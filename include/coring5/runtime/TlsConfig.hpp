#pragma once

#include "coring5/config/Snapshot.hpp"
#include "coring5/tls/OpenSsl.hpp"

#include <expected>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Coring5 {

struct PreparedTls {
  std::map<std::string, std::shared_ptr<const OpenSslCertificateSet>,
           std::less<>>
      sets;

  [[nodiscard]] std::shared_ptr<const OpenSslCertificateSet>
  find(std::string_view name) const noexcept {
    const auto it = sets.find(name);
    return it == sets.end() ? nullptr : it->second;
  }
};

// Install the hooks and fix the worker arena budgets before preparing TLS.
// Worker backing storage is reserved on worker threads on first enable.
[[nodiscard]] OpenSslLimits tls_arena_limits(std::size_t workers,
                                             uint32_t slots) noexcept;
[[nodiscard]] std::expected<OpenSslControlScope, std::string>
start_tls_preparation(std::size_t workers = 0, uint32_t slots = 0);

// Build every declared set, including unbound sets. Requires validated
// metadata and the control arena.
[[nodiscard]] std::expected<std::shared_ptr<const PreparedTls>, std::string>
prepare_certificates(std::span<const CertificateSetSpec> specs);

} // namespace Coring5
