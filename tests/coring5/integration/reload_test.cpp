#include "coring5/net/ListenSocket.hpp"
#include "coring5/runtime/Daemon.hpp"
#include "coring5/runtime/TlsConfig.hpp"
#include "support/TestServer.hpp"
#include "support/TlsTestCertificate.hpp"
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <format>
#include <future>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <ranges>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <poll.h>
#include <sstream>
#include <sys/resource.h>
#include <sys/stat.h>

namespace {
thread_local int fail_listen_after = -1;
thread_local int fail_socket_with = 0;
thread_local unsigned socket_calls = 0;
thread_local int last_prepared_fd = -1;
thread_local int fail_write_after = -1;
thread_local Coring5::WorkerGroup *capture_listen_attempt = nullptr;
thread_local std::shared_ptr<Coring5::ListenerReload> listen_attempt;
thread_local bool interrupt_write = false;
} // namespace

namespace {
thread_local bool track_control_allocations = false;
thread_local unsigned control_allocations = 0;
thread_local unsigned fail_allocation = 0;
thread_local unsigned allocations_at_listen = 0;
thread_local bool freeze_worker_on_listen = false;
thread_local bool hold_listen = false;

std::atomic<bool> freeze_requested{false};
std::atomic<bool> worker_frozen{false};
std::atomic<bool> release_worker{false};
std::atomic<bool> listen_entered{false};
std::atomic<bool> release_listen{false};

class ReleaseGates {
public:
  ~ReleaseGates() {
    thaw();
    release_listen.store(true);
    release_listen.notify_all();
  }
  static void thaw() {
    freeze_requested.store(false);
    release_worker.store(true);
    release_worker.notify_all();
  }
};

bool wait_until(const std::atomic<bool> &flag) {
  const auto deadline = Coring5::Clock::now() + std::chrono::seconds{1};
  while (!flag.load() && Coring5::Clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{1});
  }
  return flag.load();
}
} // namespace

extern "C" void *__real__Znwm(std::size_t);
extern "C" void *__wrap__Znwm(std::size_t size) {
  if (track_control_allocations && ++control_allocations == fail_allocation) {
    throw std::bad_alloc();
  }
  return __real__Znwm(size);
}

extern "C" int __real_io_uring_submit_and_wait(io_uring *, unsigned);
extern "C" int __wrap_io_uring_submit_and_wait(io_uring *ring, unsigned n) {
  if (freeze_requested.exchange(false)) {
    worker_frozen.store(true);
    release_worker.wait(false);
    worker_frozen.store(false);
  }
  return __real_io_uring_submit_and_wait(ring, n);
}

extern "C" int __real_listen(int fd, int backlog);
extern "C" int __wrap_listen(int fd, int backlog) {
  allocations_at_listen = control_allocations;
  if (std::exchange(freeze_worker_on_listen, false)) {
    release_worker.store(false);
    freeze_requested.store(true);
    if (!wait_until(worker_frozen)) {
      freeze_requested.store(false);
      errno = ETIMEDOUT;
      return -1;
    }
  }
  if (std::exchange(hold_listen, false)) {
    listen_entered.store(true);
    release_listen.wait(false);
  }
  if (fail_listen_after == 0) {
    if (capture_listen_attempt) {
      listen_attempt = capture_listen_attempt->mailbox(0).reload();
    }
    last_prepared_fd = fd;
    errno = EIO;
    return -1;
  }
  if (fail_listen_after > 0) {
    --fail_listen_after;
  }
  return __real_listen(fd, backlog);
}

extern "C" ssize_t __real_write(int fd, const void *buf, std::size_t count);
extern "C" ssize_t __wrap_write(int fd, const void *buf, std::size_t count) {
  if (std::exchange(interrupt_write, false)) {
    errno = EINTR;
    return -1;
  }
  if (fail_write_after >= 0 && fail_write_after-- == 0) {
    errno = EIO;
    return -1;
  }
  return __real_write(fd, buf, count);
}

extern "C" int __real_socket(int domain, int type, int protocol);
extern "C" int __wrap_socket(int domain, int type, int protocol) {
  ++socket_calls;
  if (fail_socket_with) {
    errno = std::exchange(fail_socket_with, 0);
    return -1;
  }
  return __real_socket(domain, type, protocol);
}

using namespace Coring5;
using namespace Coring5::testing;
using namespace std::chrono_literals;

namespace {
// Free port: bind port 0, read it, close. Small race window, fine for tests.
uint16_t pick_port() {
  auto ep = Endpoint::parse("127.0.0.1:0");
  auto fd = create_tcp_listener(*ep, ListenOptions{.reuse_port = false});
  auto b = local_endpoint(fd->get());
  return b->port();
}

bool echoes(uint16_t port) {
  Client c(port);
  return c.connected() && c.send_all("ping") && c.recv_n(4) == "ping";
}

int connect_tls(SSL *ssl) {
  for (;;) {
    errno = 0;
    const int result = SSL_connect(ssl);
    if (result == 1 || errno != EINTR) {
      return result;
    }
    const int error = SSL_get_error(ssl, result);
    if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) {
      return result;
    }
  }
}

// Fill the actual arena without invoking libcrypto's error reporter from the
// test driver. Even blocks too small for the initial chunk size are consumed.
class ControlArenaPressure {
public:
  ControlArenaPressure() {
    CRYPTO_malloc_fn allocate = nullptr;
    CRYPTO_get_mem_functions(&allocate, nullptr, &release_);
    for (std::size_t chunk = 1U << 20; chunk != 0; chunk /= 2) {
      while (auto *block = allocate(chunk, nullptr, 0)) {
        blocks_.push_back(block);
        bytes_ += chunk;
      }
    }
  }
  ControlArenaPressure(const ControlArenaPressure &) = delete;
  ControlArenaPressure &operator=(const ControlArenaPressure &) = delete;
  ~ControlArenaPressure() {
    for (auto *block : blocks_ | std::views::reverse) {
      release_(block, nullptr, 0);
    }
  }
  [[nodiscard]] std::size_t bytes() const { return bytes_; }

private:
  CRYPTO_free_fn release_{nullptr};
  std::vector<void *> blocks_;
  std::size_t bytes_{0};
};
} // namespace

TEST(Reload, AddsAndRemovesListenersWithoutRestart) {
  CORING5_REQUIRE_RING();
  const auto pa = pick_port();
  const auto pb = pick_port();
  const auto A = "127.0.0.1:" + std::to_string(pa);
  const auto B = "127.0.0.1:" + std::to_string(pb);

  Stack s;
  ASSERT_EQ(s.start(make_config(2, {{"a", A.c_str()}})), "");
  EXPECT_TRUE(echoes(pa));
  {
    Client c(pb);
    EXPECT_FALSE(c.connected());
  }

  // add b
  ASSERT_EQ(s.reload(make_config(2, {{"a", A.c_str()}, {"b", B.c_str()}})), "");
  EXPECT_TRUE(echoes(pa));
  EXPECT_TRUE(echoes(pb));

  // remove a (kept connections on a would drain; new ones are refused)
  ASSERT_EQ(s.reload(make_config(2, {{"b", B.c_str()}})), "");
  EXPECT_TRUE(echoes(pb));
  {
    Client c(pa);
    EXPECT_FALSE(c.connected()) << "removed listener still accepting";
  }
  EXPECT_EQ(s.sum(&WorkerMetrics::stale_events), 0U);
}

TEST(Reload, BadConfigIsRejectedAndOldOneKeepsServing) {
  CORING5_REQUIRE_RING();
  const auto pa = pick_port();
  const auto A = "127.0.0.1:" + std::to_string(pa);
  Stack s;
  ASSERT_EQ(s.start(make_config(1, {{"a", A.c_str()}})), "");
  const auto gen = s.config->current()->generation;

  EXPECT_NE(s.reload("[runtime\nbroken"), ""); // syntax
  EXPECT_NE(
      s.reload(make_config(1, {{"x", "127.0.0.1:1"}, {"x", "127.0.0.1:2"}})),
      ""); // dup name
  EXPECT_NE(s.reload(make_config(1, {{"a", "not-an-address"}})),
            ""); // parse error
  EXPECT_NE(s.reload(make_config(3, {{"a", A.c_str()}})),
            ""); // runtime changed

  EXPECT_EQ(s.config->current()->generation, gen)
      << "failed reload must not publish";
  EXPECT_TRUE(echoes(pa));
}

TEST(Reload, UnbindableListenerFailsBeforeAnyWorkerIsTouched) {
  CORING5_REQUIRE_RING();
  const auto pa = pick_port();
  const auto A = "127.0.0.1:" + std::to_string(pa);
  Stack s;
  ASSERT_EQ(s.start(make_config(2, {{"a", A.c_str()}})), "");
  const auto gen = s.config->current()->generation;
  // 192.0.2.1 (TEST-NET-1) is not a local address: bind() fails on the control
  // thread.
  EXPECT_NE(
      s.reload(make_config(2, {{"a", A.c_str()}, {"b", "192.0.2.1:9999"}})),
      "");
  EXPECT_EQ(s.config->current()->generation, gen);
  EXPECT_TRUE(echoes(pa));
}

// The headline guarantee (docs/CONFIG_AND_RELOAD.md): reloading under load does
// not fail a single request on listeners that are kept.
TEST(Reload, UnderLoadDoesNotFailRequestsOnKeptListeners) {
  CORING5_REQUIRE_RING();
  const auto pa = pick_port();
  const auto pb = pick_port();
  const auto A = "127.0.0.1:" + std::to_string(pa);
  const auto B = "127.0.0.1:" + std::to_string(pb);

  Stack s;
  ASSERT_EQ(s.start(make_config(2, {{"a", A.c_str()}})), "");

  std::atomic<bool> stop{false};
  std::atomic<int> ok{0}, failed{0};
  std::vector<std::thread> load;
  for (int i = 0; i < 4; ++i) {
    load.emplace_back([&] {
      while (!stop.load()) {
        (echoes(pa) ? ok : failed)++;
      }
    });
  }
  for (int round = 0; round < 25; ++round) {
    const bool with_b = round % 2 == 0;
    const auto cfg = with_b
                         ? make_config(2, {{"a", A.c_str()}, {"b", B.c_str()}},
                                       60000 + round)
                         : make_config(2, {{"a", A.c_str()}}, 60000 + round);
    ASSERT_EQ(s.reload(cfg), "") << "round " << round;
  }
  stop = true;
  for (auto &t : load) {
    t.join();
  }
  EXPECT_GT(ok.load(), 100);
  EXPECT_EQ(failed.load(), 0) << "requests failed during reload";
  EXPECT_EQ(s.sum(&WorkerMetrics::stale_events), 0U);
}

namespace {

std::string listener_block(std::string_view name, std::string_view address) {
  return std::format("\n[[listener]]\nname = \"{}\"\naddress = \"{}\"\n", name,
                     address);
}

std::string echo_config(unsigned workers, unsigned listeners) {
  auto config = make_config(workers, {});
  for (unsigned i = 0; i < listeners; ++i) {
    config += listener_block(std::to_string(i), "127.0.0.1:0");
  }
  return config;
}

std::vector<ino_t> listening_inodes(uint16_t port) {
  std::vector<ino_t> inodes;
  for (const auto &file :
       std::filesystem::directory_iterator("/proc/self/fd")) {
    const int fd = std::stoi(file.path().filename().string());
    int listening = 0;
    socklen_t len = sizeof(listening);
    if (::getsockopt(fd, SOL_SOCKET, SO_ACCEPTCONN, &listening, &len) != 0 ||
        !listening) {
      continue;
    }
    const auto endpoint = local_endpoint(fd);
    struct stat identity{};
    if (endpoint && endpoint->port() == port && ::fstat(fd, &identity) == 0) {
      inodes.push_back(identity.st_ino);
    }
  }
  std::ranges::sort(inodes);
  return inodes;
}

} // namespace

TEST(M504Reload, ExactCapacityRejectsOneOverAndDoesNotBorrowOutgoing) {
  CORING5_REQUIRE_RING();
  Stack stack;
  ASSERT_EQ(stack.start(echo_config(1, 1024)), "");
  const auto current = stack.config->current();
  ASSERT_EQ(current->listeners.size(), 1024U);
  ASSERT_TRUE(echoes(stack.port()));
  EXPECT_NE(stack.reload(echo_config(1, 1025)).find("capacity"),
            std::string::npos);
  EXPECT_EQ(stack.config->current(), current);
  auto replacement = echo_config(1, 1023);
  replacement += listener_block("replacement", "127.0.0.1:0");
  EXPECT_NE(stack.reload(replacement).find("capacity"), std::string::npos);
  EXPECT_EQ(stack.config->current(), current);
  EXPECT_TRUE(echoes(stack.port()));
  EXPECT_EQ(stack.sum(&WorkerMetrics::stale_events), 0U);
}

TEST(M504Reload, PartialListenFailureAndOverlapKeepAdmittingConnections) {
  CORING5_REQUIRE_RING();
  const auto initial = echo_config(2, 1);
  Stack stack;
  ASSERT_EQ(stack.start(initial), "");
  const auto current = stack.config->current();
  const auto port = stack.port();
  const auto inodes = listening_inodes(port);
  ASSERT_EQ(inodes.size(), 2U);
  Client kept(port);
  ASSERT_TRUE(kept.connected());
  std::atomic<unsigned> admitted{0}, failed{0};
  std::jthread clients([&](std::stop_token stop) {
    while (!stop.stop_requested()) {
      if (echoes(port)) {
        ++admitted;
      } else {
        ++failed;
      }
    }
  });
  const auto deadline = Clock::now() + 1s;
  while (admitted.load() < 5 && Clock::now() < deadline) {
    std::this_thread::yield();
  }
  ASSERT_GE(admitted.load(), 5U);

  for (std::string_view host : {"0.0.0.0", "[::]", "[::ffff:127.0.0.1]"}) {
    const auto candidate =
        initial + listener_block("independent", "127.0.0.2:0") +
        listener_block("overlap", std::format("{}:{}", host, port));
    EXPECT_NE(stack.reload(candidate).find("overlaps active"),
              std::string::npos);
    EXPECT_EQ(stack.config->current(), current);
  }
  const auto another_port = pick_port();
  auto candidate =
      initial +
      listener_block("independent", std::format("127.0.0.1:{}", another_port)) +
      listener_block("candidate-overlap",
                     std::format("0.0.0.0:{}", another_port));
  EXPECT_NE(stack.reload(candidate).find("overlaps candidate"),
            std::string::npos);

  fail_listen_after = 1;
  candidate = initial + listener_block("independent", "127.0.0.2:0");
  const auto failure = stack.reload(candidate);
  fail_listen_after = -1;
  EXPECT_NE(failure.find("listen failed"), std::string::npos);
  EXPECT_EQ(stack.config->current(), current);
  ASSERT_GE(last_prepared_fd, 0);
  // No descriptor-number oracle while other threads are opening clients.
  EXPECT_EQ(stack.config->publication_status().second,
            InstallationStatus::Applied);
  EXPECT_EQ(listening_inodes(port), inodes);
  EXPECT_TRUE(kept.send_all("still here"));
  EXPECT_EQ(kept.recv_n(10), "still here");
  // Maintenance handles late terminal rollback without a new reload.
  const auto rollback_deadline = Clock::now() + 1s;
  while ((stack.workers.mailbox(0).reload() ||
          stack.workers.mailbox(1).reload()) &&
         Clock::now() < rollback_deadline) {
    stack.config->reap_reload();
    std::this_thread::yield();
  }
  stack.config->reap_reload();
  EXPECT_EQ(stack.reload(candidate), "");
  clients.request_stop();
  clients.join();
  EXPECT_EQ(failed.load(), 0U);
  EXPECT_GE(admitted.load(), 5U);
}

TEST(M504Reload, DeliveryReservationAndSystemFdFailuresLeaveServiceIntact) {
  CORING5_REQUIRE_RING();
  Stack stack;
  ASSERT_EQ(stack.start(echo_config(2, 1)), "");
  const auto active = stack.config->current();
  const auto candidate = echo_config(2, 2);
  auto busy = std::make_shared<ListenerReload>(2);
  ASSERT_TRUE(stack.workers.mailbox(1).reserve_reload(busy));
  EXPECT_NE(stack.reload(candidate).find("delivery capacity"),
            std::string::npos);
  const auto cleanup_deadline = Clock::now() + 1s;
  while (stack.workers.mailbox(0).reload() && Clock::now() < cleanup_deadline) {
    stack.config->reap_reload();
    std::this_thread::yield();
  }
  ASSERT_FALSE(stack.workers.mailbox(0).reload());
  stack.workers.mailbox(1).release_reload(busy.get());
  stack.config->reap_reload();

  fail_socket_with = ENFILE;
  EXPECT_NE(stack.reload(candidate).find(std::to_string(ENFILE)),
            std::string::npos);
  EXPECT_EQ(stack.config->current(), active);
  EXPECT_TRUE(echoes(stack.port()));
  EXPECT_EQ(stack.reload(candidate), "");
  EXPECT_TRUE(echoes(stack.port(1)));
}

TEST(M504Reload, MailboxWriteFailureBeforeAndAfterPublication) {
  CORING5_REQUIRE_RING();
  Stack stack;
  ASSERT_EQ(stack.start(echo_config(2, 1)), "");
  const auto active = stack.config->current();
  const auto candidate = echo_config(2, 2);
  fail_write_after = 0;
  auto prepublication = stack.reload(candidate);
  fail_write_after = -1;
  EXPECT_NE(prepublication.find("notification failed"), std::string::npos);
  EXPECT_EQ(stack.config->current(), active);
  const auto deadline = Clock::now() + 1s;
  while ((stack.workers.mailbox(0).reload() ||
          stack.workers.mailbox(1).reload()) &&
         Clock::now() < deadline) {
    stack.config->reap_reload();
    std::this_thread::yield();
  }
  stack.config->reap_reload();
  ASSERT_FALSE(stack.workers.mailbox(0).reload());
  ASSERT_FALSE(stack.workers.mailbox(1).reload());

  fail_write_after = 2; // The first Commit notification.
  auto committed = stack.reload(candidate);
  fail_write_after = -1;
  EXPECT_EQ(committed, "");
  EXPECT_EQ(stack.config->current()->generation, active->generation + 1);
  EXPECT_TRUE(echoes(stack.port(1)));
}

TEST(M504Mailbox, RetriesInterruptedWriteAndAcceptsSaturatedCounter) {
  Mailbox mailbox;
  ASSERT_TRUE(mailbox.valid());
  interrupt_write = true;
  EXPECT_TRUE(mailbox.notify());
  EXPECT_FALSE(interrupt_write);
  uint64_t count{};
  ASSERT_EQ(::read(mailbox.event_fd(), &count, sizeof(count)), sizeof(count));
  EXPECT_EQ(count, 1U);

  constexpr uint64_t full = UINT64_MAX - 1;
  ASSERT_EQ(::write(mailbox.event_fd(), &full, sizeof(full)), sizeof(full));
  EXPECT_TRUE(mailbox.notify());
  ASSERT_EQ(::read(mailbox.event_fd(), &count, sizeof(count)), sizeof(count));
  EXPECT_EQ(count, full);
}

TEST(M504Reload, AllocationFaultAndAllocationFreePublication) {
  CORING5_REQUIRE_RING();
  Stack stack;
  ASSERT_EQ(stack.start(echo_config(1, 1)), "");
  const auto active = stack.config->current();
  const auto candidate = echo_config(1, 2);
  auto parsed = parse_config(candidate);
  ASSERT_TRUE(parsed);
  control_allocations = 0;
  track_control_allocations = true;
  fail_listen_after = 0;
  auto rejected = stack.config->apply(std::move(*parsed));
  fail_listen_after = -1;
  track_control_allocations = false;
  ASSERT_FALSE(rejected);
  const auto last_allocation = allocations_at_listen;
  ASSERT_GT(last_allocation, 0U);

  const auto rollback_deadline = Clock::now() + 1s;
  while (stack.workers.mailbox(0).reload() &&
         Clock::now() < rollback_deadline) {
    stack.config->reap_reload();
    std::this_thread::yield();
  }
  parsed = parse_config(candidate);
  ASSERT_TRUE(parsed);
  control_allocations = 0;
  fail_allocation = last_allocation;
  track_control_allocations = true;
  rejected = stack.config->apply(std::move(*parsed));
  track_control_allocations = false;
  fail_allocation = 0;
  ASSERT_FALSE(rejected);
  EXPECT_EQ(rejected.error(), "out of memory");
  EXPECT_EQ(stack.config->current(), active);
  EXPECT_FALSE(stack.workers.mailbox(0).reload());

  parsed = parse_config(candidate);
  ASSERT_TRUE(parsed);
  control_allocations = 0;
  track_control_allocations = true;
  auto committed = stack.config->apply(std::move(*parsed));
  track_control_allocations = false;
  ASSERT_TRUE(committed) << committed.error();
  EXPECT_TRUE(committed->workers_acked);
  EXPECT_EQ(control_allocations, allocations_at_listen);
  EXPECT_TRUE(echoes(stack.port(1)));
}

TEST(M504Reload, LateCommitCompletesThroughControlMaintenance) {
  CORING5_REQUIRE_RING();
  const auto configure = [](unsigned count) {
    auto config = echo_config(2, count);
    config.insert(config.find("[limits]"), "reload_ack_timeout_ms = 80\n");
    return config;
  };
  Stack stack;
  ASSERT_EQ(stack.start(configure(1)), "");
  const auto before = stack.config->current()->generation;
  const auto old = std::weak_ptr(stack.config->current());
  auto parsed = parse_config(configure(2));
  ASSERT_TRUE(parsed);
  ReleaseGates gates;
  freeze_worker_on_listen = true;
  auto result = stack.config->apply(std::move(*parsed));
  ASSERT_TRUE(result) << result.error();
  ASSERT_TRUE(worker_frozen.load());
  EXPECT_FALSE(result->workers_acked);
  EXPECT_EQ(result->generation, before + 1);
  EXPECT_EQ(stack.config->publication_status().second,
            InstallationStatus::Pending);
  EXPECT_FALSE(old.expired());
  const auto capacity = stack.config->limits();
  EXPECT_TRUE(capacity.contains("installation=pending")) << capacity;
  EXPECT_TRUE(capacity.contains("candidate=committed")) << capacity;
  EXPECT_TRUE(capacity.contains("listener_prepared=1")) << capacity;
  EXPECT_TRUE(capacity.contains("applied_generation=" + std::to_string(before)))
      << capacity;
  EXPECT_NE(stack.reload(configure(2)).find("busy"), std::string::npos);

  ReleaseGates::thaw();
  const auto deadline = Clock::now() + 1s;
  while (stack.config->publication_status().second ==
             InstallationStatus::Pending &&
         Clock::now() < deadline) {
    stack.config->reap_reload();
    std::this_thread::yield();
  }
  // The daemon invokes this same maintenance path on its periodic tick.
  stack.config->reap_reload();
  EXPECT_EQ(stack.config->publication_status().second,
            InstallationStatus::Applied);
  EXPECT_TRUE(old.expired());
  EXPECT_FALSE(stack.workers.mailbox(0).reload());
  EXPECT_FALSE(stack.workers.mailbox(1).reload());
  EXPECT_TRUE(echoes(stack.port(1)));
  EXPECT_EQ(stack.reload(configure(2)), "");
}

TEST(M514Reload, FinalOwnerReleasesRecordAndAdmissionRecoversOutOfOrder) {
  CORING5_REQUIRE_RING();
  const auto config = echo_config(1, 1);
  Stack stack;
  ASSERT_EQ(stack.start(config), "");
  const auto port = stack.port();
  Client established(port);
  ASSERT_TRUE(established.connected());
  constexpr auto capacity = ConfigGenerations::kCapacity;
  std::array<std::shared_ptr<const ConfigSnapshot>, capacity - 1> pins;
  std::array<std::weak_ptr<const ConfigSnapshot>, capacity - 1> observers;
  for (std::size_t i = 0; i < pins.size(); ++i) {
    pins[i] = stack.config->current();
    observers[i] = pins[i];
    ASSERT_EQ(stack.reload(config), "");
  }
  EXPECT_TRUE(
      stack.config->limits().contains("active=4 occupied=4 capacity=4"));
  for (unsigned i = 1; i <= 2; ++i) {
    auto error = stack.reload(config);
    EXPECT_TRUE(error.starts_with("generation retention exhausted")) << error;
    EXPECT_EQ(stack.config->current()->generation, capacity);
    EXPECT_TRUE(echoes(port));
    ASSERT_TRUE(established.send_all("ping"));
    EXPECT_EQ(established.recv_n(4), "ping");
    EXPECT_TRUE(stack.config->limits().contains(
        std::format("rejected_preparations={}\n", i)));
  }
  pins[1].reset();
  EXPECT_TRUE(observers[1].expired()); // no new public loan can start
  EXPECT_TRUE(stack.config->limits().contains("occupied=4 capacity=4"));
  stack.config->reap_reload();
  EXPECT_TRUE(observers[1].expired());
  EXPECT_FALSE(observers.front().expired());
  EXPECT_FALSE(observers.back().expired());
  ASSERT_EQ(stack.reload(config), "");
  EXPECT_EQ(stack.config->current()->generation, capacity + 1);

  pins.front().reset();
  pins.back().reset();
  stack.config->reap_reload();
  EXPECT_TRUE(observers.front().expired());
  EXPECT_TRUE(observers.back().expired());
  for (unsigned i = 0; i < 12; ++i) {
    ASSERT_EQ(stack.reload(config), "");
    EXPECT_TRUE(stack.config->limits().contains("occupied=1 capacity=4"));
  }
  EXPECT_TRUE(echoes(port));
  stack.workers.shutdown(0ms);
  EXPECT_TRUE(stack.config->limits().contains(
      "generation_retention=closed administrative_generation="));
  EXPECT_TRUE(established.wait_eof());
}

TEST(M514Reload, ByteExhaustionLeavesPublishedAndPreparedStateIntact) {
  CORING5_REQUIRE_RING();
  auto config = echo_config(1, 1) + R"(
[[route_set]]
name = "extra"
[[route_set.vhost]]
default = true
location = [{path="/", action="respond", body="body"}]
)";
  const auto reserve_body = [&](std::size_t bytes) {
    auto parsed = parse_config(config).value();
    auto &action = parsed.routes.at("extra").vhosts.front().prefix.at("/");
    auto body = std::make_shared<std::string>("body");
    body->reserve(bytes);
    std::get<RespondRoute>(action).text = std::move(body);
    return parsed;
  };
  Stack stack;
  ASSERT_EQ(stack.start(config), "");
  const auto port = stack.port();
  ASSERT_TRUE(
      stack.config->apply(reserve_body(ConfigGenerations::kByteCapacity / 2)));
  auto active = stack.config->current();
  auto over =
      stack.config->apply(reserve_body(ConfigGenerations::kByteCapacity / 2));
  ASSERT_FALSE(over);
  EXPECT_TRUE(over.error().starts_with("generation retention exhausted"));
  EXPECT_EQ(stack.config->current(), active);
  EXPECT_FALSE(stack.workers.mailbox(0).reload());
  EXPECT_TRUE(echoes(port));

  ASSERT_EQ(stack.reload(config), "");
  auto weak = std::weak_ptr(active);
  EXPECT_FALSE(weak.expired());
  ASSERT_EQ(stack.reload(config), "");
  EXPECT_TRUE(stack.config->limits().contains("occupied=2 capacity=4"));
  active.reset();
  stack.config->reap_reload();
  EXPECT_TRUE(weak.expired());
  EXPECT_TRUE(
      stack.config->apply(reserve_body(ConfigGenerations::kByteCapacity / 2)));
  EXPECT_TRUE(echoes(port));
}

TEST(M514Reload, FailedRoutePreparationReleasesBackingAndAllowsRetry) {
  CORING5_REQUIRE_RING();
  const auto original = echo_config(1, 1);
  const auto candidate = original + R"(
[[route_set]]
name = "extra"
[[route_set.vhost]]
default = true
location = [
  {path="/", action="respond", body="body"},
  {path="/static", action="static_file", root="/tmp", try_files=["$uri"]}
]
)";
  Stack stack;
  ASSERT_EQ(stack.start(original), "");
  const auto port = stack.port();
  auto parsed = parse_config(candidate);
  ASSERT_TRUE(parsed) << parsed.error();
  control_allocations = 0;
  track_control_allocations = true;
  auto result = stack.config->apply(std::move(*parsed));
  track_control_allocations = false;
  ASSERT_TRUE(result) << result.error();
  const auto successful_allocations = control_allocations;
  ASSERT_GT(successful_allocations, 0U);
  ASSERT_EQ(stack.reload(original), "");
  const auto active = stack.config->current();
  const auto active_limits = stack.config->limits();
  const auto first_record = active_limits.find("generation_record=");
  ASSERT_NE(first_record, std::string::npos);
  const auto record = active_limits.substr(
      first_record, active_limits.find('\n', first_record) - first_record);

  for (unsigned fail = 1; fail <= successful_allocations; ++fail) {
    SCOPED_TRACE(fail);
    auto trial = parse_config(candidate);
    ASSERT_TRUE(trial) << trial.error();
    const auto &routes = trial->routes.at("extra").vhosts.front().prefix;
    auto body = std::weak_ptr(std::get<RespondRoute>(routes.at("/")).text);
    auto options =
        std::weak_ptr(std::get<StaticRoute>(routes.at("/static")).options);
    ASSERT_FALSE(body.expired());
    ASSERT_FALSE(options.expired());
    control_allocations = 0;
    fail_allocation = fail;
    track_control_allocations = true;
    auto failed = stack.config->apply(std::move(*trial));
    track_control_allocations = false;
    fail_allocation = 0;
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error(), "out of memory");
    EXPECT_EQ(stack.config->current(), active);
    EXPECT_FALSE(stack.workers.mailbox(0).reload());
    EXPECT_TRUE(body.expired());
    EXPECT_TRUE(options.expired());
    const auto limits = stack.config->limits();
    EXPECT_TRUE(limits.contains("occupied=1 capacity=4"));
    EXPECT_TRUE(limits.contains(record));
  }
  EXPECT_TRUE(echoes(port));
  ASSERT_EQ(stack.reload(candidate), "");
  EXPECT_TRUE(echoes(port));
}

TEST(M514Reload, OpaqueRouteOwnersAreReleasedAtPrepare) {
  CORING5_REQUIRE_RING();
  const auto config = echo_config(1, 1) + R"(
[[route_set]]
name = "extra"
[[route_set.vhost]]
default = true
location = [
  {path="/", action="respond", body="body"},
  {path="/redirect", action="redirect", target="/next"},
  {path="/static", action="static_file", root="/tmp", try_files=["$uri"]}
]
)";
  Stack stack;
  ASSERT_EQ(stack.start(config), "");
  auto parsed = parse_config(config);
  ASSERT_TRUE(parsed) << parsed.error();
  struct Aggregate {
    const std::string body = "small";
    const std::string redirect = "/different";
    const StaticFileOptions options{.try_files = {"$uri", "/index.html"}};
    const std::string hidden =
        std::string(ConfigGenerations::kByteCapacity + 1, 'x');
  };
  auto backing = std::make_shared<const Aggregate>();
  auto opaque = std::weak_ptr(backing);
  auto &routes = parsed->routes.at("extra").vhosts.front().prefix;
  std::get<RespondRoute>(routes.at("/")).text =
      std::shared_ptr<const std::string>(backing, &backing->body);
  std::get<RedirectRoute>(routes.at("/redirect")).text =
      std::shared_ptr<const std::string>(backing, &backing->redirect);
  std::get<StaticRoute>(routes.at("/static")).options =
      std::shared_ptr<const StaticFileOptions>(backing, &backing->options);
  const auto expected = ConfigGenerations::reservation(*parsed);
  backing.reset();
  ASSERT_FALSE(opaque.expired());
  auto applied = stack.config->apply(std::move(*parsed));
  ASSERT_TRUE(applied) << applied.error();
  EXPECT_TRUE(opaque.expired());
  const auto snapshot = stack.config->current();
  const auto &published = snapshot->routes.at("extra").vhosts.front().prefix;
  EXPECT_EQ(std::get<RespondRoute>(published.at("/")).body(), "small");
  EXPECT_EQ(std::get<RedirectRoute>(published.at("/redirect")).target(),
            "/different");
  EXPECT_EQ(std::get<StaticRoute>(published.at("/static")).options->try_files,
            (std::vector<std::string>{"$uri", "/index.html"}));
  EXPECT_TRUE(stack.config->limits().contains(
      std::format("occupied=1 capacity=4 reserved_bytes={}", expected)));
  EXPECT_TRUE(echoes(stack.port()));
}

TEST(M514Reload, NormalizedBytesAdmitExactlyAndRejectOneOver) {
  CORING5_REQUIRE_RING();
  const auto config = echo_config(1, 1) + R"(
[[route_set]]
name = "extra"
[[route_set.vhost]]
default = true
location = [{path="/", action="respond", body="body"}]
)";
  Stack stack;
  ASSERT_EQ(stack.start(config), "");
  auto make_candidate = [&](std::size_t capacity) {
    auto parsed = parse_config(config).value();
    auto text = std::make_shared<std::string>("body");
    text->reserve(capacity);
    auto &action = parsed.routes.at("extra").vhosts.front().prefix.at("/");
    std::get<RespondRoute>(action).text = std::move(text);
    return parsed;
  };
  const auto active_bytes = ConfigGenerations::reservation(make_candidate(15));
  const auto fixed_bytes =
      ConfigGenerations::reservation(make_candidate(4096)) - 4096;
  const auto exact =
      ConfigGenerations::kByteCapacity - fixed_bytes - active_bytes;
  auto over = stack.config->apply(make_candidate(exact + 1));
  ASSERT_FALSE(over);
  EXPECT_TRUE(over.error().starts_with("generation retention exhausted"));
  EXPECT_EQ(stack.config->current()->generation, 1U);
  EXPECT_TRUE(echoes(stack.port()));
  auto admitted = stack.config->apply(make_candidate(exact));
  ASSERT_TRUE(admitted) << admitted.error();
  EXPECT_EQ(admitted->generation, 2U);
  EXPECT_TRUE(stack.config->limits().contains(
      std::format("occupied=1 capacity=4 reserved_bytes={}",
                  ConfigGenerations::kByteCapacity - active_bytes)));
  EXPECT_TRUE(echoes(stack.port()));
}

TEST(M514Reload, AbortRetryKeepsAttemptIdentityWithReusedGeneration) {
  CORING5_REQUIRE_RING();
  const auto parse = [](unsigned listeners, bool large) {
    auto parsed = parse_config(echo_config(1, listeners) + R"(
[[route_set]]
name = "extra"
[[route_set.vhost]]
default = true
location = [{path="/", action="respond", body="body"}]
)")
                      .value();
    if (large) {
      auto text = std::make_shared<std::string>("body");
      text->reserve(ConfigGenerations::kByteCapacity / 2);
      std::get<RespondRoute>(
          parsed.routes.at("extra").vhosts.front().prefix.at("/"))
          .text = std::move(text);
    }
    return parsed;
  };
  Stack stack;
  auto initial = parse(2, false);
  ASSERT_TRUE(stack.workers.start(initial.runtime));
  stack.config = std::make_unique<ConfigManager>(stack.workers);
  ASSERT_TRUE(stack.config->apply(std::move(initial)));
  const auto stable_bytes = ConfigGenerations::reservation(parse(1, false));
  const auto large_bytes = ConfigGenerations::reservation(parse(2, true));
  const auto small_abort_bytes =
      ConfigGenerations::reservation(parse(2, false));

  for (const bool release_large_first : {false, true}) {
    ASSERT_TRUE(stack.config->apply(parse(1, false)));
    const auto current = stack.config->current()->generation;
    std::array<std::shared_ptr<ListenerReload>, 2> attempts;
    std::array<std::shared_ptr<const ConfigSnapshot>, 2> pins;
    for (std::size_t i = 0; i < pins.size(); ++i) {
      capture_listen_attempt = &stack.workers;
      fail_listen_after = 0;
      auto rejected = stack.config->apply(parse(2, i == 0));
      fail_listen_after = -1;
      capture_listen_attempt = nullptr;
      ASSERT_FALSE(rejected);
      EXPECT_TRUE(rejected.error().contains("listen failed"));
      attempts[i] = std::move(listen_attempt);
      ASSERT_TRUE(attempts[i]);
      pins[i] = attempts[i]->snapshot;
      EXPECT_EQ(pins[i]->generation, current + 1);
      const auto deadline = Clock::now() + 2s;
      while (stack.workers.mailbox(0).reload()) {
        ASSERT_LT(Clock::now(), deadline);
        std::this_thread::yield();
      }
      stack.config->reap_reload();
      EXPECT_EQ(stack.config->current()->generation, current);
    }
    auto committed = stack.config->apply(parse(1, false));
    ASSERT_TRUE(committed) << committed.error();
    ASSERT_EQ(committed->generation, current + 1);
    const auto limits = stack.config->limits();
    EXPECT_TRUE(limits.contains(
        std::format("occupied=3 capacity=4 reserved_bytes={}",
                    stable_bytes + large_bytes + small_abort_bytes)));
    EXPECT_TRUE(limits.contains(
        std::format("generation_record={} state=retiring", current + 1)));
    EXPECT_TRUE(limits.contains(
        std::format("generation_record={} state=active", current + 1)));
    auto over = stack.config->apply(parse(1, true));
    ASSERT_FALSE(over);
    EXPECT_EQ(stack.config->current()->generation, current + 1);
    EXPECT_TRUE(echoes(stack.port()));

    const std::size_t first = release_large_first ? 0 : 1;
    auto weak_first = std::weak_ptr(pins[first]);
    pins[first].reset();
    attempts[first].reset();
    stack.config->reap_reload();
    EXPECT_TRUE(weak_first.expired());
    EXPECT_TRUE(stack.config->limits().contains(
        std::format("occupied=2 capacity=4 reserved_bytes={}",
                    stable_bytes + (release_large_first ? small_abort_bytes
                                                        : large_bytes))));
    auto weak_last = std::weak_ptr(pins[1 - first]);
    pins[1 - first].reset();
    attempts[1 - first].reset();
    stack.config->reap_reload();
    EXPECT_TRUE(weak_last.expired());
    EXPECT_TRUE(stack.config->limits().contains(
        std::format("occupied=1 capacity=4 reserved_bytes={}", stable_bytes)));
    auto accepted = stack.config->apply(parse(1, true));
    ASSERT_TRUE(accepted) << accepted.error();
    EXPECT_EQ(accepted->generation, current + 2);
    EXPECT_TRUE(echoes(stack.port()));
  }
}

TEST(M514Reload, ShutdownEndsRuntimeAccountingAndPreservesAdministrativeLoan) {
  CORING5_REQUIRE_RING();
  Stack stack;
  const auto config = echo_config(1, 1) + R"(
[[route_set]]
name = "extra"
[[route_set.vhost]]
default = true
location = [{path="/", action="respond", body="administrative"}]
)";
  ASSERT_EQ(stack.start(config), "");
  auto external = stack.config->current();
  const auto weak = std::weak_ptr(external);
  auto bytes = std::weak_ptr(
      std::get<RespondRoute>(
          external->routes.at("extra").vhosts.front().prefix.at("/"))
          .text);
  stack.workers.shutdown(0ms);
  EXPECT_EQ(stack.config->publication_status(),
            (std::pair{external, InstallationStatus::Applied}));
  const auto limits = stack.config->limits();
  EXPECT_TRUE(
      limits.contains("generation_retention=closed administrative_generation=1 "
                      "administrative_snapshot=true released_records=0"));
  EXPECT_FALSE(limits.contains("generation_record="));
  stack.config.reset();
  EXPECT_EQ(weak.lock(), external);
  EXPECT_EQ(*bytes.lock(), "administrative");
  external.reset();
  EXPECT_TRUE(weak.expired());
  EXPECT_TRUE(bytes.expired());
}

TEST(M504Reload, StoppedWorkerLeavesIncompleteStatusAfterCleanup) {
  CORING5_REQUIRE_RING();
  const auto configure = [](unsigned count) {
    auto config = echo_config(2, count);
    config.insert(config.find("[limits]"), "reload_ack_timeout_ms = 80\n");
    return config;
  };
  Stack stack;
  ASSERT_EQ(stack.start(configure(1)), "");
  const auto before = stack.config->current()->generation;
  auto parsed = parse_config(configure(2));
  ASSERT_TRUE(parsed);
  ReleaseGates gates;
  freeze_worker_on_listen = true;
  auto result = stack.config->apply(std::move(*parsed));
  ASSERT_TRUE(result) << result.error();
  ASSERT_TRUE(worker_frozen.load());
  EXPECT_FALSE(result->workers_acked);
  const auto published = stack.config->current();
  ASSERT_EQ(published->generation, before + 1);
  EXPECT_EQ(stack.config->publication_status().second,
            InstallationStatus::Pending);

  // Both workers can receive shutdown before the blocked participant is thawed.
  for (std::size_t w = 0; w < stack.workers.size(); ++w) {
    stack.workers.mailbox(w).post(Shutdown{0ms});
  }
  ReleaseGates::thaw();
  const auto deadline = Clock::now() + 1s;
  while (stack.config->publication_status().second ==
             InstallationStatus::Pending &&
         Clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  EXPECT_EQ(stack.config->publication_status().second,
            InstallationStatus::Incomplete);
  stack.config->reap_reload();
  EXPECT_FALSE(stack.workers.mailbox(0).reload());
  EXPECT_FALSE(stack.workers.mailbox(1).reload());
  EXPECT_EQ(stack.config->publication_status(),
            (std::pair{published, InstallationStatus::Incomplete}));
  stack.workers.shutdown(0ms);
  EXPECT_TRUE(stack.config->limits().contains("effective_cpus=unavailable"));
  EXPECT_EQ(stack.config->publication_status(),
            (std::pair{published, InstallationStatus::Incomplete}));
}

TEST(M504Reload, LatePrepareAfterDeadlineMustReleaseBeforeAdmission) {
  CORING5_REQUIRE_RING();
  const auto configure = [](unsigned count) {
    auto config = echo_config(2, count);
    config.insert(config.find("[limits]"), "reload_ack_timeout_ms = 80\n");
    return config;
  };
  Stack stack;
  ASSERT_EQ(stack.start(configure(1)), "");
  const auto active = stack.config->current();
  ReleaseGates gates;
  release_worker.store(false);
  freeze_requested.store(true);
  ASSERT_TRUE(wait_until(worker_frozen));
  EXPECT_NE(stack.reload(configure(2)).find("preparation timed out"),
            std::string::npos);
  EXPECT_EQ(stack.config->current(), active);
  auto queued_candidate = [&] {
    for (std::size_t i = 0; i < stack.workers.size(); ++i) {
      if (auto attempt = stack.workers.mailbox(i).reload()) {
        return std::weak_ptr(attempt->snapshot);
      }
    }
    return std::weak_ptr<const ConfigSnapshot>{};
  }();
  ASSERT_FALSE(queued_candidate.expired());
  EXPECT_NE(stack.reload(configure(2)).find("busy"), std::string::npos);

  ReleaseGates::thaw();
  const auto deadline = Clock::now() + 1s;
  while ((stack.workers.mailbox(0).reload() ||
          stack.workers.mailbox(1).reload()) &&
         Clock::now() < deadline) {
    stack.config->reap_reload();
    std::this_thread::yield();
  }
  stack.config->reap_reload();
  ASSERT_FALSE(stack.workers.mailbox(0).reload());
  ASSERT_FALSE(stack.workers.mailbox(1).reload());
  EXPECT_TRUE(queued_candidate.expired());
  EXPECT_EQ(stack.reload(configure(2)), "");
  EXPECT_TRUE(echoes(stack.port(1)));
}

TEST(M504Reload, ShutdownRequestsAbortWhileControlIsStillInListen) {
  CORING5_REQUIRE_RING();
  Stack stack;
  ASSERT_EQ(stack.start(echo_config(2, 1)), "");
  const auto active = stack.config->current();
  std::future<std::string> reload;
  ReleaseGates gates;
  listen_entered.store(false);
  release_listen.store(false);
  reload = std::async(std::launch::async, [&] {
    hold_listen = true;
    return stack.reload(echo_config(2, 2));
  });
  ASSERT_TRUE(wait_until(listen_entered));
  stack.workers.request_stop();
  EXPECT_EQ(stack.config->current(), active);
  release_listen.store(true);
  release_listen.notify_all();
  EXPECT_NE(reload.get().find("aborted"), std::string::npos);
  EXPECT_EQ(stack.config->current(), active);
  EXPECT_TRUE(echoes(stack.port()));
  stack.workers.shutdown(0ms);
}

TEST(M504Reload, RealEmfileLeavesActiveGeneration) {
  CORING5_REQUIRE_RING();
  EXPECT_EXIT(
      {
        Stack stack;
        if (!stack.start(echo_config(1, 1)).empty()) {
          std::_Exit(2);
        }
        const auto active = stack.config->current();
        rlimit limit{};
        if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) {
          std::_Exit(3);
        }
        rlimit low = limit;
        low.rlim_cur = std::min<rlim_t>(low.rlim_cur, 128);
        if (::setrlimit(RLIMIT_NOFILE, &low) != 0) {
          std::_Exit(4);
        }
        std::vector<FdOwner> pressure;
        while (true) {
          FdOwner fd(::open("/dev/null", O_RDONLY | O_CLOEXEC));
          if (!fd) {
            break;
          }
          pressure.push_back(std::move(fd));
        }
        const FdOwner real_probe(::socket(AF_INET, SOCK_STREAM, 0));
        const bool real_emfile = !real_probe && errno == EMFILE;
        const auto calls = socket_calls;
        const auto rejected = stack.reload(echo_config(1, 2));
        const bool before_socket = calls == socket_calls;
        pressure.clear();
        const bool restored = ::setrlimit(RLIMIT_NOFILE, &limit) == 0;
        const bool ok = real_emfile && before_socket && restored &&
                        rejected.contains("insufficient reload FD budget") &&
                        stack.config->current() == active &&
                        echoes(stack.port()) &&
                        stack.reload(echo_config(1, 2)).empty();
        stack.workers.shutdown(0ms);
        std::_Exit(ok ? 0 : 5);
      },
      ::testing::ExitedWithCode(0), "");
}

TEST(M504Reload, FundedCandidateLeavesFreshAdmissionAvailableThroughAbort) {
  CORING5_REQUIRE_RING();
  struct RestoreLimit {
    rlimit previous{};
    ~RestoreLimit() { EXPECT_EQ(::setrlimit(RLIMIT_NOFILE, &previous), 0); }
  } limit;
  ASSERT_EQ(::getrlimit(RLIMIT_NOFILE, &limit.previous), 0);
  rlimit low = limit.previous;
  low.rlim_cur = std::min<rlim_t>(low.rlim_cur, 128);
  ASSERT_EQ(::setrlimit(RLIMIT_NOFILE, &low), 0);
  Stack stack;
  const auto config = [](unsigned count) {
    auto text = echo_config(1, count);
    text.insert(text.find("[limits]"), "[runtime.pools]\necho = 8\n");
    return text;
  };
  const auto initial = config(1);
  const auto candidate = config(3);
  ASSERT_EQ(stack.start(initial), "");
  std::vector<FdOwner> pressure;
  for (unsigned i = 0; i < 20; ++i) {
    pressure.emplace_back(::open("/dev/null", O_RDONLY | O_CLOEXEC));
    ASSERT_TRUE(pressure.back());
  }
  const auto active = stack.config->current();
  const auto port = stack.port();
  const auto inodes = listening_inodes(port);
  ASSERT_TRUE(echoes(port));
  for (unsigned retry = 0; retry < 2; ++retry) {
    std::future<std::string> reload;
    ReleaseGates gates;
    listen_entered.store(false);
    release_listen.store(false);
    reload = std::async(std::launch::async, [&] {
      // Both independently bound FDs remain held throughout the gate.
      hold_listen = true;
      fail_listen_after = 1;
      return stack.reload(candidate);
    });
    ASSERT_TRUE(wait_until(listen_entered));
    const auto capacity = stack.config->limits();
    EXPECT_TRUE(capacity.contains("candidate=preparing")) << capacity;
    EXPECT_TRUE(capacity.contains("listener_prepared=2")) << capacity;
    EXPECT_TRUE(capacity.contains("listener_candidate_peak=3")) << capacity;
    EXPECT_TRUE(capacity.contains("fd_budget=unavailable")) << capacity;
    EXPECT_TRUE(capacity.contains("effective_cpus=unavailable")) << capacity;
    for (unsigned n = 0; n < 4; ++n) {
      ASSERT_TRUE(echoes(port));
    }
    EXPECT_EQ(stack.config->current(), active);
    release_listen.store(true);
    release_listen.notify_all();
    EXPECT_NE(reload.get().find("listen failed"), std::string::npos);
    EXPECT_EQ(listening_inodes(port), inodes);
    const auto deadline = Clock::now() + 1s;
    while (stack.workers.mailbox(0).reload() && Clock::now() < deadline) {
      std::this_thread::sleep_for(1ms);
    }
    stack.config->reap_reload();
    ASSERT_FALSE(stack.workers.mailbox(0).reload());
  }
  auto parsed = parse_config(candidate);
  ASSERT_TRUE(parsed) << parsed.error();
  const auto applied = stack.config->apply(std::move(*parsed));
  ASSERT_TRUE(applied) << applied.error();
  EXPECT_TRUE(applied->workers_acked);
  EXPECT_TRUE(echoes(stack.port(1)));
  EXPECT_TRUE(echoes(stack.port(2)));
}

TEST(Reload, PublishesRouteOnlyChangesAndRejectsDanglingBindings) {
  CORING5_REQUIRE_RING();
  const std::string listener = make_config(1, {}) + R"(
[[listener]]
name = "web"
address = "127.0.0.1:0"
protocol = "http1"
route = "site"
)";
  const std::string routes = R"(
[[route_set]]
name = "site"
[[route_set.vhost]]
default = true
location = [{path="/", action="respond", body="first"}]
)";
  Stack stack;
  ASSERT_EQ(stack.start(listener + routes), "");
  const auto old = stack.config->current();
  const auto id = old->listeners.front().id;
  const auto port = stack.port();
  ASSERT_NE(port, 0);
  Client client(port);
  ASSERT_TRUE(client.connected());
  const std::string request = "GET / HTTP/1.1\r\nHost: site\r\n\r\n";
  constexpr std::string_view first =
      "HTTP/1.1 200 OK\r\nContent-Length: 5\r\n\r\nfirst";
  ASSERT_TRUE(client.send_all(request));
  ASSERT_EQ(client.recv_n(first.size()), first);
  auto changed = listener + routes;
  changed.replace(changed.find("first"), 5, "second");
  auto parsed = parse_config(changed);
  ASSERT_TRUE(parsed) << parsed.error();
  auto report = stack.config->apply(std::move(*parsed));
  ASSERT_TRUE(report) << report.error();
  EXPECT_TRUE(report->workers_acked);
  EXPECT_TRUE(report->diff.routes_changed);
  EXPECT_EQ(report->diff.kept, (std::vector<ListenerId>{id}));
  EXPECT_TRUE(report->diff.added.empty());
  EXPECT_TRUE(report->diff.removed.empty());
  EXPECT_EQ(stack.port(), port);
  constexpr std::string_view second =
      "HTTP/1.1 200 OK\r\nContent-Length: 6\r\n\r\nsecond";
  ASSERT_TRUE(client.send_all(request));
  EXPECT_EQ(client.recv_n(second.size()), second);
  const auto current = stack.config->current();
  EXPECT_EQ(current->generation, old->generation + 1);
  std::array<char, 8> scratch;
  const auto before = old->match(id, "", "/", scratch);
  const auto after = current->match(id, "", "/", scratch);
  ASSERT_NE(before.action, nullptr);
  ASSERT_NE(after.action, nullptr);
  EXPECT_EQ(std::get<RespondRoute>(*before.action).body(), "first");
  EXPECT_EQ(std::get<RespondRoute>(*after.action).body(), "second");

  EXPECT_NE(stack.reload(listener).find("unknown route set"),
            std::string::npos);
  EXPECT_EQ(stack.config->current(), current);
}

TEST(M504Reload, CompatibleRenameKeepsHttpConnectionAndInode) {
  CORING5_REQUIRE_RING();
  const auto config = [](std::string_view name, std::string_view address,
                         std::string_view body) {
    return make_config(1, {}) + listener_block(name, address) +
           std::format(R"(
protocol = "http1"
route = "site"
[[route_set]]
name = "site"
[[route_set.vhost]]
default = true
location = [{{path="/", action="respond", body="{}"}}]
)",
                       body);
  };
  Stack stack;
  ASSERT_EQ(stack.start(config("before", "127.0.0.1:0", "old")), "");
  const auto before = stack.config->current();
  const auto port = stack.port();
  const auto inode = listening_inodes(port);
  ASSERT_EQ(inode.size(), 1U);
  Client kept(port);
  ASSERT_TRUE(kept.connected());
  const std::string request = "GET / HTTP/1.1\r\nHost: site\r\n\r\n";
  const std::string response = "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n";
  ASSERT_TRUE(kept.send_all(request));
  ASSERT_EQ(kept.recv_n(response.size() + 3), response + "old");
  ASSERT_EQ(
      stack.reload(config("after", std::format("127.0.0.1:{}", port), "new")),
      "");
  const auto after = stack.config->current();
  EXPECT_NE(before->listeners.front().id, after->listeners.front().id);
  EXPECT_EQ(before->listeners.front().connection_id,
            after->listeners.front().connection_id);
  EXPECT_EQ(listening_inodes(port), inode);
  ASSERT_TRUE(kept.send_all(request));
  EXPECT_EQ(kept.recv_n(response.size() + 3), response + "new");
  Client added(port);
  ASSERT_TRUE(added.connected());
  ASSERT_TRUE(added.send_all(request));
  EXPECT_EQ(added.recv_n(response.size() + 3), response + "new");
  EXPECT_EQ(stack.sum(&WorkerMetrics::stale_events), 0U);
}

TEST(M504Reload, CompatibleRenamesAttributeEachAcceptedHttpConnection) {
  CORING5_REQUIRE_RING();
  char path[] = "/tmp/coring504-access.XXXXXX";
  ASSERT_NE(::mkdtemp(path), nullptr);
  struct TempDirectory {
    std::filesystem::path path;
    ~TempDirectory() {
      std::error_code error;
      std::filesystem::remove_all(path, error);
    }
  } directory{path};
  const auto config_path = (directory.path / "config").string();
  const auto access_path = (directory.path / "access").string();
  const auto port = pick_port();
  const auto config = [&](std::string_view name, std::string_view body) {
    return make_config(1, {}) +
           std::format("\n[access_log]\npath = \"{}\"\n", access_path) +
           listener_block(name, std::format("127.0.0.1:{}", port)) +
           std::format(R"(
protocol = "http1"
route = "site"
[[route_set]]
name = "site"
[[route_set.vhost]]
default = true
location = [{{path="/", action="respond", body="{}"}}]
)",
                       body);
  };
  std::ofstream(config_path) << config("first", "one");
  Daemon daemon({.config_path = config_path,
                 .control_socket = (directory.path / "ctl").string()});
  const auto started = daemon.start();
  ASSERT_TRUE(started) << started.error();
  const auto sockets = listening_inodes(port);
  ASSERT_EQ(sockets.size(), 1U);
  const auto exchange = [](Client &client, std::string_view body) {
    constexpr std::string_view head =
        "HTTP/1.1 200 OK\r\nContent-Length: 3\r\n\r\n";
    ASSERT_TRUE(client.connected());
    ASSERT_TRUE(client.send_all("GET / HTTP/1.1\r\nHost: site\r\n\r\n"));
    EXPECT_EQ(client.recv_n(head.size() + body.size()),
              std::string(head) + std::string(body));
  };
  {
    Client first(port);
    ASSERT_NO_FATAL_FAILURE(exchange(first, "one"));
    std::ofstream(config_path) << config("second", "two");
    EXPECT_TRUE(daemon.reload().contains("acked=true"));
    EXPECT_EQ(listening_inodes(port), sockets);
    ASSERT_NO_FATAL_FAILURE(exchange(first, "two"));
    Client second(port);
    ASSERT_NO_FATAL_FAILURE(exchange(second, "two"));
    std::ofstream(config_path) << config("third", "tri");
    EXPECT_TRUE(daemon.reload().contains("acked=true"));
    EXPECT_EQ(listening_inodes(port), sockets);
    ASSERT_NO_FATAL_FAILURE(exchange(first, "tri"));
    ASSERT_NO_FATAL_FAILURE(exchange(second, "tri"));
    Client third(port);
    ASSERT_NO_FATAL_FAILURE(exchange(third, "tri"));
  }
  ASSERT_TRUE(daemon.stop());
  std::ifstream log(access_path);
  std::vector<uint32_t> ids;
  for (std::string row; std::getline(log, row);) {
    std::istringstream fields(row);
    uint64_t unix_ms{}, duration{};
    uint32_t listener{};
    ASSERT_TRUE(fields >> unix_ms >> duration >> listener);
    ids.push_back(listener);
  }
  EXPECT_EQ(ids, (std::vector<uint32_t>{1, 1, 2, 1, 2, 3}));
}

TEST(Reload, TlsEnableCommitsOnlyAfterWorkerPreparation) {
  CORING5_REQUIRE_RING();
  const std::string plaintext = R"(
[runtime]
buffer_count = 16
tls_sessions_per_worker = 2

[[listener]]
name = "web"
address = "127.0.0.1:0"
protocol = "http1"
max_connections = 8
route = "site"
)";
  const std::string routes = R"(
[[route_set]]
name = "site"
[[route_set.vhost]]
default = true
location = [{path="/", action="respond", body="serving"}]
)";
  Stack stack;
  ASSERT_EQ(stack.start(plaintext + routes), "");
  const auto original = stack.config->current();
  const auto port = stack.port();
  const auto request = "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
  auto check_plaintext = [&] {
    Client client(port);
    ASSERT_TRUE(client.connected());
    ASSERT_TRUE(client.send_all(request));
    EXPECT_EQ(client.recv_n(12), "HTTP/1.1 200");
  };

  auto pem = [] {
    auto control = start_tls_preparation(1, 2);
    if (!control) {
      ADD_FAILURE() << control.error();
      return Coring5::testing::TestPem{};
    }
    return make_test_pem();
  }();
  ASSERT_TRUE(pem);
  const auto path = "/proc/self/fd/" + std::to_string(fileno(pem.get()));
  const auto https_config = [&](std::string_view file) {
    return plaintext +
           std::format("tls = \"edge\"\n[[certificate_set]]\nname = \"edge\"\n"
                       "cert_file = \"{}\"\nkey_file = \"{}\"\n",
                       file, file) +
           routes;
  };
  EXPECT_FALSE(
      stack.reload(https_config("/nonexistent/coring-reload.pem")).empty());
  EXPECT_EQ(stack.config->current(), original);
  check_plaintext();

  // Hold the preassigned worker arena on another issuing thread during
  // preparation to force the real worker to reject the reservation.
  ASSERT_TRUE(start_openssl_worker(0));
  auto denied = std::async(std::launch::async,
                           [&] { return stack.reload(https_config(path)); });
  const auto failure = denied.get();
  ASSERT_TRUE(stop_openssl_worker());
  EXPECT_TRUE(failure.contains("could not prepare TLS resources")) << failure;
  EXPECT_EQ(stack.config->current(), original);
  check_plaintext();

  ASSERT_EQ(stack.reload(https_config(path)), "");
  EXPECT_EQ(stack.port(), port);
  EXPECT_EQ(stack.config->current()->listeners.front().id,
            original->listeners.front().id);

  auto control = OpenSslControlScope::acquire();
  ASSERT_TRUE(control);
  FdOwner fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(fd.valid());
  const timeval timeout{.tv_sec = 2, .tv_usec = 0};
  ASSERT_EQ(::setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout,
                         sizeof(timeout)),
            0);
  const auto &endpoint = original->listeners.front().endpoint;
  ASSERT_EQ(::connect(fd.get(), endpoint.sa(), endpoint.len), 0);
  std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context{
      SSL_CTX_new(TLS_client_method()), SSL_CTX_free};
  ASSERT_TRUE(context);
  std::unique_ptr<SSL, decltype(&SSL_free)> ssl{SSL_new(context.get()),
                                                SSL_free};
  ASSERT_TRUE(ssl);
  ASSERT_EQ(SSL_set_fd(ssl.get(), fd.get()), 1);
  ASSERT_EQ(connect_tls(ssl.get()), 1);

  ASSERT_EQ(stack.reload(plaintext + routes), "");
  check_plaintext();
  ASSERT_GT(SSL_write(ssl.get(), request, std::strlen(request)), 0);
  std::array<char, 256> response{};
  const int n = SSL_read(ssl.get(), response.data(), response.size());
  ASSERT_GT(n, 0);
  EXPECT_TRUE(std::string_view(response.data(), n).starts_with("HTTP/1.1 200"));
  EXPECT_EQ(stack.sum(&WorkerMetrics::stale_events), 0U);
}

TEST(Reload, TlsPolicyChangeDuringTicketRotation) {
  CORING5_REQUIRE_RING();
  auto pems = [] {
    auto control = start_tls_preparation(2, 4);
    EXPECT_TRUE(control);
    return control ? std::array{make_test_pem(1), make_test_pem(2)}
                   : std::array<TestPem, 2>{};
  }();
  ASSERT_TRUE(pems[0] && pems[1]);
  const auto config = [](std::string_view pem) {
    return std::string{R"(
[runtime]
workers = 2
buffer_count = 16
tls_sessions_per_worker = 4
drain_timeout_ms = 100
[[listener]]
name = "web"
address = "127.0.0.1:0"
protocol = "http1"
max_connections = 8
route = "site"
tls = "edge"
[[route_set]]
name = "site"
[[route_set.vhost]]
default = true
location = [{path="/", action="respond", body="serving"}]
[[certificate_set]]
name = "edge"
)"} + std::format("cert_file = \"{}\"\nkey_file = \"{}\"\n", pem, pem);
  };
  const auto path = [](const TestPem &pem) {
    return "/proc/self/fd/" + std::to_string(fileno(pem.get()));
  };
  Stack stack;
  ASSERT_EQ(stack.start(config(path(pems[0]))), "");
  const auto before = stack.config->current();
  const auto endpoint = before->listeners.front().endpoint;
  const auto replacement_config = config(path(pems[1]));
  // The admin thread can attach with no OpenSSL error state. Run the rejected
  // reload on a fresh thread while every control-arena free block is held.
  std::thread cold_reload([&] {
    auto control = OpenSslControlScope::acquire();
    ASSERT_TRUE(control);
    const auto capacity = [&] {
      ControlArenaPressure pressure;
      return pressure.bytes();
    }();
    ASSERT_GT(capacity, 0U);
    {
      ControlArenaPressure pressure;
      ASSERT_EQ(pressure.bytes(), capacity);
      EXPECT_EQ(
          stack.reload(replacement_config),
          "certificate_set 'edge' default: OpenSSL control arena exhausted");
      EXPECT_EQ(stack.config->current(), before);
    }
    ControlArenaPressure recovered;
    EXPECT_EQ(recovered.bytes(), capacity);
  });
  cold_reload.join();
  ASSERT_FALSE(::testing::Test::HasFatalFailure());
  EXPECT_EQ(stack.port(), endpoint.port());
  auto control = OpenSslControlScope::acquire();
  ASSERT_TRUE(control);
  const std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context{
      SSL_CTX_new(TLS_client_method()), SSL_CTX_free};
  ASSERT_TRUE(context);
  SSL_CTX_set_session_cache_mode(context.get(), SSL_SESS_CACHE_CLIENT);

  const auto request = [](SSL *ssl) {
    constexpr std::string_view bytes =
        "GET / HTTP/1.1\r\nHost: localhost\r\n\r\n";
    ASSERT_EQ(SSL_write(ssl, bytes.data(), bytes.size()), bytes.size());
    std::array<char, 256> response{};
    std::size_t size = 0;
    std::string_view received;
    do {
      ASSERT_LT(size, response.size());
      int n;
      do {
        n = SSL_read(ssl, response.data() + size, response.size() - size);
      } while (n < 0 && errno == EINTR &&
               SSL_get_error(ssl, n) == SSL_ERROR_WANT_READ);
      ASSERT_GT(n, 0);
      size += n;
      received = {response.data(), size};
    } while (!received.ends_with("\r\n\r\nserving"));
    EXPECT_TRUE(received.starts_with("HTTP/1.1 200"));
  };
  FdOwner kept_fd;
  auto close_client = [](SSL *ssl) {
    SSL_set_shutdown(ssl, SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
    SSL_free(ssl);
  };
  std::unique_ptr<SSL, decltype(close_client)> kept_ssl{nullptr, close_client};
  using Session = std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)>;
  const auto connect = [&](SSL_SESSION *session, bool reused, long serial,
                           Session *issued, bool keep_open = false) {
    FdOwner fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    ASSERT_TRUE(fd.valid());
    const timeval timeout{.tv_sec = 1, .tv_usec = 0};
    ASSERT_EQ(::setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout,
                           sizeof(timeout)),
              0);
    ASSERT_EQ(::connect(fd.get(), endpoint.sa(), endpoint.len), 0);
    std::unique_ptr<SSL, decltype(close_client)> ssl{SSL_new(context.get()),
                                                     close_client};
    ASSERT_TRUE(ssl);
    ASSERT_EQ(SSL_set_fd(ssl.get(), fd.get()), 1);
    if (session) {
      Session offer{SSL_SESSION_dup(session), SSL_SESSION_free};
      ASSERT_TRUE(offer);
      ASSERT_EQ(SSL_set_session(ssl.get(), offer.get()), 1);
    }
    ASSERT_EQ(connect_tls(ssl.get()), 1);
    EXPECT_EQ(SSL_session_reused(ssl.get()), reused);
    const auto *peer = SSL_get0_peer_certificate(ssl.get());
    ASSERT_NE(peer, nullptr);
    EXPECT_EQ(ASN1_INTEGER_get(X509_get0_serialNumber(peer)), serial);
    ASSERT_NO_FATAL_FAILURE(request(ssl.get()));
    if (issued) {
      issued->reset(SSL_get1_session(ssl.get()));
      ASSERT_TRUE(*issued);
      EXPECT_EQ(SSL_SESSION_has_ticket(issued->get()), 1);
    }
    if (keep_open) {
      kept_fd = std::move(fd);
      kept_ssl = std::move(ssl);
    }
  };

  Session first{nullptr, SSL_SESSION_free};
  ASSERT_NO_FATAL_FAILURE(connect(nullptr, false, 1, &first, true));
  EXPECT_FALSE(
      stack.reload(config("/nonexistent/coring-ticket-test.pem")).empty());
  ASSERT_NO_FATAL_FAILURE(connect(first.get(), true, 1, nullptr));

  fail_listen_after = 1;
  const auto listener_failure = stack.reload(
      replacement_config + listener_block("independent", "127.0.0.2:0") +
      "protocol = \"http1\"\n");
  fail_listen_after = -1;
  EXPECT_NE(listener_failure.find("listen failed"), std::string::npos);
  EXPECT_EQ(stack.config->current(), before);
  ASSERT_NO_FATAL_FAILURE(connect(first.get(), true, 1, nullptr));
  const auto rollback_deadline = Clock::now() + 1s;
  while ((stack.workers.mailbox(0).reload() ||
          stack.workers.mailbox(1).reload()) &&
         Clock::now() < rollback_deadline) {
    stack.config->reap_reload();
    std::this_thread::yield();
  }
  stack.config->reap_reload();

  // On a warmed thread the allocation actually reaches the libcrypto error
  // reporter, during both reload and ticket rotation.
  std::size_t warm_capacity = 0;
  {
    ControlArenaPressure pressure;
    warm_capacity = pressure.bytes();
    ASSERT_GT(warm_capacity, 0U);
    EXPECT_EQ(
        stack.reload(replacement_config),
        "certificate_set 'edge' default: OpenSSL control arena exhausted");
    EXPECT_EQ(stack.config->current(), before);
    auto failed = stack.config->rotate_tickets(Clock::now() + 1h);
    ASSERT_FALSE(failed);
    EXPECT_EQ(failed.error(),
              "TLS ticket keys: OpenSSL control arena exhausted");
  }
  {
    ControlArenaPressure recovered;
    EXPECT_EQ(recovered.bytes(), warm_capacity);
  }
  ASSERT_NO_FATAL_FAILURE(request(kept_ssl.get()));
  ASSERT_NO_FATAL_FAILURE(connect(nullptr, false, 1, nullptr));
  ASSERT_NO_FATAL_FAILURE(connect(first.get(), true, 1, nullptr));

  // Post the next ticket ring without waiting for its ack, then apply the
  // certificate change while the original key is still in the overlap.
  auto rotation = stack.config->rotate_tickets(Clock::now() + 1h);
  ASSERT_TRUE(rotation);
  ASSERT_TRUE(*rotation);
  EXPECT_EQ(stack.config->current(), before);
  ASSERT_EQ(stack.reload(replacement_config), "");
  EXPECT_EQ(stack.config->current()->generation, before->generation + 1);
  EXPECT_EQ(stack.config->current()->listeners.front().id,
            before->listeners.front().id);
  ASSERT_EQ(stack.port(), endpoint.port());
  Session replacement{nullptr, SSL_SESSION_free};
  ASSERT_NO_FATAL_FAILURE(connect(first.get(), false, 2, &replacement));
  ASSERT_NO_FATAL_FAILURE(connect(replacement.get(), true, 2, nullptr));
  EXPECT_EQ(stack.sum(&WorkerMetrics::stale_events), 0U);
}

TEST(M504Reload, ShutdownWithDelayedRealTlsWithdrawal) {
  CORING5_REQUIRE_RING();
  auto pem = [] {
    auto control = start_tls_preparation(2, 4);
    return control ? make_test_pem(1) : TestPem{};
  }();
  ASSERT_TRUE(pem);
  const auto path = std::format("/proc/self/fd/{}", fileno(pem.get()));
  const auto initial = std::string{R"(
[runtime]
workers = 2
buffer_count = 16
tick_ms = 10
drain_timeout_ms = 100
reload_ack_timeout_ms = 100
tls_sessions_per_worker = 4
[runtime.pools]
http1 = 8
[[listener]]
name = "web"
address = "127.0.0.1:0"
protocol = "http1"
tls = "edge"
max_connections = 2
[[certificate_set]]
name = "edge"
)"} + std::format("cert_file = \"{}\"\nkey_file = \"{}\"\n", path, path);
  Stack stack;
  ASSERT_EQ(stack.start(initial), "");
  const auto before = stack.config->current()->generation;
  auto parsed = parse_config(initial + listener_block("other", "127.0.0.1:0") +
                             "protocol = \"http1\"\nmax_connections = 2\n");
  ASSERT_TRUE(parsed) << parsed.error();
  ReleaseGates gates;
  freeze_worker_on_listen = true;
  const auto result = stack.config->apply(std::move(*parsed));
  ASSERT_TRUE(result) << result.error();
  ASSERT_TRUE(worker_frozen.load());
  EXPECT_FALSE(result->workers_acked);

  auto attempt = stack.workers.mailbox(0).reload();
  ASSERT_TRUE(attempt);
  unsigned lagging = 0;
  {
    std::lock_guard lock(attempt->mutex);
    ASSERT_TRUE(attempt->withdraw_tickets);
    ASSERT_NE(attempt->workers[0].withdrawn, attempt->workers[1].withdrawn);
    lagging = attempt->workers[0].withdrawn ? 1 : 0;
    EXPECT_EQ(attempt->workers[0].state, ReloadState::Ready);
    EXPECT_EQ(attempt->workers[1].state, ReloadState::Ready);
  }
  const auto published = stack.config->current();
  EXPECT_EQ(published->generation, before + 1);
  EXPECT_EQ(stack.config->publication_status().second,
            InstallationStatus::Pending);
  // Stop the lagging worker before it consumes Commit. Its withdrawal
  // releases the healthy worker from the barrier without an Applied ACK.
  stack.workers.mailbox(lagging).post(Shutdown{0ms});
  ReleaseGates::thaw();
  const auto deadline = Clock::now() + 1s;
  while (stack.config->publication_status().second ==
             InstallationStatus::Pending &&
         Clock::now() < deadline) {
    std::this_thread::sleep_for(1ms);
  }
  {
    std::lock_guard lock(attempt->mutex);
    EXPECT_TRUE(attempt->workers[lagging].withdrawn);
    EXPECT_EQ(attempt->workers[lagging].state, ReloadState::Stopped);
    EXPECT_EQ(attempt->workers[1 - lagging].state, ReloadState::Applied);
  }
  attempt.reset();
  // Exercise cleanup by the real join path, independent of maintenance.
  stack.workers.shutdown(0ms);
  EXPECT_TRUE(stack.config->limits().contains("effective_cpus=unavailable"));
  EXPECT_EQ(stack.config->publication_status(),
            (std::pair{published, InstallationStatus::Incomplete}));
}

namespace {

bool read_tls_prefix_before(SSL *ssl, int fd, std::span<char> prefix,
                            const TimePoint deadline) {
  while (!prefix.empty() && Clock::now() < deadline) {
    ERR_clear_error();
    errno = 0;
    const int n = SSL_read(ssl, prefix.data(), static_cast<int>(prefix.size()));
    if (n > 0) {
      if (Clock::now() >= deadline) {
        return false;
      }
      prefix = prefix.subspan(static_cast<std::size_t>(n));
      continue;
    }

    const int read_errno = errno;
    const int error = SSL_get_error(ssl, n);
    if (error == SSL_ERROR_SYSCALL && read_errno == EINTR) {
      continue;
    }
    if (error != SSL_ERROR_WANT_READ && error != SSL_ERROR_WANT_WRITE) {
      return false;
    }
    if (read_errno == EINTR) {
      continue;
    }

    const short events = error == SSL_ERROR_WANT_READ ? POLLIN : POLLOUT;
    pollfd ready{fd, events, 0};
    while (true) {
      const auto remaining = deadline - Clock::now();
      if (remaining <= Clock::duration::zero()) {
        return false;
      }
      const auto seconds =
          std::chrono::duration_cast<std::chrono::seconds>(remaining);
      const auto nanos = std::chrono::duration_cast<std::chrono::nanoseconds>(
          remaining - seconds);
      const timespec timeout{seconds.count(), nanos.count()};
      const int status = ::ppoll(&ready, 1, &timeout, nullptr);
      if (status > 0 && !(ready.revents & POLLNVAL)) {
        break;
      }
      if (status >= 0 || errno != EINTR) {
        return false;
      }
    }
  }
  return prefix.empty();
}

} // namespace

TEST(M514Reload, CertificateRotationRetainsFourSessionGenerations) {
  CORING5_REQUIRE_RING();
  auto pems = [] {
    auto preparation = start_tls_preparation(1, 8);
    EXPECT_TRUE(preparation);
    return preparation ? std::array{make_test_pem(1), make_test_pem(2)}
                       : std::array<TestPem, 2>{};
  }();
  ASSERT_TRUE(pems[0] && pems[1]);
  const auto config = [&](std::size_t pem, unsigned body) {
    const auto path =
        "/proc/self/fd/" + std::to_string(fileno(pems[pem].get()));
    return std::string{R"(
[runtime]
buffer_count = 16
tls_sessions_per_worker = 8
drain_timeout_ms = 100
[[listener]]
name = "web"
address = "127.0.0.1:0"
protocol = "http1"
max_connections = 8
route = "site"
tls = "edge"
[[route_set]]
name = "site"
[[route_set.vhost]]
default = true
)"} + std::format(R"(location = [{{path="/", action="respond", body="{}"}}]
[[certificate_set]]
name = "edge"
cert_file = "{}"
key_file = "{}"
)",
                  body, path, path);
  };
  Stack stack;
  ASSERT_EQ(stack.start(config(0, 1)), "");
  auto control = OpenSslControlScope::acquire();
  ASSERT_TRUE(control);
  using Context = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
  const std::array contexts{
      Context{SSL_CTX_new(TLS_client_method()), SSL_CTX_free},
      Context{SSL_CTX_new(TLS_client_method()), SSL_CTX_free}};
  for (std::size_t i = 0; i < contexts.size(); ++i) {
    ASSERT_TRUE(contexts[i]);
    std::rewind(pems[i].get());
    const std::unique_ptr<X509, decltype(&X509_free)> trusted{
        PEM_read_X509(pems[i].get(), nullptr, nullptr, nullptr), X509_free};
    ASSERT_TRUE(trusted);
    ASSERT_EQ(X509_STORE_add_cert(SSL_CTX_get_cert_store(contexts[i].get()),
                                  trusted.get()),
              1);
    SSL_CTX_set_verify(contexts[i].get(), SSL_VERIFY_PEER, nullptr);
  }
  struct Peer {
    FdOwner socket;
    std::unique_ptr<SSL, decltype(&SSL_free)> ssl{nullptr, SSL_free};
  };
  const auto endpoint = stack.config->current()->listeners.front().endpoint;
  const auto connect = [&](Peer &peer, long serial, bool trusted = true) {
    peer.socket.reset(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    ASSERT_TRUE(peer.socket);
    const timeval timeout{.tv_sec = 2, .tv_usec = 0};
    ASSERT_EQ(::setsockopt(peer.socket.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout,
                           sizeof(timeout)),
              0);
    ASSERT_EQ(::setsockopt(peer.socket.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout,
                           sizeof(timeout)),
              0);
    ASSERT_EQ(::connect(peer.socket.get(), endpoint.sa(), endpoint.len), 0);
    peer.ssl.reset(
        SSL_new(contexts[static_cast<std::size_t>(serial - 1)].get()));
    ASSERT_TRUE(peer.ssl);
    ASSERT_EQ(SSL_set_fd(peer.ssl.get(), peer.socket.get()), 1);
    if (!trusted) {
      EXPECT_NE(connect_tls(peer.ssl.get()), 1);
      EXPECT_NE(SSL_get_verify_result(peer.ssl.get()), X509_V_OK);
      ERR_clear_error();
      return;
    }
    ASSERT_EQ(connect_tls(peer.ssl.get()), 1);
    EXPECT_EQ(SSL_get_verify_result(peer.ssl.get()), X509_V_OK);
    const auto *cert = SSL_get0_peer_certificate(peer.ssl.get());
    ASSERT_NE(cert, nullptr);
    EXPECT_EQ(ASN1_INTEGER_get(X509_get0_serialNumber(cert)), serial);
  };
  const auto request = [](Peer &peer, unsigned body) {
    constexpr std::string_view get = "GET / HTTP/1.1\r\nHost: site\r\n\r\n";
    ASSERT_EQ(SSL_write(peer.ssl.get(), get.data(), get.size()), get.size());
    const auto reply =
        std::format("HTTP/1.1 200 OK\r\nContent-Length: 1\r\n\r\n{}", body);
    const int flags = ::fcntl(peer.socket.get(), F_GETFL);
    ASSERT_GE(flags, 0);
    ASSERT_EQ(::fcntl(peer.socket.get(), F_SETFL, flags | O_NONBLOCK), 0);
    std::array<char, 128> buffer{};
    ASSERT_TRUE(read_tls_prefix_before(peer.ssl.get(), peer.socket.get(),
                                       std::span(buffer).first(reply.size()),
                                       Clock::now() + 2s));
    ASSERT_EQ(::fcntl(peer.socket.get(), F_SETFL, flags), 0);
    EXPECT_EQ(std::string_view(buffer.data(), reply.size()), reply);
  };
  std::array<Peer, ConfigGenerations::kCapacity> peers;
  for (std::size_t i = 0; i < peers.size(); ++i) {
    if (i != 0) {
      ASSERT_EQ(stack.reload(config(i % 2, static_cast<unsigned>(i + 1))), "");
    }
    ASSERT_NO_FATAL_FAILURE(connect(peers[i], static_cast<long>(i % 2 + 1)));
    ASSERT_NO_FATAL_FAILURE(request(peers[i], static_cast<unsigned>(i + 1)));
  }
  auto rejected = stack.reload(config(0, 5));
  EXPECT_TRUE(rejected.starts_with("generation retention exhausted"))
      << rejected;
  EXPECT_EQ(stack.config->current()->generation, 4U);
  EXPECT_TRUE(
      stack.config->limits().contains("active=4 occupied=4 capacity=4"));
  EXPECT_TRUE(
      stack.config->limits().contains("tls_catalogues=sampled retained=4"));
  ASSERT_NO_FATAL_FAILURE(request(peers[0], 4));

  // Close the second oldest session while leaving the oldest one established.
  peers[1] = Peer{};
  const auto deadline = Clock::now() + 2s;
  for (;;) {
    stack.config->reap_reload();
    if (stack.config->limits().contains("active=4 occupied=3 capacity=4")) {
      break;
    }
    ASSERT_LT(Clock::now(), deadline);
    std::this_thread::yield();
  }
  ASSERT_EQ(stack.reload(config(0, 5)), "");
  ASSERT_NO_FATAL_FAILURE(request(peers[0], 5));
  {
    Peer revoked;
    ASSERT_NO_FATAL_FAILURE(connect(revoked, 2, false));
  }
  Peer fresh;
  ASSERT_NO_FATAL_FAILURE(connect(fresh, 1));
  ASSERT_NO_FATAL_FAILURE(request(fresh, 5));
  stack.workers.shutdown(0ms);
  const auto limits = stack.config->limits();
  EXPECT_TRUE(limits.contains(
      "generation_retention=closed administrative_generation="));
  EXPECT_TRUE(limits.contains("tls_catalogues=sampled retained=0"));
  EXPECT_EQ(stack.sum(&WorkerMetrics::stale_events), 0U);
}

TEST(M503TlsReal, ForcedShutdownWithEstablishedHttp1Tls) {
  CORING5_REQUIRE_RING();
  auto pem = [] {
    auto preparation = start_tls_preparation(1, 2);
    EXPECT_TRUE(preparation);
    return preparation ? make_test_pem() : TestPem{};
  }();
  ASSERT_TRUE(pem);
  const auto pem_path = "/proc/self/fd/" + std::to_string(fileno(pem.get()));
  const std::string config = R"(
[runtime]
buffer_count = 16
tls_sessions_per_worker = 2
[[listener]]
name = "web"
address = "127.0.0.1:0"
protocol = "http1"
max_connections = 8
route = "site"
tls = "edge"
[[route_set]]
name = "site"
[[route_set.vhost]]
default = true
location = [{path="/", action="respond", body="serving"}]
[[certificate_set]]
name = "edge"
)" + std::format("cert_file = \"{}\"\nkey_file = \"{}\"\n", pem_path, pem_path);
  Stack stack;
  ASSERT_EQ(stack.start(config), "");
  auto control = OpenSslControlScope::acquire();
  ASSERT_TRUE(control);
  FdOwner fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(fd.valid());
  const timeval timeout{.tv_sec = 2, .tv_usec = 0};
  ASSERT_EQ(::setsockopt(fd.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout,
                         sizeof(timeout)),
            0);
  const auto &endpoint = stack.config->current()->listeners.front().endpoint;
  ASSERT_EQ(::connect(fd.get(), endpoint.sa(), endpoint.len), 0);
  const std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> context{
      SSL_CTX_new(TLS_client_method()), SSL_CTX_free};
  ASSERT_TRUE(context);
  const std::unique_ptr<SSL, decltype(&SSL_free)> ssl{SSL_new(context.get()),
                                                      SSL_free};
  ASSERT_TRUE(ssl);
  ASSERT_EQ(SSL_set_fd(ssl.get(), fd.get()), 1);
  ASSERT_EQ(connect_tls(ssl.get()), 1);
  constexpr std::string_view pipeline =
      "GET / HTTP/1.1\r\nHost: localhost\r\n\r\nGET / HTTP/1.1\r\n";
  ASSERT_EQ(SSL_write(ssl.get(), pipeline.data(), pipeline.size()),
            static_cast<int>(pipeline.size()));
  const int flags = ::fcntl(fd.get(), F_GETFL);
  ASSERT_GE(flags, 0);
  ASSERT_EQ(::fcntl(fd.get(), F_SETFL, flags | O_NONBLOCK), 0);
  constexpr std::string_view expected = "HTTP/1.1 200";
  std::array<char, expected.size()> response{};
  const auto read_deadline = Clock::now() + 2s;
  ASSERT_TRUE(
      read_tls_prefix_before(ssl.get(), fd.get(), response, read_deadline));
  EXPECT_EQ(std::string_view(response.data(), response.size()), expected);
  stack.workers.shutdown(0ms);
  EXPECT_EQ(stack.sum(&WorkerMetrics::conns_live), 0U);
  EXPECT_EQ(stack.sum(&WorkerMetrics::buffers_free), 16U);
  EXPECT_EQ(stack.sum(&WorkerMetrics::stale_events), 0U);
  EXPECT_FALSE(Client(stack.port()).connected());
}

TEST(M509Limits, TwoListenersShareOneProtocolCapacity) {
  CORING5_REQUIRE_RING();
  const auto config = [](uint32_t second) {
    return std::format(R"(
[runtime]
max_connections_per_worker=4
[[listener]]
name="a"
address="127.0.0.1:0"
max_connections=1
[[listener]]
name="b"
address="127.0.0.1:0"
max_connections={}
)",
                       second);
  };
  Stack stack;
  ASSERT_EQ(stack.start(config(1)), "");
  ASSERT_NE(stack.port(0), stack.port(1));
  auto a1 = std::make_unique<Client>(stack.port(0));
  Client a2(stack.port(0));
  for (Client *c : {a1.get(), &a2}) {
    ASSERT_TRUE(c->connected());
    ASSERT_TRUE(c->send_all("held"));
    ASSERT_EQ(c->recv_n(4), "held");
  }
  Client b(stack.port(1));
  ASSERT_TRUE(b.connected());
  EXPECT_TRUE(b.wait_eof());

  const auto active = stack.config->current();
  const auto candidate = stack.reload(config(2));
  EXPECT_TRUE(candidate.contains("pool capacity is 2")) << candidate;
  EXPECT_EQ(stack.config->current(), active);
  ASSERT_TRUE(a2.send_all("still here"));
  ASSERT_EQ(a2.recv_n(10), "still here");
  const auto observation = stack.config->limits();
  EXPECT_TRUE(observation.contains("listener_sizing_contribution=2"));
  EXPECT_TRUE(observation.contains("echo_capacity=2"));
  a1.reset();
  const auto deadline = Clock::now() + 1s;
  while (stack.sum(&WorkerMetrics::conns_live) != 1 &&
         Clock::now() < deadline) {
    std::this_thread::yield();
  }
  ASSERT_EQ(stack.sum(&WorkerMetrics::conns_live), 1U);
  EXPECT_TRUE(echoes(stack.port(1)));
}

namespace Coring5 {
class ConfigIdentifierTest : public ::testing::Test {
protected:
  // Seed the last two values. Allocation, validation and publication still
  // use the actual control path, including the reserved-zero checks.
  static void seed(ConfigManager &manager, bool generation) {
    if (generation) {
      manager.next_generation_ = UINT64_MAX - 1;
    } else {
      manager.next_upstream_id_ = UINT32_MAX - 1;
      manager.next_listener_id_ = UINT32_MAX - 1;
    }
  }
};
} // namespace Coring5

TEST_F(ConfigIdentifierTest, LastIdsThenRejectNewNamesAndRetainService) {
  CORING5_REQUIRE_RING();
  Stack stack;
  ASSERT_EQ(stack.start(echo_config(1, 1)), "");
  Client held(stack.port());
  ASSERT_TRUE(held.connected());
  seed(*stack.config, false);
  const auto groups = [](unsigned n) {
    std::string text;
    for (unsigned j = 0; j < n; ++j) {
      text += std::format(
          "\n[[upstream]]\nname='g{}'\nbackends=['127.0.0.1:1']\n", j);
    }
    return text;
  };
  ASSERT_EQ(stack.reload(echo_config(1, 3) + groups(2)), "");
  const auto before = stack.config->current();
  for (unsigned j = 0; j < 2; ++j) {
    EXPECT_EQ(before->upstreams[j].id.value, UINT32_MAX - 1 + j);
    EXPECT_EQ(before->listeners[j + 1].id.value, UINT32_MAX - 1 + j);
  }
  EXPECT_TRUE(stack.reload(echo_config(1, 3) + groups(3))
                  .contains("UpstreamId exhausted"));
  EXPECT_EQ(stack.config->current(), before);
  EXPECT_TRUE(stack.reload(echo_config(1, 4) + groups(2))
                  .contains("ListenerId exhausted"));
  EXPECT_EQ(stack.config->current(), before);
  ASSERT_TRUE(held.send_all("held"));
  EXPECT_EQ(held.recv_n(4), "held");
  EXPECT_TRUE(echoes(stack.port(2)));
  EXPECT_EQ(stack.reload(echo_config(1, 3) + groups(2)), "");
}

TEST_F(ConfigIdentifierTest, GenerationCannotWrapToZero) {
  CORING5_REQUIRE_RING();
  Stack stack;
  const auto cfg = echo_config(1, 1);
  ASSERT_EQ(stack.start(cfg), "");
  seed(*stack.config, true);
  ASSERT_EQ(stack.reload(cfg), "");
  EXPECT_EQ(stack.config->current()->generation, UINT64_MAX - 1);
  ASSERT_EQ(stack.reload(cfg), "");
  const auto before = stack.config->current();
  ASSERT_EQ(before->generation, UINT64_MAX);
  EXPECT_TRUE(stack.reload(cfg).contains("generation exhausted"));
  EXPECT_EQ(stack.config->current(), before);
  EXPECT_EQ(stack.sum(&WorkerMetrics::config_generation), UINT64_MAX);
  EXPECT_TRUE(echoes(stack.port()));
}
