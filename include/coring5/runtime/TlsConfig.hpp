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

// Control-owned, serialized with config apply and worker shutdown. Retain the
// catalogue through delayed mailbox deliveries, then retain just the sets
// still held by a listener or a session. Final destruction stays on control.
class TlsGenerations {
public:
  static constexpr std::size_t kMaxGenerations = 4;
  [[nodiscard]] std::size_t retained() const noexcept {
    return generations_.size();
  }
  [[nodiscard]] std::size_t retained_sets() const noexcept;
  [[nodiscard]] std::expected<std::shared_ptr<const PreparedTls>, std::string>
  prepare(std::span<const CertificateSetSpec> specs);
  void stage(const std::shared_ptr<const PreparedTls> &catalogue);
  void publish(const std::shared_ptr<const PreparedTls> &catalogue) noexcept {
    current_ = catalogue.get();
  }
  void collect(); // prepare, publish and collect require the control arena
  void clear();   // after all workers join, including their sessions

private:
  struct Generation {
    std::shared_ptr<const PreparedTls> catalogue;
    std::vector<std::shared_ptr<const OpenSslCertificateSet>> sets;
  };

  std::vector<Generation> generations_;
  const PreparedTls *current_{nullptr}; // owned by generations_
};

} // namespace Coring5
