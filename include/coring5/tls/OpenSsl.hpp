#pragma once

#include "coring5/base/Types.hpp"
#include "coring5/tls/TlsSession.hpp"

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace Coring5 {

// Arena bounds include allocator metadata. The session quota limits a slot's
// live blocks within its worker arena, including realloc overlap.
// Zero worker fields reserve only the control arena for PEM preparation.
struct OpenSslLimits {
  std::size_t control_bytes;
  std::size_t worker_bytes;
  std::size_t session_bytes;
  std::size_t workers;
  std::size_t sessions_per_worker;
};

// Call once on the control thread before any other OpenSSL use.
// The hooks and control arena live through OpenSSL's process-exit cleanup. Failure
// after hook installation is a TLS startup failure and requires a restart.
// OpenSSL allocation requires the control arena or a bound worker arena.
[[nodiscard]] Result<> start_openssl(const OpenSslLimits &limits) noexcept;

// Serialized cold-path access when startup, admin reload and signal reload
// may run on different threads. Destroy on the acquiring thread. A nested
// acquisition borrows the outer scope's binding.
class OpenSslControlScope {
public:
  [[nodiscard]] static Result<OpenSslControlScope>
  start(const OpenSslLimits &limits) noexcept;
  [[nodiscard]] static Result<OpenSslControlScope> acquire() noexcept;
  OpenSslControlScope(OpenSslControlScope &&other) noexcept;
  OpenSslControlScope &operator=(OpenSslControlScope &&) = delete;
  ~OpenSslControlScope();

private:
  explicit OpenSslControlScope(bool attached) noexcept : attached_(attached) {}
  bool attached_;
};

#ifdef CORING5_M5_ARENA_AUDIT
void audit_openssl_providers(const char *stage) noexcept;
#endif

// Prepare and bind fixed-size backing storage on the issuing worker thread.
// Stop after its final backend has been destroyed. A false result value means
// live allocations remain after thread teardown and must pin the arena.
[[nodiscard]] Result<> start_openssl_worker(std::size_t worker) noexcept;
[[nodiscard]] Result<bool> stop_openssl_worker() noexcept;
// Retry collection of a detached arena on its worker or after the worker joins.
[[nodiscard]] bool reclaim_openssl_worker(std::size_t worker) noexcept;

// Control-arena storage. Publish a read-only view and destroy it on control
// after all workers have dropped it. Windows are based on the steady clock.
class OpenSslTicketKeys {
public:
  struct Reap {
    void operator()(OpenSslTicketKeys *keys) const noexcept;
  };
  using Owner = std::unique_ptr<OpenSslTicketKeys, Reap>;
  static constexpr auto kLifetime = std::chrono::hours{1};

  // Supply the current ring only once its staged issuing key is active.
  [[nodiscard]] static Result<Owner>
  prepare(TimePoint now, uint64_t policy,
          const OpenSslTicketKeys *previous = nullptr) noexcept;
  [[nodiscard]] bool rotation_due(TimePoint now) const noexcept;
  [[nodiscard]] uint64_t policy() const noexcept { return policy_; }

private:
  friend class OpenSslBackend;
  OpenSslTicketKeys() = default;
  OpenSslTicketKeys(const OpenSslTicketKeys &) = delete;
  OpenSslTicketKeys &operator=(const OpenSslTicketKeys &) = delete;

  struct Key {
    std::array<unsigned char, 16> name;
    std::array<unsigned char, 32> cipher;
    std::array<unsigned char, 32> mac;
    TimePoint starts;
  };

  uint64_t policy_;
  std::array<Key, 3> keys_;
  std::size_t size_;
};

// Worker-local view shared by its TLS slots. Each slot remembers the policy
// at accept, so a delayed handshake cannot issue under a different policy.
struct OpenSslTicketState {
  const OpenSslTicketKeys *keys{nullptr};
  TimePoint now{};
};

struct OpenSslTicketBinding {
  const OpenSslTicketState *state{nullptr};
  ListenerId listener{};
  uint64_t policy{0};
};

// One immutable server context prepared and retired on the control thread.
// Keep it alive through the last session using it. The certificate chain and
// unencrypted key are PEM files. Listener selection belongs to the caller.
class OpenSslServerContext {
public:
  [[nodiscard]] static Result<OpenSslServerContext>
  load(const char *chain_path, const char *key_path) noexcept;

  OpenSslServerContext(OpenSslServerContext &&other) noexcept;
  OpenSslServerContext &operator=(OpenSslServerContext &&) = delete;
  ~OpenSslServerContext();

private:
  friend class OpenSslBackend;
  friend class OpenSslCertificateSet;
  struct State;
  explicit OpenSslServerContext(State *state) noexcept : state_(state) {}

  State *state_;
};

// One immutable set in a certificate generation. The caller supplies freshly
// loaded contexts and unique exact DNS names. A stable address is required by
// the SNI callback. Keep a control-owned reference through the final use.
class OpenSslCertificateSet {
public:
  struct NamedContext {
    std::string name;
    OpenSslServerContext context;
  };

  OpenSslCertificateSet(OpenSslServerContext fallback,
                        std::vector<NamedContext> sni) noexcept;
  OpenSslCertificateSet(const OpenSslCertificateSet &) = delete;
  OpenSslCertificateSet &operator=(const OpenSslCertificateSet &) = delete;

private:
  friend class OpenSslBackend;

  const OpenSslServerContext fallback_;
  const std::vector<NamedContext> sni_;
};

// One backend per startup-reserved slot. Initialize and drive it on the
// owning worker, and destroy it after the TlsSession and its I/O are done.
class OpenSslBackend final : public TlsBackend {
public:
  OpenSslBackend() = default;
  OpenSslBackend(const OpenSslBackend &) = delete;
  OpenSslBackend &operator=(const OpenSslBackend &) = delete;
  ~OpenSslBackend() override;

  [[nodiscard]] Result<> init(const OpenSslServerContext &context,
                              std::size_t slot) noexcept;
  // Pins the certificate set from SSL_new through SSL_free, including SNI
  // callbacks that run after a reload. Copying this pin allocates no storage.
  [[nodiscard]] Result<>
  init(std::shared_ptr<const OpenSslCertificateSet> certificates,
       std::size_t slot, OpenSslTicketBinding tickets = {}) noexcept;

  [[nodiscard]] Result<TlsStep> handshake(TlsBioBuffers &bio) noexcept override;
  [[nodiscard]] Result<TlsStep>
  read(TlsBioBuffers &bio, std::span<std::byte> out) noexcept override;
  [[nodiscard]] Result<TlsStep>
  write(TlsBioBuffers &bio, std::span<const std::byte> in) noexcept override;
  [[nodiscard]] Result<TlsStep> shutdown(TlsBioBuffers &bio) noexcept override;
  [[nodiscard]] std::string_view alpn() const noexcept override;
  [[nodiscard]] std::string_view sni() const noexcept override;

private:
  friend class OpenSslCertificateSet;
  friend class OpenSslServerContext;
  template <class Operation>
  Result<TlsStep> drive(TlsBioBuffers &bio, Operation operation,
                        bool shutdown = false) noexcept;

  struct State;
  State *state_{nullptr};
};

} // namespace Coring5
