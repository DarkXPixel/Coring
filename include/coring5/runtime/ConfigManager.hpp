#pragma once

// Control-side owner of reload preparation, publication and retirement.

#include "coring5/config/Diff.hpp"
#include "coring5/config/Loader.hpp"
#include "coring5/config/Snapshot.hpp"
#include "coring5/runtime/WorkerGroup.hpp"
#include <dirent.h>
#include <expected>
#include <memory>
#include <mutex>
#include <set>
#include <string>

namespace Coring5 {

struct ReloadReport {
  uint64_t generation{0};
  ConfigDiff diff;
  bool workers_acked{false};
  uint64_t tls_generation{0};
};

class ConfigManager {
public:
  explicit ConfigManager(WorkerGroup &workers);

  // First configuration: same pipeline as reload().
  [[nodiscard]] std::expected<ReloadReport, std::string>
  apply(ParsedConfig parsed);
  [[nodiscard]] std::expected<ReloadReport, std::string>
  reload_file(const std::string &path);

  // Control maintenance. Posts at most one ticket publication at a time.
  [[nodiscard]] std::expected<bool, std::string>
  rotate_tickets(TimePoint now = Clock::now());

  [[nodiscard]] std::shared_ptr<const ConfigSnapshot> current() const;
  [[nodiscard]]
  std::pair<std::shared_ptr<const ConfigSnapshot>, InstallationStatus>
  publication_status() const;
  void reap_reload();
  [[nodiscard]] std::string limits();
  [[nodiscard]] const RuntimeConfig &runtime() const noexcept {
    return runtime_;
  }

private:
  friend class ConfigIdentifierTest;
  struct FdBudget {
    uint64_t soft{}, hard{}, observed{}, occupied{}, accept{}, serving{},
        control{};
    [[nodiscard]] uint64_t protected_total() const noexcept {
      return occupied + accept + serving + control;
    }
    [[nodiscard]] uint64_t available() const noexcept {
      return soft > protected_total() ? soft - protected_total() : 0;
    }
  };
  [[nodiscard]] std::expected<FdBudget, std::string_view>
  observe_fd_budget(uint64_t candidate_listeners, uint64_t max_observations);
  std::expected<ReloadReport, std::string> apply_locked(ParsedConfig parsed);
  std::expected<void, std::string>
  check_fd_budget(uint64_t candidate_fds, uint64_t candidate_listeners = 0);
  void post_tickets(const OpenSslTicketKeys *keys);
  void reap_reload_locked();
  void retire_route_text(const std::shared_ptr<const ConfigSnapshot> &old);

  WorkerGroup &workers_;
  // Open before the initial configuration starts accepting connections.
  struct CloseDirectory {
    void operator()(DIR *directory) const noexcept { ::closedir(directory); }
  };
  std::unique_ptr<DIR, CloseDirectory> fd_inventory_;
  std::shared_ptr<const ConfigSnapshot> current_;
  // Keep published root fds pinned here through worker acknowledgements.
  std::shared_ptr<const StaticRoots> current_roots_;
  // Keep the control thread responsible for freeing previous response bytes.
  std::set<std::shared_ptr<const std::string>, std::owner_less<>> retired_text_;
  std::shared_ptr<ReloadAck> ticket_ack_;
  RuntimeConfig runtime_;
  AccessLogConfig access_log_;
  bool have_runtime_{false};
  uint32_t next_listener_id_{1};
  uint32_t next_upstream_id_{1};
  uint64_t next_generation_{1};
};

} // namespace Coring5
