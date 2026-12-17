#include "coring5/runtime/Worker.hpp"
#include "coring5/http/Handlers.hpp"
#include "coring5/net/ListenSocket.hpp"
#include "coring5/runtime/ExchangeDelivery.hpp"
#include "coring5/runtime/TlsConfig.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <format>
#include <new>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

namespace Coring5 {

namespace {

constexpr OpTag mailbox_tag = OpTag::make(OpKind::Mailbox, 0, 0);
constexpr OpTag tick_tag = OpTag::make(OpKind::Tick, 0, 0);

bool pin_to_cpu(int cpu) {
  const auto size = CPU_ALLOC_SIZE(kCpuIdCount);
  auto *set = CPU_ALLOC(kCpuIdCount);
  if (!set) {
    return false;
  }
  CPU_ZERO_S(size, set);
  CPU_SET_S(static_cast<std::size_t>(cpu), size, set);
  const bool pinned = ::pthread_setaffinity_np(::pthread_self(), size, set) == 0;
  CPU_FREE(set);
  return pinned;
}

void block_all_signals() {
  sigset_t all;
  sigfillset(&all);
  ::pthread_sigmask(SIG_BLOCK, &all, nullptr); // handled by the main thread
}

__kernel_timespec to_timespec(Millis ms) {
  __kernel_timespec ts{};
  ts.tv_sec = ms.count() / 1000;
  ts.tv_nsec = (ms.count() % 1000) * 1'000'000;
  return ts;
}

} // namespace

template <class RingT, class BufferRingT>
BasicWorker<RingT, BufferRingT>::BasicWorker(WorkerInit init)
    : init_(std::move(init)) {}

template <class RingT, class BufferRingT>
BasicWorker<RingT, BufferRingT>::~BasicWorker() {
  if ((initialized_ && !done_) || tick_armed_ || mailbox_armed_) {
    fail_stop("worker_teardown", Error{Errc::Internal});
  }
  // A pre-arming init failure may still have a registered, unused group.
  if (buffers_ && !done_) {
    recovery_deadline_.arm(kIoRecoveryGrace);
    if (auto result = buffers_->unregister(); !result) {
      fail_stop("startup_unregister", result.error());
    }
  }
  // Slots detach from their backing pools before those pools are released.
  connections_.reset();
  listeners_.reset();
  exchanges_.reset(); // returns body chunks: before chunks_/stage_ go away
  upstreams_.reset();
  stage_ = ChunkPool{};
  chunks_ = ChunkPool{};
  ctx_.reset();
  timers_.reset();
  ring_.reset();
  buffers_.reset();
  // All TLS leases have returned before releasing the backing arena.
  if (tls_) {
    tls_.reset();
    (void)stop_openssl_worker();
  }
}

template <class RingT, class BufferRingT>
std::expected<void, std::string> BasicWorker<RingT, BufferRingT>::init() {
  if (init_.mailbox == nullptr || init_.metrics == nullptr ||
      !init_.mailbox->valid()) {
    return std::unexpected("worker: mailbox/metrics not provided");
  }
  block_all_signals();
  // 1. pin BEFORE any allocation so pages are first-touched on this core/node.
  if (init_.cpu >= 0 && !pin_to_cpu(init_.cpu)) {
    return std::unexpected(std::format("worker {}: cannot pin to cpu {}",
                                       init_.id.value, init_.cpu));
  }

  // 2. ring on the thread that will use it (I1).
  RingConfig rc;
  rc.sq_entries = init_.runtime.ring_sq_entries;
  rc.cq_entries = init_.runtime.ring_cq_entries;
  auto ring = RingT::create(rc);
  if (!ring) {
    return std::unexpected(std::format(
        "worker {}: io_uring setup failed for ring_sq_entries={} "
        "ring_cq_entries={} ({}, errno {}). Kernel >= 6.1 required.",
        init_.id.value, rc.sq_entries, rc.cq_entries,
        to_string(ring.error().code), ring.error().sys));
  }
#ifndef CORING5_FAKE_RING
  if ((*ring)->raw()->sq.ring_entries != rc.sq_entries ||
      (*ring)->raw()->cq.ring_entries != rc.cq_entries) {
    return std::unexpected(
        std::format("worker {}: kernel SQ/CQ size differs from requested {}/{}",
                    init_.id.value, rc.sq_entries, rc.cq_entries));
  }
#endif
  ring_ = std::move(*ring);

  auto bufs = BufferRingT::create(*ring_, 0, init_.runtime.buffer_count,
                                 init_.runtime.buffer_size);
  if (!bufs) {
    return std::unexpected(std::format(
        "worker {}: buffer ring failed for buffer_count={} buffer_size={} B "
        "({}, errno {})",
        init_.id.value, init_.runtime.buffer_count, init_.runtime.buffer_size,
        to_string(bufs.error().code), bufs.error().sys));
  }
  buffers_ = std::move(*bufs);

  timers_ = std::make_unique<TimerWheel>(
      Clock::now(), std::chrono::duration_cast<Nanos>(init_.runtime.tick),
      1024);

  snapshot_ =
      std::make_shared<const ConfigSnapshot>(); // defaults until first apply
  ctx_ = std::make_unique<IoContext>(IoContext{*ring_,
                                               *buffers_,
                                               *timers_,
                                               *init_.metrics,
                                               &snapshot_->limits,
                                               Clock::now(),
                                               {}});
  ctx_->access_log = init_.access_log;

  // Chunk memory (chunk = buffer_size): one lazily-faulted slab per worker,
  // only when an l4 or http1 pool exists. Serves l4 relay queues and HTTP/1
  // body streams. Bounded by construction (queues cannot exceed it).
  upstreams_ = std::make_unique<UpstreamPool>();
  const uint32_t http1_cap = init_.runtime.pool_capacity[pool_index(PoolId::Http1)];
  if (init_.runtime.pool_capacity[pool_index(PoolId::L4)] > 0 || http1_cap > 0) {
    const uint64_t n =
        (static_cast<uint64_t>(init_.runtime.relay_memory_mib) << 20) /
        init_.runtime.buffer_size;
    auto cp =
        ChunkPool::create(init_.runtime.buffer_size, static_cast<uint32_t>(n));
    if (!cp) {
      return std::unexpected(std::format(
          "worker {}: relay chunk pool failed ({}, errno {})", init_.id.value,
          to_string(cp.error().code), cp.error().sys));
    }
    chunks_ = std::move(*cp);
  }
  // HTTP/1: two stages per side, plus egress response trailers, allocated
  // lazily from a noreserve slab. Output must fit the longest valid Location
  // plus its status line and framing even with a small request-head limit.
  if (http1_cap > 0) {
    const uint32_t stage_bytes = init_.runtime.http1_stage_effective != 0
                                     ? init_.runtime.http1_stage_effective
                                     : init_.runtime.buffer_size;
    constexpr uint32_t min_response_stage = kMaxLocationBytes + 128;
    auto sp = ChunkPool::create(std::max(stage_bytes, min_response_stage),
                                5 * http1_cap);
    if (!sp) {
      return std::unexpected(std::format(
          "worker {}: http1 stage pool failed ({}, errno {})", init_.id.value,
          to_string(sp.error().code), sp.error().sys));
    }
    stage_ = std::move(*sp);
    route_scratch_ = std::make_unique_for_overwrite<char[]>(stage_bytes);
    ctx_->route_scratch = {route_scratch_.get(), stage_bytes};
    ctx_->idle_upstreams = &idle_upstreams_;
  }
  exchanges_ = std::make_unique<ExchangePool>(
      http1_cap, chunks_, StreamLimits::from(snapshot_->limits));
  ctx_->upstreams = upstreams_.get();
  ctx_->chunks = &chunks_;
  ctx_->exchanges = exchanges_.get();
  ctx_->stage = &stage_;
  ctx_->snapshot = snapshot_.get();

  listeners_ =
      std::make_unique<HandlePool<ListenerSlot>>(kMaxListenersPerWorker);
  // One pool per connection type, sized from the loaded configuration. A
  // protocol without listeners gets capacity 0 and costs no memory.
  connections_ = std::make_unique<ConnPools>(init_.runtime.pool_capacity);
  ctx_->closed.reserve(connections_->total_capacity());
  closed_listeners_.reserve(kMaxListenersPerWorker);
  staged_listeners_.reserve(kMaxListenersPerWorker);
  ctx_->cancel_retries = &connection_cancels_;

  tick_ts_ = to_timespec(init_.runtime.tick);
  arm_mailbox();
  arm_tick();
  initialized_ = true;
  if (!mailbox_armed_ || !tick_armed_) {
    abort_start();
    return std::unexpected(std::format(
        "worker {}: cannot queue initial ring operations", init_.id.value));
  }
  set(init_.metrics->buffers_free, buffers_->free_count());
  publish_capacity();
  return {};
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::arm_mailbox() {
  mailbox_armed_ =
      ring_->poll_multishot(init_.mailbox->event_fd(), mailbox_tag);
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::arm_tick() {
  // If the SQ is full this stays false and run() retries on the next iteration;
  // the worker never terminates because of SQ exhaustion (invariant I7).
  tick_armed_ = ring_->timeout(&tick_ts_, tick_tag);
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::run() {
  if (!initialized_) {
    return;
  }
  init_.metrics->worker_tid.store(::gettid());
  try {
    while (!done_) {
      run_once();
    }
  } catch (...) {
    // A dispatch exception may leave a partially processed CQ batch. It
    // cannot be replayed and the owners must survive until process exit.
    fail_stop("serving_exception", Error{Errc::Internal});
  }
  init_.metrics->worker_tid.store(0);
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::abort_start() {
  ctx_->now = Clock::now();
  begin_shutdown(Shutdown{Millis{0}});
  check_shutdown_progress();
  run();
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::run_once() {
  // Neither exchange nor TLS continuations need another CQE to run.
  const bool ready = exchanges_->has_ready() || (tls_ && tls_->has_ready());
  constexpr unsigned accept_budget = 32;
  const bool accept_ready = !listener_accepts_.empty() && ring_->has_sq_space();
  auto r = ready || accept_ready || !connection_cancels_.empty() ||
                   !listener_cancels_.empty()
               ? ring_->submit_nowait()
           : phase_ != Phase::Running || !tick_armed_ || !listener_accepts_.empty()
               ? ring_->submit_and_wait_bounded()
               : ring_->submit_and_wait(1);
  if (!r) {
    const int err = r.error().sys;
    if (!(err == EBADR && ring_->lost_entries()) && err != EINTR &&
        err != EBUSY && err != EAGAIN) {
      fail_stop("ring_enter", r.error());
    }
    // Retryable: do NOT skip the rest of the iteration. EBUSY means the
    // kernel could not flush CQ-overflow entries or accept more work until
    // the application reaps; skipping the reap below would livelock. Timers
    // and housekeeping must also keep running after EINTR. Unsubmitted SQEs
    // stay queued and go out with the next submit.
    ring_->flush_events(); // make overflowed CQEs visible to the reap below
  }

  const auto t0 = Clock::now();
  ctx_->now = t0;
  unsigned accept_visits = accept_budget;
  bool accept_progress = false;
  if (accept_needs_slot_ && phase_ == Phase::Running &&
      !ring_->lost_entries() && ring_->has_sq_space()) {
    // A previous full SQ can repeatedly be refilled by CQ callbacks. Claim
    // one newly freed entry before those callbacks, then batch the rest
    // after admitted I/O and infrastructure as usual.
    accept_progress = arm_queued_accepts(1);
    --accept_visits;
  }

  const unsigned n = ring_->reap([this](const Cqe &c) { dispatch(c); });
  inc(init_.metrics->cqes, n);
  ownership_error_ |= ring_->lost_entries();
  if (ownership_error_ && phase_ == Phase::Running) {
    begin_shutdown(Shutdown{Millis{0}});
  }
  process_inbox();
  const bool tick = std::exchange(tick_ready_, false);
  if (tick) {
    process_tick();
  }

  timers_->advance(t0, [this](TimerNode &node) {
    if (!connections_->on_timer(*ctx_, node.pool, node.owner, node.kind)) {
      inc(init_.metrics->stale_events); // would mean a leaked TimerNode
    }
  });

  drain_exchanges(); // before reap_closed(): may close connections
  if (tls_) {
    tls_->expire_retired(ctx_->now, [this](ConnRef owner) {
      connections_->expire_tls(*ctx_, owner);
    });
    tickets_.now = Clock::now();
    tls_->drain([this](ConnRef owner) {
      if (!connections_->on_tls(*ctx_, owner)) {
        inc(init_.metrics->stale_events);
      }
    });
  }

  if (phase_ == Phase::Stopping) {
    stop_infrastructure();
  }
  (void)retry_cancels();
  reap_closed();
  retire_tls_if_idle();
  buffers_->publish(); // one tail store per iteration
  check_shutdown_progress();
  if (phase_ != Phase::Stopping) {
    if (!tick_armed_) {
      arm_tick();
    }
    if (!mailbox_armed_) {
      arm_mailbox();
    }
  }
  if (phase_ == Phase::Running) {
    const bool batched = arm_queued_accepts(accept_visits);
    accept_needs_slot_ =
        !listener_accepts_.empty() && !accept_progress && !batched;
  }

  if (tick) {
    publish_capacity();
  }
  inc(init_.metrics->loop_iterations);
  set(init_.metrics->buffers_free, buffers_->free_count());
  set(init_.metrics->relay_chunks_in_use, chunks_.in_use());
  set(init_.metrics->relay_chunks_peak, chunks_.peak_in_use());
  set(init_.metrics->sq_full, ring_->sq_full_events());
  if (ring_->cq_overflowed()) {
    inc(init_.metrics->cq_overflow);
  }
  init_.metrics->loop_ns.record(static_cast<uint64_t>(
      std::chrono::duration_cast<Nanos>(Clock::now() - t0).count()));
}

// ---------------------------------------------------------------- dispatch

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::dispatch(const Cqe &cqe) {
  switch (cqe.tag.kind()) {
  case OpKind::Accept:
    on_accept(cqe);
    return;
  case OpKind::Mailbox:
    on_mailbox(cqe);
    return;
  case OpKind::Tick:
    on_tick(cqe);
    return;
  case OpKind::Nop:
    return; // placeholder SQE (see Ring::connect_with_timeout): no owner
  case OpKind::Cancel:
    if (cqe.tag.aux() == kAuxMailboxCancel || cqe.tag.aux() == kAuxTickCancel) {
      auto &pending =
          cqe.tag.aux() == kAuxMailboxCancel ? mailbox_cancel_ : tick_cancel_;
      ownership_error_ |= !pending || cqe.more();
      pending = false;
      return;
    }
    if (cqe.tag.aux() == kAuxWorker) {
      on_listener_cancel(cqe);
      return;
    }
    [[fallthrough]];
  default:
    on_connection_cqe(cqe);
    return;
  }
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::on_connection_cqe(const Cqe &cqe) {
  // The Lease recycles the provided buffer on every path out of this function.
  typename BufferRingT::Lease lease;
  if (cqe.has_buffer()) {
    lease = buffers_->take(cqe.buffer_id(),
                           cqe.res > 0 ? static_cast<uint32_t>(cqe.res) : 0U);
    ownership_error_ |= !lease.valid();
  }
  if (!connections_->on_cqe(*ctx_, cqe, lease)) [[unlikely]] {
    inc(init_.metrics->stale_events); // invariant I3/I4 violated
    ownership_error_ = true;
    if (cqe.tag.kind() == OpKind::FileOpen && cqe.res >= 0) {
      ::close(cqe.res);
    }
  }
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::on_accept(const Cqe &cqe) {
  const Handle lh = cqe.tag.handle();
  ListenerSlot *slot = listeners_->get(lh);
  bool multishot = false;
#ifdef CORING5_FAKE_RING
  multishot = slot && slot->legacy_multishot;
#endif
  if (slot == nullptr || !slot->accept_armed || (cqe.more() && !multishot))
      [[unlikely]] {
    inc(init_.metrics->stale_events);
    ownership_error_ = true;
    if (cqe.res >= 0) {
      ::close(cqe.res);
    }
    return;
  }

  if (cqe.res >= 0) {
    FdOwner fd(cqe.res);
    const ListenerSpec *spec = snapshot_->find(slot->id);
    if (phase_ != Phase::Running || slot->removing || spec == nullptr) {
      // fd closes via FdOwner: draining or listener already removed.
    } else {
      inc(init_.metrics->accepts);
      const PoolId pool = pool_for(spec->protocol);
      const auto p = pool_index(pool);
      inc(init_.metrics->pool_accepts[p]);
      bool accepted = false;
      ctx_->accepted =
          AcceptInfo{spec->id, spec->upstream_id, spec->connection_id};
      if (spec->tls.empty()) {
        accepted = connections_->spawn(pool, *ctx_, fd);
      } else if (pool == PoolId::Http1 && slot->certificates && tls_enabled_ &&
                 tls_) {
        accepted =
            connections_->spawn_https(*ctx_, fd, *tls_, slot->certificates);
      }
      if (!accepted) {
        inc(init_.metrics->conns_rejected);
        inc(init_.metrics->pool_rejected[p]);
      }
      publish_pool_gauges();
    }
  } else if (cqe.res != -ECANCELED) {
    inc(init_.metrics->accept_errors); // e.g. -EMFILE: back off, retry on tick
  }

  if (!cqe.more()) {
    slot->accept_armed = false;
    --slot->pending_ops;
    if (!slot->removing && phase_ == Phase::Running) {
      if (cqe.res >= 0) {
        queue_accept(lh, *slot);
      } else {
        slot->rearm = true; // errors back off until the next tick
      }
    }
    maybe_free_listener(lh, *slot);
  }
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::on_listener_cancel(const Cqe &cqe) {
  const Handle lh = cqe.tag.handle();
  ListenerSlot *slot = listeners_->get(lh);
  if (slot == nullptr || !slot->cancel_pending || cqe.more()) [[unlikely]] {
    inc(init_.metrics->stale_events);
    ownership_error_ = true;
    return;
  }
  slot->cancel_pending = false;
  --slot->pending_ops; // -ENOENT/-EALREADY are fine: accept had already ended
  maybe_free_listener(lh, *slot);
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::on_mailbox(const Cqe &cqe) {
  if (!mailbox_armed_) [[unlikely]] {
    ownership_error_ = true;
    return;
  }
  if (cqe.res >= 0 && phase_ != Phase::Stopping) {
    inbox_ready_ = true;
  }
  if (!cqe.more()) {
    mailbox_armed_ = false;
  }
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::process_inbox() {
  const bool notified = std::exchange(inbox_ready_, false);
  if (notified) {
    init_.mailbox->clear_notification();
  }
  if (!notified && (!tick_ready_ && tick_armed_)) {
    return;
  }
  if (!init_.mailbox->pending() && !notified) {
    return;
  }
  if (auto shutdown = init_.mailbox->take_shutdown(); shutdown) {
    begin_shutdown(*shutdown);
  }
  if (phase_ == Phase::Running && init_.mailbox->pending()) {
    if (auto update = init_.mailbox->take_tickets(); update) {
      tickets_.keys = update->keys;
      update->ack->complete(true);
    }
    process_reload(false);
  }
#ifdef CORING5_FAKE_RING
  if (notified) {
    init_.mailbox->drain(inbox_);
    for (auto &message : inbox_) {
      if (auto *apply_message = std::get_if<ApplyConfig>(&message)) {
        apply(*apply_message);
      } else if (auto *shutdown = std::get_if<Shutdown>(&message)) {
        begin_shutdown(*shutdown);
      } else if (const auto *update = std::get_if<ApplyTickets>(&message)) {
        tickets_.keys = update->keys;
        update->ack->complete(phase_ == Phase::Running);
      } else {
        prepare_tls(std::get<PrepareTls>(message));
      }
    }
    inbox_.clear();
  }
#endif
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::on_tick(const Cqe &cqe) {
  if (!tick_armed_ || cqe.more()) [[unlikely]] {
    ownership_error_ = true;
    return;
  }
  tick_armed_ = false;
  tick_ready_ = true;
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::process_tick() {
  if (phase_ == Phase::Stopping) {
    return;
  }
  if (openssl_retired_) {
    openssl_retired_ = !reclaim_openssl_worker(init_.id.value);
  }
  if (ctx_->idle_upstreams) {
    idle_upstreams_.expire(*upstreams_, ctx_->now);
  }
  // Retry listeners whose accept ended on an error (-EMFILE etc.).
  listeners_->for_each([this](Handle h, ListenerSlot &s) {
    if (s.rearm && !s.removing && phase_ == Phase::Running) {
      s.rearm = false;
      queue_accept(h, s);
    }
  });
}

// ----------------------------------------------------------------- control

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::prepare_tls(const PrepareTls &msg) {
  auto reservation = msg.reservation.lock();
  if (!reservation) {
    return;
  }
  bool ok = phase_ == Phase::Running;
  if (ok && !tls_) {
    static_assert(RuntimeConfig::kMaxTlsSessions ==
                  TlsTransportPool::kMaxSlots);
    auto pool =
        std::unique_ptr<TlsTransportPool>(new (std::nothrow) TlsTransportPool);
    ok = pool && pool->init(init_.runtime.tls_sessions_per_worker,
                            buffers_->buf_size(), &tickets_)
                     .has_value();
    if (ok) {
      ok = start_openssl_worker(init_.id.value).has_value();
      openssl_retired_ = !ok;
      if (ok) {
        tls_ = std::move(pool);
      }
    }
  }
  if (ok) {
    tls_reservation_ = reservation;
  }
  reservation->complete(ok);
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::retire_tls_if_idle() {
  if (tls_ && !tls_enabled_ && tls_->live() == 0 &&
      tls_reservation_.expired()) {
    tls_.reset();
    auto stopped = stop_openssl_worker();
    openssl_retired_ = !stopped || !*stopped;
  }
}

template <class RingT, class BufferRingT>
const char *BasicWorker<RingT, BufferRingT>::reserve_listeners(
    const ListenerReload &attempt) {
  if (snapshot_->generation != attempt.base_generation) {
    return "listener reservation base generation mismatch";
  }
  for (const auto &reuse : attempt.reuse) {
    const auto *slot = listeners_->get(find_listener(reuse.old_id));
    if (!slot || slot->removing || !slot->fd ||
        slot->endpoint != attempt.snapshot->find(reuse.new_id)->endpoint) {
      return "reusable listener missing";
    }
  }
  for (const auto id : attempt.add) {
    const auto &endpoint = attempt.snapshot->find(id)->endpoint;
    bool overlaps = false;
    listeners_->for_each([&](Handle, const ListenerSlot &slot) {
      overlaps |= slot.removing && listener_overlap(endpoint, slot.endpoint);
    });
    if (overlaps) {
      return "listener endpoint overlaps a retiring socket";
    }
    auto [handle, slot] =
        listeners_->template create<ListenerSlot>(id, FdOwner{});
    if (!slot) {
      return "listener slot capacity exhausted";
    }
    slot->staged = true;
    slot->endpoint = endpoint;
    staged_listeners_.push_back(handle);
  }
  return nullptr;
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::discard_listener_reservations() {
  for (const auto handle : staged_listeners_) {
    listeners_->destroy(handle);
  }
  staged_listeners_.clear();
  tls_reservation_.reset();
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::process_reload(bool stopping) {
  auto attempt = init_.mailbox->reload();
  if (!attempt) {
    return;
  }
  auto &payload = attempt->workers[init_.id.value];
  std::unique_lock lock(attempt->mutex);
  if (stopping && (attempt->decision == ReloadDecision::Holding ||
                   attempt->decision == ReloadDecision::Preparing)) {
    attempt->decision = ReloadDecision::Aborted;
  }
  if (attempt->decision == ReloadDecision::Holding) {
    return;
  }
  if (attempt->decision == ReloadDecision::Preparing) {
    if (payload.state != ReloadState::Waiting) {
      return;
    }
    lock.unlock();
    reap_listeners();
    const auto prepared = static_cast<uint32_t>(staged_listeners_.size());
    const ListenerDemand demand{.active = listeners_->live() -
                                          retiring_listeners_ - prepared,
                                .retiring = retiring_listeners_,
                                .prepared = prepared,
                                .capacity = listeners_->capacity()};
    const char *failure = reserve_listeners(*attempt);
    if (!failure && attempt->tls_reservation) {
      prepare_tls(PrepareTls{attempt->tls_reservation});
      if (tls_reservation_.expired()) {
        failure = "could not prepare TLS resources on worker";
      }
    }
    publish_capacity();
    lock.lock();
    payload.listener_demand = demand;
    payload.failure = failure;
    if (attempt->decision == ReloadDecision::Preparing) {
      payload.state = failure ? ReloadState::Rejected : ReloadState::Ready;
      return;
    }
  }

  const bool committed = attempt->decision == ReloadDecision::Committed;
  if (committed && attempt->withdraw_tickets) {
    tickets_.keys = nullptr;
    payload.withdrawn = true;
    if (!stopping &&
        !std::ranges::all_of(attempt->workers, [](const auto &entry) {
          return entry.withdrawn;
        })) {
      return;
    }
  }
  lock.unlock();
  if (committed && !stopping) {
    apply_reload(*attempt, payload);
  } else {
    discard_listener_reservations();
    if (committed) {
      for (auto &fd : payload.fds) {
        fd.reset();
      }
    }
  }
  publish_capacity();
  init_.mailbox->release_reload(attempt.get());
  std::lock_guard terminal_lock(attempt->mutex);
  payload.state = stopping    ? ReloadState::Stopped
                  : committed ? ReloadState::Applied
                              : ReloadState::Aborted;
  // An admitted attempt stays anchored on control until it can observe this
  // terminal result. A partially claimed attempt may have no control anchor.
  if (attempt->admitted) {
    attempt.reset();
  }
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::install_config(
    const std::shared_ptr<const ConfigSnapshot> &snapshot,
    const std::shared_ptr<const StaticRoots> &roots, UpstreamPool &upstreams,
    const OpenSslTicketKeys *keys) {
  const bool enabled =
      std::ranges::any_of(snapshot->listeners, [](const ListenerSpec &spec) {
        return !spec.tls.empty();
      });
  if (enabled && !tls_) {
    fail_stop("unprepared_tls", Error{Errc::Internal});
  }
  if (tls_enabled_ && !enabled) {
    tls_->retire(ctx_->now + init_.runtime.drain_timeout);
  }
  tls_enabled_ = enabled;
  tickets_.keys = keys;
  snapshot_ = snapshot;
  ctx_->limits = &snapshot_->limits;
  ctx_->snapshot = snapshot_.get();
  static_roots_ = roots;
  ctx_->static_roots = static_roots_.get();
  exchanges_->set_limits(StreamLimits::from(snapshot_->limits));
  upstreams_->install(upstreams);
  idle_upstreams_.expire(*upstreams_, ctx_->now);
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::install_certificates(
    const std::shared_ptr<const PreparedTls> &catalogue) {
  listeners_->for_each([&](Handle, ListenerSlot &slot) {
    const auto *spec = snapshot_->find(slot.id);
    slot.certificates =
        spec && catalogue ? catalogue->find(spec->tls) : nullptr;
  });
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::apply_reload(
    const ListenerReload &attempt, ReloadWorker &payload) {
  if (staged_listeners_.size() != payload.fds.size()) {
    fail_stop("listener_reservation_count", Error{Errc::Internal});
  }
  install_config(attempt.snapshot, attempt.roots, payload.upstreams,
                 attempt.tickets);
  for (const auto &reuse : attempt.reuse) {
    auto *slot = listeners_->get(find_listener(reuse.old_id));
    if (!slot || slot->removing) {
      fail_stop("listener_reuse", Error{Errc::Internal});
    }
    slot->id = reuse.new_id;
  }
  for (auto id : attempt.remove) {
    if (Handle handle = find_listener(id); handle.valid()) {
      remove_listener(handle, *listeners_->get(handle));
    }
  }
  for (std::size_t i = 0; i < staged_listeners_.size(); ++i) {
    auto *slot = listeners_->get(staged_listeners_[i]);
    if (!slot || !slot->staged || slot->id != attempt.add[i] ||
        !payload.fds[i]) {
      fail_stop("listener_reservation_identity", Error{Errc::Internal});
    }
    slot->fd = std::move(payload.fds[i]);
    slot->staged = false;
    queue_accept(staged_listeners_[i], *slot);
  }
  staged_listeners_.clear();
  install_certificates(attempt.certificates);
  tls_reservation_.reset();
  set(init_.metrics->config_generation, snapshot_->generation);
}

#ifdef CORING5_FAKE_RING
template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::apply(ApplyConfig &msg) {
  bool ok = (phase_ == Phase::Running);
  if (ok) {
    const bool enabled = std::ranges::any_of(
        msg.snapshot->listeners,
        [](const ListenerSpec &spec) { return !spec.tls.empty(); });
    if (tls_enabled_ && !enabled) {
      tls_->retire(ctx_->now + init_.runtime.drain_timeout);
    }
    tls_enabled_ = enabled && tls_ != nullptr;
    tickets_.keys = msg.tickets;
    snapshot_ = msg.snapshot; // drops our ref to the old snapshot
    ctx_->limits = &snapshot_->limits;
    ctx_->snapshot = snapshot_.get();
    static_roots_ = std::move(msg.roots);
    ctx_->static_roots = static_roots_.get();
    exchanges_->set_limits(StreamLimits::from(snapshot_->limits));
    upstreams_->install(msg.upstreams);
    idle_upstreams_.expire(*upstreams_, ctx_->now);
    set(init_.metrics->config_generation, snapshot_->generation);

    for (auto &id : msg.remove) {
      if (Handle h = find_listener(id); h.valid()) {
        remove_listener(h, *listeners_->get(h));
      }
    }
    // Control messages are applied after advancing the entire CQ batch.
    // Reclaim removed listeners with no accept/cancel pins before adding.
    reap_listeners();
    for (auto &lf : msg.add) {
      auto [h, slot] =
          listeners_->template create<ListenerSlot>(lf.id, std::move(lf.fd));
      if (slot == nullptr) {
        ok = false;
        continue;
      }
      arm_accept(h, *slot);
    }
    listeners_->for_each([this, &msg](Handle, ListenerSlot &slot) {
      const auto *spec = snapshot_->find(slot.id);
      slot.certificates = spec && msg.certificates
                              ? msg.certificates->find(spec->tls)
                              : nullptr;
    });
  }
  msg.snapshot.reset(); // release BEFORE acking: retirement happens on control
  msg.certificates.reset();
  msg.tls_reservation.reset();
  if (msg.ack) {
    msg.ack->complete(ok);
  }
}

#endif

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::begin_shutdown(const Shutdown &msg) {
  if (phase_ != Phase::Running) {
    return;
  }
  const auto drain = drain_budget(msg.drain_timeout);
  recovery_deadline_.arm(drain + kIoRecoveryGrace + Millis{500});
  init_.mailbox->close();
  tickets_.keys = nullptr;
  if (auto update = init_.mailbox->take_tickets()) {
    update->ack->complete(false);
  }
  process_reload(true);
  phase_ = Phase::Draining;
  drain_deadline_ = io_deadline_after(Clock::now(), drain);
  idle_upstreams_.stop();
  listeners_->for_each(
      [this](Handle h, ListenerSlot &s) { remove_listener(h, s); });
  connections_->begin_drain_all(*ctx_);
}

// ----------------------------------------------------------------- helpers

template <class RingT, class BufferRingT>
Handle BasicWorker<RingT, BufferRingT>::find_listener(ListenerId id) {
  Handle found{};
  listeners_->for_each([&](Handle h, ListenerSlot &s) {
    if (s.id == id && !s.staged) {
      found = h;
    }
  });
  return found;
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::queue_accept(Handle h, ListenerSlot &slot) {
  // The same node can queue accept or cancellation, never both.
  assert(!slot.staged && !slot.removing && !slot.accept_armed);
  slot.cancel_retry.ref = h;
  listener_accepts_.push(slot.cancel_retry);
}

template <class RingT, class BufferRingT>
bool BasicWorker<RingT, BufferRingT>::arm_queued_accepts(unsigned budget) {
  bool progress = false;
  listener_accepts_.run(budget, [this, &progress](Handle h) {
    auto &slot = *listeners_->get(h);
    const auto tag = OpTag::make(OpKind::Accept, h);
    bool queued;
#ifdef CORING5_FAKE_RING
    if (slot.legacy_multishot) {
      queued = ring_->accept_multishot(slot.fd.get(), tag);
    } else
#endif
    {
      queued = ring_->accept_once(slot.fd.get(), tag);
    }
    if (!queued) {
      return false;
    }
    slot.accept_armed = true;
    ++slot.pending_ops;
    progress = true;
    return true;
  });
  return progress;
}

#ifdef CORING5_FAKE_RING
template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::arm_accept(Handle h, ListenerSlot &slot) {
  slot.legacy_multishot = true;
  if (ring_->accept_multishot(slot.fd.get(), OpTag::make(OpKind::Accept, h))) {
    slot.accept_armed = true;
    ++slot.pending_ops;
  } else {
    slot.rearm = true; // SQ full: retry on the next tick
  }
}
#endif

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::remove_listener(Handle h,
                                                      ListenerSlot &slot) {
  if (slot.removing) {
    return;
  }
  slot.removing = true;
  ++retiring_listeners_;
  slot.rearm = false;
  slot.cancel_retry.unlink();
  if (slot.accept_armed) {
    // The cancel has its own CQE and counts as pending (same rule as I2).
    if (ring_->cancel_fd(slot.fd.get(),
                         OpTag::make(OpKind::Cancel, h, kAuxWorker))) {
      slot.cancel_pending = true;
      ++slot.pending_ops;
    } else {
      slot.cancel_retry.ref = h;
      listener_cancels_.push(slot.cancel_retry);
      (void)::shutdown(slot.fd.get(), SHUT_RD);
    }
  }
  maybe_free_listener(h, slot);
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::maybe_free_listener(Handle h,
                                                          ListenerSlot &slot) {
  if (slot.removing && slot.pending_ops == 0) {
    slot.cancel_retry.unlink();
    closed_listeners_.push_back(h);
  }
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::drain_exchanges() {
  // Bounded per iteration so a busy pool cannot starve the ring; leftovers keep
  // has_ready() true and the next submit does not block.
  constexpr uint32_t kBudget = 1024;
  exchanges_->drain(kBudget, [this](Handle, Exchange &ex) {
    deliver_exchange_ingress(ex, [this](ConnRef ingress) {
      return connections_->on_exchange(*ctx_, ingress);
    });
  });
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::reap_listeners() {
  for (const Handle h : closed_listeners_) {
    listeners_->destroy(h);
    --retiring_listeners_;
  }
  closed_listeners_.clear();
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::reap_closed() {
  reap_listeners();
  if (ctx_->closed.empty()) {
    return;
  }
  for (const ConnRef c : ctx_->closed) {
    connections_->destroy(c);
  }
  ctx_->closed.clear();
  publish_pool_gauges();
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::publish_pool_gauges() {
  for (std::size_t p = 0; p < kPoolCount; ++p) {
    set(init_.metrics->pool_live[p],
        connections_->live(static_cast<PoolId>(p)));
  }
  set(init_.metrics->relay_chunks_in_use, chunks_.in_use());
  set(init_.metrics->conns_live, connections_->live());
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::publish_capacity() {
  const auto &rt = init_.runtime;
  WorkerCapacity value{
      .observed_ns = static_cast<uint64_t>(
          std::chrono::duration_cast<Nanos>(Clock::now().time_since_epoch())
              .count()),
      .generation = snapshot_->generation,
      .accepting = phase_ == Phase::Running,
      .sq_entries = rt.ring_sq_entries,
      .cq_entries = rt.ring_cq_entries,
      .buffer_bytes = buffers_->buf_size(),
      .relay_chunk_bytes = chunks_.chunk_size(),
      .stage_chunk_bytes = stage_.chunk_size(),
      .route_scratch_bytes = ctx_->route_scratch.size(),
      .tls_accepting = tls_enabled_ && phase_ == Phase::Running,
      .tls_wire_bytes = tls_ ? tls_->wire_bytes() : 0,
      .listeners = {listeners_->capacity(), listeners_->live()},
      .listeners_retiring = retiring_listeners_,
      .listeners_prepared = staged_listeners_.size(),
      .connections = {},
      .buffers = {rt.buffer_count, rt.buffer_count - buffers_->free_count()},
      .exchanges = {exchanges_->capacity(), exchanges_->live()},
      .relay = {chunks_.capacity(), chunks_.in_use()},
      .stage = {stage_.capacity(), stage_.in_use()},
      .idle = {ctx_->idle_upstreams ? IdleUpstreams::kCapacity : 0,
               idle_upstreams_.live()},
      .tls = tls_ ? CapacityUse{tls_->capacity(), tls_->live()} : CapacityUse{},
      .buffers_unpublished = buffers_->pending_count(),
      .relay_peak = chunks_.peak_in_use(),
      .stage_peak = stage_.peak_in_use()};
  for (std::size_t i = 0; i < kPoolCount; ++i) {
    const auto pool = static_cast<PoolId>(i);
    value.connections[i] = {connections_->capacity(pool),
                            connections_->live(pool)};
  }
  init_.metrics->capacity.publish(value);
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::check_shutdown_progress() {
  if (phase_ == Phase::Running) {
    return;
  }
  const auto now = Clock::now();
  if (phase_ == Phase::Draining &&
      (ownership_error_ || now >= drain_deadline_)) {
    phase_ = Phase::Stopping;
    connections_->close_all(*ctx_, Errc::Timeout);
  }
  if (connections_->live() == 0) {
    phase_ = Phase::Stopping;
  }
  if (phase_ != Phase::Stopping) {
    return;
  }

  stop_infrastructure();
  const bool owners_drained =
      connections_->live() == 0 && listeners_->live() == 0 && !tick_armed_ &&
      !mailbox_armed_ && !tick_cancel_ && !mailbox_cancel_ &&
      !exchanges_->has_ready() && exchanges_->live() == 0 &&
      (!tls_ || (!tls_->has_ready() && tls_->live() == 0)) &&
      chunks_.in_use() == 0 && stage_.in_use() == 0 &&
      buffers_->free_count() == buffers_->count();
  const bool queues_empty = ring_->queues_drained();
  if (owners_drained && !ownership_error_ && queues_empty) {
    const auto result = buffers_->unregister();
    if (result) {
      done_ = true;
      return;
    }
    unregister_error_ = result.error();
  }
  if (Clock::now() >= io_deadline_after(drain_deadline_, kIoRecoveryGrace)) {
    if (ownership_error_) {
      fail_stop("ownership_integrity", Error{Errc::Internal});
    }
    if (!owners_drained) {
      fail_stop("outstanding_owners", Error{Errc::Timeout});
    }
    if (!queues_empty) {
      fail_stop("transport_queues", Error{Errc::Timeout});
    }
    fail_stop("buffer_unregister", unregister_error_);
  }
}

template <class RingT, class BufferRingT>
[[noreturn]] void
BasicWorker<RingT, BufferRingT>::fail_stop(const char *predicate,
                                           Error error) const noexcept {
  char diagnostic[512];
  int connection_ops = -1;
  // Full accounting is useful on small profiles. Keep fatal diagnostics
  // bounded even at the maximum number of configured connection slots.
  if (connections_ && connections_->total_capacity() <= 4096) {
    connection_ops = 0;
    connections_->for_each_pool([&](auto &pool) {
      connection_ops += static_cast<int>(pool.inflight_ops());
    });
  }
  unsigned listener_ops = 0;
  if (listeners_) {
    listeners_->for_each(
        [&](Handle, ListenerSlot &s) { listener_ops += s.pending_ops; });
  }
  const int infrastructure_ops =
      tick_armed_ + mailbox_armed_ + tick_cancel_ + mailbox_cancel_;
  std::snprintf(
      diagnostic, sizeof(diagnostic),
      "coring5: fail-stop worker=%u predicate=%s category=%s errno=%d "
      "group=%u available=%u total=%u pending=%u connections=%u listeners=%u "
      "exchanges=%u tls=%u stage=%u chunks=%u "
      "connection_ops=%d listener_ops=%u infrastructure_ops=%d "
      "tick=%d mailbox=%d tick_cancel=%d mailbox_cancel=%d ownership_error=%d "
      "unregister_errno=%d\n",
      static_cast<unsigned>(init_.id.value), predicate,
      to_string(error.code).data(), error.sys,
      buffers_ ? static_cast<unsigned>(buffers_->bgid()) : 0,
      buffers_ ? buffers_->free_count() : 0, buffers_ ? buffers_->count() : 0,
      buffers_ ? buffers_->pending_count() : 0,
      connections_ ? connections_->live() : 0,
      listeners_ ? listeners_->live() : 0, exchanges_ ? exchanges_->live() : 0,
      tls_ ? tls_->live() : 0, stage_.in_use(), chunks_.in_use(),
      connection_ops, listener_ops, infrastructure_ops, tick_armed_,
      mailbox_armed_, tick_cancel_, mailbox_cancel_, ownership_error_,
      unregister_error_.sys);
  io_fail_stop(diagnostic);
}

template <class RingT, class BufferRingT>
void BasicWorker<RingT, BufferRingT>::stop_infrastructure() {
  if (mailbox_armed_ && !mailbox_cancel_issued_) {
    mailbox_cancel_issued_ = mailbox_cancel_ = ring_->cancel_tag(
        mailbox_tag, OpTag::make(OpKind::Cancel, 0, 0, kAuxMailboxCancel));
  }
  if (tick_armed_ && !tick_cancel_issued_) {
    tick_cancel_issued_ = tick_cancel_ = ring_->cancel_tag(
        tick_tag, OpTag::make(OpKind::Cancel, 0, 0, kAuxTickCancel));
  }
}

template <class RingT, class BufferRingT>
unsigned BasicWorker<RingT, BufferRingT>::retry_cancels() {
  constexpr unsigned budget = 32;
  const unsigned listener_visits =
      listener_cancels_.run(budget, [this](Handle h) {
        auto *slot = listeners_->get(h);
        if (!slot || !slot->accept_armed) {
          return true;
        }
        if (!ring_->cancel_fd(slot->fd.get(),
                              OpTag::make(OpKind::Cancel, h, kAuxWorker))) {
          return false;
        }
        slot->cancel_pending = true;
        ++slot->pending_ops;
        return true;
      });
  const unsigned connection_visits =
      connection_cancels_.run(budget, [this](ConnRef ref) {
        return connections_->visit(ref.pool, [&](auto &pool) {
          auto *conn = pool.get(ref.handle);
          return !conn || conn->core.retry_cancels(*ctx_);
        });
      });
  return listener_visits + connection_visits;
}

template class BasicWorker<IoRing, IoBufferRing>;

} // namespace Coring5
