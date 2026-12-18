#pragma once

// Fixed control lanes and an eventfd polled by the issuing worker.

#include "coring5/base/Ack.hpp"
#include "coring5/base/Types.hpp"
#include "coring5/config/Snapshot.hpp"
#include "coring5/io/FdOwner.hpp"
#include "coring5/upstream/UpstreamPool.hpp"
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <variant>
#include <vector>

namespace Coring5 {

struct StaticRoots;
struct PreparedTls;
class OpenSslTicketKeys;

struct ListenerFd {
  ListenerId id;
  FdOwner fd; // this worker's own SO_REUSEPORT socket for the listener
};

// Infallible on the worker (invariant I5): everything that can fail (parse,
// validate, bind) was done by the control thread before this was posted.
struct ApplyConfig {
  std::shared_ptr<const ConfigSnapshot> snapshot;
  std::vector<ListenerFd> add;
  std::vector<ListenerId> remove;
  std::shared_ptr<ReloadAck> ack; // may be null
  std::shared_ptr<const StaticRoots> roots{};
  UpstreamPool upstreams{};
  std::shared_ptr<const PreparedTls> certificates{};
  // Keep a successful preparation reserved through delayed apply delivery.
  std::shared_ptr<ReloadAck> tls_reservation{};
  const OpenSslTicketKeys *tickets{nullptr};
};

struct PrepareTls {
  // If control times out, queued preparations can be skipped and any
  // completed reservations can be retired without a rollback message.
  std::weak_ptr<ReloadAck> reservation;
};

// Control retains the keys from enqueue until workers have switched away
// and acknowledged. A null pointer pauses ticket use for a policy change.
struct ApplyTickets {
  const OpenSslTicketKeys *keys;
  std::shared_ptr<ReloadAck> ack;
};

struct Shutdown {
  Millis drain_timeout{10000};
};

// The attempt object is the delivery identity. A worker retains it until its
// local lane has been released. No response can address a later attempt.
struct ListenerReuse {
  ListenerId old_id;
  ListenerId new_id;
};

enum class ReloadDecision { Holding, Preparing, Aborted, Committed };
enum class ReloadState { Waiting, Ready, Rejected, Applied, Aborted, Stopped };
enum class InstallationStatus { Applied, Pending, Incomplete };

struct ListenerDemand {
  uint32_t active{};
  uint32_t retiring{};
  uint32_t prepared{};
  uint32_t capacity{};
};

struct ReloadWorker {
  ReloadState state{ReloadState::Waiting};
  bool withdrawn{false};
  const char *failure{nullptr};
  ListenerDemand listener_demand;
  // Written on control before Commit; exclusively consumed by this worker
  // after Commit. On Abort only control touches these owners.
  std::vector<FdOwner> fds;
  UpstreamPool upstreams;
};

struct ListenerReload {
  explicit ListenerReload(std::size_t count) : workers(count) {}

  // Call with mutex held, or after all worker references have been released.
  [[nodiscard]] InstallationStatus installation_status() const noexcept;

  std::mutex mutex;
  ReloadDecision decision{ReloadDecision::Holding};
  bool admitted{false};
  std::vector<ReloadWorker> workers;
  uint64_t base_generation{0};
  uint64_t candidate_fds{};
  std::vector<ListenerId> add;
  std::vector<ListenerId> remove;
  std::vector<ListenerReuse> reuse;
  std::shared_ptr<const ConfigSnapshot> snapshot;
  bool withdraw_tickets{false};

private:
  friend class ConfigManager;
  friend class WorkerGroup;
  template <class RingT, class BufferRingT> friend class BasicWorker;

  // Terminal delivery releases runtime backing on control even if a
  // mailbox observer keeps the attempt and its administrative snapshot.
  void release_runtime() noexcept;

  std::shared_ptr<const StaticRoots> roots;
  std::shared_ptr<const PreparedTls> certificates;
  std::shared_ptr<ReloadAck> tls_reservation;
  const OpenSslTicketKeys *tickets{nullptr};
};

#ifdef CORING5_FAKE_RING
using Message = std::variant<ApplyConfig, Shutdown, PrepareTls, ApplyTickets>;
#endif

class Mailbox {
public:
  Mailbox();
  Mailbox(const Mailbox &) = delete;
  Mailbox &operator=(const Mailbox &) = delete;
  ~Mailbox();

  [[nodiscard]] bool valid() const noexcept { return efd_.valid(); }
  [[nodiscard]] int event_fd() const noexcept { return efd_.get(); }

  bool reserve_reload(const std::shared_ptr<ListenerReload> &attempt);
  void release_reload(const ListenerReload *attempt);
  std::shared_ptr<ListenerReload> reload();
  bool post_tickets(ApplyTickets update);
  std::optional<ApplyTickets> take_tickets();
  void post(Shutdown shutdown);
  std::optional<Shutdown> take_shutdown();
  void close();
  [[nodiscard]] bool pending() const noexcept {
    return pending_.load(std::memory_order_acquire);
  }
  bool notify() noexcept;
  void clear_notification() noexcept;

#ifdef CORING5_FAKE_RING
  // Legacy lifecycle fixtures that drive CQ ownership directly.
  void post(Message message);
  void drain(std::vector<Message> &out);
#endif

private:
  void update_pending() noexcept;

  FdOwner efd_;
  std::mutex mtx_;
  std::shared_ptr<ListenerReload> reload_;
  std::optional<ApplyTickets> tickets_;
  std::optional<Shutdown> shutdown_;
  std::atomic<bool> pending_{false};
  bool closed_{false};
#ifdef CORING5_FAKE_RING
  std::vector<Message> fixtures_;
#endif
};

} // namespace Coring5
