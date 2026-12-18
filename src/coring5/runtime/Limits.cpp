#include "coring5/net/IdleUpstreams.hpp"
#include "coring5/runtime/ConfigManager.hpp"
#include "coring5/runtime/TlsConfig.hpp"

#include <format>
#include <sched.h>
#include <sys/resource.h>

namespace Coring5 {

namespace {
// A stopped worker can still have an unjoined thread object. Never query
// TID zero (the caller) or accept a sample spanning the worker's exit.
std::string effective_affinity(const WorkerMetrics &metrics) {
  constexpr auto bytes = CPU_ALLOC_SIZE(kCpuIdCount);
  auto release = [](cpu_set_t *p) { CPU_FREE(p); };
  std::unique_ptr<cpu_set_t, decltype(release)> mask(CPU_ALLOC(kCpuIdCount));
  const auto tid = metrics.worker_tid.load();
  if (!mask || tid <= 0 || ::sched_getaffinity(tid, bytes, mask.get()) != 0 ||
      metrics.worker_tid.load() != tid) {
    return "unavailable";
  }
  std::string result;
  for (std::size_t cpu = 0; cpu < kCpuIdCount; ++cpu) {
    if (!CPU_ISSET_S(cpu, bytes, mask.get())) {
      continue;
    }
    const auto first = cpu;
    while (cpu + 1 < kCpuIdCount && CPU_ISSET_S(cpu + 1, bytes, mask.get())) {
      ++cpu;
    }
    if (!result.empty()) {
      result += ',';
    }
    result += std::to_string(first);
    if (cpu != first) {
      result += '-' + std::to_string(cpu);
    }
  }
  return result.empty() ? "unavailable" : result;
}
} // namespace

std::string ConfigManager::limits() {
  std::shared_ptr<const ConfigSnapshot> snapshot;
  InstallationStatus installation;
  struct Candidate {
    ReloadDecision phase{};
    uint64_t generation{};
    std::size_t listeners{}, add{}, reuse{};
    uint64_t fds{};
  };
  std::optional<Candidate> candidate;
  std::vector<std::optional<ListenerDemand>> demand(workers_.size());
  {
    std::lock_guard state(workers_.state_);
    snapshot = current_;
    installation = workers_.installation_;
    if (const auto &attempt = workers_.pending_) {
      std::lock_guard decision(attempt->mutex);
      const auto phase = attempt->decision;
      if (phase == ReloadDecision::Committed) {
        installation = attempt->installation_status();
      }
      candidate = Candidate{phase,
                            attempt->snapshot->generation,
                            attempt->snapshot->listeners.size(),
                            attempt->add.size(),
                            attempt->reuse.size(),
                            attempt->candidate_fds};
      for (std::size_t w = 0; w < demand.size(); ++w) {
        const auto &sample = attempt->workers[w].listener_demand;
        if (sample.capacity != 0) {
          demand[w] = sample;
        }
      }
    }
  }
  if (!snapshot) {
    return "limits unavailable=starting";
  }

  std::string out;
  auto write = [&out]<class... Args>(std::format_string<Args...> fmt,
                                     Args &&...args) {
    std::format_to(std::back_inserter(out), fmt, std::forward<Args>(args)...);
  };
  const auto &rt =
      runtime_; // written at startup before the control socket opens
  const auto &policy = snapshot->limits;
  const auto arenas = tls_arena_limits(rt.workers, rt.tls_sessions_per_worker);
  std::size_t sni_entries = 0;
  for (const auto &set : snapshot->certificate_sets) {
    sni_entries += set.sni.size();
  }
  write("limits_version=1 observation=sampled published_generation={} "
        "installation={} configured_listeners={} workers={}\n",
        snapshot->generation,
        installation == InstallationStatus::Applied   ? "applied"
        : installation == InstallationStatus::Pending ? "pending"
                                                      : "incomplete",
        snapshot->listeners.size(), rt.workers);
  write("policy max_connections_per_worker={} ring_sq_entries={} "
        "ring_cq_entries={} buffer_count={} buffer_size_bytes={} "
        "relay_memory_mib={} http1_stage_configured_bytes={} "
        "http1_stage_budget_bytes={} tls_sessions_per_worker={} tick_ms={} "
        "drain_timeout_ms={} reload_ack_timeout_ms={}\n",
        rt.max_connections_per_worker, rt.ring_sq_entries, rt.ring_cq_entries,
        rt.buffer_count, rt.buffer_size, rt.relay_memory_mib,
        rt.http1_stage_bytes, rt.http1_stage_effective,
        rt.tls_sessions_per_worker, rt.tick.count(), rt.drain_timeout.count(),
        rt.reload_ack_timeout.count());
  write("published_http max_head_bytes={} max_headers={} max_uri_bytes={} "
        "max_requests={} max_request_body_bytes={} high_watermark_bytes={} "
        "low_watermark_bytes={} idle_timeout_ms={} header_timeout_ms={} "
        "connect_timeout_ms={} keepalive_timeout_ms={}\n",
        policy.max_head_bytes, policy.max_headers, policy.max_uri_bytes,
        policy.max_requests, policy.max_request_body_bytes,
        policy.queue_high_watermark, policy.queue_low_watermark,
        policy.idle_timeout.count(), policy.header_timeout.count(),
        policy.connect_timeout.count(), policy.keepalive_timeout.count());
  write("published_resources upstreams={} certificate_sets={} sni_entries={} "
        "idle_upstream_per_backend={} access_log_enabled={} rotate_bytes={} "
        "rotate_files={}\n",
        snapshot->upstreams.size(), snapshot->certificate_sets.size(),
        sni_entries, IdleUpstreams::kPerBackend, !access_log_.path.empty(),
        access_log_.rotate_bytes, access_log_.rotate_files);
  std::array<uint64_t, kPoolCount> contributions{};
  for (const auto &listener : snapshot->listeners) {
    contributions[pool_index(pool_for(listener.protocol))] +=
        listener.max_connections;
  }
  for (std::size_t p = 0; p < contributions.size(); ++p) {
    write("protocol={} listener_sizing_contribution={} startup_override={} "
          "startup_capacity={} serving_supported={}\n",
          to_string(static_cast<PoolId>(p)), contributions[p], rt.pools[p],
          rt.pool_capacity[p], p < pool_index(PoolId::Http2));
  }
  if (candidate) {
    constexpr std::array phases{"holding", "preparing", "aborted", "committed"};
    write("candidate={} generation={} listeners={} new_slots_per_worker={} "
          "reused_slots_per_worker={} requested_fds={}\n",
          phases[static_cast<std::size_t>(candidate->phase)],
          candidate->generation, candidate->listeners, candidate->add,
          candidate->reuse, candidate->fds);
  } else {
    out += "candidate=none\n";
  }
  rlimit memlock{};
  if (::getrlimit(RLIMIT_MEMLOCK, &memlock) == 0) {
    write("memlock=sampled soft_bytes={} hard_bytes={}\n", memlock.rlim_cur,
          memlock.rlim_max);
  } else {
    out += "memlock=unavailable\n";
  }

  std::vector<std::string> affinity(workers_.size(), "unavailable");
  {
    std::unique_lock lock(workers_.mutation_, std::try_to_lock);
    if (!lock) {
      out += "fd_budget=unavailable tls_catalogues=unavailable "
             "reason=control_busy\n";
      out += "generation_retention=unavailable reason=control_busy\n";
    } else {
      for (std::size_t w = 0; w < affinity.size(); ++w) {
        affinity[w] = effective_affinity(workers_.metrics()[w]);
      }
      constexpr uint64_t diagnostic_fd_visits = 16384;
      auto fd = observe_fd_budget(0, diagnostic_fd_visits);
      if (fd) {
        write("fd_budget=sampled candidate_fds_in_formula=0 soft={} hard={} "
              "observed={} occupied_below_soft={} protected_accept={} "
              "protected_serving={} protected_control={} available={}\n",
              fd->soft, fd->hard, fd->observed, fd->occupied, fd->accept,
              fd->serving, fd->control, fd->available());
      } else {
        write("fd_budget=unavailable reason=\"{}\"\n", fd.error());
      }
      const auto &generations = workers_.generations_;
      std::shared_ptr<const ConfigSnapshot> pending_snapshot;
      {
        std::lock_guard state(workers_.state_);
        if (const auto &attempt = workers_.pending_) {
          pending_snapshot = attempt->snapshot;
        }
      }
      std::size_t tls_records = 0;
      std::size_t tls_sets = 0;
      if (workers_.running_) {
        write("generation_retention=sampled active={} occupied={} capacity={} "
              "reserved_bytes={} capacity_bytes={} released_records={} "
              "pending_generation={} rejected_preparations={}\n",
              generations.published(), generations.retained(),
              ConfigGenerations::kCapacity, generations.reserved_bytes(),
              ConfigGenerations::kByteCapacity, generations.released(),
              pending_snapshot ? pending_snapshot->generation : 0,
              generations.rejected());
      } else {
        write("generation_retention=closed administrative_generation={} "
              "administrative_snapshot=true released_records={}\n",
              snapshot->generation, generations.released());
      }
      for (const auto &record : generations.records()) {
        if (record.generation == 0) {
          continue;
        }
        tls_records += bool(record.certificates) || !record.sets.empty();
        tls_sets += record.sets.size();
        write("generation_record={} state={} reserved_bytes={} "
              "snapshot_anchor={} roots_anchor={} route_anchors={} "
              "tls_catalogue_anchor={} tls_set_anchors={}\n",
              record.generation,
              generations.is_active(record) ? "active"
              : record.snapshot &&
                      record.snapshot->get() == pending_snapshot.get()
                  ? "pending"
                  : "retiring",
              record.reserved_bytes, bool(record.snapshot), bool(record.roots),
              record.routes.size(), bool(record.certificates),
              record.sets.size());
      }
      write("tls_catalogues=sampled retained={} capacity={} retained_sets={} "
            "unused_records={} "
            "control_initialized={} control_budget_bytes={} "
            "worker_budget_bytes={} session_budget_bytes={} "
            "contiguous_arena_available=unavailable\n",
            tls_records, ConfigGenerations::kCapacity, tls_sets,
            ConfigGenerations::kCapacity - generations.retained(),
            workers_.tls_initialized_, arenas.control_bytes,
            arenas.worker_bytes, arenas.session_bytes);
    }
  }

  const auto specs = workers_.metrics();
  for (std::size_t w = 0; w < specs.size(); ++w) {
    write("worker={} cpu_policy=", w);
    if (rt.cpus.empty()) {
      out += "inherited ";
    } else {
      write("pinned configured_cpu={} ", rt.cpus[w]);
    }
    write("effective_cpus={} ", affinity[w]);
    const auto v = specs[w].capacity.read();
    if (!v) {
      out += "observation=unavailable\n";
      continue;
    }
    const auto now = static_cast<uint64_t>(
        std::chrono::duration_cast<Nanos>(Clock::now().time_since_epoch())
            .count());
    const auto age_ms = (now - v->observed_ns) / 1000000;
    const auto stale = age_ms > static_cast<uint64_t>(rt.tick.count()) * 3;
    write("applied_generation={} age_ms={} observation={} accepting={} ",
          v->generation, age_ms, stale ? "stale" : "sampled",
          v->accepting != 0);
    write("sq_entries={} cq_entries={} buffer_bytes={} relay_chunk_bytes={} "
          "stage_chunk_bytes={} route_scratch_bytes={} relay_peak={} "
          "stage_peak={} ",
          v->sq_entries, v->cq_entries, v->buffer_bytes, v->relay_chunk_bytes,
          v->stage_chunk_bytes, v->route_scratch_bytes, v->relay_peak,
          v->stage_peak);
    write("listener_capacity={} listener_active={} listener_retiring={} "
          "listener_prepared={} listener_free={} ",
          v->listeners.capacity,
          v->listeners.used - v->listeners_retiring - v->listeners_prepared,
          v->listeners_retiring, v->listeners_prepared,
          v->listeners.capacity - v->listeners.used);
    if (demand[w]) {
      const auto &d = *demand[w];
      // The exact pre-reservation occupancy is sampled in the attempt, rather
      // than estimated by combining independent worker and control reads.
      const auto occupied = d.active + d.retiring + d.prepared;
      write("listener_occupied_before_reserve={} listener_candidate_peak={} ",
            occupied, occupied + candidate->add);
    }
    const auto pool = [&](std::string_view name, CapacityUse use,
                          bool eligible = true) {
      if (use.capacity == 0) {
        write("{}=unprovisioned ", name);
      } else if (eligible) {
        write("{}_capacity={} {}_used={} {}_free={} ", name, use.capacity, name,
              use.used, name, use.capacity - use.used);
      } else {
        write("{}_capacity={} {}_used={} {}_free=unavailable ", name,
              use.capacity, name, use.used, name);
      }
    };
    for (std::size_t p = 0; p < kPoolCount; ++p) {
      pool(to_string(static_cast<PoolId>(p)), v->connections[p],
           v->accepting && p < pool_index(PoolId::Http2));
    }
    write("buffers_capacity={} buffers_worker_leased={} "
          "buffers_returned_unpublished={} "
          "buffers_selected_undispatched=unavailable "
          "buffers_kernel_available=unavailable ",
          v->buffers.capacity, v->buffers.used, v->buffers_unpublished);
    pool("exchange", v->exchanges);
    pool("relay", v->relay);
    pool("stage", v->stage);
    pool("idle_upstream", v->idle, v->accepting != 0);
    pool("tls", v->tls, v->tls_accepting != 0);
    write("tls_accepting={} tls_wire_bytes={}\n", v->tls_accepting != 0,
          v->tls_wire_bytes);
  }
  out += "limits_end=1\n";
  return out;
}

} // namespace Coring5
