#pragma once

#include "coring5/config/Routes.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace Coring5 {

struct ConfigSnapshot;
struct ParsedConfig;
struct PreparedTls;
struct StaticRoots;
class OpenSslCertificateSet;

// Control-owned under the WorkerGroup mutation lock. Workers use the existing
// snapshot and narrow resource owners. They never access the records.
class ConfigGenerations {
public:
  static constexpr std::size_t kCapacity = 4;
  static constexpr uint64_t kByteCapacity = 64ULL * 1024 * 1024;

  ConfigGenerations() = default;
  ConfigGenerations(const ConfigGenerations &) = delete;
  ConfigGenerations &operator=(const ConfigGenerations &) = delete;

  struct Record {
    uint64_t generation{};
    uint64_t reserved_bytes{};
    // Private ownership domain, distinct from the public snapshot loan.
    std::shared_ptr<const std::shared_ptr<const ConfigSnapshot>> snapshot;
    std::shared_ptr<const StaticRoots> roots;
    std::shared_ptr<const PreparedTls> certificates;
    std::vector<std::shared_ptr<const OpenSslCertificateSet>> sets;
    std::vector<std::shared_ptr<const void>> routes;

    [[nodiscard]] std::shared_ptr<const ConfigSnapshot>
    lend_snapshot(std::shared_ptr<const ConfigSnapshot> backing);
    void pin_routes(RouteSets &route_sets);
    void pin_certificates();
  };

  // Conservative storage allowance for the candidate and its reload payload.
  // OpenSSL backing and descriptors have their own bounded reservations.
  [[nodiscard]] static uint64_t reservation(const ParsedConfig &parsed);
  [[nodiscard]] bool admit(uint64_t bytes) noexcept;
  void stage(Record record) noexcept;
  void publish(const ConfigSnapshot &snapshot) noexcept;
  [[nodiscard]] bool is_active(const Record &record) const noexcept {
    return &record == published_;
  }
  // With no pending delivery and, if TLS is in use, the control arena attached.
  void collect() noexcept;
  void clear() noexcept; // after join, with the control arena if initialized

  [[nodiscard]] const auto &records() const noexcept { return records_; }
  [[nodiscard]] uint64_t published() const noexcept {
    return published_ ? published_->generation : 0;
  }
  [[nodiscard]] uint64_t reserved_bytes() const noexcept { return bytes_; }
  [[nodiscard]] uint64_t rejected() const noexcept { return rejected_; }
  [[nodiscard]] uint64_t released() const noexcept { return released_; }
  [[nodiscard]] std::size_t retained() const noexcept { return retained_; }

private:
  std::array<Record, kCapacity> records_;
  const Record *published_{};
  uint64_t bytes_{};
  uint64_t rejected_{};
  uint64_t released_{};
  std::size_t retained_{};
};

} // namespace Coring5
