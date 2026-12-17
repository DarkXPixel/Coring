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

std::expected<std::shared_ptr<const PreparedTls>, std::string>
TlsGenerations::prepare(std::span<const CertificateSetSpec> specs) {
  collect();
  if (!specs.empty() && generations_.size() >= kMaxGenerations) {
    return std::unexpected(
        std::format("TLS catalogue requested=1 retained={} capacity={}",
                    generations_.size(), kMaxGenerations));
  }
  // Reopen the PEM files even if the TOML metadata matches the current config.
  return prepare_certificates(specs);
}

void TlsGenerations::stage(
    const std::shared_ptr<const PreparedTls> &catalogue) {
  if (catalogue) {
    Generation generation{catalogue, {}};
    generation.sets.reserve(catalogue->sets.size());
    for (const auto &entry : catalogue->sets) {
      generation.sets.push_back(entry.second);
    }
    generations_.push_back(std::move(generation));
  }
}

void TlsGenerations::collect() {
  std::erase_if(generations_, [this](Generation &generation) {
    if (generation.catalogue) {
      if (generation.catalogue.get() == current_ ||
          generation.catalogue.use_count() != 1) {
        return false;
      }
      // No mailbox can now create new pins from this catalogue. Drop its
      // references before deciding which individual sets can be retired.
      generation.catalogue.reset();
    }
    std::erase_if(generation.sets,
                  [](const auto &set) { return set.use_count() == 1; });
    return generation.sets.empty();
  });
}

std::size_t TlsGenerations::retained_sets() const noexcept {
  std::size_t sets = 0;
  for (const auto &generation : generations_) {
    sets += generation.sets.size();
  }
  return sets;
}

void TlsGenerations::clear() {
  if (!generations_.empty()) {
    // Shutdown is serialized with config apply, so the arena is available.
    auto control = OpenSslControlScope::acquire();
    generations_.clear();
    current_ = nullptr;
  }
}

} // namespace Coring5
