#include "coring5/runtime/ConfigManager.hpp"

#include "coring5/control/ControlServer.hpp"
#include "coring5/handlers/StaticFileRoot.hpp"
#include "coring5/net/ListenSocket.hpp"
#include "coring5/runtime/TlsConfig.hpp"
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <format>
#include <new>
#include <optional>
#include <set>
#include <sys/resource.h>
#include <thread>

namespace Coring5 {

namespace {

bool is_terminal(ReloadState state) {
  return state == ReloadState::Applied || state == ReloadState::Aborted ||
         state == ReloadState::Stopped;
}

bool terminal(const ListenerReload &attempt) {
  return std::ranges::all_of(attempt.workers, [](const auto &worker) {
    return is_terminal(worker.state);
  });
}

bool ready(const ListenerReload &attempt) {
  return std::ranges::all_of(attempt.workers, [](const auto &worker) {
    return worker.state == ReloadState::Ready;
  });
}

std::string runtime_change(const RuntimeConfig &before,
                           const RuntimeConfig &after) {
  const auto change = [](std::string_view key, auto old, auto value) {
    return std::format(
        "the [runtime] section changed: {} {} -> {}: restart required", key,
        old, value);
  };
  if (before == after) {
    return {};
  }
  if (before.cpus != after.cpus) {
    const auto render = [](const std::vector<int> &cpus) {
      std::string out = "[";
      for (const int cpu : cpus) {
        if (out.size() > 512) {
          out += ",...";
          break;
        }
        if (out.size() > 1) {
          out += ',';
        }
        out += std::to_string(cpu);
      }
      return out + ']';
    };
    return change("cpus", render(before.cpus), render(after.cpus));
  }
  for (std::size_t p = 0; p < kPoolCount; ++p) {
    if (before.pools[p] != after.pools[p]) {
      return change(std::format("pools.{}", to_string(static_cast<PoolId>(p))),
                    before.pools[p], after.pools[p]);
    }
  }
  for (const auto &[key, member] :
       {std::pair{"workers", &RuntimeConfig::workers},
        {"max_connections_per_worker",
         &RuntimeConfig::max_connections_per_worker},
        {"buffer_count", &RuntimeConfig::buffer_count},
        {"buffer_size", &RuntimeConfig::buffer_size},
        {"ring_sq_entries", &RuntimeConfig::ring_sq_entries},
        {"ring_cq_entries", &RuntimeConfig::ring_cq_entries},
        {"relay_memory_mib", &RuntimeConfig::relay_memory_mib},
        {"http1_stage_bytes", &RuntimeConfig::http1_stage_bytes},
        {"tls_sessions_per_worker", &RuntimeConfig::tls_sessions_per_worker}}) {
    if (before.*member != after.*member) {
      return change(key, before.*member, after.*member);
    }
  }
  for (const auto &[key, member] :
       {std::pair{"tick_ms", &RuntimeConfig::tick},
        {"drain_timeout_ms", &RuntimeConfig::drain_timeout},
        {"reload_ack_timeout_ms", &RuntimeConfig::reload_ack_timeout}}) {
    if (before.*member != after.*member) {
      return change(key, (before.*member).count(), (after.*member).count());
    }
  }
  return "the [runtime] section changed: restart required";
}

} // namespace

ConfigManager::ConfigManager(WorkerGroup &workers)
    : workers_(workers), fd_inventory_(::opendir("/proc/self/fd")) {}

std::expected<ConfigManager::FdBudget, std::string_view>
ConfigManager::observe_fd_budget(uint64_t candidate_listeners,
                                 uint64_t max_observations) {
  rlimit nofile{};
  if (!fd_inventory_ || ::getrlimit(RLIMIT_NOFILE, &nofile) != 0 ||
      nofile.rlim_cur == RLIM_INFINITY) {
    return std::unexpected("cannot establish reload FD budget");
  }
  uint64_t occupied = 0;
  uint64_t observed = 0;
  ::rewinddir(fd_inventory_.get());
  for (;;) {
    errno = 0;
    const auto *entry = ::readdir(fd_inventory_.get());
    if (!entry) {
      if (errno != 0) {
        return std::unexpected("cannot inventory reload FDs");
      }
      break;
    }
    const std::string_view name(entry->d_name);
    uint64_t fd{};
    const auto [end, error] =
        std::from_chars(name.data(), name.data() + name.size(), fd);
    if (error == std::errc{} && end == name.data() + name.size()) {
      if (observed == max_observations) {
        return std::unexpected("FD diagnostic observation bound reached");
      }
      ++observed;
      occupied += fd < nofile.rlim_cur;
    }
  }

  // The inventory covers fixed FDs and old roots/listeners, including retired
  // listeners. Racing producers are charged at their full independent ceiling
  // even when an existing FD was already included in the inventory.
  // One extra accepted control socket can be rejected before finding a slot.
  // The writer can reopen its log. Main's diagnostic FD is already open.
  constexpr uint64_t control_fds = ControlServer::kMaxClients + 1 + 1;
  // Only this mutation can add listeners. Every existing accept credit owns a
  // listener FD that remains installed until the target and cancel CQEs
  // retire. A live listener present at the end of enumeration was present at
  // its entry. Count all entries here, also FDs above a lowered soft limit.
  const uint64_t accept_fds =
      std::min(observed + candidate_listeners,
               uint64_t{kMaxListenersPerWorker} * workers_.size());
  return FdBudget{
      nofile.rlim_cur, nofile.rlim_max,
      observed,        occupied,
      accept_fds,      workers_.serving_fds_per_worker_ * workers_.size(),
      control_fds};
}

std::expected<void, std::string>
ConfigManager::check_fd_budget(uint64_t candidate_fds,
                               uint64_t candidate_listeners) {
  if (!have_runtime_ || candidate_fds == 0) {
    return {};
  }
  auto budget = observe_fd_budget(candidate_listeners, UINT64_MAX);
  if (!budget) {
    return std::unexpected(std::string(budget.error()));
  }
  if (candidate_fds > budget->available()) {
    return std::unexpected(std::format(
        "insufficient reload FD budget before allocation: requested={} "
        "available={} soft_limit={} occupied={} protected_accept={} "
        "protected_serving={} protected_control={}",
        candidate_fds, budget->available(), budget->soft, budget->occupied,
        budget->accept, budget->serving, budget->control));
  }
  return {};
}

std::shared_ptr<const ConfigSnapshot> ConfigManager::current() const {
  std::lock_guard lock(workers_.state_);
  return current_;
}

std::pair<std::shared_ptr<const ConfigSnapshot>, InstallationStatus>
ConfigManager::publication_status() const {
  std::lock_guard lock(workers_.state_);
  const auto &attempt = workers_.pending_;
  if (!attempt) {
    return {current_, workers_.installation_};
  }
  std::lock_guard decision(attempt->mutex);
  return {current_, attempt->decision == ReloadDecision::Committed
                        ? attempt->installation_status()
                        : workers_.installation_};
}

void ConfigManager::reap_reload() {
  std::lock_guard mutation(workers_.mutation_);
  reap_reload_locked();
}

void ConfigManager::reap_reload_locked() {
  std::shared_ptr<ListenerReload> finished;
  {
    std::lock_guard state(workers_.state_);
    auto &attempt = workers_.pending_;
    if (attempt) {
      std::lock_guard decision(attempt->mutex);
      if (!terminal(*attempt)) {
        return;
      }
      if (attempt->decision == ReloadDecision::Committed) {
        workers_.installation_ = attempt->installation_status();
      }
      finished = std::move(attempt);
    }
  }
  if (!finished && workers_.generations_.retained() ==
                       (workers_.generations_.published() != 0 ? 1U : 0U)) {
    return;
  }
  const bool committed =
      finished && finished->decision == ReloadDecision::Committed;
  auto tls_control = OpenSslControlScope::acquire();
  if (finished) {
    finished->release_runtime();
    finished.reset();
  }
  if (committed) {
    workers_.retired_tickets_.reset();
  }
  if (!workers_.tls_initialized_ || tls_control) {
    workers_.generations_.collect();
  }
}

void ConfigManager::post_tickets(const OpenSslTicketKeys *keys) {
  for (std::size_t w = 0; w < workers_.size(); ++w) {
    if (!workers_.mailbox(w).post_tickets(ApplyTickets{keys, ticket_ack_})) {
      ticket_ack_->complete(false);
    }
  }
}

std::expected<bool, std::string> ConfigManager::rotate_tickets(TimePoint now) {
  std::unique_lock mutation(workers_.mutation_, std::try_to_lock);
  if (!mutation) {
    return false;
  }
  reap_reload_locked();
  {
    std::lock_guard state(workers_.state_);
    if (workers_.stopping_ || workers_.pending_) {
      return false;
    }
  }
  auto &current = workers_.tickets_;
  if (!current || (ticket_ack_ && !ticket_ack_->done())) {
    return false;
  }
  auto control = OpenSslControlScope::acquire();
  if (!control) {
    return std::unexpected("cannot attach the OpenSSL control arena");
  }
  workers_.retired_tickets_.reset();
  if (!current->rotation_due(now)) {
    return false;
  }
  auto next = OpenSslTicketKeys::prepare(now, current->policy(), current.get());
  if (!next) {
    return std::unexpected(
        next.error().code == Errc::Overloaded
            ? "TLS ticket keys: OpenSSL control arena exhausted"
            : "cannot prepare TLS ticket keys");
  }
  ticket_ack_ =
      std::make_shared<ReloadAck>(static_cast<uint32_t>(workers_.size()));
  workers_.retired_tickets_ = std::move(current);
  current = std::move(*next);
  post_tickets(current.get());
  return true;
}

std::expected<ReloadReport, std::string>
ConfigManager::apply(ParsedConfig parsed) try {
  std::lock_guard mutation(workers_.mutation_);
  return apply_locked(std::move(parsed));
} catch (const std::bad_alloc &) {
  return std::unexpected("out of memory");
}

std::expected<ReloadReport, std::string>
ConfigManager::reload_file(const std::string &path) try {
  std::lock_guard mutation(workers_.mutation_);
  reap_reload_locked();
  {
    std::lock_guard state(workers_.state_);
    if (workers_.stopping_) {
      return std::unexpected("shutdown requested");
    }
    if (workers_.pending_) {
      return std::unexpected("reload busy: previous attempt is pending");
    }
  }
  if (auto funded = check_fd_budget(1); !funded) {
    return std::unexpected(std::move(funded.error()));
  }
  auto parsed = load_config_file(path);
  if (!parsed) {
    return std::unexpected(std::move(parsed.error()));
  }
  return apply_locked(std::move(*parsed));
} catch (const std::bad_alloc &) {
  return std::unexpected("out of memory");
}

std::expected<ReloadReport, std::string>
ConfigManager::apply_locked(ParsedConfig parsed) {
  reap_reload_locked();
  {
    std::lock_guard state(workers_.state_);
    if (workers_.stopping_) {
      return std::unexpected("shutdown requested");
    }
    if (workers_.pending_) {
      return std::unexpected("reload busy: previous attempt is pending");
    }
  }

  // 1-2. Validate and check settings fixed for the process lifetime.
  const auto *running =
      have_runtime_ && parsed.runtime == runtime_ ? &runtime_ : nullptr;
  if (auto v = validate_config(parsed, running); !v) {
    return std::unexpected(std::move(v.error()));
  }
  if (have_runtime_) {
    if (auto reason = runtime_change(runtime_, parsed.runtime);
        !reason.empty()) {
      return std::unexpected(std::move(reason));
    }
    if (parsed.access_log != access_log_) {
      const auto &log = parsed.access_log;
      if (log.path != access_log_.path) {
        return std::unexpected(
            std::format("the [access_log] section changed: path '{}' -> '{}': "
                        "restart required",
                        access_log_.path, log.path));
      }
      return std::unexpected(std::format(
          "the [access_log] section changed: rotate_bytes {} -> {}, "
          "rotate_files {} -> {}: restart required",
          access_log_.rotate_bytes, log.rotate_bytes, access_log_.rotate_files,
          log.rotate_files));
    }
  }
  if (next_generation_ == 0) {
    return std::unexpected(
        "config generation exhausted at UINT64_MAX: restart required");
  }
  if (!workers_.running()) {
    return std::unexpected("workers are not running");
  }
  if (workers_.size() != parsed.runtime.workers) {
    return std::unexpected("worker count mismatch");
  }
  auto &generations = workers_.generations_;
  const auto exhausted = [&generations](uint64_t bytes) {
    return std::unexpected(std::format(
        "generation retention exhausted: retained={} capacity={} "
        "reserved_bytes={} available_bytes={} requested_bytes{}{}",
        generations.retained(), ConfigGenerations::kCapacity,
        generations.reserved_bytes(),
        ConfigGenerations::kByteCapacity - generations.reserved_bytes(),
        bytes > ConfigGenerations::kByteCapacity ? ">" : "=",
        std::min(bytes, ConfigGenerations::kByteCapacity)));
  };
  const auto estimate = ConfigGenerations::reservation(parsed);
  if (!generations.admit(estimate)) {
    return exhausted(estimate);
  }
  std::optional<OpenSslControlScope> tls_control;
  ConfigGenerations::Record record;
  record.pin_routes(parsed.routes);
  // Untrusted owners are gone. Charge the actual independent capacities,
  // since copying into supported storage can change allocator rounding.
  const auto bytes = ConfigGenerations::reservation(parsed);
  if (!generations.admit(bytes)) {
    return exhausted(bytes);
  }
  record.reserved_bytes = bytes;
  // 3. stable ids: same name AND address keep their id (and their sockets).
  auto next = std::make_shared<ConfigSnapshot>();
  next->limits = parsed.limits;
  next->upstreams.reserve(parsed.upstreams.size());
  next->listeners.reserve(parsed.listeners.size());
  // Upstreams: the name is the identity, so an unchanged name keeps its id.
  for (auto &u : parsed.upstreams) {
    const UpstreamSpec *prev = nullptr;
    if (current_) {
      for (const auto &old : current_->upstreams) {
        if (old.name == u.name) {
          prev = &old;
          break;
        }
      }
    }
    if (!prev && next_upstream_id_ == 0) {
      return std::unexpected(
          "UpstreamId exhausted at UINT32_MAX: restart required");
    }
    u.id = prev ? prev->id : UpstreamId{next_upstream_id_++};
    next->upstreams.push_back(std::move(u));
  }
  next->install_routes(std::move(parsed.routes));
  for (auto &spec : parsed.listeners) {
    if (!spec.upstream.empty()) {
      for (const auto &u :
           next->upstreams) { // validate_config checked it exists
        if (u.name == spec.upstream) {
          spec.upstream_id = u.id;
        }
      }
    }
    const ListenerSpec *prev = nullptr;
    if (current_) {
      for (const auto &old : current_->listeners) {
        if (old.name == spec.name && old.address == spec.address) {
          prev = &old;
          break;
        }
      }
    }
    if (prev != nullptr) {
      // A kept socket retains its bound endpoint, including an ephemeral port.
      spec.endpoint = prev->endpoint;
    }
    if (!prev && next_listener_id_ == 0) {
      return std::unexpected(
          "ListenerId exhausted at UINT32_MAX: restart required");
    }
    spec.id = prev ? prev->id : ListenerId{next_listener_id_++};
    spec.connection_id = prev ? prev->connection_id : spec.id;
    next->listeners.push_back(std::move(spec));
  }
  next->generation = next_generation_;

  const bool have_certificates = !parsed.certificate_sets.empty();
  const auto tls_enabled = [](const ConfigSnapshot &snapshot) {
    return std::ranges::any_of(snapshot.listeners, [](const ListenerSpec &s) {
      return !s.tls.empty();
    });
  };
  const bool enabling_tls =
      tls_enabled(*next) && (!current_ || !tls_enabled(*current_));
  next->certificate_sets = std::move(parsed.certificate_sets);

  ConfigSnapshot empty;
  ConfigDiff diff = diff_snapshots(current_ ? *current_ : empty, *next);

  const std::size_t n = workers_.size();
  record.generation = next->generation;
  const auto snapshot = record.lend_snapshot(next);
  auto attempt = std::make_shared<ListenerReload>(n);
  attempt->base_generation = current_ ? current_->generation : 0;
  attempt->remove = diff.removed;
  attempt->snapshot = snapshot;
  if (enabling_tls) {
    attempt->tls_reservation =
        std::make_shared<ReloadAck>(static_cast<uint32_t>(n));
  }

  // Retain a unique exact outgoing socket when the effective socket policy
  // matches. All listeners currently use the same immutable ListenOptions.
  for (auto &spec : next->listeners) {
    if (std::ranges::find(diff.added, spec.id) == diff.added.end()) {
      continue;
    }
    const ListenerSpec *reuse = nullptr;
    if (current_ && spec.endpoint.port() != 0) {
      for (const auto &old : current_->listeners) {
        if (old.endpoint == spec.endpoint && old.protocol == spec.protocol &&
            std::ranges::find(diff.removed, old.id) != diff.removed.end()) {
          if (reuse) {
            return std::unexpected("ambiguous listener socket replacement");
          }
          reuse = &old;
        }
      }
    }
    if (reuse) {
      attempt->reuse.push_back({reuse->id, spec.id});
      spec.connection_id = reuse->connection_id;
    } else {
      attempt->add.push_back(spec.id);
    }
  }

  std::set<std::string_view> root_paths;
  for (const auto &[name, set] : next->routes) {
    for (const auto &host : set.vhosts) {
      for (const auto *paths : {&host.exact, &host.prefix}) {
        for (const auto &[path, action] : *paths) {
          if (const auto *file = std::get_if<StaticRoute>(&action)) {
            root_paths.insert(file->root);
          }
        }
      }
    }
  }

  // PEM chain and key files are opened serially by the built-in TLS backend.
  // Reserve its input FD and one entropy device fallback alongside the peak.
  const uint64_t tls_fds = have_certificates ? 2 : 0;
  const uint64_t listener_fds = n * uint64_t{attempt->add.size()};
  attempt->candidate_fds = listener_fds + root_paths.size() + tls_fds;
  if (auto funded = check_fd_budget(attempt->candidate_fds, listener_fds);
      !funded) {
    return std::unexpected(std::move(funded.error()));
  }

  std::shared_ptr<const PreparedTls> certificates;
  if (have_certificates || workers_.tls_initialized_) {
    const auto slots = parsed.runtime.tls_sessions_per_worker;
    auto control = start_tls_preparation(slots ? workers_.size() : 0, slots);
    if (!control) {
      return std::unexpected(std::move(control.error()));
    }
    tls_control.emplace(std::move(*control));
    workers_.tls_initialized_ = true;
    auto prepared = prepare_certificates(next->certificate_sets);
    if (!prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    certificates = std::move(*prepared);
  }
  attempt->certificates = certificates;
  record.certificates = certificates;
  record.pin_certificates();
  auto roots = std::make_shared<StaticRoots>();
  for (const auto path : root_paths) {
    auto root = StaticFileRoot::open(path);
    if (!root) {
      return std::unexpected(
          std::format("static root '{}': open failed (errno {})", path,
                      root.error().sys));
    }
    roots->directories.emplace(std::string(path), std::move(*root));
  }
  attempt->roots = roots;
  record.roots = roots;
  for (auto &worker : attempt->workers) {
    worker.upstreams = UpstreamPool::prepare(*next);
    worker.fds.reserve(attempt->add.size());
  }
  const auto check_overlap = [&](const ListenerSpec &spec) -> std::string {
    if (current_) {
      for (const auto &old : current_->listeners) {
        if (listener_overlap(spec.endpoint, old.endpoint)) {
          return std::format("listener '{}' overlaps active listener '{}'",
                             spec.name, old.name);
        }
      }
    }
    for (const auto &other : next->listeners) {
      if (other.id != spec.id &&
          listener_overlap(spec.endpoint, other.endpoint)) {
        return std::format("listener '{}' overlaps candidate listener '{}'",
                           spec.name, other.name);
      }
    }
    return {};
  };
  for (const auto id : attempt->add) {
    auto spec = std::ranges::find(next->listeners, id, &ListenerSpec::id);
    if (auto conflict = check_overlap(*spec); !conflict.empty()) {
      return std::unexpected(std::move(conflict));
    }
    for (std::size_t w = 0; w < n; ++w) {
      auto fd = bind_tcp_listener(spec->endpoint, ListenOptions{});
      if (!fd) {
        return std::unexpected(
            std::format("listener '{}' ({}): cannot bind (errno {})",
                        spec->name, spec->address, fd.error().sys));
      }
      if (spec->endpoint.port() == 0) {
        auto endpoint = local_endpoint(fd->get());
        if (!endpoint || endpoint->port() == 0) {
          return std::unexpected(
              "could not determine the prepared listener port");
        }
        spec->endpoint = *endpoint;
        if (auto conflict = check_overlap(*spec); !conflict.empty()) {
          return std::unexpected(std::move(conflict));
        }
      }
      attempt->workers[w].fds.push_back(std::move(*fd));
    }
  }

  OpenSslTicketKeys::Owner tickets;
  if (tls_enabled(*next)) {
    auto prepared = OpenSslTicketKeys::prepare(Clock::now(), next_generation_);
    if (!prepared) {
      return std::unexpected(
          prepared.error().code == Errc::Overloaded
              ? "TLS ticket keys: OpenSSL control arena exhausted"
              : "cannot prepare TLS ticket keys");
    }
    tickets = std::move(*prepared);
  }

  const auto deadline = Clock::now() + parsed.runtime.reload_ack_timeout;
  while (ticket_ack_ && !ticket_ack_->done() && Clock::now() < deadline) {
    {
      std::lock_guard state(workers_.state_);
      if (workers_.stopping_) {
        return std::unexpected("shutdown requested");
      }
    }
    std::this_thread::sleep_for(Millis{1});
  }
  if (ticket_ack_ && (!ticket_ack_->done() || ticket_ack_->failures() != 0)) {
    return std::unexpected("previous TLS ticket publication is incomplete");
  }
  workers_.retired_tickets_.reset();
  attempt->withdraw_tickets = workers_.tickets_ != nullptr;
  attempt->tickets = tickets.get();

  const auto abort = [&] {
    {
      std::lock_guard decision(attempt->mutex);
      attempt->decision = ReloadDecision::Aborted;
    }
    for (std::size_t w = 0; w < n; ++w) {
      // Workers never access this part of an aborted payload.
      attempt->workers[w].fds.clear();
      (void)workers_.mailbox(w).notify();
    }
  };
  {
    std::lock_guard state(workers_.state_);
    if (workers_.stopping_) {
      return std::unexpected("shutdown requested");
    }
    // The full ownership record and its credits precede mailbox delivery.
    generations.stage(std::move(record));
    attempt->admitted = true;
    workers_.pending_ = attempt;
  }
  std::size_t claimed = 0;
  for (; claimed < n; ++claimed) {
    if (!workers_.mailbox(claimed).reserve_reload(attempt)) {
      break;
    }
  }
  if (claimed != n) {
    {
      std::lock_guard decision(attempt->mutex);
      for (std::size_t w = claimed; w < n; ++w) {
        attempt->workers[w].state = ReloadState::Aborted;
      }
    }
    abort();
    return std::unexpected("reload delivery capacity unavailable");
  }

  {
    std::lock_guard decision(attempt->mutex);
    if (attempt->decision == ReloadDecision::Holding) {
      attempt->decision = ReloadDecision::Preparing;
    }
  }

  for (std::size_t w = 0; w < n; ++w) {
    if (!workers_.mailbox(w).notify()) {
      abort();
      return std::unexpected("reload prepare notification failed");
    }
  }

  const char *failure = nullptr;
  std::optional<std::size_t> rejected_worker;
  ListenerDemand rejected_demand;
  while (true) {
    {
      std::lock_guard decision(attempt->mutex);
      if (attempt->decision == ReloadDecision::Aborted) {
        failure = "reload preparation aborted";
      } else {
        for (std::size_t w = 0; w < n; ++w) {
          const auto &worker = attempt->workers[w];
          if (worker.state == ReloadState::Rejected) {
            failure = worker.failure;
            rejected_worker = w;
            rejected_demand = worker.listener_demand;
            break;
          }
        }
      }
      if (failure || ready(*attempt)) {
        break;
      }
    }
    if (Clock::now() >= deadline) {
      failure = "reload preparation timed out";
      break;
    }
    std::this_thread::sleep_for(Millis{1});
  }
  if (failure) {
    abort();
    if (rejected_worker) {
      const auto &d = rejected_demand;
      return std::unexpected(std::format(
          "{}: worker={} listener_requested={} listener_peak={} "
          "listener_capacity={} listener_active={} listener_retiring={} "
          "listener_prepared={} tls_sessions_per_worker={}",
          failure, *rejected_worker, attempt->add.size(),
          d.active + d.retiring + d.prepared + attempt->add.size(), d.capacity,
          d.active, d.retiring, d.prepared,
          parsed.runtime.tls_sessions_per_worker));
    }
    return std::unexpected(failure);
  }

  for (auto &worker : attempt->workers) {
    for (const auto &fd : worker.fds) {
      if (auto result = start_listening(fd.get(), ListenOptions{}); !result) {
        abort();
        return std::unexpected(std::format("listener listen failed (errno {})",
                                           result.error().sys));
      }
    }
  }

  bool published = false;
  {
    std::lock_guard state(workers_.state_);
    std::lock_guard decision(attempt->mutex);
    if (!workers_.stopping_ && attempt->decision == ReloadDecision::Preparing) {
      current_ = snapshot;
      generations.publish(*snapshot);
      workers_.retired_tickets_ = std::move(workers_.tickets_);
      workers_.tickets_ = std::move(tickets);
      ++next_generation_;
      attempt->decision = ReloadDecision::Committed;
      published = true;
    }
  }
  if (!published) {
    abort();
    return std::unexpected("reload preparation aborted");
  }
  if (!have_runtime_) {
    runtime_ = std::move(parsed.runtime);
    access_log_ = std::move(parsed.access_log);
    have_runtime_ = true;
  }

  for (std::size_t w = 0; w < n; ++w) {
    (void)workers_.mailbox(w).notify();
  }
  const auto ack_deadline = Clock::now() + runtime_.reload_ack_timeout;
  bool acked = false;
  while (true) {
    {
      std::lock_guard decision(attempt->mutex);
      if (terminal(*attempt)) {
        acked = attempt->installation_status() == InstallationStatus::Applied;
        break;
      }
    }
    bool stopping;
    {
      std::lock_guard state(workers_.state_);
      stopping = workers_.stopping_;
    }
    if (stopping || Clock::now() >= ack_deadline) {
      break;
    }
    std::this_thread::sleep_for(Millis{1});
  }
  attempt.reset();
  reap_reload_locked();
  return ReloadReport{next->generation, std::move(diff), acked,
                      have_certificates ? next->generation : 0};
}

} // namespace Coring5
