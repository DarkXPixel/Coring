#include "coring5/runtime/TlsConfig.hpp"

#include <format>
#include <utility>

namespace Coring5 {
namespace {

constexpr std::size_t kControlBytes = 16U * 1024U * 1024U;
constexpr std::size_t kWorkerOverhead = 2U * 1024U * 1024U;
constexpr std::size_t kSessionBytes = 256U * 1024U;

} // namespace

OpenSslLimits tls_arena_limits(std::size_t workers, uint32_t slots) noexcept {
  return {.control_bytes = kControlBytes,
          .worker_bytes =
              slots == 0 ? 0 : kWorkerOverhead + slots * kSessionBytes,
          .session_bytes = slots == 0 ? 0 : kSessionBytes,
          .workers = workers,
          .sessions_per_worker = slots};
}

std::expected<OpenSslControlScope, std::string>
start_tls_preparation(std::size_t workers, uint32_t slots) {
  // Control preparation is serialized. Arena budgets stay fixed after the
  // hooks are installed, even when worker backing storage is reclaimed.
  static OpenSslLimits reserved{};
  if (auto ready = OpenSslControlScope::acquire()) {
    if (workers > reserved.workers || slots > reserved.sessions_per_worker) {
      return std::unexpected(
          "OpenSSL arenas are fixed at startup: restart required");
    }
    return std::move(*ready);
  }
  const auto limits = tls_arena_limits(workers, slots);
  auto started = OpenSslControlScope::start(limits);
  if (!started) {
    return std::unexpected(std::format("cannot initialize OpenSSL arenas ({})",
                                       to_string(started.error().code)));
  }
  reserved = limits;
  return std::move(*started);
}

std::expected<std::shared_ptr<const PreparedTls>, std::string>
prepare_certificates(std::span<const CertificateSetSpec> specs) {
  if (specs.empty()) {
    return std::shared_ptr<const PreparedTls>{};
  }
  auto prepared = std::make_shared<PreparedTls>();
  for (const auto &spec : specs) {
    const auto load = [](const CertificateFiles &files) {
      return OpenSslServerContext::load(files.cert_file.c_str(),
                                        files.key_file.c_str());
    };
    const auto reason = [](Error error) {
      return error.code == Errc::Overloaded
                 ? "OpenSSL control arena exhausted"
                 : "cannot load or match PEM certificate chain and key";
    };
    auto fallback = load(spec.fallback);
    if (!fallback) {
      return std::unexpected(std::format("certificate_set '{}' default: {}",
                                         spec.name, reason(fallback.error())));
    }
    std::vector<OpenSslCertificateSet::NamedContext> sni;
    sni.reserve(spec.sni.size());
    for (const auto &host : spec.sni) {
      auto named = load(host.files);
      if (!named) {
        return std::unexpected(std::format("certificate_set '{}' SNI '{}': {}",
                                           spec.name, host.name,
                                           reason(named.error())));
      }
      sni.push_back({host.name, std::move(*named)});
    }
    prepared->sets.emplace(
        spec.name, std::make_shared<OpenSslCertificateSet>(std::move(*fallback),
                                                           std::move(sni)));
  }
  return prepared;
}

} // namespace Coring5
