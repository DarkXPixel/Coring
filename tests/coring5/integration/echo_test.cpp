#include "coring5/net/ListenSocket.hpp"
#include "support/TestServer.hpp"
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <vector>

using namespace Coring5;
using namespace Coring5::testing;
using namespace std::chrono_literals;

namespace {

template <class Pred>
bool wait_until(Pred p, std::chrono::milliseconds limit = 5s) {
  const auto end = std::chrono::steady_clock::now() + limit;
  while (!p()) {
    if (std::chrono::steady_clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(5ms);
  }
  return true;
}

} // namespace

TEST(Echo, RoundTrip) {
  CORING5_REQUIRE_RING();
  Stack s;
  ASSERT_EQ(s.start(make_config(2, {{"e", "127.0.0.1:0"}})), "");
  Client c(s.port());
  ASSERT_TRUE(c.connected());
  ASSERT_TRUE(c.send_all("hello coring"));
  EXPECT_EQ(c.recv_n(12), "hello coring");
}

TEST(Echo, LargePayloadSurvivesShortWritesAndMultipleBuffers) {
  CORING5_REQUIRE_RING();
  Stack s;
  ASSERT_EQ(s.start(make_config(1, {{"e", "127.0.0.1:0"}})), "");
  std::string payload(1 << 20, '\0');
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<char>(i * 31 + 7);
  }
  Client c(s.port());
  ASSERT_TRUE(c.connected());
  std::thread writer([&] { EXPECT_TRUE(c.send_all(payload)); });
  const auto got = c.recv_n(payload.size());
  writer.join();
  EXPECT_EQ(got.size(), payload.size()) << c.last_recv();
  EXPECT_TRUE(got == payload);
}

TEST(Echo, ManyConcurrentClientsAcrossWorkers) {
  CORING5_REQUIRE_RING();
  Stack s;
  ASSERT_EQ(s.start(make_config(4, {{"e", "127.0.0.1:0"}})), "");
  constexpr int kClients = 64;
  std::vector<std::thread> ts;
  std::atomic<int> ok{0};
  for (int i = 0; i < kClients; ++i) {
    ts.emplace_back([&, i] {
      Client c(s.port());
      const std::string msg = "client-" + std::to_string(i);
      if (c.connected() && c.send_all(msg) && c.recv_n(msg.size()) == msg) {
        ++ok;
      }
    });
  }
  for (auto &t : ts) {
    t.join();
  }
  EXPECT_EQ(ok.load(), kClients);
  EXPECT_EQ(s.sum(&WorkerMetrics::stale_events), 0U) << "invariant I4 violated";
}

TEST(Echo, ClientCloseReleasesTheConnectionSlot) {
  CORING5_REQUIRE_RING();
  Stack s;
  ASSERT_EQ(s.start(make_config(1, {{"e", "127.0.0.1:0"}})), "");
  for (int i = 0; i < 200;
       ++i) { // more than max_connections_per_worker / 2 over time
    Client c(s.port());
    ASSERT_TRUE(c.connected());
    ASSERT_TRUE(c.send_all("x"));
    ASSERT_EQ(c.recv_n(1), "x");
    if (i % 2 == 0) {
      c.reset(); // RST instead of FIN
    }
  }
  EXPECT_TRUE(wait_until([&] {
    return s.sum(&WorkerMetrics::conns_live) == 0;
  })) << "connection slots leaked";
  EXPECT_EQ(s.sum(&WorkerMetrics::stale_events), 0U);
}

TEST(Echo, PoolExhaustionShedsLoadWithoutCrashing) {
  CORING5_REQUIRE_RING();
  Stack s;
  auto cfg = make_config(1, {{"e", "127.0.0.1:0"}});
  const auto pos = cfg.find("max_connections_per_worker = 512");
  cfg.replace(pos, std::string("max_connections_per_worker = 512").size(),
              "max_connections_per_worker = 8");
  ASSERT_EQ(s.start(cfg), "");
  std::vector<std::unique_ptr<Client>> held;
  for (int i = 0; i < 32; ++i) {
    held.push_back(std::make_unique<Client>(s.port()));
  }
  EXPECT_TRUE(
      wait_until([&] { return s.sum(&WorkerMetrics::conns_rejected) >= 24; }));
  // Existing connections still work; new ones work again once slots free up.
  held.resize(0);
  EXPECT_TRUE(
      wait_until([&] { return s.sum(&WorkerMetrics::conns_live) == 0; }));
  Client c(s.port());
  ASSERT_TRUE(c.send_all("ok"));
  EXPECT_EQ(c.recv_n(2), "ok");
}

TEST(Echo, IdleTimeoutClosesTheConnection) {
  CORING5_REQUIRE_RING();
  Stack s;
  ASSERT_EQ(s.start(make_config(1, {{"e", "127.0.0.1:0"}}, /*idle_ms=*/100)),
            "");
  Client c(s.port());
  ASSERT_TRUE(c.connected());
  EXPECT_TRUE(c.wait_eof()) << "idle connection not closed by the timer wheel: " << c.last_recv();
}

TEST(Echo, GracefulShutdownDrainsAndClosesEverything) {
  CORING5_REQUIRE_RING();
  Stack s;
  ASSERT_EQ(s.start(make_config(2, {{"e", "127.0.0.1:0"}})), "");
  const auto port = s.port();
  std::vector<std::unique_ptr<Client>> cs;
  for (int i = 0; i < 16; ++i) {
    cs.push_back(std::make_unique<Client>(port));
    ASSERT_TRUE(cs.back()->send_all("a"));
    ASSERT_EQ(cs.back()->recv_n(1), "a");
  }
  const auto t0 = std::chrono::steady_clock::now();
  s.workers.shutdown(
      2000ms); // joins: must return, idle connections close at once
  EXPECT_LT(std::chrono::steady_clock::now() - t0, 1500ms);
  for (auto &c : cs) {
    EXPECT_TRUE(c->wait_eof());
  }
  Client late(port);
  EXPECT_FALSE(late.connected()) << "listener still open after shutdown";
}

TEST(M503Startup, RejectedBarrierDrainsSuccessfullyInitializedWorker) {
  CORING5_REQUIRE_RING();
  RuntimeConfig rt;
  WorkerGroup group;
  RuntimeConfig invalid;
  invalid.buffer_count = 3;
  const auto partial = group.start(invalid);
  ASSERT_FALSE(partial);
  EXPECT_NE(partial.error().find("buffer ring failed"), std::string::npos);
  invalid = RuntimeConfig{};
  invalid.pool_capacity[pool_index(PoolId::Http1)] = 1;
  invalid.relay_memory_mib = 0;
  const auto registered = group.start(invalid);
  ASSERT_FALSE(registered);
  EXPECT_NE(registered.error().find("relay chunk pool failed"),
            std::string::npos);
  rt.workers = 2;
  rt.cpus = {-1, 4096};
  rt.tick = 30000ms;
  const auto start = group.start(rt);
  ASSERT_FALSE(start);
  EXPECT_NE(start.error().find("cannot pin"), std::string::npos);
  rt.workers = 1;
  rt.cpus.clear();
  ASSERT_TRUE(group.start(rt));
  group.shutdown(0ms);
  group.shutdown(0ms);
}

TEST(M503Ring, MultishotReceiveAndSendZcRetireBeforeBufferUnregister) {
  CORING5_REQUIRE_RING();
  auto ring_result =
      Ring::create(RingConfig{.sq_entries = 8, .cq_entries = 16});
  ASSERT_TRUE(ring_result);
  auto &ring = **ring_result;
  const auto binding = Endpoint::parse("127.0.0.1:0");
  ASSERT_TRUE(binding);
  auto listener =
      create_tcp_listener(*binding, ListenOptions{.reuse_port = false});
  ASSERT_TRUE(listener);
  const auto addr = local_endpoint(listener->get());
  ASSERT_TRUE(addr);
  const FdOwner tx(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(tx.valid());

  const auto tag = [](OpKind kind) { return OpTag::make(kind, 0, 1); };
  const auto until = [&](auto complete, auto handle) {
    const auto deadline = Clock::now() + 2s;
    while (!complete() && Clock::now() < deadline) {
      const auto result = ring.submit_and_wait_bounded();
      if (!result && result.error().sys != EBUSY &&
          result.error().sys != EINTR) {
        std::fprintf(stderr,
                     "enter failed with errno %d during ring fixture drain\n",
                     result.error().sys);
        ::_exit(1);
      }
      ring.reap(handle);
    }
    if (!complete()) {
      std::fputs("ring fixture did not reach a terminal CQE\n", stderr);
      ::_exit(1);
    }
  };
  ASSERT_TRUE(
      ring.connect(tx.get(), addr->sa(), addr->len, tag(OpKind::Connect)));
  bool connected = false;
  ASSERT_NO_FATAL_FAILURE(until([&] { return connected; },
                                [&](const Cqe &cqe) {
                                  EXPECT_EQ(cqe.tag.kind(), OpKind::Connect);
                                  EXPECT_EQ(cqe.res, 0);
                                  connected = true;
                                }));
  const FdOwner rx(::accept4(listener->get(), nullptr, nullptr,
                             SOCK_CLOEXEC | SOCK_NONBLOCK));
  ASSERT_TRUE(rx.valid());
  auto group = BufferRing::create(ring, 0, 8, 4096);
  ASSERT_TRUE(group);
  auto &buffers = **group;
  std::string payload(4096, ' ');
  for (std::size_t i = 0; i < payload.size(); ++i) {
    payload[i] = static_cast<char>('a' + i % 23);
  }
  const bool zc = ring.caps().send_zc;
  const auto send = tag(zc ? OpKind::SendZc : OpKind::Send);
  const auto recv = tag(OpKind::Recv);
  const auto cancel = tag(OpKind::Cancel);
  ASSERT_TRUE(ring.recv_multishot_provided(rx.get(), buffers.bgid(), recv));

  // With no traffic the multishot receive remains armed even once consumed
  // from the SQ, including on kernels that defer task work.
  if (!ring.submit_and_wait_bounded()) {
    std::_Exit(1);
  }
  EXPECT_TRUE(ring.queues_drained());
  bool recv_terminal = false;
  bool cancel_terminal = false;
  bool send_terminal = false;
  bool send_result = false;
  unsigned fragments = 0;
  unsigned notifications = 0;
  std::size_t sent = 0;
  std::size_t send_length = 0;
  std::string received;
  received.reserve(payload.size());
  auto handle = [&](const Cqe &cqe) {
    if (cqe.tag.raw == recv.raw) {
      EXPECT_FALSE(recv_terminal);
      if (cqe.has_buffer()) {
        auto lease = buffers.take(
            cqe.buffer_id(), cqe.res > 0 ? static_cast<unsigned>(cqe.res) : 0U);
        EXPECT_TRUE(lease.valid());
        if (lease.valid() && !lease.bytes().empty()) {
          received.append(reinterpret_cast<const char *>(lease.bytes().data()),
                          lease.size());
          ++fragments;
        }
      }
      recv_terminal = !cqe.more();
    } else if (cqe.tag.raw == cancel.raw) {
      EXPECT_FALSE(cancel_terminal);
      EXPECT_FALSE(cqe.more());
      cancel_terminal = !cqe.more();
    } else if (cqe.tag.raw == send.raw) {
      if (!cqe.is_notif()) {
        EXPECT_FALSE(send_result);
        if (cqe.res <= 0 || static_cast<std::size_t>(cqe.res) > send_length) {
          std::_Exit(1);
        }
        sent += static_cast<std::size_t>(cqe.res);
        send_result = true;
      } else {
        EXPECT_TRUE(zc && send_result && !send_terminal && !cqe.more());
        ++notifications;
      }
      send_terminal = !cqe.more();
    } else {
      ADD_FAILURE() << "unexpected ring completion " << cqe.tag.raw;
    }
    buffers.publish();
  };
  // Wait for the first fragment to reach the receiver before queuing the
  // remainder. Short sends can split either portion further.
  for (const std::size_t boundary : {std::size_t{257}, payload.size()}) {
    while (sent < boundary) {
      send_terminal = send_result = false;
      send_length = boundary - sent;
      const bool queued =
          zc ? ring.send_zc(tx.get(), payload.data() + sent, send_length, send)
             : ring.send(tx.get(), payload.data() + sent, send_length, send);
      if (!queued) {
        std::_Exit(1);
      }
      until([&] { return send_terminal; }, handle);
    }
    until([&] { return received.size() >= boundary || recv_terminal; }, handle);
    EXPECT_GE(received.size(), boundary);
  }
  EXPECT_EQ(received, payload);
  EXPECT_GE(fragments, 2U);
  EXPECT_FALSE(recv_terminal);
  if (!ring.cancel_tag(recv, cancel)) {
    std::_Exit(1);
  }
  until([&] { return recv_terminal && cancel_terminal; }, handle);
  EXPECT_EQ(buffers.free_count(), buffers.count());
  EXPECT_TRUE(ring.queues_drained());
  EXPECT_FALSE(ring.lost_entries());
  ASSERT_TRUE(buffers.unregister());
  if (!zc) {
    GTEST_SKIP() << "multishot and normal send passed, SEND_ZC unavailable";
  }

  EXPECT_GT(notifications, 0U);

  // Reject a nonzero reserved field before the kernel allocates a notification.
  // A bad fd or unknown ZC flags can still advertise a notification.
  auto *sqe = io_uring_get_sqe(ring.raw());
  ASSERT_NE(sqe, nullptr);
  io_uring_prep_send_zc(sqe, tx.get(), payload.data(), payload.size(), 0, 0);
  sqe->__pad2[0] = 1;
  io_uring_sqe_set_data64(sqe, send.raw);
  bool rejected_result = false;
  bool rejected_terminal = false;
  until([&] { return rejected_terminal; },
        [&](const Cqe &cqe) {
          EXPECT_EQ(cqe.tag.raw, send.raw);
          if (!cqe.is_notif()) {
            EXPECT_EQ(cqe.res, -EINVAL);
            EXPECT_FALSE(cqe.more());
            rejected_result = true;
          }
          rejected_terminal = !cqe.more();
        });
  EXPECT_TRUE(rejected_result);
  EXPECT_TRUE(ring.queues_drained());
}

TEST(M503Ring, FallbackTransportQueuesCanBeEmptyWithArmedTimeout) {
  CORING5_REQUIRE_RING();
  auto result = Ring::create(
      RingConfig{.sq_entries = 8, .cq_entries = 16, .defer_taskrun = false});
  ASSERT_TRUE(result);
  auto &ring = **result;
  EXPECT_FALSE(ring.caps().defer_taskrun);
  const auto tick = OpTag::make(OpKind::Tick, 0, 0);
  const auto cancel = OpTag::make(OpKind::Cancel, 0, 0);
  const __kernel_timespec long_timeout{.tv_sec = 30, .tv_nsec = 0};
  ASSERT_TRUE(ring.timeout(&long_timeout, tick));
  if (!ring.submit_and_wait_bounded()) {
    std::_Exit(2);
  }
  EXPECT_TRUE(ring.queues_drained());
  if (!ring.cancel_tag(tick, cancel)) {
    std::_Exit(3);
  }
  bool tick_seen = false;
  bool cancel_seen = false;
  const auto deadline = Clock::now() + 2s;
  while (!(tick_seen && cancel_seen)) {
    if (Clock::now() >= deadline || !ring.submit_and_wait_bounded()) {
      std::_Exit(4);
    }
    ring.reap([&](const Cqe &cqe) {
      EXPECT_FALSE(cqe.more());
      if (cqe.tag.raw == tick.raw) {
        EXPECT_FALSE(tick_seen);
        EXPECT_EQ(cqe.res, -ECANCELED);
        tick_seen = true;
      } else {
        EXPECT_EQ(cqe.tag.raw, cancel.raw);
        EXPECT_FALSE(cancel_seen);
        EXPECT_EQ(cqe.res, 0);
        cancel_seen = true;
      }
    });
  }
  EXPECT_TRUE(ring.queues_drained());
}

namespace {

void daemon_shutdown(bool admin) {
  char dir[] = "/tmp/coring-m503-stop.XXXXXX";
  ASSERT_NE(::mkdtemp(dir), nullptr);
  struct TempDir {
    std::filesystem::path path;
    ~TempDir() {
      std::error_code ignored;
      std::filesystem::remove_all(path, ignored);
    }
  } temp{dir};
  const auto config = temp.path / "coring.toml";
  const auto control = (temp.path / "control.sock").string();
  {
    std::ofstream out(config);
    out << make_config(1, {{"test", "127.0.0.1:0"}});
    ASSERT_TRUE(out);
  }
  const auto daemon =
      std::filesystem::read_symlink("/proc/self/exe").parent_path() /
      "../../src/coring5/coringd";
  int fd[2];
  ASSERT_EQ(::pipe2(fd, O_NONBLOCK | O_CLOEXEC), 0);
  const FdOwner read_end(fd[0]);
  const FdOwner write_end(fd[1]);
  char filler[4096]{};
  while (::write(write_end.get(), filler, sizeof(filler)) > 0) {
  }
  ASSERT_EQ(errno, EAGAIN);
  ASSERT_EQ(::fcntl(write_end.get(), F_SETFL, 0), 0);
  const pid_t pid = ::fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    if (::dup2(write_end.get(), STDERR_FILENO) < 0) {
      std::_Exit(2);
    }
    ::execl(daemon.c_str(), "coringd", "--config", config.c_str(), "--control",
            control.c_str(), static_cast<char *>(nullptr));
    std::_Exit(3);
  }
  struct Child {
    pid_t pid;
    ~Child() {
      if (pid > 0) {
        ::kill(pid, SIGKILL);
        while (::waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
      }
    }
  } child{pid};

  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  ASSERT_LT(control.size(), sizeof(addr.sun_path));
  std::memcpy(addr.sun_path, control.c_str(), control.size() + 1);
  const FdOwner socket(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(socket.valid());
  ASSERT_TRUE(wait_until(
      [&] {
        return ::connect(socket.get(),
                         reinterpret_cast<const sockaddr *>(&addr),
                         sizeof(addr)) == 0;
      },
      2s));
  if (admin) {
    constexpr std::string_view command = "shutdown\n";
    ASSERT_EQ(
        ::send(socket.get(), command.data(), command.size(), MSG_NOSIGNAL),
        static_cast<ssize_t>(command.size()));
  } else {
    ASSERT_EQ(::kill(pid, SIGTERM), 0);
  }
  int status{};
  ASSERT_TRUE(
      wait_until([&] { return ::waitpid(pid, &status, WNOHANG) == pid; }, 2s));
  child.pid = -1;
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
  EXPECT_FALSE(std::filesystem::exists(control));
}

} // namespace

TEST(M503Daemon, SigtermDrainsWithFullStderr) {
  CORING5_REQUIRE_RING();
  daemon_shutdown(false);
}

TEST(M503Daemon, AdminShutdownDrainsWithFullStderr) {
  CORING5_REQUIRE_RING();
  daemon_shutdown(true);
}

namespace Coring5 {

class WorkerGroupStartupTest : public ::testing::Test {
protected:
  static inline int rollback_marker = -1;

  static void block_and_fail(WorkerId id) {
    if (id.value == 1) {
      for (;;) {
        ::pause();
      }
    }
    if (id.value == 2) {
      throw std::runtime_error("injected initialization failure");
    }
  }

  static void rolled_back(WorkerId id) {
    if (id.value == 0) {
      (void)::write(rollback_marker, "R", 1);
    }
  }

  static void launch_failure(std::size_t index) {
    if (index == 1) {
      throw std::system_error(
          std::make_error_code(std::errc::resource_unavailable_try_again));
    }
  }

  static bool fails_launch() {
    RuntimeConfig rt;
    rt.workers = 2;
    WorkerGroup group;
    const auto result =
        group.start_workers(rt, {}, 2s, {.before_launch = launch_failure});
    return !result && !group.running() && group.size() == 0;
  }

  static bool starts_and_disarms() {
    WorkerGroup group;
    if (!group.start_workers(RuntimeConfig{}, {}, 1s, {})) {
      return false;
    }
    std::this_thread::sleep_for(1100ms);
    group.shutdown(0ms);
    return !group.running();
  }

  static void blocked_start() {
    RuntimeConfig rt;
    rt.workers = 3;
    WorkerGroup group;
    (void)group.start_workers(
        rt, {}, 2s,
        {.before_init = block_and_fail, .after_rollback = rolled_back});
  }
};

TEST_F(WorkerGroupStartupTest, FailureReleasesReadyWorkerBeforeBlockedJoin) {
  CORING5_REQUIRE_RING();
  int fd[2];
  ASSERT_EQ(::pipe2(fd, O_CLOEXEC | O_NONBLOCK), 0);
  FdOwner read_end(fd[0]);
  FdOwner write_end(fd[1]);
  int log[2];
  ASSERT_EQ(::pipe2(log, O_CLOEXEC | O_NONBLOCK), 0);
  FdOwner log_read(log[0]);
  FdOwner log_write(log[1]);
  char fill[4096]{};
  while (::write(log_write.get(), fill, sizeof(fill)) > 0) {
  }
  ASSERT_EQ(errno, EAGAIN);
  ASSERT_EQ(::fcntl(log_write.get(), F_SETFL, 0), 0);
  rollback_marker = write_end.get();
  EXPECT_EXIT(
      {
        if (::dup2(log_write.get(), STDERR_FILENO) < 0) {
          std::_Exit(2);
        }
        blocked_start();
        std::_Exit(3);
      },
      ::testing::KilledBySignal(SIGKILL), "");
  char marker{};
  ASSERT_EQ(::read(read_end.get(), &marker, 1), 1);
  EXPECT_EQ(marker, 'R'); // rollback completed before the blocked join
}

TEST_F(WorkerGroupStartupTest, PartialThreadLaunchFailureRollsBack) {
  CORING5_REQUIRE_RING();
  EXPECT_EXIT(std::_Exit(fails_launch() ? 0 : 1), ::testing::ExitedWithCode(0),
              "");
}

TEST_F(WorkerGroupStartupTest, SuccessfulStartupDisarmsWatchdog) {
  CORING5_REQUIRE_RING();
  EXPECT_EXIT(std::_Exit(starts_and_disarms() ? 0 : 1),
              ::testing::ExitedWithCode(0), "");
}

TEST(M503Deadline, BoundedDrainArithmetic) {
  EXPECT_EQ(drain_budget(Millis::min()), 0ms);
  EXPECT_EQ(drain_budget(Millis::zero()), 0ms);
  EXPECT_EQ(drain_budget(Millis::max()), kMaxDrainTimeout);
  EXPECT_EQ(drain_budget(kMaxDrainTimeout), kMaxDrainTimeout);
  EXPECT_EQ(drain_budget(Millis::max()) + kIoRecoveryGrace + 1s,
            kMaxWatchdogTimeout);
  EXPECT_EQ(io_deadline_after(TimePoint::max() - 1ms, 2ms), TimePoint::max());
  EXPECT_EQ(io_deadline_after(TimePoint{}, Millis::max()),
            TimePoint{} + kMaxWatchdogTimeout);
  EXPECT_EQ(io_deadline_after(TimePoint{}, Millis::min()), TimePoint{});
}

TEST(M503Deadline, NonpositiveArmStillEscalates) {
  for (Millis timeout : {Millis::zero(), Millis::min()}) {
    EXPECT_EXIT(
        {
          IoRecoveryDeadline deadline;
          deadline.arm(timeout);
          std::this_thread::sleep_for(1s);
          std::_Exit(1);
        },
        ::testing::KilledBySignal(SIGKILL), "");
  }
}

} // namespace Coring5

TEST(M503Ring, LinkedConnectTogetherAndSplitAtKernelSubmissionBoundary) {
  CORING5_REQUIRE_RING();
  for (bool split : {false, true}) {
    auto result = Ring::create(RingConfig{.sq_entries = 8, .cq_entries = 16});
    ASSERT_TRUE(result);
    auto &ring = **result;
    const auto binding = Endpoint::parse("127.0.0.1:0");
    ASSERT_TRUE(binding);
    auto listener = create_tcp_listener(*binding, {.reuse_port = false});
    ASSERT_TRUE(listener);
    const auto addr = local_endpoint(listener->get());
    ASSERT_TRUE(addr);
    const FdOwner client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    ASSERT_TRUE(client.valid());
    const auto connect = OpTag::make(OpKind::Connect, 0, 1);
    const auto timeout = OpTag::make(OpKind::LinkTimeout, 0, 1);
    const __kernel_timespec limit{1, 0};
    ASSERT_TRUE(ring.connect_with_timeout(client.get(), addr->sa(), addr->len,
                                          &limit, connect, timeout));
    if (split) {
      // Publish the valid CONNECT prefix in isolation. Keep the fd, sockaddr
      // and timeout alive until both CQEs in either variant.
      auto &tail = ring.raw()->sq.sqe_tail;
      --tail;
      const auto consumed = ring.submit();
      ++tail;
      if (!consumed || *consumed != 1) {
        std::_Exit(1);
      }
    }
    bool connected = false;
    bool timed = false;
    const auto until = Clock::now() + 2s;
    while (!connected || !timed) {
      if (Clock::now() >= until || !ring.submit_and_wait_bounded()) {
        std::_Exit(2);
      }
      ring.reap([&](const Cqe &cqe) {
        EXPECT_FALSE(cqe.more());
        if (cqe.tag.raw == connect.raw) {
          EXPECT_FALSE(connected);
          EXPECT_EQ(cqe.res, 0);
          connected = true;
        } else if (cqe.tag.raw == timeout.raw) {
          EXPECT_FALSE(timed);
          EXPECT_EQ(cqe.res, split ? -EINVAL : -ECANCELED);
          timed = true;
        } else {
          ADD_FAILURE() << "unexpected CQE";
        }
      });
    }
    EXPECT_TRUE(ring.queues_drained());
  }
}

TEST(M503Startup, OrdinaryInitializationFailureReturnsInChild) {
  CORING5_REQUIRE_RING();
  EXPECT_EXIT(
      {
        WorkerGroup group;
        RuntimeConfig rt;
        rt.buffer_count = 3;
        const auto result = group.start(rt);
        std::_Exit(!result && !group.running() && group.size() == 0 ? 0 : 1);
      },
      ::testing::ExitedWithCode(0), "");
}
