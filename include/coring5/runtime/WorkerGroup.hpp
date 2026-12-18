#pragma once

// Owns the worker threads, their mailboxes and metric shards.
//
// start() returns only after EVERY worker finished init() (pin, ring, buffers,
// pools). If any worker fails, the others are stopped and the error from the
// failing worker is returned: no half-started process.

#include "coring5/config/Snapshot.hpp"
#include "coring5/obs/AccessLog.hpp"
#include "coring5/obs/Metrics.hpp"
#include "coring5/runtime/ConfigGenerations.hpp"
#include "coring5/runtime/Mailbox.hpp"
#include "coring5/runtime/Worker.hpp"
#include <expected>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace Coring5 {

class WorkerGroup {
public:
  WorkerGroup() = default;
  WorkerGroup(const WorkerGroup &) = delete;
  WorkerGroup &operator=(const WorkerGroup &) = delete;
  ~WorkerGroup();

  // Optional rings must outlive all workers, with one ring per worker.
  [[nodiscard]] std::expected<void, std::string>
  start(const RuntimeConfig &rt, std::span<AccessLogRing> access_logs = {});

  // Graceful: stop accepting, drain connections up to `drain_timeout`, join.
  void shutdown(Millis drain_timeout);
  void request_stop() noexcept;

  [[nodiscard]] std::size_t size() const noexcept { return mailboxes_.size(); }
  [[nodiscard]] Mailbox &mailbox(std::size_t i) { return *mailboxes_[i]; }
  [[nodiscard]] std::span<const WorkerMetrics> metrics() const noexcept {
    return {metrics_.get(), mailboxes_.size()};
  }
  [[nodiscard]] bool running() const noexcept { return running_; }

private:
  friend class ConfigManager;
  friend class WorkerGroupStartupTest;
  struct StartupHooks {
    void (*before_launch)(std::size_t){};
    void (*before_init)(WorkerId){};
    void (*after_rollback)(WorkerId){};
  };
  std::expected<void, std::string>
  start_workers(const RuntimeConfig &rt, std::span<AccessLogRing> access_logs,
                Millis startup_timeout, StartupHooks hooks);

  // Own the control-side anchors until the workers have joined.
  ConfigGenerations generations_;
  OpenSslTicketKeys::Owner tickets_;
  OpenSslTicketKeys::Owner retired_tickets_;
  std::vector<std::unique_ptr<Mailbox>> mailboxes_;
  std::unique_ptr<WorkerMetrics[]> metrics_;
  std::vector<std::thread> threads_;
  // Only control mutations take mutation_. The short state lock protects
  // admission/publication and is never held across a mailbox operation.
  std::mutex mutation_;
  std::mutex state_;
  std::shared_ptr<ListenerReload> pending_;
  uint64_t serving_fds_per_worker_{0};
  InstallationStatus installation_{InstallationStatus::Applied};
  bool stopping_{false};
  bool running_{false};
  bool tls_initialized_{false};
};

} // namespace Coring5
