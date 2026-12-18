#include "coring5/runtime/ConfigGenerations.hpp"
#include "coring5/runtime/TlsConfig.hpp"
#include "coring5/runtime/Worker.hpp"

#include "support/TlsTestCertificate.hpp"
#include <gtest/gtest.h>
#include <openssl/ssl.h>

#include <algorithm>
#include <arpa/inet.h>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdexcept>
#include <sys/wait.h>
#include <thread>

namespace {
thread_local bool count_new = false;
thread_local unsigned new_calls = 0;
} // namespace

extern "C" void *__real__Znwm(std::size_t);
extern "C" void *__wrap__Znwm(std::size_t bytes) {
  if (count_new) {
    ++new_calls;
  }
  return __real__Znwm(bytes);
}

namespace Coring5 {

class WorkerRingTest : public ::testing::Test {
protected:
  void start_worker(uint32_t tls_capacity = 0, Millis drain = Millis{10000},
                    WorkerId id = {}) {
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
    runtime.pool_capacity[pool_index(PoolId::L4)] = 1;
    worker = std::make_unique<Worker>(WorkerInit{.id = id,
                                                 .runtime = runtime,
                                                 .mailbox = &mailbox,
                                                 .metrics = &metrics});
    auto initialized = worker->init();
    ASSERT_TRUE(initialized) << initialized.error();
    ring = worker->ring_.get();
    ring->track_operations = true;
    ring->after_batch = [this] {
      for (const auto ref : worker->ctx_->closed) {
        worker->connections_->visit(ref.pool, [&](auto &pool) {
          const auto *conn = pool.get(ref.handle);
          ASSERT_NE(conn, nullptr);
          EXPECT_EQ(conn->core.state(), ConnCore::State::Closed);
          EXPECT_EQ(conn->core.inflight(), 0U);
          EXPECT_TRUE(
              std::ranges::none_of(ring->outstanding, [ref](const auto &op) {
                const auto owner = op.tag.handle();
                return owner.index == ref.handle.index &&
                       owner.gen == ref.handle.gen &&
                       op.tag.pool() == ref.pool && op.kind != OpKind::Accept &&
                       !(op.kind == OpKind::Cancel &&
                         op.tag.aux() == kAuxWorker);
              }));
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
    ASSERT_TRUE(worker->buffers_->select(0, std::as_bytes(std::span(request))));
    ring->complete(recv.tag, static_cast<int32_t>(request.size()),
                   IORING_CQE_F_BUFFER);
    step();
    send = queued(OpKind::Send, client);
    ASSERT_GT(send.len, 1U);
    ASSERT_EQ(worker->exchanges_->live(), 1U);
    ASSERT_GT(worker->chunks_.peak_in_use(), 0U);
    ASSERT_GT(worker->stage_.in_use(), 0U);
  }

  void TearDown() override { cleanup_worker(); }

  void cleanup_worker() {
    if (ring) {
      // Detach any observers left by a test that exited before explicit reset.
      ring->before_destroy = {};
      buffers().before_unregister = {};
      buffers().before_destroy = {};
    }
    if (ring && !worker->done_) {
      ring->sq_capacity = ~0U;
      ring->cq_capacity = std::numeric_limits<std::size_t>::max();
      ring->submit_script.clear();
      fail_unregister(0);
      if (worker->phase_ == Worker::Phase::Running) {
        mailbox.post(Shutdown{Millis{0}});
        notify_mailbox();
        step();
      }
      for (unsigned attempt = 0; !worker->done_ && attempt < 12; ++attempt) {
        complete_remaining();
        step();
      }
      EXPECT_TRUE(worker->done_);
      // On unexpected test failure the fake has no kernel borrowers. Dispose
      // the fixture after recording the failure instead of fail-stopping CTest.
      worker->done_ = true;
    }
    ring = nullptr;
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
    if (done()) {
      EXPECT_TRUE(ring->operations_retired());
      EXPECT_EQ(worker->buffers_->invalid_transitions, 0U);
    }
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

  void complete_remaining(bool infrastructure_only = false) {
    ring->flush();
    for (const auto &op : ring->outstanding) {
      const bool infra =
          op.kind == OpKind::Mailbox || op.kind == OpKind::Tick ||
          (op.kind == OpKind::Cancel && (op.tag.aux() == kAuxMailboxCancel ||
                                         op.tag.aux() == kAuxTickCancel));
      if ((!infrastructure_only || infra) && !ring->completion_queued(op.tag)) {
        ring->complete(op.tag,
                       op.kind == OpKind::Cancel ? -ENOENT : -ECANCELED);
      }
    }
  }

  void expect_clean(unsigned closed = 1) {
    step(); // callers have supplied the final application completions
    for (unsigned i = 0; !worker->done_ && i < 5; ++i) {
      complete_remaining(true);
      step();
    }
    EXPECT_TRUE(ring->queues_drained());
    EXPECT_TRUE(ring->operations_retired());
    EXPECT_FALSE(worker->buffers_->registered);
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

  FakeSubmission pending_kind(OpKind kind) const {
    for (const auto &op : ring->pending) {
      if (op.kind == kind) {
        return op;
      }
    }
    throw std::logic_error("expected worker submission missing");
  }

  void before_hard_deadline() {
    worker->drain_deadline_ = Clock::now() - kIoRecoveryGrace + Millis{2000};
    worker->check_shutdown_progress();
    EXPECT_FALSE(worker->done_);
  }
  void shorten_watchdog() { worker->recovery_deadline_.arm(Millis{100}); }
  void expire_recovery() {
    worker->drain_deadline_ = Clock::now() - kIoRecoveryGrace;
    worker->check_shutdown_progress();
  }
  void assert_oracle_rejects_missing_tick_pin() {
    worker->tick_armed_ = false; // deliberate mutation of the worker's proof
    EXPECT_TRUE(ring->queues_drained());
    worker->check_shutdown_progress();
    EXPECT_TRUE(worker->done_);
    EXPECT_FALSE(ring->operations_retired());
    ASSERT_EQ(ring->outstanding.size(), 1U);
    EXPECT_EQ(ring->outstanding.front().kind, OpKind::Tick);
  }
  FakeBufferRing &buffers() { return *worker->buffers_; }
  void fail_unregister(int error) {
    worker->buffers_->unregister_error = error;
  }
  bool done() const { return worker->done_; }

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
  void expect_http_closing(Handle owner) {
    worker->connections_->visit(PoolId::Http1, [&](auto &pool) {
      auto *conn = pool.get(owner);
      ASSERT_NE(conn, nullptr);
      EXPECT_EQ(conn->core.state(), ConnCore::State::Closing);
      EXPECT_GT(conn->core.inflight(), 0U);
    });
  }

  // The fake worker follows run_once's CQ, timers, Exchange and TLS order.
  uint64_t advance_tls(Millis elapsed) {
    auto &ctx = *worker->ctx_;
    ctx.now += elapsed;
    ring->reap([this](const Cqe &cqe) { worker->dispatch(cqe); });
    worker->timers_->advance(ctx.now, [&](TimerNode &node) {
      EXPECT_TRUE(worker->connections_->on_timer(ctx, node.pool, node.owner,
                                                 node.kind));
    });
    const auto closes = get(metrics.closes[static_cast<size_t>(Errc::Timeout)]);
    worker->drain_exchanges();
    tls_pool()->drain([&](ConnRef owner) {
      EXPECT_TRUE(worker->connections_->on_tls(ctx, owner));
    });
    (void)retry_visits();
    worker->reap_closed();
    return closes;
  }

  void install_limits(Millis idle, uint32_t high = 262144) {
    auto config = copy_snapshot();
    ++config->generation;
    config->limits.idle_timeout = idle;
    config->limits.queue_high_watermark = high;
    config->limits.queue_low_watermark = high / 2;
    ApplyConfig apply{config, {}, {}, {}};
    apply.upstreams = UpstreamPool::prepare(*config);
    worker->apply(apply);
  }
  WorkerCapacity observe() {
    worker->publish_capacity();
    return metrics.capacity.read().value();
  }
  void advance_io(Millis elapsed) {
    worker->ctx_->now += elapsed;
    ring->flush();
    ring->reap([this](const Cqe &cqe) { worker->dispatch(cqe); });
    buffers().publish();
  }
  void fire_relay(Handle owner) {
    ASSERT_TRUE(worker->connections_->on_timer(*worker->ctx_, PoolId::L4, owner,
                                               DeadlineKind::Idle));
  }
  auto timeouts() const {
    return get(metrics.closes[static_cast<std::size_t>(Errc::Timeout)]);
  }
  void expire_connect_timer() {
    worker->ctx_->now += Millis{1000};
    worker->timers_->advance(worker->ctx_->now, [this](TimerNode &node) {
      EXPECT_EQ(node.kind, DeadlineKind::UpstreamConnect);
      EXPECT_TRUE(worker->connections_->on_timer(*worker->ctx_, node.pool,
                                                 node.owner, node.kind));
    });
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
    constexpr uint16_t bid = 3;
    ASSERT_TRUE(worker->buffers_->select(bid, bytes));
    ring->complete(tag, static_cast<int32_t>(bytes.size()),
                   IORING_CQE_F_BUFFER | (bid << IORING_CQE_BUFFER_SHIFT));
    step();
  }

  Handle add_fake_listener(ListenerId id, FdOwner fd, bool armed) {
    const auto [h, slot] = worker->listeners_->create(id, std::move(fd));
    if (slot && armed) {
      worker->arm_accept(h, *slot);
    }
    return h;
  }
  uint32_t listener_capacity() const { return worker->listeners_->capacity(); }
  Handle listener_handle(ListenerId id) const {
    return worker->find_listener(id);
  }
  std::shared_ptr<ListenerReload>
  prepare_reload(std::shared_ptr<ConfigSnapshot> snapshot,
                 std::size_t workers = 1) {
    auto attempt = std::make_shared<ListenerReload>(workers);
    attempt->snapshot = std::move(snapshot);
    attempt->base_generation = worker->snapshot_->generation;
    attempt->decision = ReloadDecision::Preparing;
    EXPECT_TRUE(mailbox.reserve_reload(attempt));
    return attempt;
  }
  auto &idle_upstreams() { return worker->idle_upstreams_; }
  auto &upstreams() { return *worker->upstreams_; }
  const auto &staged() const { return worker->staged_listeners_; }
  auto *get_listener(Handle handle) { return worker->listeners_->get(handle); }
  bool destroy_unarmed_listener(Handle handle) {
    return worker->listeners_->destroy(handle);
  }

  ListenerId last_accept_id() const { return worker->ctx_->accepted.listener; }
  unsigned retry_visits() { return worker->retry_cancels(); }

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

class M503Dial : public WorkerRingTest {
protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(start_worker());
    auto config = std::make_shared<ConfigSnapshot>();
    auto &upstream = config->upstreams.emplace_back();
    upstream.connect_timeout = Millis{500};
    upstream.id = UpstreamId{1};
    upstream.backends.push_back(*Endpoint::parse("127.0.0.1:12345"));
    auto &spec = config->listeners.emplace_back();
    spec.id = ListenerId{1};
    spec.protocol = ProtocolKind::L4;
    spec.upstream_id = upstream.id;
    listener = ::dup(mailbox.event_fd());
    ASSERT_GE(listener, 0);
    ApplyConfig apply{config, {}, {}, {}};
    apply.upstreams = UpstreamPool::prepare(*config);
    apply.add.push_back({spec.id, FdOwner(listener)});
    mailbox.post(std::move(apply));
    notify_mailbox();
    step();
    accept_tag = queued(OpKind::Accept, listener).tag;
    client = ::dup(mailbox.event_fd());
    ASSERT_GE(client, 0);
    ring->complete(accept_tag, client, IORING_CQE_F_MORE);
    step();
    connect = pending_kind(OpKind::Connect);
    timeout = pending_kind(OpKind::LinkTimeout);
    peer = connect.fd;
    ASSERT_NE(connect.buf, nullptr);
    ASSERT_NE(timeout.buf, nullptr);
  }

  FakeSubmission connect{}, timeout{};
  int peer{-1};
};

class M503Relay : public M503Dial {
protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(M503Dial::SetUp());
    ring->complete(connect.tag, 0);
    step(); // both SQEs submitted, CONNECT completes first
    EXPECT_EQ(get(metrics.upstream_connect_ok), 0U);
    ring->complete(timeout.tag, -ECANCELED);
    step();
    EXPECT_EQ(get(metrics.upstream_connect_ok), 1U);
  }
};

TEST_F(M503Dial, PartialSubmitOrphanRejectsSuccessfulConnect) {
  ring->submit_script.push_back({1, EINTR});
  step();
  ASSERT_EQ(ring->pending.size(), 1U);
  EXPECT_EQ(ring->pending.front().tag.raw, timeout.tag.raw);
  tick_without_mailbox();
  step(); // FakeRing independently generates the orphan's -EINVAL
  EXPECT_NE(::fcntl(peer, F_GETFD), -1); // CONNECT still owns the fd
  ring->complete(connect.tag, 0);
  step(); // a late success cannot revive the dial
  EXPECT_EQ(get(metrics.upstream_connect_ok), 0U);
  EXPECT_EQ(get(metrics.upstream_connect_fail), 1U);
  EXPECT_NE(::fcntl(peer, F_GETFD), -1); // cancellation owns the fd
  shutdown(Millis{0});
  complete_remaining();
  expect_clean();
}

TEST_F(M503Dial, KernelTimeoutWinsOverConnectSuccess) {
  ring->complete(timeout.tag, -ETIME);
  step();
  EXPECT_NE(::fcntl(peer, F_GETFD), -1);
  EXPECT_EQ(get(metrics.upstream_connect_fail), 1U);
  const auto cancel_peer = queued(OpKind::Cancel, peer);
  const auto cancel_client = queued(OpKind::Cancel, client);
  ring->complete(connect.tag, 0);
  step();
  EXPECT_EQ(get(metrics.upstream_connect_ok), 0U);
  EXPECT_EQ(get(metrics.upstream_connect_fail), 1U);
  EXPECT_NE(::fcntl(peer, F_GETFD), -1);
  ring->complete(cancel_peer.tag, -ENOENT);
  ring->complete(cancel_client.tag, -ENOENT);
  step();
  EXPECT_EQ(::fcntl(peer, F_GETFD), -1);
}

TEST_F(M503Dial, WheelExpiryDuringSaturationPinsDialThroughFailedCancel) {
  ring->flush();
  ring->sq_capacity = 0;
  expire_connect_timer();
  EXPECT_EQ(get(metrics.upstream_connect_fail), 1U);
  EXPECT_NE(::fcntl(peer, F_GETFD), -1);
  EXPECT_NE(::fcntl(client, F_GETFD), -1);
  ring->sq_capacity = ~0U;
  tick_without_mailbox();
  step();
  const auto cancel = queued(OpKind::Cancel, peer);
  const auto primary_cancel = queued(OpKind::Cancel, client);
  ring->complete(cancel.tag, -ENOENT);
  ring->complete(primary_cancel.tag, -EALREADY);
  step();
  EXPECT_NE(::fcntl(peer, F_GETFD), -1);
  EXPECT_EQ(get(metrics.conns_live), 1U);
  ring->complete(connect.tag, 0);
  ring->complete(timeout.tag, -ECANCELED);
  step();
  EXPECT_EQ(get(metrics.upstream_connect_ok), 0U);
  EXPECT_EQ(get(metrics.upstream_connect_fail), 1U);
  EXPECT_EQ(::fcntl(peer, F_GETFD), -1);
}

class M509Relay : public M503Relay {
protected:
  FakeSubmission operation(OpKind kind, int fd) {
    ring->flush();
    for (const auto &op : ring->outstanding) {
      if (op.fd == fd && op.kind == kind) {
        return op;
      }
    }
    throw std::logic_error("missing relay operation");
  }
  void receive(int fd, uint32_t n, Millis elapsed = {}) {
    const auto tag = operation(OpKind::Recv, fd).tag;
    ASSERT_TRUE(buffers().select(2, std::vector<std::byte>(n, std::byte{42})));
    ring->complete(tag, static_cast<int32_t>(n),
                   IORING_CQE_F_BUFFER | (2U << IORING_CQE_BUFFER_SHIFT));
    advance_io(elapsed);
  }
  void transmit(int fd, uint32_t n, Millis elapsed = {}) {
    const auto op = operation(OpKind::Send, fd);
    ASSERT_LE(n, op.len);
    ring->complete(op.tag, static_cast<int32_t>(n));
    advance_io(elapsed);
  }
  void check_idle(unsigned before, unsigned after) {
    install_limits(Millis{before});
    receive(client, 1);
    transmit(peer, 1);
    advance_io(Millis{before - 1});
    install_limits(Millis{after});
    fire_relay(connect.tag.handle());
    EXPECT_EQ(timeouts(), 0U);
    advance_io(Millis{1});
    fire_relay(connect.tag.handle());
    EXPECT_EQ(timeouts(), 1U);
  }
  void expect_paused() {
    ring->flush();
    EXPECT_TRUE(std::ranges::none_of(ring->outstanding, [&](const auto &op) {
      return op.kind == OpKind::Recv && op.fd == client;
    }));
    EXPECT_EQ(get(metrics.relay_pauses), 1U);
    EXPECT_EQ(ring->ledger_errors, 0U);
  }
};

TEST_F(M509Relay, IncreaseNearExpiryDoesNotExtendIdle) {
  check_idle(500, 3000);
}
TEST_F(M509Relay, DecreaseNearExpiryDoesNotShortenIdle) {
  check_idle(3000, 500);
}

TEST_F(M509Relay, ProgressStartsNewIntervalButOnlyForItsOwnSink) {
  install_limits(Millis{500});
  receive(client, 32);
  receive(peer, 32, Millis{100});
  install_limits(Millis{3000});
  transmit(peer, 1, Millis{399});
  advance_io(Millis{100});
  fire_relay(connect.tag.handle()); // the reverse queue expires at t=600
  EXPECT_EQ(timeouts(), 0U);
  advance_io(Millis{1});
  fire_relay(connect.tag.handle());
  EXPECT_EQ(timeouts(), 1U);
}

TEST_F(M509Relay, ShortSendUsesNewShorterInterval) {
  install_limits(Millis{3000});
  receive(client, 32);
  install_limits(Millis{500});
  transmit(peer, 1, Millis{2000});
  advance_io(Millis{499});
  fire_relay(connect.tag.handle());
  EXPECT_EQ(timeouts(), 0U);
  advance_io(Millis{1});
  fire_relay(connect.tag.handle());
  EXPECT_EQ(timeouts(), 1U);
}

TEST_F(M509Relay, LowerHighWithOneFullCompletionOutstanding) {
  const auto size = buffers().buf_size();
  install_limits(Millis{3000}, size + 1);
  receive(client, size);
  const auto head = operation(OpKind::Send, peer);
  install_limits(Millis{3000}, size);
  receive(client, size); // exactly one more full lease may arrive
  expect_paused();
  EXPECT_EQ(observe().relay.used, 2U);
  EXPECT_EQ(operation(OpKind::Send, peer).buf, head.buf);
  transmit(peer, size);
  expect_paused();
  transmit(peer, size / 2);
  EXPECT_EQ(operation(OpKind::Recv, client).len, 0U);
  transmit(peer, size / 2);
  receive(client, 1);
  transmit(peer, 1);
  EXPECT_EQ(observe().relay.used, 0U);
  EXPECT_EQ(buffers().free_count(), buffers().count());
}

TEST_F(M509Relay, EnobufsRetryRechecksNewWatermark) {
  const auto size = buffers().buf_size();
  install_limits(Millis{3000}, size + 1);
  receive(client, size);
  ring->complete(operation(OpKind::Recv, client).tag, -ENOBUFS);
  advance_io({});
  EXPECT_EQ(get(metrics.nobufs), 1U);
  install_limits(Millis{3000}, size);
  advance_io(Millis{50});
  fire_relay(connect.tag.handle());
  expect_paused();
  transmit(peer, size);
  receive(client, size);
  transmit(peer, size);
  EXPECT_EQ(observe().relay.used, 0U);
  EXPECT_EQ(ring->ledger_errors, 0U);
}

TEST_F(M509Relay, SnapshotCannotInferUndispatchedBufferSelections) {
  auto before = observe();
  ASSERT_TRUE(buffers().select(2, {}));
  EXPECT_EQ(observe().buffers.used, before.buffers.used);
  auto lease = buffers().take(2, 0);
  ASSERT_TRUE(lease.valid());
  EXPECT_EQ(observe().buffers.used, 1U);
  lease.release();
  auto returned = observe();
  EXPECT_EQ(returned.buffers.used, 0U);
  EXPECT_EQ(returned.buffers_unpublished, 1U);
  buffers().publish();
  EXPECT_EQ(observe().buffers_unpublished, 0U);
}

TEST_F(M503Relay, LateReceiveAndSendPinBothFdsAndChunkAfterHardStop) {
  const auto reverse_recv = queued(OpKind::Recv, peer);
  constexpr std::string_view data = "relayed";
  feed(queued(OpKind::Recv, client).tag, std::as_bytes(std::span(data)));
  const auto output = queued(OpKind::Send, peer);
  const auto *pinned = static_cast<const char *>(output.buf);
  ASSERT_EQ(std::string_view(pinned, output.len), data);
  const auto forward_recv = queued(OpKind::Recv, client);
  shutdown(Millis{0});
  const auto peer_cancel = queued(OpKind::Cancel, peer);
  const auto client_cancel = queued(OpKind::Cancel, client);
  ring->complete(peer_cancel.tag, 1);
  ring->complete(listener_cancel, 0);
  ring->complete(accept_tag, -ECANCELED);
  step();
  before_hard_deadline();
  EXPECT_EQ(std::string_view(pinned, output.len), data);
  EXPECT_GT(get(metrics.relay_chunks_in_use), 0U);
  feed(reverse_recv.tag, {});
  ring->complete(forward_recv.tag, -ECANCELED);
  ring->complete(output.tag, -ECANCELED);
  step();
  EXPECT_NE(fcntl(peer, F_GETFD), -1);
  EXPECT_NE(fcntl(client, F_GETFD), -1);
  ring->complete(client_cancel.tag, -ENOENT);
  expect_clean();
  EXPECT_EQ(fcntl(peer, F_GETFD), -1);
}

using M503Http1 = WorkerRingTest;

TEST_F(M503Http1, HardStopKeepsStageAndFdUntilTerminalAndRetriesUnregister) {
  const auto bytes =
      std::span(static_cast<const std::byte *>(send.buf), send.len);
  const std::vector<std::byte> original(bytes.begin(), bytes.end());
  shutdown(Millis{0});
  const auto cancel = queued(OpKind::Cancel, client);
  ring->complete(cancel.tag, -EALREADY);
  ring->complete(listener_cancel, 0);
  step();
  before_hard_deadline();

  const int late = ::dup(mailbox.event_fd());
  ASSERT_GE(late, 0);
  ring->cq_capacity = 1;
  ring->complete(accept_tag, late, IORING_CQE_F_MORE);
  ring->complete(accept_tag, -ECANCELED);
  step();
  EXPECT_EQ(fcntl(late, F_GETFD), -1);
  EXPECT_NE(fcntl(listener, F_GETFD), -1);
  EXPECT_NE(fcntl(client, F_GETFD), -1);
  EXPECT_TRUE(std::ranges::equal(bytes, original));
  step();
  EXPECT_EQ(fcntl(listener, F_GETFD), -1);

  ring->complete(send.tag, -ECANCELED);
  step();
  EXPECT_EQ(fcntl(client, F_GETFD), -1);
  FdOwner reused_owner(::fcntl(mailbox.event_fd(), F_DUPFD_CLOEXEC, client));
  ASSERT_EQ(reused_owner.get(), client);
  fail_unregister(EIO);
  for (unsigned i = 0; i < 5; ++i) {
    complete_remaining(true);
    step();
  }
  EXPECT_TRUE(ring->queues_drained());
  EXPECT_FALSE(done());
  EXPECT_NE(fcntl(reused_owner.get(), F_GETFD), -1);
  fail_unregister(0);
  step();
  EXPECT_TRUE(done());
}

TEST_F(M503Http1, UnregisterThenRingThenSlabAfterTerminalCompletions) {
  std::vector<std::string_view> events;
  events.reserve(3);
  buffers().before_unregister = [&] {
    EXPECT_TRUE(ring->operations_retired());
    EXPECT_EQ(buffers().pending_count(), 0U);
    EXPECT_EQ(::fcntl(client, F_GETFD), -1);
    EXPECT_EQ(::fcntl(listener, F_GETFD), -1);
    events.push_back("unregister");
  };
  const auto *group = &buffers();
  ring->before_destroy = [&, group] {
    EXPECT_FALSE(group->registered);
    events.push_back("ring");
  };
  buffers().before_destroy = [&] { events.push_back("slab"); };
  shutdown(Millis{0});
  complete_remaining();
  expect_clean();
  ring = nullptr;
  worker.reset();
  EXPECT_EQ(events,
            (std::vector<std::string_view>{"unregister", "ring", "slab"}));
}

TEST_F(M503Http1, TeardownDetachesObserversAfterInjectedException) {
  unsigned calls = 0;
  try {
    auto state = std::make_shared<bool>(true);
    ring->before_destroy = [state, &calls] { ++calls; };
    buffers().before_unregister = [state, &calls] { ++calls; };
    buffers().before_destroy = [state, &calls] { ++calls; };
    throw std::logic_error("observer scope exit");
  } catch (const std::logic_error &) {
    cleanup_worker();
  }
  EXPECT_EQ(calls, 0U);
}

TEST_F(M503Http1, MissingCompletionTriggersStandaloneFailStop) {
  EXPECT_EXIT(
      {
        shutdown(Millis{0});
        if (done() || ::fcntl(client, F_GETFD) < 0 ||
            get(metrics.conns_live) != 1 || ::testing::Test::HasFailure()) {
          std::_Exit(2);
        }
        worker->run(); // No clock injection: a target remains outstanding.
        std::_Exit(3);
      },
      ::testing::ExitedWithCode(kIoFailStopExit),
      "predicate=outstanding_owners");
}

TEST_F(M503Http1, WatchdogExpiresWhileRecoveryIterationIsBlocked) {
  EXPECT_EXIT(
      {
        shutdown(Millis{0});
        shorten_watchdog();
        ring->after_batch = [] { (void)::poll(nullptr, 0, -1); };
        worker->run();
        std::_Exit(3);
      },
      ::testing::KilledBySignal(SIGKILL), "");
}

TEST_F(M503Http1, FatalEnterSkipsOrdinaryTeardown) {
  EXPECT_EXIT(
      {
        ring->submit_script.push_back({0, EIO});
        worker->run();
        std::_Exit(3);
      },
      ::testing::ExitedWithCode(kIoFailStopExit),
      "predicate=ring_enter.*errno=5");
}

TEST_F(M503Http1, ServingExceptionDoesNotReplayBatch) {
  EXPECT_EXIT(
      {
        ring->after_batch = [] { throw std::logic_error("dispatch fault"); };
        tick_without_mailbox();
        worker->run();
        std::_Exit(3);
      },
      ::testing::ExitedWithCode(kIoFailStopExit),
      "predicate=serving_exception");
}

TEST_F(M503Http1, LostCompletionPreventsSuccessfulTeardown) {
  EXPECT_EXIT(
      {
        ring->lost_entries_fault = true;
        ring->submit_script.push_back({0, EBADR});
        step();
        complete_remaining();
        step();
        if (done() || !ring->operations_retired()) {
          std::_Exit(2);
        }
        expire_recovery();
        std::_Exit(3);
      },
      ::testing::ExitedWithCode(kIoFailStopExit),
      "predicate=ownership_integrity.*ownership_error=1");
}

TEST_F(M503Http1, PermanentUnregisterFailureRetainsErrno) {
  EXPECT_EXIT(
      {
        fail_unregister(EIO);
        shutdown(Millis{0});
        for (unsigned i = 0; i < 5 && !done(); ++i) {
          complete_remaining();
          step();
        }
        if (done() || !ring->operations_retired()) {
          std::_Exit(2);
        }
        expire_recovery();
        std::_Exit(3);
      },
      ::testing::ExitedWithCode(kIoFailStopExit),
      "predicate=buffer_unregister category=internal errno=5.*available=4 "
      "total=4 pending=0");
}

TEST(M503Recovery, ClosedStderrStillExitsProcess) {
  EXPECT_EXIT(
      {
        ::close(STDERR_FILENO);
        io_fail_stop("injected failure");
      },
      ::testing::ExitedWithCode(kIoFailStopExit), "");
}

TEST(M503Recovery, FullBlockingStderrCannotDelayFailStop) {
  EXPECT_EXIT(
      {
        int fd[2];
        if (::pipe2(fd, O_CLOEXEC | O_NONBLOCK) != 0) {
          std::_Exit(2);
        }
        char buffer[4096]{};
        while (::write(fd[1], buffer, sizeof(buffer)) > 0) {
        }
        if (errno != EAGAIN || ::dup2(fd[1], STDERR_FILENO) < 0 ||
            ::fcntl(STDERR_FILENO, F_SETFL, 0) < 0) {
          std::_Exit(3);
        }
        io_fail_stop("injected failure");
      },
      ::testing::KilledBySignal(SIGKILL), "");
}

TEST_F(M503Http1, IndependentOracleDetectsMissingOwnershipPin) {
  EXPECT_EXIT(
      {
        shutdown(Millis{0});
        ring->flush();
        const auto tick = OpTag::make(OpKind::Tick, 0, 0);
        for (const auto &op : ring->outstanding) {
          if (op.tag.raw != tick.raw) {
            ring->complete(op.tag, -ECANCELED);
          }
        }
        step();
        step(); // deliver Exchange work scheduled by slot retirement
        if (done()) {
          std::_Exit(2);
        }
        assert_oracle_rejects_missing_tick_pin();
        std::_Exit(::testing::Test::HasFailure() ? 3 : 0);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST_F(M503Http1, CancelQueueSaturationAndRetriedPartialSubmit) {
  ring->sq_capacity = 0;
  mailbox.post(Shutdown{Millis{0}});
  notify_mailbox();
  step();
  before_hard_deadline();
  EXPECT_NE(fcntl(client, F_GETFD), -1);
  ring->sq_capacity = ~0U;
  step();
  ASSERT_GE(ring->pending.size(), 2U);
  const auto remaining = ring->pending.size();
  ring->submit_script.push_back({1, EBUSY});
  step();
  EXPECT_EQ(ring->pending.size(), remaining - 1);
  ring->submit_script.push_back({0, EINTR});
  step();
  EXPECT_EQ(ring->pending.size(), remaining - 1);
  ring->submit_script.push_back({1});
  step();
  EXPECT_EQ(ring->pending.size(), remaining - 2);
  complete_remaining();
  expect_clean();
}

class M503Listener : public WorkerRingTest {
protected:
  void SetUp() override { ASSERT_NO_FATAL_FAILURE(start_worker()); }
};

TEST(M514Generations, ExactByteReservationAndAbortRelease) {
  ConfigGenerations generations;
  const auto capacity = ConfigGenerations::kByteCapacity;
  EXPECT_FALSE(generations.admit(capacity + 1));
  EXPECT_TRUE(generations.admit(capacity - 1));
  ConfigGenerations::Record first;
  first.generation = 1;
  first.reserved_bytes = capacity - 1;
  const auto active = first.lend_snapshot(std::make_shared<ConfigSnapshot>());
  generations.stage(std::move(first));
  generations.publish(*active);
  EXPECT_FALSE(generations.admit(2));
  ASSERT_TRUE(generations.admit(1));
  ConfigGenerations::Record second;
  second.generation = 2;
  second.reserved_bytes = 1;
  auto snapshot = second.lend_snapshot(std::make_shared<ConfigSnapshot>());
  generations.stage(std::move(second));
  EXPECT_EQ(generations.reserved_bytes(), capacity);
  EXPECT_FALSE(generations.admit(1));
  generations.collect(); // aborted delivery still owns the snapshot
  EXPECT_EQ(generations.retained(), 2U);
  snapshot.reset();
  generations.collect();
  EXPECT_EQ(generations.released(), 1U);
  EXPECT_EQ(generations.reserved_bytes(), capacity - 1);
  EXPECT_EQ(generations.rejected(), 3U);
  EXPECT_TRUE(generations.admit(1));
}

TEST(M514Generations, WeakAcquisitionDuringCollectionPreservesLastOwner) {
  ConfigGenerations generations;
  std::atomic<int> gate{0};
  std::thread::id empty_destroyer;
  std::thread::id live_destroyer;
  std::weak_ptr<const std::string> weak_route;
  const auto stage = [&](uint64_t id, auto deleter) {
    ConfigGenerations::Record record;
    record.generation = id;
    record.reserved_bytes = id;
    auto snapshot =
        std::shared_ptr<ConfigSnapshot>(new ConfigSnapshot, deleter);
    if (id == 2) {
      auto &action = snapshot->routes["site"].vhosts.emplace_back().exact["/"];
      action = RespondRoute{200, "narrow"};
      record.pin_routes(snapshot->routes);
      weak_route = std::get<RespondRoute>(action).text;
    }
    auto loan = record.lend_snapshot(std::move(snapshot));
    generations.stage(std::move(record));
    return loan;
  };
  auto barrier = stage(1, [&](const ConfigSnapshot *value) {
    delete value;
    gate.store(1);
    gate.notify_one();
    gate.wait(1);
  });
  auto empty = stage(2, [&](const ConfigSnapshot *value) {
    empty_destroyer = std::this_thread::get_id();
    delete value;
  });
  auto live = stage(3, [&](const ConfigSnapshot *value) {
    live_destroyer = std::this_thread::get_id();
    delete value;
  });
  auto weak_empty = std::weak_ptr(empty);
  auto weak_live = std::weak_ptr(live);
  barrier.reset();
  empty.reset();
  auto borrower = std::thread([&, existing = std::move(live)]() mutable {
    gate.wait(0);
    EXPECT_FALSE(weak_empty.lock());
    auto narrow = weak_route.lock();
    EXPECT_NE(narrow, nullptr);
    if (narrow) {
      EXPECT_EQ(*narrow, "narrow");
    }
    auto late = weak_live.lock();
    EXPECT_EQ(late, existing);
    existing.reset();
    gate.store(2);
    gate.notify_one();
    gate.wait(2);
    late.reset();
  });
  generations.collect();
  EXPECT_EQ(generations.retained(), 2U);
  EXPECT_EQ(generations.reserved_bytes(), 5U);
  EXPECT_EQ(empty_destroyer, std::this_thread::get_id());
  gate.store(3);
  gate.notify_one();
  borrower.join();
  EXPECT_EQ(live_destroyer, std::thread::id{});
  EXPECT_FALSE(weak_live.lock());
  EXPECT_FALSE(weak_route.lock());
  EXPECT_EQ(generations.reserved_bytes(), 5U);
  generations.collect();
  EXPECT_EQ(live_destroyer, std::this_thread::get_id());
  EXPECT_EQ(generations.released(), 3U);
  EXPECT_EQ(generations.reserved_bytes(), 0U);
}

TEST(M514Generations, ReusesKnownRouteBackingAcrossIndependentLoans) {
  for (const bool release_first : {true, false}) {
    ConfigGenerations generations;
    auto opaque = std::make_shared<const std::string>("shared");
    auto opaque_observer = std::weak_ptr(opaque);
    std::weak_ptr<const std::string> backing;
    std::array<std::shared_ptr<const std::string>, 2> pins;
    for (std::size_t i = 0; i < pins.size(); ++i) {
      RouteSets routes;
      auto &action = routes["site"].vhosts.emplace_back().exact["/"];
      std::get<RespondRoute>(action).text = i == 0 ? opaque : pins[0];
      ConfigGenerations::Record record;
      record.generation = i + 1;
      record.reserved_bytes = 1;
      record.pin_routes(routes);
      pins[i] = std::get<RespondRoute>(action).text;
      if (i == 0) {
        EXPECT_NE(pins[0].get(), opaque.get());
        // Inspect the physical backing through the unit's control record.
        backing =
            *std::static_pointer_cast<const std::shared_ptr<const std::string>>(
                record.routes.front());
      }
      generations.stage(std::move(record));
    }
    opaque.reset();
    EXPECT_TRUE(opaque_observer.expired());
    ASSERT_EQ(pins[0].get(), pins[1].get());
    EXPECT_TRUE(pins[0].owner_before(pins[1]) || pins[1].owner_before(pins[0]));
    pins[release_first ? 0 : 1].reset();
    generations.collect();
    EXPECT_FALSE(backing.expired());
    EXPECT_EQ(generations.released(), 1U);
    EXPECT_EQ(generations.reserved_bytes(), 1U);
    pins[release_first ? 1 : 0].reset();
    EXPECT_FALSE(backing.expired());
    generations.collect();
    EXPECT_TRUE(backing.expired());
    EXPECT_EQ(generations.released(), 2U);
    EXPECT_EQ(generations.reserved_bytes(), 0U);
  }
}

class M514Http : public M503Listener {};

TEST_F(M514Http, PendingSendKeepsRouteAcrossCommitUntilTerminalCompletion) {
  ConfigGenerations generations;
  auto original = copy_snapshot();
  original->generation = 1;
  auto &spec = original->listeners.emplace_back();
  spec.id = ListenerId{1};
  spec.protocol = ProtocolKind::Http1;
  spec.route = "site";
  auto &routes = original->routes[spec.route];
  routes.hosts.emplace("", 0);
  auto &action = routes.vhosts.emplace_back().exact["/"];
  action = RespondRoute{200, std::string(1024 * 1024, 'x')};
  ConfigGenerations::Record record;
  record.generation = 1;
  record.reserved_bytes = 1;
  record.pin_routes(original->routes);
  auto loan = record.lend_snapshot(original);
  const auto bytes = std::weak_ptr(std::get<RespondRoute>(action).text);
  const auto snapshot = std::weak_ptr(loan);
  generations.stage(std::move(record));
  generations.publish(*loan);
  const auto listener_id = spec.id;
  original.reset();
  listener = ::dup(mailbox.event_fd());
  ASSERT_GE(listener, 0);
  ApplyConfig apply{std::move(loan), {}, {}, {}};
  apply.add.push_back({listener_id, FdOwner(listener)});
  mailbox.post(std::move(apply));
  notify_mailbox();
  step();
  accept_tag = queued(OpKind::Accept, listener).tag;
  client = ::dup(mailbox.event_fd());
  ASSERT_GE(client, 0);
  ring->complete(accept_tag, client);
  step();
  constexpr std::string_view request = "GET / HTTP/1.1\r\nHost: site\r\n\r\n";
  feed(queued(OpKind::Recv, client).tag, std::as_bytes(std::span(request)));
  const auto output = queued(OpKind::Send, client);
  const auto data =
      std::string(static_cast<const char *>(output.buf), output.len);
  ASSERT_TRUE(data.starts_with("HTTP/1.1 200"));

  auto next = copy_snapshot();
  next->generation = 2;
  next->routes.at("site").vhosts.front().exact.at("/") =
      RespondRoute{200, "new"};
  ConfigGenerations::Record replacement;
  replacement.generation = next->generation;
  auto next_loan = replacement.lend_snapshot(next);
  generations.stage(std::move(replacement));
  auto attempt = prepare_reload(std::move(next));
  attempt->snapshot = next_loan;
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers.front().state, ReloadState::Ready);
  attempt->decision = ReloadDecision::Committed;
  generations.publish(*next_loan);
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers.front().state, ReloadState::Applied);
  generations.collect();
  EXPECT_TRUE(snapshot.expired());
  EXPECT_FALSE(bytes.expired());
  EXPECT_EQ(generations.retained(), 2U);
  EXPECT_EQ(std::string_view(static_cast<const char *>(output.buf), output.len),
            data);

  shutdown(Millis{0});
  ring->complete(queued(OpKind::Cancel, client).tag, -ENOENT);
  ring->complete(listener_cancel, 0);
  ring->complete(accept_tag, -ECANCELED);
  step();
  generations.collect();
  EXPECT_FALSE(bytes.expired());
  ring->complete(output.tag, -ECANCELED);
  complete_remaining();
  expect_clean();
  EXPECT_TRUE(bytes.expired()); // public loans ended with the CQE
  EXPECT_EQ(generations.reserved_bytes(), 1U); // private backing remains
  generations.collect();
  EXPECT_TRUE(bytes.expired());
  EXPECT_EQ(generations.released(), 1U);
}

TEST_F(M514Http, FileLookupKeepsOptionsAndDuplicateDirectoryAcrossCommit) {
  ConfigGenerations generations;
  auto original = copy_snapshot();
  original->generation = 1;
  auto &spec = original->listeners.emplace_back();
  spec.id = ListenerId{1};
  spec.protocol = ProtocolKind::Http1;
  spec.route = "files";
  auto &routes = original->routes[spec.route];
  routes.hosts.emplace("", 0);
  auto &action = routes.vhosts.emplace_back().prefix["/"];
  action = StaticRoute{
      "/tmp", std::make_shared<const StaticFileOptions>(
                  StaticFileOptions{.try_files = {"$uri", "/original.html"}})};
  auto roots = std::make_shared<StaticRoots>();
  auto root = StaticFileRoot::open("/tmp");
  ASSERT_TRUE(root);
  const int prepared_fd = root->fd();
  roots->directories.emplace("/tmp", std::move(*root));
  ConfigGenerations::Record record;
  record.generation = 1;
  record.reserved_bytes = 1;
  record.roots = roots;
  record.pin_routes(original->routes);
  auto loan = record.lend_snapshot(original);
  const auto options = std::weak_ptr(std::get<StaticRoute>(action).options);
  generations.stage(std::move(record));
  generations.publish(*loan);
  const auto listener_id = spec.id;
  original.reset();

  listener = ::dup(mailbox.event_fd());
  ASSERT_GE(listener, 0);
  ApplyConfig apply{std::move(loan), {}, {}, {}};
  apply.roots = std::move(roots);
  apply.add.push_back({listener_id, FdOwner(listener)});
  mailbox.post(std::move(apply));
  notify_mailbox();
  step();
  accept_tag = queued(OpKind::Accept, listener).tag;
  client = ::dup(mailbox.event_fd());
  ASSERT_GE(client, 0);
  ring->complete(accept_tag, client);
  step();
  constexpr std::string_view request =
      "GET /file HTTP/1.1\r\nHost: site\r\n\r\n";
  feed(queued(OpKind::Recv, client).tag, std::as_bytes(std::span(request)));
  auto open =
      std::ranges::find(ring->pending, OpKind::FileOpen, &FakeSubmission::kind);
  ASSERT_NE(open, ring->pending.end());
  const auto first = *open;
  EXPECT_STREQ(static_cast<const char *>(first.buf), "file");
  ASSERT_NE(first.fd, prepared_fd);

  auto next = copy_snapshot();
  next->generation = 2;
  next->routes.at("files").vhosts.front().prefix.at("/") =
      RespondRoute{200, "new"};
  ConfigGenerations::Record replacement;
  replacement.generation = next->generation;
  auto next_loan = replacement.lend_snapshot(next);
  generations.stage(std::move(replacement));
  auto attempt = prepare_reload(std::move(next));
  attempt->snapshot = next_loan;
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers.front().state, ReloadState::Ready);
  attempt->decision = ReloadDecision::Committed;
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers.front().state, ReloadState::Applied);

  generations.publish(*next_loan);
  generations.collect();
  EXPECT_FALSE(options.expired());
  EXPECT_EQ(::fcntl(prepared_fd, F_GETFD), -1);
  EXPECT_GE(::fcntl(first.fd, F_GETFD), 0);
  ring->complete(first.tag, -ENOENT);
  step();
  const auto fallback = queued(OpKind::FileOpen, first.fd);
  EXPECT_STREQ(static_cast<const char *>(fallback.buf), "original.html");
  shutdown(Millis{0});
  ring->complete(queued(OpKind::Cancel, client).tag, -ENOENT);
  ring->complete(listener_cancel, 0);
  ring->complete(accept_tag, -ECANCELED);
  step();
  generations.collect();
  EXPECT_GE(::fcntl(fallback.fd, F_GETFD), 0);
  EXPECT_FALSE(options.expired());
  ring->complete(fallback.tag, -ECANCELED);
  complete_remaining();
  expect_clean();
  EXPECT_EQ(::fcntl(fallback.fd, F_GETFD), -1);
  EXPECT_TRUE(options.expired());
  EXPECT_EQ(generations.reserved_bytes(), 1U);
  generations.collect();
  EXPECT_EQ(generations.reserved_bytes(), 0U);
}

TEST_F(M514Http, CommitFencesChangedIdleUpstreamAndKeepsCompatibleSocket) {
  const auto install = [&](uint64_t generation, const char *address) {
    auto snapshot = copy_snapshot();
    snapshot->generation = generation;
    snapshot->upstreams = {
        {UpstreamId{1}, "origin", {*Endpoint::parse(address)}}};
    auto attempt = prepare_reload(snapshot);
    attempt->workers[0].upstreams = UpstreamPool::prepare(*snapshot);
    notify_mailbox();
    step();
    ASSERT_EQ(attempt->workers[0].state, ReloadState::Ready);
    attempt->decision = ReloadDecision::Committed;
    notify_mailbox();
    step();
    EXPECT_EQ(attempt->workers[0].state, ReloadState::Applied);
  };
  ASSERT_NO_FATAL_FAILURE(install(1, "127.0.0.1:8080"));
  auto before = upstreams().pick(UpstreamId{1}, Clock::now());
  ASSERT_TRUE(before);
  int pair[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
  FdOwner peer(pair[1]);
  idle_upstreams().park(*before, Clock::now() + Millis{5000}, FdOwner(pair[0]));
  ASSERT_EQ(idle_upstreams().live(), 1U);

  ASSERT_NO_FATAL_FAILURE(install(2, "127.0.0.1:8080"));
  EXPECT_EQ(idle_upstreams().live(), 1U);
  EXPECT_GE(::fcntl(pair[0], F_GETFD), 0);
  ASSERT_NO_FATAL_FAILURE(install(3, "127.0.0.1:8081"));
  EXPECT_EQ(idle_upstreams().live(), 0U);
  EXPECT_EQ(::fcntl(pair[0], F_GETFD), -1);
  EXPECT_EQ(upstreams().endpoint(*before), nullptr);
  char byte;
  EXPECT_EQ(::recv(peer.get(), &byte, 1, MSG_DONTWAIT), 0);
}

class M504Listener : public M503Listener {};

TEST_F(M504Listener, FreeSlotsAreReservedBeforeCommitEvenWithFullSq) {
  auto config = copy_snapshot();
  config->generation = 1;
  auto &spec = config->listeners.emplace_back();
  spec.id = ListenerId{1};
  auto attempt = prepare_reload(config);
  attempt->add.push_back(spec.id);
  const int fd = ::dup(mailbox.event_fd());
  ASSERT_GE(fd, 0);
  attempt->workers[0].fds.emplace_back(fd);

  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers[0].state, ReloadState::Ready);
  ASSERT_EQ(staged().size(), 1U);
  const auto handle = staged().front();
  const auto *reserved = get_listener(handle);
  ASSERT_NE(reserved, nullptr);
  EXPECT_FALSE(reserved->fd);
  EXPECT_EQ(get(metrics.config_generation), 0U);

  ring->sq_capacity = 0;
  attempt->decision = ReloadDecision::Committed;
  // No notification. Terminal tick completion drives fallback and makes
  // rearming the tick fail while the SQ remains full.
  tick_without_mailbox();
  ring->pending.reserve(8);
  ring->submitted.reserve(8);
  ring->outstanding.reserve(8);
  new_calls = 0;
  count_new = true;
  step();
  count_new = false;
  EXPECT_EQ(new_calls, 0U);
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Applied);
  EXPECT_FALSE(attempt->workers[0].fds.front());
  const auto *installed = get_listener(handle);
  ASSERT_NE(installed, nullptr);
  EXPECT_EQ(installed->fd.get(), fd);
  EXPECT_FALSE(installed->accept_armed);
  EXPECT_NE(installed->cancel_retry.next, &installed->cancel_retry);
  EXPECT_EQ(get(metrics.config_generation), 1U);
  EXPECT_FALSE(mailbox.reload());

  ring->sq_capacity = ~0U;
  auto observer = std::move(ring->after_batch);
  ring->after_batch = [&] {
    // A listener that made no progress gets one SQ slot before CQ callbacks
    // could refill the SQ. Other accept work stays in the normal batch.
    EXPECT_EQ(queued(OpKind::Accept, fd).tag.handle().gen, handle.gen);
  };
  step(); // bounded enter when the tick could not be armed
  ring->after_batch = std::move(observer);
  EXPECT_EQ(queued(OpKind::Accept, fd).tag.handle().gen, handle.gen);
  EXPECT_FALSE(queued(OpKind::Accept, fd).multishot);
}

TEST_F(M504Listener, FullPoolNeverBorrowsOutgoingSlots) {
  const ListenerId outgoing{1};
  const auto out = add_fake_listener(outgoing, FdOwner{}, false);
  ASSERT_TRUE(out.valid());
  for (uint32_t i = 2; i <= listener_capacity(); ++i) {
    ASSERT_TRUE(add_fake_listener(ListenerId{i}, FdOwner{}, false).valid());
  }
  auto config = copy_snapshot();
  config->generation = 1;
  config->listeners.emplace_back().id = ListenerId{listener_capacity() + 1};
  auto attempt = prepare_reload(config);
  attempt->add.push_back(config->listeners.front().id);
  attempt->remove.push_back(outgoing);
  notify_mailbox();
  step();
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Rejected);
  EXPECT_STREQ(attempt->workers[0].failure, "listener slot capacity exhausted");
  EXPECT_EQ(get(metrics.config_generation), 0U);
  EXPECT_EQ(listener_handle(outgoing).gen, out.gen);
  attempt->decision = ReloadDecision::Aborted;
  tick_without_mailbox();
  step();
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Aborted);
  EXPECT_FALSE(mailbox.reload());
  EXPECT_NE(get_listener(out), nullptr);
}

TEST_F(M504Listener, OneShotCreditSurvivesCancelUntilLateSuccessfulAccept) {
  auto config = copy_snapshot();
  config->generation = 1;
  const auto id = config->listeners.emplace_back().id = ListenerId{1};
  auto install = prepare_reload(config);
  install->add.push_back(id);
  const int fd = ::dup(mailbox.event_fd());
  ASSERT_GE(fd, 0);
  install->workers[0].fds.emplace_back(fd);
  notify_mailbox();
  step();
  ASSERT_EQ(install->workers[0].state, ReloadState::Ready);
  install->decision = ReloadDecision::Committed;
  notify_mailbox();
  step();
  const auto target = queued(OpKind::Accept, fd);
  ASSERT_FALSE(target.multishot);

  auto empty = copy_snapshot();
  empty->generation = 2;
  empty->listeners.clear();
  auto retire = prepare_reload(empty);
  retire->remove.push_back(id);
  notify_mailbox();
  step();
  ASSERT_EQ(retire->workers[0].state, ReloadState::Ready);
  retire->decision = ReloadDecision::Committed;
  notify_mailbox();
  step();
  ring->complete(queued(OpKind::Cancel, fd).tag, 0);
  step();
  const auto *pinned = get_listener(target.tag.handle());
  ASSERT_NE(pinned, nullptr);
  EXPECT_TRUE(pinned->accept_armed);
  EXPECT_EQ(pinned->pending_ops, 1U);

  const int late = ::dup(mailbox.event_fd());
  ASSERT_GE(late, 0);
  ring->complete(target.tag, late);
  step();
  EXPECT_EQ(::fcntl(late, F_GETFD), -1);
  EXPECT_EQ(::fcntl(fd, F_GETFD), -1);
  EXPECT_EQ(get_listener(target.tag.handle()), nullptr);
  EXPECT_EQ(get(metrics.stale_events), 0U);
}

TEST_F(M504Listener, OneShotListenersAllArmWithSingleSqSlotAvailable) {
  auto config = copy_snapshot();
  config->generation = 1;
  auto attempt = prepare_reload(config);
  constexpr unsigned count = 40;
  for (unsigned i = 1; i <= count; ++i) {
    const auto id = config->listeners.emplace_back().id = ListenerId{i};
    attempt->add.push_back(id);
    const int fd = ::dup(mailbox.event_fd());
    ASSERT_GE(fd, 0);
    attempt->workers[0].fds.emplace_back(fd);
  }
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers[0].state, ReloadState::Ready);
  ring->sq_capacity = 1;
  attempt->decision = ReloadDecision::Committed;
  notify_mailbox();
  step();
  for (unsigned i = 1; i < count; ++i) {
    ASSERT_LE(ring->pending.size(), 1U);
    step();
  }
  for (const auto id : attempt->add) {
    const auto *slot = get_listener(listener_handle(id));
    ASSERT_NE(slot, nullptr);
    EXPECT_TRUE(slot->accept_armed);
    EXPECT_EQ(slot->pending_ops, 1U);
  }
}

TEST_F(M504Listener, AsymmetricCapacityRequiresBothWorkersToReserve) {
  struct Peer : M504Listener {
    using M504Listener::add_fake_listener;
    using M504Listener::destroy_unarmed_listener;
    using M504Listener::get_listener;
    using M504Listener::mailbox;
    using M504Listener::notify_mailbox;
    using M504Listener::staged;
    using M504Listener::start_worker;
    using M504Listener::step;
    ~Peer() override {
      if (worker) {
        cleanup_worker();
      }
    }
    void TestBody() override {}
  } peer;
  ASSERT_NO_FATAL_FAILURE(peer.start_worker(0, Millis{0}, WorkerId{1}));
  Handle last{};
  for (uint32_t i = 1; i <= listener_capacity(); ++i) {
    last = peer.add_fake_listener(ListenerId{i}, FdOwner{}, false);
    ASSERT_TRUE(last.valid());
  }
  const ListenerId added{listener_capacity() + 1};
  auto config = copy_snapshot();
  config->generation = 1;
  config->listeners.emplace_back().id = added;
  const auto drive = [&] {
    notify_mailbox();
    peer.notify_mailbox();
    step();
    peer.step();
  };
  for (unsigned retry = 0; retry < 2; ++retry) {
    auto attempt = prepare_reload(config, 2);
    attempt->add.push_back(added);
    ASSERT_TRUE(peer.mailbox.reserve_reload(attempt));
    drive();
    ASSERT_EQ(attempt->workers[0].state, ReloadState::Ready);
    ASSERT_EQ(staged().size(), 1U);
    const auto reserved = staged().front();
    EXPECT_EQ(attempt->workers[1].state, ReloadState::Rejected);
    EXPECT_TRUE(peer.staged().empty());
    EXPECT_EQ(get(metrics.config_generation), 0U);
    attempt->decision = ReloadDecision::Aborted;
    drive();
    EXPECT_FALSE(mailbox.reload());
    EXPECT_FALSE(peer.mailbox.reload());
    EXPECT_EQ(get_listener(reserved), nullptr);
    EXPECT_NE(peer.get_listener(last), nullptr);
  }

  ASSERT_TRUE(peer.destroy_unarmed_listener(last));
  auto attempt = prepare_reload(config, 2);
  attempt->add.push_back(added);
  ASSERT_TRUE(peer.mailbox.reserve_reload(attempt));
  drive();
  ASSERT_EQ(attempt->workers[0].state, ReloadState::Ready);
  ASSERT_EQ(attempt->workers[1].state, ReloadState::Ready);
  ASSERT_EQ(staged().size(), 1U);
  ASSERT_EQ(peer.staged().size(), 1U);
  const std::array handles{staged().front(), peer.staged().front()};
  EXPECT_EQ(handles[1].index, last.index);
  EXPECT_NE(handles[1].gen, last.gen);
  std::array<int, 2> fds{};
  for (unsigned w = 0; w < fds.size(); ++w) {
    fds[w] = ::dup(mailbox.event_fd());
    ASSERT_GE(fds[w], 0);
    attempt->workers[w].fds.emplace_back(fds[w]);
  }
  attempt->decision = ReloadDecision::Committed;
  drive();
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Applied);
  EXPECT_EQ(attempt->workers[1].state, ReloadState::Applied);
  const auto *installed = get_listener(handles[0]);
  const auto *peer_installed = peer.get_listener(handles[1]);
  ASSERT_NE(installed, nullptr);
  ASSERT_NE(peer_installed, nullptr);
  EXPECT_EQ(installed->fd.get(), fds[0]);
  EXPECT_EQ(peer_installed->fd.get(), fds[1]);
}

TEST_F(M504Listener, LateCommitBarrierKeepsServingAndShutdownIsIndependent) {
  auto config = copy_snapshot();
  config->generation = 1;
  auto &spec = config->listeners.emplace_back();
  spec.id = ListenerId{2};
  auto attempt = prepare_reload(config, 2);
  attempt->add.push_back(spec.id);
  const int fd = ::dup(mailbox.event_fd());
  ASSERT_GE(fd, 0);
  attempt->workers[0].fds.emplace_back(fd);
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers[0].state, ReloadState::Ready);
  const auto reserved = staged().front();
  attempt->withdraw_tickets = true;
  attempt->decision = ReloadDecision::Committed;
  tick_without_mailbox();
  step();
  EXPECT_TRUE(attempt->workers[0].withdrawn);
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Ready);
  EXPECT_EQ(get(metrics.config_generation), 0U);
  EXPECT_NE(get_listener(reserved), nullptr);
  EXPECT_GE(fcntl(fd, F_GETFD), 0);

  mailbox.post(Shutdown{Millis{0}});
  tick_without_mailbox(); // no mailbox CQE
  step();
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Stopped);
  EXPECT_EQ(get(metrics.config_generation), 0U);
  EXPECT_EQ(fcntl(fd, F_GETFD), -1);
  EXPECT_EQ(get_listener(reserved), nullptr);
  EXPECT_FALSE(mailbox.reload());
}

TEST_F(WorkerRingTest, TicketBarrierLetsHealthyWorkerCompleteActiveIo) {
  auto config = copy_snapshot();
  config->generation = 1;
  auto attempt = prepare_reload(config, 2);
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers[0].state, ReloadState::Ready);

  attempt->withdraw_tickets = true;
  attempt->decision = ReloadDecision::Committed;
  notify_mailbox();
  ring->complete(send.tag, static_cast<int32_t>(send.len));
  step();
  EXPECT_EQ(get(metrics.bytes_out), send.len);
  EXPECT_EQ(get(metrics.config_generation), 0U);
  EXPECT_TRUE(attempt->workers[0].withdrawn);
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Ready);

  attempt->workers[1].withdrawn = true;
  tick_without_mailbox();
  step();
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Applied);
  EXPECT_EQ(get(metrics.config_generation), 1U);
  EXPECT_FALSE(mailbox.reload());
}

TEST_F(WorkerRingTest,
       CompatibleReuseRoutesLateAcceptUsingInstalledGeneration) {
  const auto handle = accept_tag.handle();
  auto config = copy_snapshot();
  config->generation = 1;
  auto &spec = config->listeners.front();
  spec.connection_id = spec.id;
  const auto old_id = spec.id;
  spec.id = ListenerId{2};
  auto attempt = prepare_reload(config);
  attempt->reuse.push_back({old_id, spec.id});
  attempt->remove.push_back(old_id);
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers[0].state, ReloadState::Ready);
  ASSERT_TRUE(staged().empty());
  const auto *before_slot = get_listener(handle);
  ASSERT_NE(before_slot, nullptr);
  ASSERT_EQ(before_slot->pending_ops, 1U);

  attempt->decision = ReloadDecision::Committed;
  notify_mailbox();
  const int accepted_before = ::dup(mailbox.event_fd());
  ASSERT_GE(accepted_before, 0);
  ring->complete(accept_tag, accepted_before, IORING_CQE_F_MORE);
  step(); // This CQ batch precedes installation.
  ASSERT_EQ(attempt->workers[0].state, ReloadState::Applied);
  EXPECT_EQ(last_accept_id(), old_id);
  EXPECT_EQ(listener_handle(spec.id).gen, handle.gen);
  const auto *after_slot = get_listener(handle);
  ASSERT_NE(after_slot, nullptr);
  EXPECT_EQ(after_slot->fd.get(), listener);
  EXPECT_EQ(after_slot->pending_ops, 1U);
  EXPECT_TRUE(after_slot->accept_armed);
  const auto recv = queued(OpKind::Recv, accepted_before);
  ring->complete(recv.tag, -ECONNRESET);
  step();

  const int accepted_after = ::dup(mailbox.event_fd());
  ASSERT_GE(accepted_after, 0);
  ring->complete(accept_tag, accepted_after, IORING_CQE_F_MORE);
  step(); // Same kernel tag, now under the installed generation.
  EXPECT_EQ(last_accept_id(), spec.id);
  EXPECT_EQ(get(metrics.stale_events), 0U);
  EXPECT_EQ(listener_handle(spec.id).index, handle.index);
}

TEST_F(WorkerRingTest, OutgoingAcceptMayRearmWhileIndependentSlotIsReserved) {
  auto config = copy_snapshot();
  config->generation = 1;
  config->listeners.front().id = ListenerId{2};
  auto attempt = prepare_reload(config);
  attempt->add.push_back(ListenerId{2});
  attempt->remove.push_back(ListenerId{1});
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers[0].state, ReloadState::Ready);
  ASSERT_EQ(staged().size(), 1U);
  const auto reserved = staged().front();
  ASSERT_NE(reserved.index, accept_tag.handle().index);

  ring->complete(accept_tag, -EMFILE);
  tick_without_mailbox();
  step();
  const auto *rearmed = get_listener(accept_tag.handle());
  ASSERT_NE(rearmed, nullptr);
  EXPECT_TRUE(rearmed->accept_armed);
  EXPECT_EQ(queued(OpKind::Accept, listener).tag.raw, accept_tag.raw);
  EXPECT_EQ(staged().front().gen, reserved.gen);
  attempt->decision = ReloadDecision::Aborted;
  tick_without_mailbox();
  step();
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Aborted);
  EXPECT_EQ(get_listener(reserved), nullptr);
  const auto *kept = get_listener(accept_tag.handle());
  ASSERT_NE(kept, nullptr);
  EXPECT_TRUE(kept->accept_armed);
}

TEST_F(M504Listener, AbortedReservationsDoNotTouchTheNextAttempt) {
  auto config = copy_snapshot();
  config->generation = 1;
  auto &spec = config->listeners.emplace_back();
  spec.id = ListenerId{3};
  auto aborted = prepare_reload(config, 2);
  aborted->add.push_back(spec.id);
  notify_mailbox();
  step();
  ASSERT_EQ(staged().size(), 1U);
  const auto reserved = staged().front();
  aborted->decision = ReloadDecision::Aborted;
  tick_without_mailbox();
  step();
  EXPECT_EQ(aborted->workers[0].state, ReloadState::Aborted);
  ASSERT_FALSE(mailbox.reload());
  EXPECT_EQ(get_listener(reserved), nullptr);

  auto next = prepare_reload(config);
  next->add.push_back(spec.id);
  mailbox.release_reload(aborted.get());
  notify_mailbox();
  step();
  ASSERT_EQ(staged().size(), 1U);
  EXPECT_EQ(staged().front().index, reserved.index);
  EXPECT_NE(staged().front().gen, reserved.gen);
  EXPECT_EQ(next->workers[0].state, ReloadState::Ready);
  next->decision = ReloadDecision::Aborted;
  tick_without_mailbox();
  step();
}

TEST_F(M504Listener, CancelCompletionAloneDoesNotMakeRetiringSlotAvailable) {
  const auto retiring = add_fake_listener(
      ListenerId{1}, FdOwner(::dup(mailbox.event_fd())), true);
  ASSERT_TRUE(retiring.valid());
  const auto *slot = get_listener(retiring);
  ASSERT_NE(slot, nullptr);
  const int fd = slot->fd.get();
  const auto target = queued(OpKind::Accept, fd).tag;
  for (uint32_t i = 2; i <= listener_capacity(); ++i) {
    ASSERT_TRUE(add_fake_listener(ListenerId{i}, FdOwner{}, false).valid());
  }
  // Request retirement through the real transaction (no new fd required).
  auto removal = copy_snapshot();
  removal->generation = 1;
  auto retire = prepare_reload(removal);
  retire->remove.push_back(ListenerId{1});
  notify_mailbox();
  step();
  retire->decision = ReloadDecision::Committed;
  tick_without_mailbox();
  step();
  const auto cancel = queued(OpKind::Cancel, fd).tag;
  ring->complete(cancel, 0);
  step();
  ASSERT_NE(get_listener(retiring), nullptr);

  auto addition = copy_snapshot();
  addition->generation = 2;
  addition->listeners.emplace_back().id = ListenerId{listener_capacity() + 1};
  auto attempt = prepare_reload(addition);
  attempt->add.push_back(addition->listeners.front().id);
  notify_mailbox();
  step();
  EXPECT_EQ(attempt->workers[0].state, ReloadState::Rejected);
  ASSERT_NE(get_listener(retiring), nullptr);
  attempt->decision = ReloadDecision::Aborted;
  const int late = ::dup(mailbox.event_fd());
  ASSERT_GE(late, 0);
  ring->complete(target, late, IORING_CQE_F_MORE);
  step();
  EXPECT_EQ(fcntl(late, F_GETFD), -1);
  ASSERT_NE(get_listener(retiring), nullptr);
  ring->complete(target, -ECANCELED);
  step();
  EXPECT_EQ(get_listener(retiring), nullptr);
}

TEST_F(M503Listener, FullPoolReplacesListenerWithNoOutstandingOperations) {
  const ListenerId old_id{1};
  const ListenerId new_id{listener_capacity() + 1};
  listener = ::dup(mailbox.event_fd());
  ASSERT_GE(listener, 0);
  const Handle previous = add_fake_listener(old_id, FdOwner(listener), false);
  ASSERT_TRUE(previous.valid());
  for (uint32_t i = 2; i <= listener_capacity(); ++i) {
    ASSERT_TRUE(add_fake_listener(ListenerId{i}, FdOwner(), false).valid());
  }

  const int replacement = ::dup(mailbox.event_fd());
  ASSERT_GE(replacement, 0);
  auto config = std::make_shared<ConfigSnapshot>();
  config->listeners.emplace_back().id = new_id;
  auto ack = std::make_shared<ReloadAck>(1);
  ApplyConfig apply{config, {}, {}, ack};
  apply.remove.push_back(old_id);
  apply.add.push_back({new_id, FdOwner(replacement)});
  mailbox.post(std::move(apply));
  notify_mailbox();
  step();

  ASSERT_TRUE(ack->done());
  EXPECT_EQ(ack->failures(), 0U);
  EXPECT_EQ(::fcntl(listener, F_GETFD), -1);
  const Handle current = listener_handle(new_id);
  EXPECT_FALSE(listener_handle(old_id).valid());
  ASSERT_TRUE(current.valid());
  EXPECT_EQ(current.index, previous.index);
  EXPECT_NE(current.gen, previous.gen);
  EXPECT_EQ(queued(OpKind::Accept, replacement).tag.raw,
            OpTag::make(OpKind::Accept, current).raw);
  // A deliberately stale accept must never reach the new generation.
  EXPECT_EXIT(
      {
        const int late = ::dup(mailbox.event_fd());
        if (late < 0) {
          std::_Exit(2);
        }
        ring->complete(OpTag::make(OpKind::Accept, previous), late);
        step();
        std::_Exit(::fcntl(late, F_GETFD) < 0 && errno == EBADF &&
                           ::fcntl(replacement, F_GETFD) >= 0 &&
                           get(metrics.stale_events) == 1 &&
                           ring->ledger_errors == 1
                       ? 0
                       : 3);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST_F(M503Listener, SaturatedRetryVisitsOnlyOneBudgetAndResumesInOrder) {
  ring->sq_capacity = ~0U;
  std::vector<Handle> handles;
  for (uint32_t i = 1; i <= listener_capacity(); ++i) {
    const Handle h = add_fake_listener(ListenerId{i}, FdOwner(), true);
    ASSERT_TRUE(h.valid());
    handles.push_back(h);
  }
  ring->flush();
  ring->sq_capacity = 0;
  mailbox.post(Shutdown{Millis{0}});
  notify_mailbox();
  step();                         // first 32 visits, all fail
  EXPECT_EQ(retry_visits(), 32U); // next 32 visits, all fail
  ring->sq_capacity = 32;
  EXPECT_EQ(retry_visits(), 32U); // start from entry 64
  ASSERT_EQ(ring->pending.size(), 32U);
  for (unsigned i = 0; i < 32; ++i) {
    EXPECT_EQ(ring->pending[i].tag.raw,
              OpTag::make(OpKind::Cancel, handles[64 + i], kAuxWorker).raw);
  }
  // Terminal accepts can retire queued retry nodes before another visit.
  ring->sq_capacity = ~0U;
  complete_remaining();
  step();
  EXPECT_TRUE(ring->pending.empty());
  EXPECT_EQ(retry_visits(), 0U);
  EXPECT_TRUE(ring->operations_retired());
}

TEST(M503BufferRing, SelectedLeasedReturnedAndPublishedAreDistinct) {
  FakeBufferRing buffers(4, 32, 7);
  const auto data = std::as_bytes(std::span(std::string_view("bid 3")));
  ASSERT_TRUE(buffers.select(3, data));
  ASSERT_TRUE(buffers.select(1, {}));
  const auto expect_busy = [&] {
    const auto result = buffers.unregister();
    ASSERT_FALSE(result);
    EXPECT_EQ(result.error().sys, EBUSY);
  };
  expect_busy();                            // undispatched
  EXPECT_FALSE(buffers.take(2, 0).valid()); // wrong CQE BID
  auto lease = buffers.take(3, static_cast<uint32_t>(data.size()));
  ASSERT_TRUE(lease.valid());
  EXPECT_EQ(lease.id(), 3U);
  EXPECT_TRUE(std::ranges::equal(lease.bytes(), data));
  FakeBufferRing::Lease moved = std::move(lease);
  EXPECT_FALSE(lease.valid());
  auto other = buffers.take(1, 0);
  ASSERT_TRUE(other.valid());
  EXPECT_FALSE(buffers.recycle(1, moved)); // BID 1 belongs to a different lease
  expect_busy();                           // leases
  other = std::move(moved); // returns BID 1, keeps BID 3 borrowed
  EXPECT_FALSE(moved.valid());
  EXPECT_EQ(other.id(), 3U);
  other.release();
  other.release();
  EXPECT_FALSE(buffers.recycle(3, other)); // duplicate return
  EXPECT_EQ(buffers.pending_count(), 2U);
  EXPECT_FALSE(buffers.select(3, data));
  expect_busy(); // returned, unpublished
  buffers.publish();
  EXPECT_EQ(buffers.pending_count(), 0U);
  ASSERT_TRUE(buffers.select(3, data)); // recycled and published
  buffers.take(3, 0).release();
  buffers.publish();
  EXPECT_EQ(buffers.invalid_transitions, 4U);
  EXPECT_TRUE(buffers.unregister());
}

TEST(M503FakeRing, TransportEmptinessAndZcTerminalIdentityAreIndependent) {
  FakeRing ring;
  ring.track_operations = true;
  const auto tag = OpTag::make(OpKind::SendZc, 1, 1);
  std::byte data{};
  ASSERT_TRUE(ring.send_zc(3, &data, 1, tag));
  ring.flush();
  EXPECT_TRUE(ring.queues_drained());
  EXPECT_FALSE(ring.operations_retired());
  ring.complete(tag, 1, IORING_CQE_F_MORE);
  ring.reap([](const Cqe &) {});
  EXPECT_TRUE(ring.queues_drained());
  EXPECT_FALSE(ring.operations_retired());
  ring.complete(tag, 0, IORING_CQE_F_NOTIF);
  ring.reap([](const Cqe &) {});
  EXPECT_TRUE(ring.operations_retired());

  ASSERT_TRUE(ring.send_zc(-1, &data, 1, tag));
  ring.flush();
  ring.complete(tag, -EBADF);
  ring.reap([](const Cqe &) {});
  EXPECT_TRUE(ring.operations_retired());

  ring.complete(tag, 0, IORING_CQE_F_NOTIF);
  ring.reap([](const Cqe &) {});
  EXPECT_EQ(ring.ledger_errors, 1U);
  EXPECT_FALSE(ring.operations_retired());
  EXPECT_FALSE(ring.lost_entries());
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
  void SetUp() override { start_tls_worker(false); }

  void start_tls_worker(bool proxy) {
    ASSERT_NO_FATAL_FAILURE(prepare_peer(proxy));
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
    if (proxy) {
      spec.route = "proxy";
      auto &upstream = snapshot->upstreams.emplace_back();
      upstream.id = UpstreamId{1};
      upstream.connect_timeout = Millis{500};
      upstream.backends.push_back(*Endpoint::parse("127.0.0.1:12345"));
      auto &routes = snapshot->routes[spec.route];
      routes.hosts.emplace("", 0);
      routes.vhosts.emplace_back().exact.emplace(
          "/", ProxyRoute{"origin", upstream.id});
    }
    listener = ::dup(mailbox.event_fd());
    ASSERT_GE(listener, 0);
    ApplyConfig apply{snapshot, {}, {}, {}};
    apply.certificates = certificates_;
    if (proxy) {
      apply.upstreams = UpstreamPool::prepare(*snapshot);
    }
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
    if (proxy) {
      FdOwner socket(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
      FdOwner peer(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
      sockaddr_in addr{};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      auto *sa = reinterpret_cast<sockaddr *>(&addr);
      socklen_t len = sizeof(addr);
      ASSERT_EQ(::bind(socket.get(), sa, len), 0);
      ASSERT_EQ(::listen(socket.get(), 1), 0);
      ASSERT_EQ(::getsockname(socket.get(), sa, &len), 0);
      ASSERT_EQ(::connect(peer.get(), sa, len), 0);
      client = ::accept4(socket.get(), nullptr, nullptr, SOCK_CLOEXEC);
      ASSERT_GE(client, 0);
      ring->complete(accept_tag, client, IORING_CQE_F_MORE);
      step();
    } else {
      client = accept_client();
    }
  }

  void TearDown() override {
    if (worker) {
      WorkerRingTest::TearDown();
    }
    auto control = OpenSslControlScope::acquire();
    std::vector<Message> abandoned;
    mailbox.drain(abandoned);
    abandoned.clear();
    peer_.reset();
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

  std::unique_ptr<SSL, decltype(&SSL_free)> peer_{nullptr, SSL_free};
  std::vector<std::byte> hello_;
  std::shared_ptr<const PreparedTls> certificates_;

private:
  void prepare_peer(bool retain) {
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
    if (retain) {
      peer_ = std::move(ssl);
    }
  }
};

enum class TlsTimeoutOrder { WheelFirst, CqeFirst, PendingWireSend };

class M509TlsWrite : public WorkerTlsRingTest {
protected:
  void SetUp() override { start_tls_worker(true); }

  void start_request() {
    feed(queued(OpKind::Recv, client).tag, hello_);
    const auto flight = queued(OpKind::Send, client);
    std::vector<std::byte> ciphertext;
    // Keep the client-side OpenSSL allocator separate from the worker arena.
    std::thread([&] {
      auto scope = test_tls_control_scope();
      ASSERT_TRUE(scope);
      size_t n{};
      ASSERT_EQ(
          BIO_write_ex(SSL_get_rbio(peer_.get()), flight.buf, flight.len, &n),
          1);
      ASSERT_EQ(n, flight.len);
      ASSERT_EQ(SSL_do_handshake(peer_.get()), 1);
      constexpr std::string_view request =
          "GET / HTTP/1.1\r\nHost: test\r\n\r\n";
      ASSERT_EQ(SSL_write_ex(peer_.get(), request.data(), request.size(), &n),
                1);
      ASSERT_EQ(n, request.size());
      auto *out = SSL_get_wbio(peer_.get());
      ciphertext.resize(BIO_ctrl_pending(out));
      ASSERT_EQ(BIO_read_ex(out, ciphertext.data(), ciphertext.size(), &n), 1);
      ASSERT_EQ(n, ciphertext.size());
    }).join();
    ASSERT_FALSE(HasFatalFailure());
    ring->complete(flight.tag, static_cast<int32_t>(flight.len));
    step();
    // The receive can already have been submitted with the server flight.
    auto recv = std::ranges::find_if(ring->outstanding, [&](const auto &op) {
      return op.fd == client && op.kind == OpKind::Recv;
    });
    feed(recv == ring->outstanding.end() ? queued(OpKind::Recv, client).tag
                                         : recv->tag,
         ciphertext);
    // Finish post-handshake tickets before exercising the application deadline.
    for (unsigned i = 0; i < 4; ++i) {
      ring->flush();
      auto send_op =
          std::ranges::find_if(ring->outstanding, [&](const auto &op) {
            return op.fd == client && op.kind == OpKind::Send;
          });
      if (send_op == ring->outstanding.end()) {
        step(); // process plaintext buffered alongside the client Finished
        ring->flush();
        return;
      }
      ring->complete(send_op->tag, static_cast<int32_t>(send_op->len));
      step();
    }
    FAIL() << "post-handshake output did not drain";
  }
};

class TlsProxyDeadline : public M509TlsWrite,
                         public ::testing::WithParamInterface<TlsTimeoutOrder> {
};

// The expired dial produces a TLS 504. With no SQ credit the HTTP write
// already has an absolute deadline before the transport can stage its bytes.
TEST_F(M509TlsWrite, HandoffDoesNotRestartStallAfterIncrease) {
  install_limits(Millis{1000});
  ASSERT_NO_FATAL_FAILURE(start_request());
  ring->sq_capacity = 0;
  EXPECT_EQ(advance_tls(Millis{600}), 0U);
  install_limits(Millis{3000});
  ring->sq_capacity = 1;
  EXPECT_EQ(advance_tls(Millis{500}), 0U);
  ASSERT_GT(queued(OpKind::Send, client).len, 1U);
  ring->flush();
  EXPECT_EQ(advance_tls(Millis{400}), 0U);
  EXPECT_EQ(advance_tls(Millis{200}), 1U);
}

TEST_F(M509TlsWrite, ShortWriteRestartsCapturedIntervalAfterDecrease) {
  install_limits(Millis{1000});
  ASSERT_NO_FATAL_FAILURE(start_request());
  ring->sq_capacity = 0;
  EXPECT_EQ(advance_tls(Millis{600}), 0U);
  ring->sq_capacity = 1;
  EXPECT_EQ(advance_tls(Millis{100}), 0U);
  const auto wire = queued(OpKind::Send, client);
  ASSERT_GT(wire.len, 1U);
  ring->flush();
  install_limits(Millis{200});
  ring->complete(wire.tag, 1);
  EXPECT_EQ(advance_tls(Millis{600}), 0U);
  ring->sq_capacity = ~0U;
  advance_tls(Millis{0});
  EXPECT_EQ(queued(OpKind::Send, client).len, wire.len - 1);
  ring->flush();
  EXPECT_EQ(advance_tls(Millis{900}), 0U);
  EXPECT_EQ(advance_tls(Millis{200}), 1U);
}

TEST_P(TlsProxyDeadline, ClosingAndOwnershipUnderSqPressure) {
  ASSERT_NO_FATAL_FAILURE(start_request());
  const auto find_target = [&](OpKind kind) {
    auto op = std::ranges::find(ring->outstanding, kind, &FakeSubmission::kind);
    if (op == ring->outstanding.end()) {
      throw std::logic_error("missing upstream target");
    }
    return *op;
  };
  const auto connect = find_target(OpKind::Connect);
  const auto linked = find_target(OpKind::LinkTimeout);
  const bool targets_live = GetParam() != TlsTimeoutOrder::CqeFirst;
  if (!targets_live) {
    ring->complete(connect.tag, -ECANCELED);
    ring->complete(linked.tag, -ETIME);
  }
  ring->sq_capacity = 0;
  EXPECT_EQ(advance_tls(Millis{600}), 0U);
  ASSERT_TRUE(ring->pending.empty());
  FakeSubmission wire;
  std::vector<std::byte> saved;
  if (GetParam() == TlsTimeoutOrder::PendingWireSend) {
    ring->sq_capacity = 1;
    advance_tls(Millis{100});
    wire = queued(OpKind::Send, client);
    const auto bytes = static_cast<const std::byte *>(wire.buf);
    saved.assign(bytes, bytes + wire.len);
    ring->flush();
    ring->sq_capacity = 0;
  }

  EXPECT_EQ(advance_tls(Limits{}.idle_timeout + Millis{100}), 1U);
  expect_http_closing(connect.tag.handle());
  for (unsigned tick = 0; tick < 3; ++tick) {
    EXPECT_EQ(advance_tls(Millis{100}), 1U);
    EXPECT_TRUE(ring->pending.empty());
    ASSERT_EQ(tls_live(), 1U);
    EXPECT_NE(::fcntl(client, F_GETFD), -1);
    if (targets_live) {
      EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
    }
  }
  ring->sq_capacity = ~0U;
  advance_tls(Millis{100});
  ASSERT_EQ(ring->pending.size(), targets_live ? 2U : 1U);
  for (const auto &op : ring->pending) {
    EXPECT_EQ(op.kind, OpKind::Cancel);
  }
  const auto last = queued(OpKind::Cancel, client).tag;
  ring->flush();
  if (!saved.empty()) {
    EXPECT_TRUE(std::equal(saved.begin(), saved.end(),
                           static_cast<const std::byte *>(wire.buf)));
  }
  // Withhold the ingress cancel until every other connection CQE retires.
  for (const auto &op : ring->outstanding) {
    if (op.tag.pool() == PoolId::Http1 && op.tag.raw != last.raw) {
      ring->complete(op.tag, op.kind == OpKind::Connect ? 0 : -ECANCELED);
    }
  }
  advance_tls(Millis{100});
  EXPECT_TRUE(ring->pending.empty());
  EXPECT_NE(::fcntl(client, F_GETFD), -1);
  EXPECT_EQ(tls_live(), 1U);
  ring->complete(last, -ENOENT);
  advance_tls(Millis{100});
  EXPECT_TRUE(ring->pending.empty());
  EXPECT_EQ(::fcntl(client, F_GETFD), -1);
  EXPECT_EQ(::fcntl(connect.fd, F_GETFD), -1);
  EXPECT_EQ(tls_live(), 0U);
  EXPECT_EQ(get(metrics.upstream_connect_ok), 0U);
  EXPECT_EQ(get(metrics.closes[static_cast<size_t>(Errc::Timeout)]), 1U);
  EXPECT_EQ(get(metrics.conns_live), 0U);
  shutdown(Millis{1000});
  ring->complete(accept_tag, -ECANCELED);
  ring->complete(listener_cancel, 0);
  expect_clean();
}

INSTANTIATE_TEST_SUITE_P(M503, TlsProxyDeadline,
                         ::testing::Values(TlsTimeoutOrder::WheelFirst,
                                           TlsTimeoutOrder::CqeFirst,
                                           TlsTimeoutOrder::PendingWireSend),
                         [](const auto &p) {
                           switch (p.param) {
                           case TlsTimeoutOrder::WheelFirst:
                             return "WheelFirst";
                           case TlsTimeoutOrder::CqeFirst:
                             return "CqeFirst";
                           default:
                             return "PendingWireSend";
                           }
                         });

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

using M514Tls = WorkerTlsRetireTest;

TEST_F(M514Tls, RetiringSetKeepsHandshakeThroughTargetAfterCancel) {
  // The fake worker is on this test thread. Collect the last TLS reference
  // after disabling the pool has detached the worker arena.
  ConfigGenerations generations;
  ConfigGenerations::Record record;
  record.generation = 1;
  record.reserved_bytes = 1;
  record.certificates = std::move(certificates_);
  auto set = std::weak_ptr(record.certificates->sets.at("edge"));
  auto catalogue = std::weak_ptr(record.certificates);
  record.pin_certificates();
  generations.stage(std::move(record));
  const auto recv = queued(OpKind::Recv, client);
  auto attempt = prepare_reload(copy_snapshot());
  auto next = std::make_shared<ConfigSnapshot>(*attempt->snapshot);
  next->generation = 2;
  next->listeners.clear();
  attempt->snapshot = std::move(next);
  attempt->remove.push_back(ListenerId{1});
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers.front().state, ReloadState::Ready);
  attempt->decision = ReloadDecision::Committed;
  notify_mailbox();
  step();
  ASSERT_EQ(attempt->workers.front().state, ReloadState::Applied);
  generations.collect(); // catalogue can die, but the TLS set is still pinned
  EXPECT_TRUE(catalogue.expired());
  ASSERT_FALSE(set.expired());
  EXPECT_EQ(generations.retained(), 1U);
  const auto cancel = queued(OpKind::Cancel, client);
  ring->complete(cancel.tag, 0);
  ring->complete(queued(OpKind::Cancel, listener).tag, 0);
  ring->complete(accept_tag, -ECANCELED);
  step();
  generations.collect();
  EXPECT_FALSE(set.expired());
  EXPECT_EQ(tls_live(), 1U);
  EXPECT_GE(::fcntl(client, F_GETFD), 0);
  ring->complete(recv.tag, -ECANCELED);
  step();
  EXPECT_EQ(tls_pool(), nullptr);
  EXPECT_EQ(::fcntl(client, F_GETFD), -1);
  EXPECT_FALSE(set.expired());
  auto control = OpenSslControlScope::acquire();
  ASSERT_TRUE(control);
  generations.collect();
  EXPECT_TRUE(set.expired());
  EXPECT_EQ(generations.released(), 1U);

  mailbox.post(Shutdown{Millis{0}});
  notify_mailbox();
  complete_remaining();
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

using M503Tls = WorkerTlsRingTest;

TEST_F(M503Tls, HardStopRetainsTlsWireAndLateProvidedBuffer) {
  ASSERT_NO_FATAL_FAILURE(feed(queued(OpKind::Recv, client).tag, hello_));
  const auto flight = queued(OpKind::Send, client);
  const auto recv = queued(OpKind::Recv, client);
  const auto bytes =
      std::span(static_cast<const std::byte *>(flight.buf), flight.len);
  const std::vector<std::byte> original(bytes.begin(), bytes.end());
  shutdown(Millis{0});
  ring->complete(queued(OpKind::Cancel, client).tag, -ENOENT);
  ring->complete(listener_cancel, 0);
  ring->complete(accept_tag, -ECANCELED);
  step();
  before_hard_deadline();
  EXPECT_EQ(tls_live(), 1U);
  EXPECT_TRUE(std::ranges::equal(bytes, original));
  feed(recv.tag, {});
  EXPECT_EQ(tls_live(), 1U);
  ring->complete(flight.tag, -ECANCELED);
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
