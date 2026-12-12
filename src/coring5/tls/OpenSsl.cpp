#include "coring5/tls/OpenSsl.hpp"

#include "OpenSslAllocator.hpp"

#include <openssl/bio.h>
#include <openssl/core_names.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>
#include <memory>
#include <utility>

#ifdef CORING5_M5_ARENA_AUDIT
#include <openssl/params.h>
#include <openssl/provider.h>

#include <cstdio>
#endif

namespace Coring5 {
namespace {

using ContextPtr = std::unique_ptr<SSL_CTX, decltype(&SSL_CTX_free)>;
using SslPtr = std::unique_ptr<SSL, decltype(&SSL_free)>;
using BioPtr = std::unique_ptr<BIO, decltype(&BIO_free)>;
using BioMethodPtr = std::unique_ptr<BIO_METHOD, decltype(&BIO_meth_free)>;
using SlotPtr = std::unique_ptr<OpenSslMemory::Slot,
                                decltype(&OpenSslMemory::release_slot)>;

// Installed on the control thread before any worker can create a BIO.
constinit BIO_METHOD *buffer_method = nullptr;

class OpenSslCall {
public:
  explicit OpenSslCall(OpenSslMemory::Slot *slot = nullptr) noexcept
      : scope_(slot) {
    ERR_clear_error();
  }
  ~OpenSslCall() { ERR_clear_error(); }

  [[nodiscard]] bool exhausted() const noexcept { return scope_.exhausted(); }
  [[nodiscard]] std::unexpected<Error> failure() const noexcept {
    return exhausted() ? unexpected_error(Errc::Overloaded, ENOMEM)
                       : unexpected_error(Errc::TlsFailure);
  }

private:
  OpenSslMemory::Scope scope_;
};

class BioBinding {
public:
  BioBinding(BIO *bio, TlsBioBuffers &buffers) noexcept : bio_(bio) {
    BIO_set_data(bio_, &buffers);
  }
  BioBinding(const BioBinding &) = delete;
  BioBinding &operator=(const BioBinding &) = delete;
  ~BioBinding() { BIO_set_data(bio_, nullptr); }

private:
  BIO *bio_;
};

int bio_read(BIO *bio, char *data, std::size_t size,
             std::size_t *read) noexcept {
  BIO_clear_retry_flags(bio);
  *read = 0;
  auto *buffers = static_cast<TlsBioBuffers *>(BIO_get_data(bio));
  if (buffers == nullptr || size == 0) {
    return 0;
  }
  *read =
      buffers->read_ciphertext(std::as_writable_bytes(std::span{data, size}));
  if (*read != 0) {
    return 1;
  }
  if (!buffers->input_eof()) {
    BIO_set_retry_read(bio);
    return -1;
  }
  return 0;
}

int bio_write(BIO *bio, const char *data, std::size_t size,
              std::size_t *written) noexcept {
  BIO_clear_retry_flags(bio);
  *written = 0;
  auto *buffers = static_cast<TlsBioBuffers *>(BIO_get_data(bio));
  if (buffers == nullptr || size == 0) {
    return 0;
  }
  *written = buffers->write_ciphertext(std::as_bytes(std::span{data, size}));
  if (*written != 0) {
    return 1;
  }
  BIO_set_retry_write(bio);
  return -1;
}

long bio_size(std::size_t size) noexcept {
  constexpr auto kMax =
      static_cast<std::size_t>(std::numeric_limits<long>::max());
  return static_cast<long>(std::min(size, kMax));
}

long bio_control(BIO *bio, int command, long, void *) noexcept {
  const auto *buffers = static_cast<const TlsBioBuffers *>(BIO_get_data(bio));
  switch (command) {
  case BIO_CTRL_FLUSH:
    return 1;
  case BIO_CTRL_EOF:
    return buffers != nullptr && buffers->input_eof();
  case BIO_CTRL_PENDING:
    return buffers != nullptr ? bio_size(buffers->pending_input()) : 0;
  case BIO_CTRL_WPENDING:
    return buffers != nullptr ? bio_size(buffers->pending_output()) : 0;
  default:
    return 0;
  }
}

int select_alpn(SSL *, const unsigned char **out, unsigned char *out_size,
                const unsigned char *in, unsigned int in_size,
                void *) noexcept {
  static constexpr unsigned char kHttp1[] = {8,   'h', 't', 't', 'p',
                                             '/', '1', '.', '1'};
  unsigned char *selected = nullptr;
  if (SSL_select_next_proto(&selected, out_size, kHttp1, sizeof(kHttp1), in,
                            in_size) != OPENSSL_NPN_NEGOTIATED) {
    return SSL_TLSEXT_ERR_ALERT_FATAL;
  }
  *out = selected;
  return SSL_TLSEXT_ERR_OK;
}

bool prepare_rng() noexcept {
  unsigned char seed_check = 0;
  return RAND_bytes(&seed_check, 1) == 1 &&
         RAND_priv_bytes(&seed_check, 1) == 1;
}

} // namespace

Result<> start_openssl(const OpenSslLimits &limits) noexcept {
  if (auto installed = OpenSslMemory::install(limits); !installed) {
    return installed;
  }
  const auto initialized = []() noexcept -> Result<> {
    if (auto errors = OpenSslMemory::prepare_control_errors(); !errors) {
      return errors;
    }
    OpenSslMemory::Scope scope;
    if (OPENSSL_init_ssl(OPENSSL_INIT_NO_LOAD_CONFIG, nullptr) != 1 ||
        scope.exhausted()) {
      return scope.exhausted() ? unexpected_error(Errc::Overloaded, ENOMEM)
                               : unexpected_error(Errc::TlsFailure);
    }
    OpenSslCall call;
    // Prepare the process-wide RNG state on the control thread first.
    // The fallback opens one entropy device at a time. Keep that FD
    // transient so reload can budget the concurrent stock-backend calls.
    RAND_keep_random_devices_open(0);
    if (!prepare_rng()) {
      return call.failure();
    }
    const int index = BIO_get_new_index();
    if (index < 0) {
      return call.failure();
    }
    BioMethodPtr method{BIO_meth_new(index | BIO_TYPE_SOURCE_SINK,
                                     "Coring5 bounded TLS queues"),
                        BIO_meth_free};
    if (!method || BIO_meth_set_read_ex(method.get(), bio_read) != 1 ||
        BIO_meth_set_write_ex(method.get(), bio_write) != 1 ||
        BIO_meth_set_ctrl(method.get(), bio_control) != 1 || call.exhausted()) {
      return call.failure();
    }
    buffer_method = method.release();
    return {};
  }();
  if (!initialized) {
    OpenSslMemory::detach_control();
  }
  return initialized;
}

Result<OpenSslControlScope>
OpenSslControlScope::start(const OpenSslLimits &limits) noexcept {
  if (auto started = start_openssl(limits); !started) {
    return std::unexpected(started.error());
  }
  return OpenSslControlScope{true};
}

Result<OpenSslControlScope> OpenSslControlScope::acquire() noexcept {
  if (OpenSslMemory::on_control_thread()) {
    return OpenSslControlScope{false};
  }
  if (auto attached = OpenSslMemory::attach_control(); !attached) {
    return std::unexpected(attached.error());
  }
  OpenSslControlScope scope{true};
  if (buffer_method == nullptr) {
    return unexpected_error(Errc::TlsFailure);
  }
  return scope;
}

OpenSslControlScope::OpenSslControlScope(OpenSslControlScope &&other) noexcept
    : attached_(std::exchange(other.attached_, false)) {}

OpenSslControlScope::~OpenSslControlScope() {
  if (attached_) {
    OpenSslMemory::detach_control();
  }
}

#ifdef CORING5_M5_ARENA_AUDIT
void audit_openssl_providers(const char *stage) noexcept {
  auto scope = OpenSslControlScope::acquire();
  if (!scope) {
    std::fprintf(stderr, "M5_PROVIDER_END %s 0\n", stage);
    return;
  }
  const int success = OSSL_PROVIDER_do_all(
      nullptr,
      [](OSSL_PROVIDER *provider, void *data) {
        const auto *label = *static_cast<const char **>(data);
        char *version = nullptr;
        auto params = std::to_array<OSSL_PARAM>(
            {OSSL_PARAM_construct_utf8_ptr(OSSL_PROV_PARAM_VERSION, &version,
                                           0),
             OSSL_PARAM_construct_end()});
        if (OSSL_PROVIDER_get_params(provider, params.data()) != 1 ||
            version == nullptr) {
          return 0;
        }
        std::fprintf(stderr, "M5_PROVIDER %s %s %s\n", label,
                     OSSL_PROVIDER_get0_name(provider), version);
        return 1;
      },
      &stage);
  std::fprintf(stderr, "M5_PROVIDER_END %s %d\n", stage, success);
}
#endif

Result<> start_openssl_worker(std::size_t worker) noexcept {
  if (buffer_method == nullptr) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (auto attached = OpenSslMemory::attach_worker(worker); !attached) {
    return attached;
  }
  // Charge initial error and RNG state to the worker arena before any session.
  const auto prepared = []() noexcept -> Result<> {
    OpenSslCall call;
    ERR_raise(ERR_LIB_SSL, ERR_R_INTERNAL_ERROR);
    ERR_clear_error();
    if (!prepare_rng() || call.exhausted()) {
      return call.failure();
    }
    return {};
  }();
  if (!prepared) {
    (void)OpenSslMemory::detach_worker();
  }
  return prepared;
}

Result<bool> stop_openssl_worker() noexcept {
  return OpenSslMemory::detach_worker();
}

bool reclaim_openssl_worker(std::size_t worker) noexcept {
  return OpenSslMemory::reclaim_worker(worker);
}

struct OpenSslServerContext::State {
  SSL_CTX *context;
};

OpenSslServerContext::OpenSslServerContext(
    OpenSslServerContext &&other) noexcept
    : state_(std::exchange(other.state_, nullptr)) {}

OpenSslServerContext::~OpenSslServerContext() {
  if (state_ != nullptr) {
    // Retirement only releases resources. Touching the error queue here
    // could start its lazy initialization on a cold, exhausted thread.
    SSL_CTX_free(state_->context);
    std::destroy_at(state_);
    OPENSSL_free(state_);
  }
}

Result<OpenSslTicketKeys::Owner>
OpenSslTicketKeys::prepare(TimePoint now, uint64_t policy,
                           const OpenSslTicketKeys *previous) noexcept {
  if (!OpenSslMemory::on_control_thread() || policy == 0 ||
      (previous &&
       (previous->policy() != policy || !previous->rotation_due(now)))) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (auto errors = OpenSslMemory::prepare_control_errors(); !errors) {
    return std::unexpected(errors.error());
  }
  OpenSslCall call;
  if (!previous) {
    // Resolve the ticket algorithms before workers can use this policy.
    const std::unique_ptr<EVP_CIPHER, decltype(&EVP_CIPHER_free)> cipher{
        EVP_CIPHER_fetch(nullptr, "AES-256-CBC", nullptr), EVP_CIPHER_free};
    const std::unique_ptr<EVP_MAC, decltype(&EVP_MAC_free)> mac{
        EVP_MAC_fetch(nullptr, "HMAC", nullptr), EVP_MAC_free};
    const std::unique_ptr<EVP_MD, decltype(&EVP_MD_free)> digest{
        EVP_MD_fetch(nullptr, "SHA256", nullptr), EVP_MD_free};
    if (!cipher || !mac || !digest || call.exhausted()) {
      return call.failure();
    }
  }
  auto *storage = static_cast<OpenSslTicketKeys *>(
      OPENSSL_malloc(sizeof(OpenSslTicketKeys)));
  if (!storage) {
    return call.failure();
  }
  Owner ring{::new (storage) OpenSslTicketKeys{}};
  ring->policy_ = policy;
  TimePoint next = now;
  if (previous) {
    for (std::size_t i = 0; i < previous->size_; ++i) {
      const auto &key = previous->keys_[i];
      if (key.starts <= now && now < key.starts + 2 * kLifetime) {
        ring->keys_[ring->size_++] = key;
        next = std::max(next, key.starts + kLifetime);
      }
    }
  }
  // Keep the upcoming issuing key in both publications across a normal
  // rotation. A worker delayed beyond those windows stops issuing tickets.
  while (ring->size_ < ring->keys_.size() && next <= now + kLifetime) {
    auto &key = ring->keys_[ring->size_++];
    key.starts = next;
    if (RAND_bytes_ex(nullptr, key.name.data(), key.name.size(), 0) != 1 ||
        RAND_priv_bytes_ex(nullptr, key.cipher.data(), key.cipher.size(), 0) !=
            1 ||
        RAND_priv_bytes_ex(nullptr, key.mac.data(), key.mac.size(), 0) != 1 ||
        call.exhausted()) {
      return call.failure();
    }
    next += kLifetime;
  }
  return ring;
}

bool OpenSslTicketKeys::rotation_due(TimePoint now) const noexcept {
  return now >= keys_[size_ - 1].starts;
}

void OpenSslTicketKeys::Reap::operator()(
    OpenSslTicketKeys *keys) const noexcept {
  std::destroy_at(keys);
  OPENSSL_clear_free(keys, sizeof(OpenSslTicketKeys));
}

struct OpenSslBackend::State {
  SSL *ssl;
  BIO *bio; // owned by ssl
  OpenSslMemory::Slot *slot;
  std::shared_ptr<const OpenSslCertificateSet> certificates{};
  OpenSslTicketBinding tickets{};
  // Authenticated ticket appdata binds the ticket to the actual offered name
  // (including unmatched names), the listener, and its monotonic issue time.
  static constexpr std::size_t kScopePrefix = sizeof(ListenerId::value);
  std::array<unsigned char, kScopePrefix + 253> scope{};
  std::size_t scope_size{0};
  bool named_context{false};

  [[nodiscard]] const OpenSslTicketKeys *ticket_keys() const noexcept {
    const auto *keys = tickets.state ? tickets.state->keys : nullptr;
    return keys && keys->policy_ == tickets.policy ? keys : nullptr;
  }

  [[nodiscard]] const OpenSslTicketKeys::Key *issuing_key() const noexcept {
    if (const auto *keys = ticket_keys()) {
      const auto now = tickets.state->now;
      for (std::size_t i = 0; i < keys->size_; ++i) {
        const auto &key = keys->keys_[i];
        if (key.starts <= now &&
            now < key.starts + OpenSslTicketKeys::kLifetime) {
          return &key;
        }
      }
    }
    return nullptr;
  }

  static State &get(SSL *ssl) noexcept {
    return *static_cast<State *>(SSL_get_app_data(ssl));
  }

  static int client_hello(SSL *ssl, int *alert, void *arg) noexcept {
    auto &state = get(ssl);
    const auto &set = *static_cast<const OpenSslCertificateSet *>(arg);
    std::string_view hostname;
    const unsigned char *extension = nullptr;
    std::size_t length = 0;
    if (SSL_client_hello_get0_ext(ssl, TLSEXT_TYPE_server_name, &extension,
                                  &length) == 1) {
      // RFC 6066: one HostName in a length-prefixed ServerNameList.
      const auto u16 = [](const unsigned char *p) -> std::size_t {
        return (static_cast<std::size_t>(p[0]) << 8) | p[1];
      };
      if (length < 6 || length - 5 > TLSEXT_MAXLEN_host_name ||
          u16(extension) != length - 2 ||
          extension[2] != TLSEXT_NAMETYPE_host_name ||
          u16(extension + 3) != length - 5 ||
          std::memchr(extension + 5, 0, length - 5)) {
        *alert = SSL_AD_DECODE_ERROR;
        return SSL_CLIENT_HELLO_ERROR;
      }
      hostname = {reinterpret_cast<const char *>(extension + 5), length - 5};
    }
    const auto lower = [](char c) {
      return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
    };
    const auto entry = std::ranges::find_if(set.sni_, [&](const auto &named) {
      return std::ranges::equal(hostname, named.name, {}, lower, lower);
    });
    state.named_context = entry != set.sni_.end();
    const auto &context = state.named_context ? entry->context : set.fallback_;
    if (!SSL_set_SSL_CTX(ssl, context.state_->context)) {
      *alert = SSL_AD_INTERNAL_ERROR;
      return SSL_CLIENT_HELLO_ERROR;
    }

    state.scope_size = 0;
    if (state.ticket_keys() &&
        hostname.size() <= state.scope.size() - kScopePrefix) {
      std::memcpy(state.scope.data(), &state.tickets.listener.value,
                  kScopePrefix);
      std::ranges::transform(hostname, state.scope.begin() + kScopePrefix,
                             lower);
      state.scope_size = kScopePrefix + hostname.size();
      SSL_clear_options(ssl, SSL_OP_NO_TICKET);
    } else {
      SSL_set_options(ssl, SSL_OP_NO_TICKET);
    }
    if (SSL_set_num_tickets(
            ssl, state.scope_size && state.issuing_key() ? 1 : 0) != 1) {
      *alert = SSL_AD_INTERNAL_ERROR;
      return SSL_CLIENT_HELLO_ERROR;
    }
    return SSL_CLIENT_HELLO_SUCCESS;
  }

  static int ticket_key(SSL *ssl, unsigned char *name, unsigned char *iv,
                        EVP_CIPHER_CTX *cipher, EVP_MAC_CTX *mac,
                        int enc) noexcept {
    const auto &state = get(ssl);
    const auto *keys = state.ticket_keys();
    if (!keys || !state.scope_size) {
      return 0;
    }
    const auto *issuer = state.issuing_key();
    const auto *key = issuer;
    if (enc == 0) {
      key = nullptr;
      const auto now = state.tickets.state->now;
      for (std::size_t i = 0; i < keys->size_; ++i) {
        const auto &candidate = keys->keys_[i];
        if (candidate.starts <= now &&
            now < candidate.starts + 2 * OpenSslTicketKeys::kLifetime &&
            CRYPTO_memcmp(name, candidate.name.data(), candidate.name.size()) ==
                0) {
          key = &candidate;
          break;
        }
      }
    }
    if (!key) {
      return 0;
    }
    constexpr int kIvBytes = 16; // AES-CBC block size
    if (enc != 0) {
      if (RAND_bytes(iv, kIvBytes) != 1) {
        return -1;
      }
      std::memcpy(name, key->name.data(), key->name.size());
    }
    char digest[] = "SHA256";
    const OSSL_PARAM params[]{
        OSSL_PARAM_construct_utf8_string(OSSL_MAC_PARAM_DIGEST, digest, 0),
        OSSL_PARAM_construct_end()};
    if (EVP_CipherInit_ex(cipher, EVP_aes_256_cbc(), nullptr,
                          key->cipher.data(), iv, enc) != 1 ||
        EVP_MAC_init(mac, key->mac.data(), key->mac.size(), params) != 1) {
      return -1;
    }
    return enc == 0 && issuer && key != issuer ? 2 : 1;
  }

  using IssueTime = Clock::duration::rep;

  static int generate_ticket(SSL *ssl, void *) noexcept {
    const auto &state = get(ssl);
    if (!state.issuing_key() || !state.scope_size) {
      return 1; // the key callback will skip issuance
    }
    std::array<unsigned char, sizeof(IssueTime) + state.scope.size()> data;
    const auto issued = state.tickets.state->now.time_since_epoch().count();
    std::memcpy(data.data(), &issued, sizeof(issued));
    std::memcpy(data.data() + sizeof(issued), state.scope.data(),
                state.scope_size);
    return SSL_SESSION_set1_ticket_appdata(SSL_get_session(ssl), data.data(),
                                           sizeof(issued) + state.scope_size);
  }

  static SSL_TICKET_RETURN decrypt_ticket(SSL *ssl, SSL_SESSION *session,
                                          const unsigned char *, std::size_t,
                                          SSL_TICKET_STATUS status,
                                          void *) noexcept {
    if (status != SSL_TICKET_SUCCESS && status != SSL_TICKET_SUCCESS_RENEW) {
      return SSL_TICKET_RETURN_IGNORE_RENEW;
    }
    const auto &state = get(ssl);
    void *data = nullptr;
    std::size_t size = 0;
    if (!state.scope_size ||
        SSL_SESSION_get0_ticket_appdata(session, &data, &size) != 1 || !data ||
        size != sizeof(IssueTime) + state.scope_size ||
        std::memcmp(static_cast<unsigned char *>(data) + sizeof(IssueTime),
                    state.scope.data(), state.scope_size) != 0) {
      return SSL_TICKET_RETURN_IGNORE_RENEW;
    }
    IssueTime issued;
    std::memcpy(&issued, data, sizeof(issued));
    const auto now = state.tickets.state->now;
    const auto issued_at = TimePoint{Clock::duration{issued}};
    if (issued_at > now || issued_at <= now - OpenSslTicketKeys::kLifetime) {
      return SSL_TICKET_RETURN_IGNORE_RENEW;
    }
    return status == SSL_TICKET_SUCCESS_RENEW ? SSL_TICKET_RETURN_USE_RENEW
                                              : SSL_TICKET_RETURN_USE;
  }
};

Result<OpenSslServerContext>
OpenSslServerContext::load(const char *chain_path,
                           const char *key_path) noexcept {
  if (buffer_method == nullptr || !OpenSslMemory::on_control_thread() ||
      chain_path == nullptr || key_path == nullptr || *chain_path == '\0' ||
      *key_path == '\0') {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (auto errors = OpenSslMemory::prepare_control_errors(); !errors) {
    return std::unexpected(errors.error());
  }
  OpenSslCall call;
  ContextPtr context{SSL_CTX_new(TLS_server_method()), SSL_CTX_free};
  if (!context ||
      SSL_CTX_set_min_proto_version(context.get(), TLS1_3_VERSION) != 1 ||
      SSL_CTX_set_max_proto_version(context.get(), TLS1_3_VERSION) != 1 ||
      SSL_CTX_set_num_tickets(context.get(), 0) != 1 ||
      SSL_CTX_set_max_early_data(context.get(), 0) != 1 ||
      SSL_CTX_set_tlsext_ticket_key_evp_cb(
          context.get(), OpenSslBackend::State::ticket_key) != 1 ||
      SSL_CTX_set_session_ticket_cb(
          context.get(), OpenSslBackend::State::generate_ticket,
          OpenSslBackend::State::decrypt_ticket, nullptr) != 1) {
    return call.failure();
  }
  SSL_CTX_set_timeout(context.get(),
                      std::chrono::duration_cast<std::chrono::seconds>(
                          OpenSslTicketKeys::kLifetime)
                          .count());
  SSL_CTX_set_session_cache_mode(context.get(), SSL_SESS_CACHE_OFF);
  SSL_CTX_set_options(context.get(), SSL_OP_NO_TICKET);
  SSL_CTX_clear_options(context.get(), SSL_OP_IGNORE_UNEXPECTED_EOF);
  SSL_CTX_set_mode(context.get(),
                   SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_AUTO_RETRY);
  SSL_CTX_set_alpn_select_cb(context.get(), select_alpn, nullptr);
  SSL_CTX_set_default_passwd_cb(
      context.get(), [](char *, int, int, void *) noexcept { return 0; });
  if (SSL_CTX_use_certificate_chain_file(context.get(), chain_path) != 1 ||
      SSL_CTX_use_PrivateKey_file(context.get(), key_path, SSL_FILETYPE_PEM) !=
          1 ||
      SSL_CTX_check_private_key(context.get()) != 1 || call.exhausted()) {
    return call.failure();
  }
  // Populate the leaf's extension cache before publishing the context. TLS
  // chain construction can otherwise charge generation-owned data to a slot.
  // Purpose -1 only initializes the cache. Leave certificate checks to TLS.
  (void)X509_check_purpose(SSL_CTX_get0_certificate(context.get()), -1, 0);
  if (call.exhausted()) {
    return call.failure();
  }
  auto *storage = static_cast<State *>(OPENSSL_malloc(sizeof(State)));
  if (storage == nullptr) {
    return call.failure();
  }
  return OpenSslServerContext{
      std::construct_at(storage, State{context.release()})};
}

OpenSslCertificateSet::OpenSslCertificateSet(
    OpenSslServerContext fallback, std::vector<NamedContext> sni) noexcept
    : fallback_(std::move(fallback)), sni_(std::move(sni)) {
  // Select before OpenSSL processes the PSK extension. The late SNI callback
  // still tells OpenSSL whether to acknowledge the offered server name.
  const auto install = [this](const OpenSslServerContext &context) {
    auto *ssl = context.state_->context;
    SSL_CTX_set_client_hello_cb(ssl, OpenSslBackend::State::client_hello, this);
    SSL_CTX_set_tlsext_servername_callback(
        ssl, +[](SSL *s, int *, void *) noexcept {
          return OpenSslBackend::State::get(s).named_context
                     ? SSL_TLSEXT_ERR_OK
                     : SSL_TLSEXT_ERR_NOACK;
        });
  };
  install(fallback_);
  for (const auto &named : sni_) {
    install(named.context);
  }
}

Result<>
OpenSslBackend::init(std::shared_ptr<const OpenSslCertificateSet> certificates,
                     std::size_t slot_index,
                     OpenSslTicketBinding tickets) noexcept {
  if (!certificates) {
    return unexpected_error(Errc::InvalidArgument);
  }
  if (auto ready = init(certificates->fallback_, slot_index); !ready) {
    return ready;
  }
  state_->certificates = std::move(certificates);
  state_->tickets = tickets;
  return {};
}

Result<> OpenSslBackend::init(const OpenSslServerContext &context,
                              std::size_t slot_index) noexcept {
  if (state_ != nullptr || context.state_ == nullptr) {
    return unexpected_error(Errc::InvalidArgument);
  }
  auto slot = OpenSslMemory::claim_slot(slot_index);
  if (!slot) {
    return std::unexpected(slot.error());
  }
  SlotPtr claimed{*slot, OpenSslMemory::release_slot};
  OpenSslCall call{claimed.get()};
  SslPtr ssl{SSL_new(context.state_->context), SSL_free};
  if (!ssl) {
    return call.failure();
  }
  BioPtr bio{BIO_new(buffer_method), BIO_free};
  if (!bio) {
    return call.failure();
  }
  SSL_set_accept_state(ssl.get());
  auto *io = bio.release();
  SSL_set_bio(ssl.get(), io, io);
  if (call.exhausted()) {
    return call.failure();
  }
  auto *storage = static_cast<State *>(OPENSSL_malloc(sizeof(State)));
  if (storage == nullptr) {
    return call.failure();
  }
  if (SSL_set_app_data(ssl.get(), storage) != 1 || call.exhausted()) {
    OPENSSL_free(storage);
    return call.failure();
  }
  state_ =
      std::construct_at(storage, State{ssl.release(), io, claimed.release()});
  return {};
}

OpenSslBackend::~OpenSslBackend() {
  if (state_ != nullptr) {
    SlotPtr slot{state_->slot, OpenSslMemory::release_slot};
    OpenSslCall call{OpenSslMemory::on_owner_thread(*slot) ? slot.get()
                                                           : nullptr};
    SSL_free(state_->ssl);
    std::destroy_at(state_);
    OPENSSL_free(state_);
  }
}

template <class Operation>
Result<TlsStep> OpenSslBackend::drive(TlsBioBuffers &bio, Operation operation,
                                      bool shutdown) noexcept {
  if (state_ == nullptr || !OpenSslMemory::on_owner_thread(*state_->slot)) {
    return unexpected_error(Errc::InvalidArgument);
  }
  OpenSslCall call{state_->slot};
  BioBinding binding{state_->bio, bio};
  auto *ssl = state_->ssl;
  std::size_t bytes = 0;
  const int result = operation(ssl, bytes);
  if (call.exhausted()) {
    return call.failure();
  }
  if (result > 0) {
    return TlsStep{.bytes = bytes};
  }
  // SSL_shutdown can return zero after writing our alert. The peer alert
  // still needs to be read, including any ciphertext already in the queues.
  if (shutdown && result == 0) {
    return TlsStep{SSL_want_write(ssl) ? TlsProgress::WantWrite
                                       : TlsProgress::Continue};
  }
  const int error = SSL_get_error(ssl, result);
  if (call.exhausted()) {
    return call.failure();
  }
  switch (error) {
  case SSL_ERROR_WANT_READ:
    return TlsStep{TlsProgress::WantRead};
  case SSL_ERROR_WANT_WRITE:
    return TlsStep{TlsProgress::WantWrite};
  case SSL_ERROR_ZERO_RETURN:
    return TlsStep{TlsProgress::PeerClosed};
  default:
    return call.failure();
  }
}

Result<TlsStep> OpenSslBackend::handshake(TlsBioBuffers &bio) noexcept {
  return drive(bio,
               [](SSL *ssl, std::size_t &) { return SSL_do_handshake(ssl); });
}

Result<TlsStep> OpenSslBackend::read(TlsBioBuffers &bio,
                                     std::span<std::byte> out) noexcept {
  return drive(bio, [out](SSL *ssl, std::size_t &read) {
    return SSL_read_ex(ssl, out.data(), out.size(), &read);
  });
}

Result<TlsStep> OpenSslBackend::write(TlsBioBuffers &bio,
                                      std::span<const std::byte> in) noexcept {
  return drive(bio, [in](SSL *ssl, std::size_t &written) {
    return SSL_write_ex(ssl, in.data(), in.size(), &written);
  });
}

Result<TlsStep> OpenSslBackend::shutdown(TlsBioBuffers &bio) noexcept {
  return drive(
      bio, [](SSL *ssl, std::size_t &) { return SSL_shutdown(ssl); }, true);
}

std::string_view OpenSslBackend::alpn() const noexcept {
  if (state_ == nullptr || !OpenSslMemory::on_owner_thread(*state_->slot) ||
      SSL_is_init_finished(state_->ssl) != 1) {
    return {};
  }
  const unsigned char *data = nullptr;
  unsigned int size = 0;
  SSL_get0_alpn_selected(state_->ssl, &data, &size);
  return size == 0
             ? std::string_view{}
             : std::string_view{reinterpret_cast<const char *>(data), size};
}

std::string_view OpenSslBackend::sni() const noexcept {
  if (state_ == nullptr || !OpenSslMemory::on_owner_thread(*state_->slot) ||
      SSL_is_init_finished(state_->ssl) != 1) {
    return {};
  }
  const char *name = SSL_get_servername(state_->ssl, TLSEXT_NAMETYPE_host_name);
  return name == nullptr ? std::string_view{} : std::string_view{name};
}

} // namespace Coring5
