#include "coring5/tls/OpenSsl.hpp"
#include "support/TlsTestCertificate.hpp"

#include <array>
#include <csignal>
#include <cstring>
#include <format>
#include <gtest/gtest.h>
#include <openssl/ssl.h>
#include <optional>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

using namespace Coring5;
using namespace std::chrono_literals;

namespace {

using Session = std::unique_ptr<SSL_SESSION, decltype(&SSL_SESSION_free)>;

bool serve(int fd, const std::shared_ptr<const OpenSslCertificateSet> &certs,
           OpenSslTicketBinding binding) {
  OpenSslBackend backend;
  if (!backend.init(certs, 0, binding)) {
    return false;
  }
  std::array<std::byte, 32768> ingress{}, egress{}, wire{};
  std::array<std::byte, 16> staging{};
  TlsSession tls{backend, ingress, egress, staging};
  auto send_pending = [&] {
    const auto size = tls.take_ciphertext(wire);
    return size == 0 || ::send(fd, wire.data(), size, MSG_NOSIGNAL) ==
                            static_cast<ssize_t>(size);
  };
  for (unsigned i = 0; i < 16; ++i) {
    auto step = tls.handshake();
    if (!step || !send_pending()) {
      return false;
    }
    if (step->progress == TlsProgress::Complete) {
      constexpr std::array message{std::byte{'x'}};
      return tls.write_plaintext(message) == message.size() &&
             tls.flush_plaintext().has_value() && send_pending();
    }
    if (step->progress != TlsProgress::WantRead) {
      return false;
    }
    const auto n = ::recv(fd, wire.data(), wire.size(), 0);
    if (n <= 0 || tls.feed_ciphertext(
                      std::span{wire}.first(static_cast<std::size_t>(n))) !=
                      static_cast<std::size_t>(n)) {
      return false;
    }
  }
  return false;
}

class TlsTickets : public ::testing::Test {
protected:
  void SetUp() override {
    std::signal(SIGPIPE, SIG_IGN);
    constexpr std::size_t mib = 1024 * 1024;
    auto started = []() -> Result<OpenSslControlScope> {
      if (auto existing = OpenSslControlScope::acquire()) {
        return existing;
      }
      return OpenSslControlScope::start({16 * mib, 2 * mib, mib / 4, 2, 1});
    }();
    ASSERT_TRUE(started);
    control_.emplace(std::move(*started));

    const auto fallback_pem = Coring5::testing::make_test_pem(1);
    const auto named_pem = Coring5::testing::make_test_pem(2);
    ASSERT_TRUE(fallback_pem && named_pem);
    const auto load = [](const Coring5::testing::TestPem &pem) {
      const auto path = "/proc/self/fd/" + std::to_string(fileno(pem.get()));
      return OpenSslServerContext::load(path.c_str(), path.c_str());
    };
    auto fallback = load(fallback_pem);
    auto named = load(named_pem);
    ASSERT_TRUE(fallback && named);
    std::vector<OpenSslCertificateSet::NamedContext> names;
    names.push_back({"one.example", std::move(*named)});
    certs_ = std::make_shared<OpenSslCertificateSet>(std::move(*fallback),
                                                     std::move(names));
    client_.reset(SSL_CTX_new(TLS_client_method()));
    ASSERT_TRUE(client_);
    SSL_CTX_set_session_cache_mode(client_.get(), SSL_SESS_CACHE_CLIENT);
  }

  void connect(std::size_t worker, const OpenSslTicketKeys *keys, TimePoint now,
               const char *sni, ListenerId listener, SSL_SESSION *resume,
               bool reuse, Session *issued = nullptr,
               uint64_t accept_policy = 0) {
    SCOPED_TRACE(std::format(
        "worker={} minute={} sni={}", worker,
        std::chrono::duration_cast<std::chrono::minutes>(now.time_since_epoch())
            .count(),
        sni ? sni : "(none)"));
    int pair[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
    const timeval timeout{.tv_sec = 1, .tv_usec = 0};
    for (const int fd : pair) {
      EXPECT_EQ(
          ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)),
          0);
      EXPECT_EQ(
          ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)),
          0);
    }
    OpenSslTicketState view{keys, now};
    const auto policy =
        accept_policy ? accept_policy : (keys ? keys->policy() : 0);
    bool served = false;
    std::jthread server([&] {
      if (start_openssl_worker(worker)) {
        served = serve(pair[1], certs_, {&view, listener, policy});
        EXPECT_TRUE(stop_openssl_worker());
      }
      ::close(pair[1]);
    });
    auto client = std::unique_ptr<SSL, decltype(&SSL_free)>{
        SSL_new(client_.get()), SSL_free};
    EXPECT_TRUE(client);
    if (client) {
      EXPECT_EQ(SSL_set_fd(client.get(), pair[0]), 1);
      if (sni) {
        EXPECT_EQ(SSL_set_tlsext_host_name(client.get(), sni), 1);
      }
      if (resume) {
        // OpenSSL can mutate a consumed client session. Model independent
        // attempts to resume with copies of the same wire ticket.
        Session offer{SSL_SESSION_dup(resume), SSL_SESSION_free};
        EXPECT_TRUE(offer);
        EXPECT_EQ(SSL_set_session(client.get(), offer.get()), 1);
      }
      const int handshake = SSL_connect(client.get());
      EXPECT_EQ(handshake, 1) << SSL_get_error(client.get(), handshake);
      if (handshake == 1) {
        EXPECT_EQ(SSL_session_reused(client.get()), reuse);
        if (!reuse) {
          const auto *peer = SSL_get0_peer_certificate(client.get());
          EXPECT_NE(peer, nullptr);
          if (peer) {
            EXPECT_EQ(ASN1_INTEGER_get(X509_get0_serialNumber(peer)),
                      sni && std::string_view{sni} == "one.example" ? 2 : 1);
          }
        }
        char message = 0;
        EXPECT_EQ(SSL_read(client.get(), &message, 1), 1);
        EXPECT_EQ(message, 'x');
        if (issued) {
          issued->reset(SSL_get1_session(client.get()));
          EXPECT_TRUE(*issued);
          EXPECT_EQ(SSL_SESSION_has_ticket(issued->get()), 1);
          EXPECT_EQ(SSL_SESSION_get_max_early_data(issued->get()), 0U);
        }
        // Preserve the client's session as resumable without writing to the
        // socket after the peer sends its test byte and closes.
        SSL_set_shutdown(client.get(),
                         SSL_SENT_SHUTDOWN | SSL_RECEIVED_SHUTDOWN);
      }
    }
    ::close(pair[0]);
    server.join();
    EXPECT_TRUE(served);
  }

  std::optional<OpenSslControlScope> control_;
  std::shared_ptr<const OpenSslCertificateSet> certs_;
  std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)> client_{nullptr,
                                                            SSL_CTX_free};
};

TEST_F(TlsTickets, CrossWorkerRotationRenewsAndExpiresOnDelayedWorker) {
  const auto start = Clock::now();
  auto old = OpenSslTicketKeys::prepare(start, 1);
  ASSERT_TRUE(old);
  EXPECT_FALSE((*old)->rotation_due(start + 59min));
  EXPECT_TRUE((*old)->rotation_due(start + 1h));
  auto rotated = OpenSslTicketKeys::prepare(start + 1h, 1, old->get());
  ASSERT_TRUE(rotated);

  Session first{nullptr, SSL_SESSION_free};
  Session renewed{nullptr, SSL_SESSION_free};
  connect(0, old->get(), start + 30min, "one.example", {1}, nullptr, false,
          &first);
  ASSERT_TRUE(first);
  connect(1, old->get(), start + 45min, "ONE.example", {1}, first.get(), true);
  connect(1, rotated->get(), start + 65min, "one.example", {1}, first.get(),
          true, &renewed);
  ASSERT_TRUE(renewed);
  const unsigned char *first_wire = nullptr;
  const unsigned char *renewed_wire = nullptr;
  std::size_t first_size = 0;
  std::size_t renewed_size = 0;
  SSL_SESSION_get0_ticket(first.get(), &first_wire, &first_size);
  SSL_SESSION_get0_ticket(renewed.get(), &renewed_wire, &renewed_size);
  constexpr std::size_t key_name_bytes = 16;
  ASSERT_GT(first_size, key_name_bytes);
  ASSERT_GT(renewed_size, key_name_bytes);
  EXPECT_NE(std::memcmp(first_wire, renewed_wire, key_name_bytes), 0);
  // A delayed worker already knows the issuing key shared by both rings.
  connect(0, old->get(), start + 66min, "one.example", {1}, renewed.get(),
          true);
  // The ticket expires before the decrypt-only key retires.
  connect(1, rotated->get(), start + 90min, "one.example", {1}, first.get(),
          false);
  connect(0, old->get(), start + 2h, "one.example", {1}, first.get(), false);
  connect(1, rotated->get(), start + 2h, "one.example", {1}, renewed.get(),
          true);
  // When both of a delayed worker's key windows end, full TLS still works.
  connect(0, old->get(), start + 3h, "one.example", {1}, renewed.get(), false);
}

TEST_F(TlsTickets, InvalidTicketsAndDisallowedIdentitiesFallBack) {
  const auto start = Clock::now();
  auto old = OpenSslTicketKeys::prepare(start, 1);
  auto replacement = OpenSslTicketKeys::prepare(start + 1min, 2);
  ASSERT_TRUE(old && replacement);
  Session first{nullptr, SSL_SESSION_free};
  // Unmatched SNI uses the default certificate but has its own ticket scope.
  connect(0, old->get(), start, "other.example", {1}, nullptr, false, &first);
  ASSERT_TRUE(first);
  const auto now = start + 2min;
  connect(1, old->get(), now, "other.example", {2}, first.get(), false);
  connect(1, old->get(), now, "another.example", {1}, first.get(), false);
  connect(1, old->get(), now, "one.example", {1}, first.get(), false);
  connect(1, old->get(), now, nullptr, {1}, first.get(), false);
  connect(1, nullptr, now, "other.example", {1}, first.get(), false, nullptr,
          1);
  connect(1, replacement->get(), now, "other.example", {1}, first.get(), false,
          nullptr, 1); // accepted on the old policy before reload
  connect(1, replacement->get(), now, "other.example", {1}, first.get(), false);

  Session corrupt{SSL_SESSION_dup(first.get()), SSL_SESSION_free};
  ASSERT_TRUE(corrupt);
  const unsigned char *ticket = nullptr;
  std::size_t size = 0;
  SSL_SESSION_get0_ticket(corrupt.get(), &ticket, &size);
  ASSERT_GT(size, 32U);
  // Alter the owned copy's MAC so the client offers it with a fresh binder.
  const_cast<unsigned char *>(ticket)[size - 1] ^= 1;
  connect(1, old->get(), now, "other.example", {1}, corrupt.get(), false);
  connect(1, old->get(), now, "other.example", {1}, first.get(), true);
}

} // namespace
