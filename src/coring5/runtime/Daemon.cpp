#include "coring5/runtime/Daemon.hpp"
#include "coring5/io/FailStop.hpp"
#include "coring5/runtime/TlsConfig.hpp"

#ifdef CORING5_M5_ARENA_AUDIT
#include "coring5/tls/OpenSsl.hpp"
#endif

#include <cstring>
#include <format>
#include <new>
#include <sched.h>

namespace Coring5 {

std::expected<void, std::string> Daemon::start() {
  if (workers_.running()) {
    return std::unexpected("daemon already started");
  }
  IoRecoveryDeadline startup;
  startup.arm(kStartupTimeout);
  auto parsed = load_config_file(opts_.config_path);
  if (!parsed) {
    return std::unexpected(parsed.error());
  }
  if (auto v = validate_config(*parsed); !v) {
    return std::unexpected(v.error());
  }
  if (!parsed->runtime.cpus.empty()) {
    // Match the worker's CPU ID representation. The kernel may change the
    // effective mask again before a worker sets its affinity.
    const std::size_t bytes = CPU_ALLOC_SIZE(kCpuIdCount);
    const std::unique_ptr<cpu_set_t, decltype(&free)> allowed(
        CPU_ALLOC(kCpuIdCount), &free);
    if (!allowed || ::sched_getaffinity(0, bytes, allowed.get()) != 0) {
      const int error = allowed ? errno : ENOMEM;
      return std::unexpected(std::format(
          "[runtime] cpus: cannot read process affinity (errno {})", error));
    }
    for (uint32_t worker = 0; worker < parsed->runtime.workers; ++worker) {
      const auto cpu = static_cast<std::size_t>(parsed->runtime.cpus[worker]);
      if (!CPU_ISSET_S(cpu, bytes, allowed.get())) {
        return std::unexpected(std::format(
            "[runtime] cpus[{}] = {}: CPU is outside the process affinity mask",
            worker, cpu));
      }
    }
  }
  if (opts_.check_only) {
    if (!parsed->certificate_sets.empty()) {
      auto control = start_tls_preparation();
      if (!control) {
        return std::unexpected(std::move(control.error()));
      }
      if (auto prepared = prepare_certificates(parsed->certificate_sets);
          !prepared) {
        return std::unexpected(std::move(prepared.error()));
      }
    }
    return {};
  }
  drain_timeout_ = parsed->runtime.drain_timeout;

  access_writer_.reset();
  std::span<AccessLogRing> access_logs;
  const auto &log = parsed->access_log;
  if (!log.path.empty()) {
    const auto n = parsed->runtime.workers;
    access_logs_.reset(new (std::nothrow) AccessLogRing[n]);
    if (!access_logs_) {
      return std::unexpected("[access_log] could not allocate worker rings");
    }
    access_logs = {access_logs_.get(), n};
    if (auto r = access_writer_.emplace().start(
            log.path.c_str(), access_logs, {log.rotate_bytes, log.rotate_files});
        !r) {
      access_logs_.reset();
      return std::unexpected(std::format("[access_log] '{}': {}", log.path,
                                         std::strerror(r.error().sys)));
    }
  }

  if (auto r = workers_.start(parsed->runtime, access_logs);
      !r) {
    (void)stop();
    return std::unexpected(r.error());
  }
  try {
    config_ = std::make_unique<ConfigManager>(workers_);
    auto applied = config_->apply(std::move(*parsed));
    if (!applied) {
      (void)stop();
      return std::unexpected(applied.error());
    }

#ifdef CORING5_M5_ARENA_AUDIT
    if (!config_->current()->certificate_sets.empty()) {
      audit_openssl_providers("prepared");
    }
#endif
    control_ = std::make_unique<ControlServer>(
        opts_.control_socket,
        ControlHandlers{
            .reload = [this] { return reload(); },
            .stats = [this] { return stats(); },
            .loop_histograms =
                [this] { return render_loop_histograms(workers_.metrics()); },
            .status = [this] { return status(); },
            .shutdown = [this] { request_stop(); },
            .limits = [this] { return config_->limits(); }});
    if (auto err = control_->start(); !err.empty()) {
      (void)stop();
      return std::unexpected(err);
    }
  } catch (...) {
    (void)stop();
    throw;
  }
  return {};
}

std::string Daemon::reload() {
  if (stop_requested()) {
    return "ERR shutdown requested";
  }
  auto r = config_->reload_file(opts_.config_path);
  if (!r) {
    return "ERR " + r.error();
  }
  return std::format(
      "OK generation={} listeners_added={} removed={} "
      "limits_changed={} upstreams_changed={} routes_changed={} acked={} "
      "tls_generation={}",
      r->generation, r->diff.added.size(), r->diff.removed.size(),
      r->diff.limits_changed, r->diff.upstreams_changed, r->diff.routes_changed,
      r->workers_acked, r->tls_generation);
}

std::expected<bool, std::string> Daemon::rotate_tickets() {
  return config_->rotate_tickets();
}

std::string Daemon::stats() const {
#ifdef CORING5_M5_ARENA_AUDIT
  if (!config_->current()->certificate_sets.empty()) {
    audit_openssl_providers("stats");
  }
#endif
  return render_metrics(workers_.metrics()) +
         std::format("coring_access_log_sink_errno {}\n",
                     access_writer_ ? access_writer_->error() : 0);
}

std::string Daemon::status() const {
  if (!config_) {
    return "starting";
  }
  const auto [snap, installation] = config_->publication_status();
  if (!snap) {
    return "starting";
  }
  std::string_view reload_status;
  if (installation == InstallationStatus::Pending) {
    reload_status = " reload=pending health=degraded";
  } else if (installation == InstallationStatus::Incomplete) {
    reload_status = " reload=incomplete health=degraded";
  }
  return std::format(
      "running workers={} generation={} listeners={} tls_generation={} "
      "certificate_sets={}{}",
      workers_.size(), snap->generation, snap->listeners.size(),
      snap->certificate_sets.empty() ? 0 : snap->generation,
      snap->certificate_sets.size(), reload_status);
}

Result<> Daemon::stop() {
  request_stop();
  IoRecoveryDeadline deadline;
  deadline.arm(drain_budget(drain_timeout_) + kIoRecoveryGrace + Millis{1000});
  if (control_) {
    control_->stop();
  }
  workers_.shutdown(drain_timeout_);
  auto result = access_writer_ ? access_writer_->stop() : Result<>{};
  access_logs_.reset();
  return result;
}

} // namespace Coring5
