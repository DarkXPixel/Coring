#pragma once

// One thread-per-core worker. Constructed AND run on its own thread (invariant
// I1: IORING_SETUP_SINGLE_ISSUER), see WorkerGroup.
//
// Connections live in per-type pools (runtime/ConnPools.hpp, sizes from the
// loaded configuration); there is no polymorphic Connection base class.
//
// The destructor releases resources in dependency order after the run loop
// proves quiescence. Declaration order also keeps connection dependencies
// alive during member construction and destruction.

#include "coring5/base/Types.hpp"
#include "coring5/config/Snapshot.hpp"
#include "coring5/http/ExchangePool.hpp"
#include "coring5/io/FailStop.hpp"
#include "coring5/io/IoContext.hpp"
#include "coring5/io/RingSeam.hpp"
#include "coring5/io/TimerWheel.hpp"
#include "coring5/mem/ChunkPool.hpp"
#include "coring5/mem/HandlePool.hpp"
#include "coring5/net/IdleUpstreams.hpp"
#include "coring5/obs/AccessLog.hpp"
#include "coring5/obs/Metrics.hpp"
#include "coring5/runtime/ConnPools.hpp"
#include "coring5/runtime/Mailbox.hpp"
#include "coring5/tls/OpenSsl.hpp"
#include "coring5/upstream/UpstreamPool.hpp"
#include <expected>
#include <memory>
#include <string>
#include <vector>

namespace Coring5 {

// Each occupied listener slot can hold one outstanding accept FD credit.

class OpenSslCertificateSet;

struct WorkerInit {
  WorkerId id;
  RuntimeConfig runtime;
  int cpu{-1}; // -1: do not pin
  Mailbox *mailbox{nullptr};
  WorkerMetrics *metrics{nullptr};
  AccessLogRing *access_log{nullptr};
};

template <class RingT, class BufferRingT> class BasicWorker {
public:
  explicit BasicWorker(WorkerInit init);
  ~BasicWorker();
  BasicWorker(const BasicWorker &) = delete;
  BasicWorker &operator=(const BasicWorker &) = delete;

  // Pin -> ring -> buffer ring -> connection pools. Runs on the worker.
  [[nodiscard]] std::expected<void, std::string> init();
  // Runs until a Shutdown message has been fully processed.
  void run();
  void abort_start(); // issuing thread, after a rejected startup barrier

private:
  friend class WorkerRingTest;
  void run_once();

  enum class Phase : uint8_t { Running, Draining, Stopping };

  struct ListenerSlot {
    ListenerSlot(ListenerId i, FdOwner f) : id(i), fd(std::move(f)) {}
    ListenerId id;
    FdOwner fd;
    Endpoint endpoint;
    bool staged{false};
    std::shared_ptr<const OpenSslCertificateSet> certificates;
    uint8_t pending_ops{0}; // accept (until a CQE without F_MORE) + cancel
    bool accept_armed{false};
    bool cancel_pending{false};
    bool removing{false};
    CancelQueue<Handle>::Node cancel_retry;
    bool rearm{false}; // accept ended with an error: re-arm on the next tick
#ifdef CORING5_FAKE_RING
    bool legacy_multishot{false};
#endif
  };

  // ---- completion dispatch ----
  void dispatch(const Cqe &cqe);
  void on_connection_cqe(const Cqe &cqe);
  void on_accept(const Cqe &cqe);
  void on_listener_cancel(const Cqe &cqe);
  void on_mailbox(const Cqe &cqe);
  void on_tick(const Cqe &cqe);
  void process_inbox();
  void process_tick();

  // ---- control messages ----
  void prepare_tls(const PrepareTls &msg);
  void process_reload(bool stopping);
  const char *reserve_listeners(const ListenerReload &attempt);
  void discard_listener_reservations();
  void apply_reload(const ListenerReload &attempt, ReloadWorker &payload);
  void install_config(const std::shared_ptr<const ConfigSnapshot> &snapshot,
                      const std::shared_ptr<const StaticRoots> &roots,
                      UpstreamPool &upstreams, const OpenSslTicketKeys *keys);
  void
  install_certificates(const std::shared_ptr<const PreparedTls> &catalogue);
#ifdef CORING5_FAKE_RING
  void apply(ApplyConfig &msg);
#endif
  void begin_shutdown(const Shutdown &msg);

  // ---- helpers ----
  void queue_accept(Handle h, ListenerSlot &slot);
  bool arm_queued_accepts(unsigned budget);
#ifdef CORING5_FAKE_RING
  void arm_accept(Handle h, ListenerSlot &slot); // legacy multishot fixtures
#endif
  void remove_listener(Handle h, ListenerSlot &slot);
  void maybe_free_listener(Handle h, ListenerSlot &slot);
  void stop_infrastructure();
  unsigned retry_cancels();
  void arm_tick();
  void arm_mailbox();
  void drain_exchanges();
  void reap_listeners();
  void reap_closed();
  void retire_tls_if_idle();
  void publish_pool_gauges();
  void publish_capacity();
  void check_shutdown_progress();
  [[noreturn]] void fail_stop(const char *predicate,
                              Error error) const noexcept;
  [[nodiscard]] Handle find_listener(ListenerId id);

  WorkerInit init_;
  std::unique_ptr<RingT> ring_;
  std::unique_ptr<BufferRingT> buffers_;
  std::unique_ptr<TimerWheel> timers_;
  std::shared_ptr<const ConfigSnapshot> snapshot_;
  std::shared_ptr<const StaticRoots> static_roots_;
  std::unique_ptr<IoContext> ctx_;
  // l4 / http1 services. Declared BEFORE connections_ and destroyed AFTER it: a
  // connection's destructor returns its chunks / backend accounting / detaches
  // its exchange. `chunks_` (chunk = buffer_size) feeds relay queues and body
  // streams; `stage_` feeds HTTP/1 sessions. exchanges_ is destroyed before
  // both chunk pools (its streams return chunks).
  ChunkPool chunks_;
  ChunkPool stage_;
  std::unique_ptr<char[]> route_scratch_;
  std::unique_ptr<UpstreamPool> upstreams_;
  IdleUpstreams idle_upstreams_;
  std::unique_ptr<ExchangePool> exchanges_;
  CancelQueue<Handle> listener_cancels_;
  CancelQueue<Handle> listener_accepts_;
  CancelQueue<ConnRef> connection_cancels_;
  std::unique_ptr<HandlePool<ListenerSlot>> listeners_;
  OpenSslTicketState tickets_;
  std::unique_ptr<TlsTransportPool> tls_;
  std::unique_ptr<ConnPools> connections_;

  __kernel_timespec tick_ts_{};
#ifdef CORING5_FAKE_RING
  std::vector<Message> inbox_;
#endif
  uint32_t retiring_listeners_{};
  std::vector<Handle> staged_listeners_;
  std::vector<Handle> closed_listeners_;
  IoRecoveryDeadline recovery_deadline_;
  Phase phase_{Phase::Running};
  bool inbox_ready_{false};
  bool tick_ready_{false};
  bool accept_needs_slot_{false};
  bool done_{false};
  bool tick_armed_{false}; // re-armed from the loop if the SQ was full
  bool mailbox_armed_{false};
  bool mailbox_cancel_{false};
  bool tick_cancel_{false};
  bool mailbox_cancel_issued_{false};
  bool tick_cancel_issued_{false};
  bool ownership_error_{false};
  Error unregister_error_{Errc::Ok, 0};
  TimePoint drain_deadline_{};
  bool initialized_{false};
  std::weak_ptr<ReloadAck> tls_reservation_;
  bool tls_enabled_{false};
  bool openssl_retired_{false};
};

// Match the build-target seam used by IoContext and the protocol pools.
using Worker = BasicWorker<IoRing, IoBufferRing>;

} // namespace Coring5
