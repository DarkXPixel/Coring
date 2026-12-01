#include "coring5/net/ListenSocket.hpp"
#include "support/TestServer.hpp"
#include "support/TlsTestCertificate.hpp"
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <format>
#include <future>
#include <openssl/ssl.h>
#include <ranges>
#include <thread>
#include <vector>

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

  EXPECT_NE(stack.reload(listener).find("unknown route set"), std::string::npos);
  EXPECT_EQ(stack.config->current(), current);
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
  std::array<char, 128> response{};
  const int n = SSL_read(ssl.get(), response.data(), response.size());
  ASSERT_GT(n, 0);
  EXPECT_TRUE(std::string_view(response.data(), n).starts_with("HTTP/1.1 200"));
  stack.workers.shutdown(0ms);
  EXPECT_EQ(stack.sum(&WorkerMetrics::conns_live), 0U);
  EXPECT_EQ(stack.sum(&WorkerMetrics::buffers_free), 16U);
  EXPECT_EQ(stack.sum(&WorkerMetrics::stale_events), 0U);
  EXPECT_FALSE(Client(stack.port()).connected());
}
