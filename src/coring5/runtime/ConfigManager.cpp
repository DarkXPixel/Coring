#include "coring5/runtime/ConfigManager.hpp"

#include "coring5/handlers/StaticFileRoot.hpp"
#include "coring5/net/ListenSocket.hpp"
#include <algorithm>
#include <format>
#include <optional>

namespace Coring5 {

std::shared_ptr<const ConfigSnapshot> ConfigManager::current() const {
  std::lock_guard lock(mtx_);
  return current_;
}

void ConfigManager::retire_route_text(
    const std::shared_ptr<const ConfigSnapshot> &old) {
  std::erase_if(retired_text_,
                [](const auto &text) { return text.use_count() == 1; });
  if (!old) {
    return;
  }
  // On an ack timeout a worker may still start a response from this snapshot.
  const bool snapshot_in_use = old.use_count() > 1;
  const auto retain = [this, snapshot_in_use](const auto &text) {
    if (text && (snapshot_in_use || text.use_count() > 1)) {
      retired_text_.insert(text);
    }
  };
  for (const auto &[name, set] : old->routes) {
    for (const auto &host : set.vhosts) {
      for (const auto *paths : {&host.exact, &host.prefix}) {
        for (const auto &[path, action] : *paths) {
          if (const auto *respond = std::get_if<RespondRoute>(&action)) {
            retain(respond->text);
          } else if (const auto *redirect = std::get_if<RedirectRoute>(&action)) {
            retain(redirect->text);
          }
        }
      }
    }
  }
}

void ConfigManager::post_tickets(const OpenSslTicketKeys *keys) {
  ticket_ack_ =
      std::make_shared<ReloadAck>(static_cast<uint32_t>(workers_.size()));
  for (std::size_t w = 0; w < workers_.size(); ++w) {
    workers_.mailbox(w).post(ApplyTickets{keys, ticket_ack_});
  }
}

std::expected<void, std::string> ConfigManager::pause_tickets() {
  // Do not pile up generations behind a stalled worker.
  if (ticket_ack_ && !ticket_ack_->wait_for(runtime_.reload_ack_timeout)) {
    return std::unexpected("previous TLS ticket publication timed out");
  }
  workers_.retired_tickets_.reset();
  if (!tickets_paused_) {
    post_tickets(nullptr);
    tickets_paused_ = true;
  }
  if (!ticket_ack_->wait_for(runtime_.reload_ack_timeout) ||
      ticket_ack_->failures() != 0) {
    // Keep serving the old configuration. Maintenance restores its tickets
    // once every worker has processed the pause.
    return std::unexpected("could not pause TLS tickets on every worker");
  }
  return {};
}

std::expected<bool, std::string> ConfigManager::rotate_tickets(TimePoint now) {
  std::lock_guard lock(mtx_);
  auto &current = workers_.tickets_;
  if (!current || (ticket_ack_ && !ticket_ack_->done()) ||
      (!workers_.retired_tickets_ && !tickets_paused_ &&
       !current->rotation_due(now))) {
    return false;
  }
  auto control = OpenSslControlScope::acquire();
  if (!control) {
    return std::unexpected("cannot attach the OpenSSL control arena");
  }
  workers_.retired_tickets_.reset();
  if (current->rotation_due(now)) {
    auto next =
        OpenSslTicketKeys::prepare(now, current->policy(), current.get());
    if (!next) {
      return std::unexpected(
          next.error().code == Errc::Overloaded
              ? "TLS ticket keys: OpenSSL control arena exhausted"
              : "cannot prepare TLS ticket keys");
    }
    workers_.retired_tickets_ = std::move(current);
    current = std::move(*next);
  } else if (!tickets_paused_) {
    return false;
  }
  post_tickets(current.get());
  tickets_paused_ = false;
  return true;
}

std::expected<ReloadReport, std::string>
ConfigManager::apply(ParsedConfig parsed) {
  std::lock_guard lock(mtx_);

  // 1-2. Validate and check settings fixed for the process lifetime.
  if (auto v = validate_config(parsed, have_runtime_ ? &runtime_ : nullptr);
      !v) {
    return std::unexpected(std::move(v.error()));
  }
  if (have_runtime_ && !(parsed.runtime == runtime_)) {
    return std::unexpected("the [runtime] section changed: restart required");
  }
  if (have_runtime_ && parsed.access_log != access_log_) {
    return std::unexpected("the [access_log] section changed: restart required");
  }
  if (have_runtime_ &&
      static_cast<uint64_t>(parsed.limits.max_head_bytes) +
              parsed.runtime.buffer_size >
          runtime_.http1_stage_effective) {
    return std::unexpected(
        "[limits] max_head_bytes + [runtime] buffer_size exceeds the HTTP/1 "
        "stage size workers started with (http1_stage_bytes): restart required");
  }
  if (!have_runtime_ && !workers_.running()) {
    return std::unexpected("workers are not running");
  }
  if (workers_.size() != parsed.runtime.workers) {
    return std::unexpected("worker count mismatch");
  }
  // Pools were sized from the FIRST configuration. Reject, before any worker
  // is touched (invariant I5), a reload whose listeners do not fit them.
  if (auto fit = check_pools_fit(have_runtime_ ? runtime_ : parsed.runtime,
                                 parsed.listeners);
      !fit) {
    return std::unexpected(std::move(fit.error()));
  }

  // 3. stable ids: same name AND address keep their id (and their sockets).
  auto next = std::make_shared<ConfigSnapshot>();
  next->limits = parsed.limits;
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
    u.id = prev != nullptr ? prev->id : UpstreamId{next_upstream_id_++};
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
    spec.id = prev != nullptr ? prev->id : ListenerId{next_listener_id_++};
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
  std::optional<OpenSslControlScope> tls_control;
  std::shared_ptr<const PreparedTls> certificates;
  if (have_certificates || workers_.tls_initialized_) {
    const auto slots = parsed.runtime.tls_sessions_per_worker;
    auto control = start_tls_preparation(slots ? workers_.size() : 0, slots);
    if (!control) {
      return std::unexpected(std::move(control.error()));
    }
    tls_control.emplace(std::move(*control));
    workers_.tls_initialized_ = true;
    auto prepared = workers_.tls_generations_.prepare(parsed.certificate_sets);
    if (!prepared) {
      return std::unexpected(std::move(prepared.error()));
    }
    certificates = std::move(*prepared);
  }
  next->certificate_sets = std::move(parsed.certificate_sets);

  ConfigSnapshot empty;
  ConfigDiff diff = diff_snapshots(current_ ? *current_ : empty, *next);

  // 4. Prepare static roots, upstreams and sockets for new listeners.
  const std::size_t n = workers_.size();
  std::vector<ApplyConfig> msgs(n);
  auto ack = std::make_shared<ReloadAck>(static_cast<uint32_t>(n));
  auto roots = std::make_shared<StaticRoots>();
  for (const auto &[name, set] : next->routes) {
    for (const auto &host : set.vhosts) {
      for (const auto *paths : {&host.exact, &host.prefix}) {
        for (const auto &[path, action] : *paths) {
          const auto *file = std::get_if<StaticRoute>(&action);
          if (!file || roots->directories.contains(file->root)) {
            continue;
          }
          auto root = StaticFileRoot::open(file->root);
          if (!root) {
            return std::unexpected(
                std::format("static root '{}': open failed (errno {})",
                            file->root, root.error().sys));
          }
          roots->directories.emplace(file->root, std::move(*root));
        }
      }
    }
  }
  for (auto &m : msgs) {
    m.roots = roots;
    m.upstreams = UpstreamPool::prepare(*next);
    m.snapshot = next;
    m.certificates = certificates;
    m.remove = diff.removed;
    m.ack = ack;
  }
  for (ListenerId id : diff.added) {
    ListenerSpec *spec = nullptr;
    for (auto &l : next->listeners) {
      if (l.id == id) {
        spec = &l;
      }
    }
    if (spec == nullptr) {
      return std::unexpected(
          std::format("no listener spec for newly added id {}", id.value));
    }
    Endpoint ep = spec->endpoint;
    for (std::size_t w = 0; w < n; ++w) {
      auto fd = create_tcp_listener(ep, ListenOptions{});
      if (!fd) {
        return std::unexpected(
            std::format("listener '{}' ({}): cannot bind (errno {})",
                        spec->name, spec->address, fd.error().sys));
      }
      if (w == 0 && ep.port() == 0) {
        // Port 0: every worker must share the SAME ephemeral port.
        if (auto bound = local_endpoint(fd->get())) {
          ep = *bound;
          spec->endpoint = *bound;
        }
      }
      msgs[w].add.push_back(ListenerFd{id, std::move(*fd)});
    }
  }

  // Reserve on each issuing thread before publishing. Hold the reservation
  // through delivery even if the apply acknowledgement times out.
  if (enabling_tls) {
    auto reservation = std::make_shared<ReloadAck>(static_cast<uint32_t>(n));
    for (std::size_t w = 0; w < n; ++w) {
      workers_.mailbox(w).post(PrepareTls{reservation});
    }
    if (!reservation->wait_for(parsed.runtime.reload_ack_timeout)) {
      return std::unexpected("TLS worker preparation timed out");
    }
    if (reservation->failures() != 0) {
      return std::unexpected(
          std::format("{} worker(s) could not prepare TLS resources",
                      reservation->failures()));
    }
    for (auto &m : msgs) {
      m.tls_reservation = reservation;
    }
  }

  // Treat every successfully prepared TLS reload as a policy boundary.
  // Generate fresh keys first, then withdraw old keys on all workers before
  // making any new policy visible. This also covers accepted ClientHellos
  // that have not yet made a resumption decision on the old policy.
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
  if (workers_.tickets_) {
    if (auto pause = pause_tickets(); !pause) {
      return std::unexpected(std::move(pause.error()));
    }
  }
  workers_.tickets_ = std::move(tickets);
  tickets_paused_ = false;
  ticket_ack_ = workers_.tickets_ ? ack : nullptr;
  for (auto &m : msgs) {
    m.tickets = workers_.tickets_.get();
  }

  // 5-6. publish.
  if (tls_control) {
    workers_.tls_generations_.publish(certificates);
  }
  for (std::size_t w = 0; w < n; ++w) {
    workers_.mailbox(w).post(std::move(msgs[w]));
  }

  // 7. wait. A timeout is reported; workers still converge on their own.
  const bool acked = ack->wait_for(parsed.runtime.reload_ack_timeout);

  // 8. retire the old snapshot on THIS thread.
  auto old = std::move(current_);
  current_ = std::move(next);
  current_roots_ = std::move(roots);
  if (!have_runtime_) {
    runtime_ = parsed.runtime; // keeps the pool capacities workers started with
    access_log_ = std::move(parsed.access_log);
  }
  have_runtime_ = true;
  ++next_generation_;
  retire_route_text(old);
  old.reset();
  if (tls_control) {
    workers_.tls_generations_.collect();
  }

  if (acked && ack->failures() != 0) {
    return std::unexpected(
        std::format("{} worker(s) failed to apply generation {}",
                    ack->failures(), current_->generation));
  }
  return ReloadReport{current_->generation, std::move(diff), acked,
                      have_certificates ? current_->generation : 0};
}

} // namespace Coring5
