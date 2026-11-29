#include "coring5/runtime/TlsConfig.hpp"
#include "coring5/runtime/Worker.hpp"

#include "support/TlsTestCertificate.hpp"
#include <gtest/gtest.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdexcept>
#include <thread>

namespace Coring5 {

class WorkerRingTest : public ::testing::Test {
protected:
  void start_worker(uint32_t tls_capacity = 0, Millis drain = Millis{10000}) {
    // init() blocks signals on the issuing thread, just as in WorkerGroup.
    ASSERT_EQ(pthread_sigmask(SIG_SETMASK, nullptr, &old_mask_), 0);
    RuntimeConfig runtime;
    runtime.buffer_count = 4;
    runtime.tls_sessions_per_worker = tls_capacity;
    runtime.drain_timeout = drain;
    if (tls_capacity != 0) {
      runtime.buffer_size = 64 * 1024; // larger than the baseline TLS queue
    }
    runtime.relay_memory_mib = 1;
    runtime.http1_stage_effective =
        Limits{}.max_head_bytes + runtime.buffer_size;
    runtime.pool_capacity[pool_index(PoolId::Http1)] = 2;
    worker = std::make_unique<Worker>(WorkerInit{.id = {},
                                                 .runtime = runtime,
                                                 .mailbox = &mailbox,
                                                 .metrics = &metrics});
    auto initialized = worker->init();
    ASSERT_TRUE(initialized) << initialized.error();
    ring = worker->ring_.get();
    ring->after_batch = [this] {
      if (get(metrics.loop_iterations) >= 12) {
        throw std::logic_error(
            "worker did not drain within the scripted iterations");
      }
      for (const auto ref : worker->ctx_->closed) {
        worker->connections_->visit(ref.pool, [&](auto &pool) {
          const auto *conn = pool.get(ref.handle);
          ASSERT_NE(conn, nullptr);
          EXPECT_EQ(conn->core.state(), ConnCore::State::Closed);
          EXPECT_EQ(conn->core.inflight(), 0U);
        });
        ++closed_count;
      }
    };

    mailbox_tag = queued(OpKind::Mailbox, mailbox.event_fd()).tag;
  }

  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(start_worker());
    auto snapshot = std::make_shared<ConfigSnapshot>();
    auto &spec = snapshot->listeners.emplace_back();
    spec.id = ListenerId{1};
    spec.protocol = ProtocolKind::Http1;
    spec.route = "default";
    auto &routes = snapshot->routes[spec.route];
    routes.hosts.emplace("", 0);
    routes.vhosts.emplace_back().exact.emplace("/", RespondRoute{200, "hello"});
    // FakeRing records fd numbers only. Give the worker actual owned fds
    // so the tests observe exactly when it releases them.
    listener = ::dup(mailbox.event_fd());
    ASSERT_GE(listener, 0);
    ApplyConfig apply{snapshot, {}, {}, {}};
    apply.add.push_back({spec.id, FdOwner(listener)});
    mailbox.post(std::move(apply));
    notify_mailbox();
    step();

    accept_tag = queued(OpKind::Accept, listener).tag;
    client = ::dup(mailbox.event_fd());
    ASSERT_GE(client, 0);
    ring->complete(accept_tag, client, IORING_CQE_F_MORE);
    step();
    ASSERT_EQ(get(metrics.conns_live), 1U);
    const auto recv = queued(OpKind::Recv, client);
    constexpr std::string_view request =
        "GET / HTTP/1.1\r\nHost: example.test\r\n\r\n";
    ASSERT_NE(worker->buffers_.get(), nullptr);
    (void)worker->buffers_->fill(0, std::as_bytes(std::span(request)));
    ring->complete(recv.tag, static_cast<int32_t>(request.size()),
                   IORING_CQE_F_BUFFER);
    step();
    send = queued(OpKind::Send, client);
    ASSERT_GT(send.len, 1U);
    ASSERT_EQ(worker->exchanges_->live(), 1U);
    ASSERT_GT(worker->chunks_.peak_in_use(), 0U);
    ASSERT_GT(worker->stage_.in_use(), 0U);
  }

  void TearDown() override {
    worker.reset();
    EXPECT_EQ(pthread_sigmask(SIG_SETMASK, &old_mask_, nullptr), 0);
  }

  FakeSubmission queued(OpKind kind, int fd) const {
    for (const auto &op : ring->pending) {
      if (op.kind == kind && op.fd == fd) {
        return op;
      }
    }
    throw std::logic_error("expected worker submission missing");
  }

  void step() {
    ASSERT_FALSE(worker->done_);
    worker->run_once();
  }
  void notify_mailbox() {
    ring->complete(mailbox_tag, POLLIN, IORING_CQE_F_MORE);
  }
  void tick_without_mailbox() {
    ring->complete(OpTag::make(OpKind::Tick, 0, 0), -ETIME);
  }
  std::shared_ptr<ConfigSnapshot> copy_snapshot() const {
    return std::make_shared<ConfigSnapshot>(*worker->snapshot_);
  }

  void shutdown(Millis timeout) {
    mailbox.post(Shutdown{timeout});
    notify_mailbox();
    step();
    listener_cancel = queued(OpKind::Cancel, listener).tag;
  }

  void expect_clean(unsigned closed = 1) {
    // Let the production loop process the final batch and any re-listed
    // exchange.
    worker->run();
    EXPECT_TRUE(worker->done_);
    EXPECT_EQ(closed_count, closed);
    EXPECT_EQ(worker->connections_->live(), 0U);
    EXPECT_EQ(worker->listeners_->live(), 0U);
    EXPECT_EQ(worker->exchanges_->live(), 0U);
    EXPECT_FALSE(worker->exchanges_->has_ready());
    EXPECT_EQ(worker->buffers_->free_count(), worker->buffers_->count());
    EXPECT_EQ(worker->stage_.free_count(), worker->stage_.capacity());
    EXPECT_EQ(worker->chunks_.free_count(), worker->chunks_.capacity());
    if (worker->tls_) {
      EXPECT_EQ(worker->tls_->live(), 0U);
      EXPECT_FALSE(worker->tls_->has_ready());
    }
    EXPECT_EQ(get(metrics.stale_events), 0U);
    for (const int fd : {listener, client}) {
      EXPECT_EQ(fcntl(fd, F_GETFD), -1);
      EXPECT_EQ(errno, EBADF);
    }
  }

  TlsTransportPool *tls_pool() const { return worker->tls_.get(); }
  uint32_t tls_live() const { return tls_pool() ? tls_pool()->live() : 0U; }
  std::shared_ptr<ReloadAck> reserve_tls() {
    auto ack = std::make_shared<ReloadAck>(1);
    mailbox.post(PrepareTls{ack});
    notify_mailbox();
    step();
    EXPECT_TRUE(ack->done());
    return ack;
  }
  void expire_handshake() {
    worker->timers_->advance(
        worker->ctx_->now + Limits{}.header_timeout + Millis{50},
        [this](TimerNode &node) {
          EXPECT_EQ(node.kind, DeadlineKind::TlsHandshake);
          EXPECT_TRUE(worker->connections_->on_timer(*worker->ctx_, node.pool,
                                                     node.owner, node.kind));
        });
  }
  void feed(OpTag tag, std::span<const std::byte> bytes) {
    (void)worker->buffers_->fill(0, bytes);
    ring->complete(tag, static_cast<int32_t>(bytes.size()),
                   IORING_CQE_F_BUFFER);
    step();
  }

  sigset_t old_mask_{};
  Mailbox mailbox;
  WorkerMetrics metrics{};
  std::unique_ptr<Worker> worker;
  FakeRing *ring{};
  int listener{-1}, client{-1};
  OpTag mailbox_tag{}, accept_tag{}, listener_cancel{};
  FakeSubmission send{};
  unsigned closed_count{0};
};

TEST_F(WorkerRingTest, GracefulDrainFinishesShortSend) {
  shutdown(Millis{60000});
  ring->complete(listener_cancel, 0);
  ring->complete(send.tag, 1);
  step();
  EXPECT_NE(fcntl(listener, F_GETFD), -1); // final accept CQE outstanding
  EXPECT_NE(fcntl(client, F_GETFD), -1);
  const auto rest = queued(OpKind::Send, client);
  ASSERT_EQ(rest.len, send.len - 1);
  ring->complete(accept_tag, -ECANCELED);
  ring->complete(rest.tag, static_cast<int32_t>(rest.len));
  expect_clean();
  EXPECT_EQ(get(metrics.bytes_out), send.len);
}

TEST_F(WorkerRingTest, ExpiredDrainWaitsForCancelledSend) {
  shutdown(Millis{0});
  const auto cancel = queued(OpKind::Cancel, client);
  ring->complete(accept_tag, -ECANCELED);
  ring->complete(cancel.tag, 0);
  step();
  EXPECT_NE(fcntl(listener, F_GETFD), -1); // listener cancel still outstanding
  EXPECT_NE(fcntl(client, F_GETFD), -1);   // send still outstanding
  EXPECT_EQ(get(metrics.conns_live), 1U);
  ring->complete(send.tag, -ECANCELED);
  ring->complete(listener_cancel, 0);
  expect_clean();
  EXPECT_EQ(get(metrics.bytes_out), 0U);
}

TEST_F(WorkerRingTest, MissingTlsPreparationDoesNotDispatchPlaintext) {
  auto snapshot = copy_snapshot();
  auto &spec = snapshot->listeners.emplace_back();
  spec.id = ListenerId{2};
  spec.protocol = ProtocolKind::Http1;
  spec.tls = "edge";

  const int tls_listener = ::dup(mailbox.event_fd());
  ASSERT_GE(tls_listener, 0);
  ApplyConfig apply{snapshot, {}, {}, {}};
  apply.add.push_back({spec.id, FdOwner(tls_listener)});
  mailbox.post(std::move(apply));
  notify_mailbox();
  step();

  const int tls_client = ::dup(mailbox.event_fd());
  ASSERT_GE(tls_client, 0);
  ring->complete(queued(OpKind::Accept, tls_listener).tag, tls_client,
                 IORING_CQE_F_MORE);
  step();
  EXPECT_EQ(get(metrics.conns_live), 1U); // original plaintext connection
  EXPECT_EQ(get(metrics.conns_rejected), 1U);
  EXPECT_EQ(get(metrics.stale_events), 0U);
  EXPECT_EQ(fcntl(tls_client, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
}

static Result<OpenSslControlScope> test_tls_control_scope() {
  if (auto scope = OpenSslControlScope::acquire()) {
    return scope;
  }
  constexpr std::size_t mib = 1024 * 1024;
  return OpenSslControlScope::start({16 * mib, 2 * mib, mib / 4, 1, 2});
}

class WorkerTlsStagingTest : public WorkerRingTest {
protected:
  void SetUp() override {
    {
      auto control = test_tls_control_scope();
      ASSERT_TRUE(control);
    }
    ASSERT_NO_FATAL_FAILURE(start_worker(1));
  }
};

TEST_F(WorkerTlsStagingTest, PreparationTimeoutReleasesUnpublishedResources) {
  auto reservation = std::make_shared<ReloadAck>(2);
  mailbox.post(PrepareTls{reservation});
  notify_mailbox();
  step();
  ASSERT_NE(tls_pool(), nullptr);
  EXPECT_EQ(tls_live(), 0U);
  EXPECT_FALSE(reservation->wait_for(Millis{0})); // another worker never acked
  reservation.reset();

  tick_without_mailbox();
  step();
  EXPECT_EQ(tls_pool(), nullptr);
  EXPECT_TRUE(reclaim_openssl_worker(0));
  EXPECT_EQ(get(metrics.config_generation), 0U);
  EXPECT_EQ(get(metrics.stale_events), 0U);
}

class WorkerTlsRingTest : public WorkerRingTest {
protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(prepare_peer());
    ASSERT_NO_FATAL_FAILURE(start_worker(tls_capacity(), tls_drain()));
    ASSERT_EQ(tls_pool(), nullptr);
    auto reservation = reserve_tls();
    ASSERT_EQ(reservation->failures(), 0U);
    ASSERT_NE(tls_pool(), nullptr);
    auto snapshot = std::make_shared<ConfigSnapshot>();
    auto &spec = snapshot->listeners.emplace_back();
    spec.id = ListenerId{1};
    spec.protocol = ProtocolKind::Http1;
    spec.tls = "edge";
    listener = ::dup(mailbox.event_fd());
    ASSERT_GE(listener, 0);
    ApplyConfig apply{snapshot, {}, {}, {}};
    apply.certificates = certificates_;
    apply.tls_reservation = std::move(reservation);
    apply.add.push_back({spec.id, FdOwner(listener)});
    auto ack = std::make_shared<ReloadAck>(1);
    apply.ack = ack;
    auto *prepared = tls_pool();
    mailbox.post(std::move(apply));
    EXPECT_FALSE(ack->wait_for(Millis{0}));
    tick_without_mailbox();
    step(); // a loop with no mailbox CQE must keep the staged resources
    ASSERT_EQ(tls_pool(), prepared);
    notify_mailbox();
    step();
    EXPECT_TRUE(ack->done());
    EXPECT_EQ(ack->failures(), 0U);
    accept_tag = queued(OpKind::Accept, listener).tag;
    client = accept_client();
  }

  void TearDown() override {
    if (worker) {
      WorkerRingTest::TearDown();
    }
    auto control = OpenSslControlScope::acquire();
    std::vector<Message> abandoned;
    mailbox.drain(abandoned);
    abandoned.clear();
    certificates_.reset();
  }

  int accept_client() {
    const int fd = ::dup(mailbox.event_fd());
    EXPECT_GE(fd, 0);
    ring->complete(accept_tag, fd, IORING_CQE_F_MORE);
    step();
    return fd;
  }

  virtual uint32_t tls_capacity() const { return 1; }
  virtual Millis tls_drain() const { return Millis{10000}; }

  std::vector<std::byte> hello_;
  std::shared_ptr<const PreparedTls> certificates_;

private:
  void prepare_peer() {
    auto control = test_tls_control_scope();
    ASSERT_TRUE(control);
    auto pem = testing::make_test_pem();
    ASSERT_TRUE(pem);
    const auto path = "/proc/self/fd/" + std::to_string(fileno(pem.get()));
    auto server = OpenSslServerContext::load(path.c_str(), path.c_str());
    ASSERT_TRUE(server);
    auto catalogue = std::make_shared<PreparedTls>();
    catalogue->sets.emplace(
        "edge", std::make_shared<OpenSslCertificateSet>(
                    std::move(*server),
                    std::vector<OpenSslCertificateSet::NamedContext>{}));
    certificates_ = std::move(catalogue);

    std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> client_context{
        SSL_CTX_new(TLS_client_method()), SSL_CTX_free};
    ASSERT_TRUE(client_context);
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl{SSL_new(client_context.get()),
                                                  SSL_free};
    ASSERT_TRUE(ssl);
    auto *bio = BIO_new(BIO_s_mem());
    ASSERT_NE(bio, nullptr);
    SSL_set0_wbio(ssl.get(), bio);
    auto *input = BIO_new(BIO_s_mem());
    ASSERT_NE(input, nullptr);
    SSL_set0_rbio(ssl.get(), input);
    SSL_set_connect_state(ssl.get());
    const int ret = SSL_do_handshake(ssl.get());
    ASSERT_EQ(SSL_get_error(ssl.get(), ret), SSL_ERROR_WANT_READ);
    hello_.resize(BIO_ctrl_pending(bio));
    std::size_t n = 0;
    ASSERT_EQ(BIO_read_ex(bio, hello_.data(), hello_.size(), &n), 1);
    ASSERT_EQ(n, hello_.size());
  }
};

TEST_F(WorkerRingTest, TlsPreparationFailureAndExpiredRequestKeepServing) {
  const auto serving = get(metrics.config_generation);
  auto failure = reserve_tls(); // this plaintext worker has a zero TLS limit
  EXPECT_EQ(failure->failures(), 1U);
  EXPECT_EQ(tls_pool(), nullptr);

  auto delayed = std::make_shared<ReloadAck>(1);
  mailbox.post(PrepareTls{delayed});
  EXPECT_FALSE(delayed->wait_for(Millis{0}));
  delayed.reset();
  notify_mailbox();
  step();
  EXPECT_EQ(tls_pool(), nullptr);
  EXPECT_EQ(get(metrics.config_generation), serving);

  shutdown(Millis{1000});
  ring->complete(accept_tag, -ECANCELED);
  ring->complete(listener_cancel, 0);
  ring->complete(send.tag, static_cast<int32_t>(send.len));
  expect_clean();
  EXPECT_EQ(get(metrics.bytes_out), send.len);
}

class WorkerTlsRetireTest : public WorkerTlsRingTest {
protected:
  uint32_t tls_capacity() const override { return 2; }
  Millis tls_drain() const override { return Millis{0}; }
};

TEST_F(WorkerTlsRetireTest, DisableRetainsPoolAndCertificateThroughFinalCqe) {
  // The retirement deadline closes the handshake with a recv outstanding.
  auto generation = std::weak_ptr{certificates_->sets.at("edge")};
  auto catalogue = std::move(certificates_);
  const auto recv = queued(OpKind::Recv, client);
  auto snapshot = copy_snapshot();
  const auto id = snapshot->listeners.front().id;
  snapshot->listeners.clear();
  mailbox.post(ApplyConfig{snapshot, {}, {id}, {}});
  notify_mailbox();
  step();

  EXPECT_EQ(tls_live(), 1U);
  EXPECT_NE(generation.lock(), nullptr);
  EXPECT_EQ(catalogue->sets.at("edge").use_count(), 2); // catalogue + session
  const auto cancel = queued(OpKind::Cancel, client);
  const int late_client = ::dup(mailbox.event_fd());
  ASSERT_GE(late_client, 0);
  ring->complete(accept_tag, late_client, IORING_CQE_F_MORE);
  ring->complete(queued(OpKind::Cancel, listener).tag, 0);
  ring->complete(cancel.tag, 0);
  step();
  EXPECT_EQ(fcntl(late_client, F_GETFD), -1);
  EXPECT_NE(tls_pool(), nullptr);
  EXPECT_EQ(tls_live(), 1U);
  EXPECT_NE(fcntl(client, F_GETFD), -1);

  ring->complete(recv.tag, -ECANCELED);
  step();
  EXPECT_EQ(tls_pool(), nullptr);
  EXPECT_EQ(catalogue->sets.at("edge").use_count(), 1);
  EXPECT_TRUE(reclaim_openssl_worker(0));
  EXPECT_EQ(get(metrics.stale_events), 0U);

  certificates_ =
      std::move(catalogue); // release the control anchor in teardown
  mailbox.post(Shutdown{Millis{1000}});
  notify_mailbox();
  ring->complete(accept_tag, -ECANCELED);
  expect_clean();
}

TEST_F(WorkerTlsRetireTest, ReenableReusesPoolWhileOlderSessionDrains) {
  const auto old_recv = queued(OpKind::Recv, client);
  auto *original = tls_pool();
  auto disabled = copy_snapshot();
  disabled->listeners.front().tls.clear();
  mailbox.post(ApplyConfig{disabled, {}, {}, {}});
  notify_mailbox();
  step();
  const auto old_cancel = queued(OpKind::Cancel, client);
  auto reservation = reserve_tls();
  ASSERT_EQ(reservation->failures(), 0U);
  auto enabled = copy_snapshot();
  enabled->listeners.front().tls = "edge";
  ApplyConfig apply{enabled, {}, {}, {}};
  apply.certificates = certificates_;
  apply.tls_reservation = std::move(reservation);
  mailbox.post(std::move(apply));
  notify_mailbox();
  step();
  EXPECT_EQ(tls_pool(), original);

  const int older = client;
  client = accept_client();
  ASSERT_EQ(tls_live(), 2U);
  const auto recv = queued(OpKind::Recv, client);
  ring->complete(old_cancel.tag, 0);
  ring->complete(old_recv.tag, -ECANCELED);
  step();
  EXPECT_EQ(fcntl(older, F_GETFD), -1);
  EXPECT_EQ(tls_pool(), original);
  EXPECT_EQ(tls_live(), 1U);

  shutdown(Millis{0});
  ring->complete(queued(OpKind::Cancel, client).tag, 0);
  ring->complete(recv.tag, -ECANCELED);
  ring->complete(accept_tag, -ECANCELED);
  ring->complete(listener_cancel, 0);
  expect_clean(2);
}

TEST(OpenSslWorkerArena, DeferredForeignFreeKeepsRetiredArenaReusable) {
  {
    auto control = test_tls_control_scope();
    ASSERT_TRUE(control);
  }
  ASSERT_TRUE(start_openssl_worker(0));
  auto *held = static_cast<unsigned char *>(OPENSSL_malloc(32));
  ASSERT_NE(held, nullptr);
  *held = 42;
  auto stopped = stop_openssl_worker();
  ASSERT_TRUE(stopped);
  EXPECT_FALSE(*stopped);
  EXPECT_FALSE(reclaim_openssl_worker(0));

  ASSERT_TRUE(start_openssl_worker(0));
  EXPECT_EQ(*held, 42);
  stopped = stop_openssl_worker();
  ASSERT_TRUE(stopped);
  EXPECT_FALSE(*stopped);
  std::thread foreign([held] { OPENSSL_free(held); });
  foreign.join();
  EXPECT_TRUE(reclaim_openssl_worker(0));

  ASSERT_TRUE(start_openssl_worker(0));
  stopped = stop_openssl_worker();
  ASSERT_TRUE(stopped);
  EXPECT_TRUE(*stopped);
}

TEST(OpenSslWorkerArena, GrowingReallocExhaustionPreservesDataAndCharge) {
  {
    auto control = test_tls_control_scope();
    ASSERT_TRUE(control);
  }
  ASSERT_TRUE(start_openssl_worker(0));
  constexpr std::size_t mib = 1024 * 1024;
  auto *held = static_cast<unsigned char *>(OPENSSL_malloc(mib));
  ASSERT_NE(held, nullptr);
  held[0] = 42;
  held[mib - 1] = 76;
  // The 2 MiB worker arena can't hold the original and replacement together.
  auto *replacement = OPENSSL_realloc(held, mib + mib / 2);
  EXPECT_EQ(replacement, nullptr);
  if (replacement == nullptr) {
    EXPECT_EQ(held[0], 42);
    EXPECT_EQ(held[mib - 1], 76);
    OPENSSL_free(held);
  } else {
    OPENSSL_free(replacement);
  }

  // Reuse the original extent. OpenSSL may have allocated error state beside
  // it while reporting the realloc failure, splitting the available space.
  replacement = OPENSSL_malloc(mib);
  EXPECT_NE(replacement, nullptr);
  OPENSSL_free(replacement);
  auto stopped = stop_openssl_worker();
  ASSERT_TRUE(stopped);
  EXPECT_TRUE(*stopped);
}

TEST_F(WorkerTlsRingTest, HandshakeTimeoutRetainsSlotThroughLateReceive) {
  const auto recv = queued(OpKind::Recv, client);
  expire_handshake();
  const auto cancel = queued(OpKind::Cancel, client);
  ring->complete(cancel.tag, 0);
  const int rejected = accept_client();
  EXPECT_EQ(tls_live(), 1U);
  EXPECT_EQ(get(metrics.conns_rejected), 1U);
  EXPECT_EQ(get(metrics.closes[static_cast<size_t>(Errc::Timeout)]), 1U);
  EXPECT_EQ(fcntl(rejected, F_GETFD), -1);
  EXPECT_NE(fcntl(client, F_GETFD), -1);

  ASSERT_NO_FATAL_FAILURE(feed(recv.tag, hello_));
  EXPECT_EQ(tls_live(), 0U);
  EXPECT_EQ(fcntl(client, F_GETFD), -1);
  client = accept_client();
  const auto reused = queued(OpKind::Recv, client);
  EXPECT_EQ(reused.tag.index(), recv.tag.index());
  EXPECT_NE(reused.tag.gen(), recv.tag.gen());
  shutdown(Millis{1000});
  ring->complete(queued(OpKind::Cancel, client).tag, 0);
  ring->complete(reused.tag, -ECANCELED);
  ring->complete(accept_tag, -ECANCELED);
  ring->complete(listener_cancel, 0);
  expect_clean(3);
}

TEST_F(WorkerTlsRingTest, FragmentedHandshakeShortSendAndDrain) {
  const auto hello = std::span<const std::byte>(hello_);
  ASSERT_GT(hello.size(), 7U);
  ASSERT_NO_FATAL_FAILURE(
      feed(queued(OpKind::Recv, client).tag, hello.first(7)));
  ASSERT_NO_FATAL_FAILURE(
      feed(queued(OpKind::Recv, client).tag, hello.subspan(7)));
  const auto flight = queued(OpKind::Send, client);
  const auto recv = queued(OpKind::Recv, client);
  ASSERT_GT(flight.len, 1U);
  const auto *wire = static_cast<const std::byte *>(flight.buf);
  const std::vector<std::byte> expected(wire + 1, wire + flight.len);
  ring->complete(flight.tag, 1);
  step();
  const auto suffix = queued(OpKind::Send, client);
  EXPECT_EQ(suffix.buf, wire + 1);
  ASSERT_EQ(suffix.len, expected.size());
  EXPECT_TRUE(std::ranges::equal(
      expected,
      std::span(static_cast<const std::byte *>(suffix.buf), suffix.len)));
  EXPECT_EQ(get(metrics.bytes_out), 1U);

  shutdown(Millis{1000});
  ring->complete(queued(OpKind::Cancel, client).tag, 0);
  ring->complete(recv.tag, -ECANCELED);
  ring->complete(accept_tag, -ECANCELED);
  ring->complete(listener_cancel, 0);
  step();
  EXPECT_EQ(tls_live(), 1U);
  EXPECT_NE(fcntl(client, F_GETFD), -1);
  ring->complete(suffix.tag, static_cast<int32_t>(suffix.len));
  expect_clean();
}

TEST_F(WorkerTlsRingTest, SqFullAfterFragmentShedsWithoutCountingRecv) {
  const auto recv = queued(OpKind::Recv, client);
  ring->sq_capacity = 0;
  ASSERT_NO_FATAL_FAILURE(feed(recv.tag, std::span(hello_).first(7)));
  EXPECT_EQ(tls_live(), 0U);
  EXPECT_EQ(get(metrics.conns_live), 0U);
  EXPECT_EQ(get(metrics.closes[static_cast<size_t>(Errc::Overloaded)]), 1U);
  EXPECT_EQ(fcntl(client, F_GETFD), -1);

  ring->sq_capacity = ~0U;
  shutdown(Millis{1000});
  ring->complete(accept_tag, -ECANCELED);
  ring->complete(listener_cancel, 0);
  expect_clean(0); // the slot was closed by the TLS drain after the CQE batch
}

TEST_F(WorkerTlsRingTest, FatalAlertDrainsBeforeReap) {
  // A server receiving a ServerHello must send a fatal alert.
  ASSERT_GT(hello_.size(), 5U);
  hello_[5] = std::byte{2};
  ASSERT_NO_FATAL_FAILURE(feed(queued(OpKind::Recv, client).tag, hello_));
  const auto alert = queued(OpKind::Send, client);
  ASSERT_GT(alert.len, 1U);
  const auto *wire = static_cast<const std::byte *>(alert.buf);
  EXPECT_EQ(wire[0], std::byte{21}); // alert record
  ring->complete(alert.tag, 1);
  step();
  EXPECT_EQ(tls_live(), 1U);
  EXPECT_NE(fcntl(client, F_GETFD), -1);
  const auto suffix = queued(OpKind::Send, client);
  EXPECT_EQ(suffix.buf, wire + 1);
  EXPECT_EQ(suffix.len, alert.len - 1);
  ring->complete(suffix.tag, static_cast<int32_t>(suffix.len));
  step();
  EXPECT_EQ(tls_live(), 0U);
  EXPECT_EQ(fcntl(client, F_GETFD), -1);
  EXPECT_EQ(get(metrics.closes[static_cast<size_t>(Errc::TlsFailure)]), 1U);

  shutdown(Millis{1000});
  ring->complete(accept_tag, -ECANCELED);
  ring->complete(listener_cancel, 0);
  expect_clean(0); // the TLS drain closed the connection after the CQE batch
}

} // namespace Coring5
