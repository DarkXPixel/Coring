#include "coring5/net/UpstreamDialer.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <span>
#include <sys/socket.h>

namespace Coring5 {

namespace {

// Errors that say nothing about the backend: our own resources are short, so
// neither retrying elsewhere nor charging the backend's health makes sense.
bool is_local_exhaustion(int err) noexcept {
  return err == EMFILE || err == ENFILE || err == ENOBUFS || err == ENOMEM ||
         err == EADDRNOTAVAIL;
}

// An interrupted or canceled connect without timeout evidence says nothing
// about the backend.
bool is_transient(int err) noexcept {
  return err == EINTR || err == EAGAIN || err == ECANCELED;
}

} // namespace

DialStatus UpstreamDialer::fail(Errc why) noexcept {
  timer_.cancel();
  failure_ = why;
  status_ = DialStatus::Failed;
  return status_;
}

DialStatus UpstreamDialer::start(IoContext &ctx, ConnCore &core,
                                 UpstreamPool &pool, UpstreamId upstream,
                                 uint32_t attempt_limit,
                                 TimePoint overall_deadline, BackendRef first) {
  pool_ = &pool;
  upstream_ = upstream;
  attempts_ = 0;
  pending_cqes_ = 0;
  connect_pending_ = false;
  lease_.reset();

  deadline_ = overall_deadline == TimePoint::max()
                  ? ctx.now + pool.connect_timeout(upstream,
                                                   ctx.limits->connect_timeout)
                  : overall_deadline;
  if (ctx.now >= deadline_) {
    return fail(Errc::Timeout);
  }
  const uint32_t backends = pool.backend_count(upstream);
  if (backends == 0) {
    return fail(Errc::UpstreamUnavailable);
  }
  max_attempts_ = std::clamp(attempt_limit, 1u, std::min(kMaxAttempts, backends));
  status_ = DialStatus::Pending;
  attempt(ctx, core, first);
  return status_;
}

void UpstreamDialer::attempt(IoContext &ctx, ConnCore &core, BackendRef first) {
  const std::span<const uint32_t> tried(tried_, attempts_);
  auto ref = first.valid() && first.upstream == upstream_
                 ? Result<BackendRef>{first}
                 : pool_->pick(upstream_, ctx.now, tried);
  if (!ref) {
    fail(Errc::UpstreamUnavailable);
    return;
  }
  const Endpoint *ep = pool_->endpoint(*ref);
  if (ep == nullptr) { // cannot happen right after pick(); stay defensive
    fail(Errc::Internal);
    return;
  }
  if (ref->panic) {
    inc(ctx.metrics.upstream_panic_picks);
  }
  target_ = *ep; // the connect SQE needs a stable sockaddr

  FdOwner sock(::socket(target_.family(),
                        SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!sock) {
    fail(is_local_exhaustion(errno) ? Errc::Overloaded : Errc::Internal);
    return;
  }
  const int one = 1;
  (void)::setsockopt(sock.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

  // Slice the remaining budget over the attempts still allowed, so the whole
  // phase stays within ONE connect timeout.
  const auto remaining = std::chrono::duration_cast<Nanos>(deadline_ - ctx.now);
  const auto slice = remaining / (max_attempts_ - attempts_);
  attempt_deadline_ = ctx.now + slice;
  // Linux steady_clock and IORING_TIMEOUT_ABS both use CLOCK_MONOTONIC.
  const auto absolute = attempt_deadline_.time_since_epoch();
  connect_ts_.tv_sec =
      std::chrono::duration_cast<std::chrono::seconds>(absolute).count();
  connect_ts_.tv_nsec = (absolute % std::chrono::seconds{1}).count();

  // No operation is in flight on the previous socket (settle() waited for both
  // CQEs), so replacing it closes an idle fd (I3).
  core.set_peer(std::move(sock));
  lease_ = BackendLease(*pool_, *ref);
  tried_[attempts_++] = ref->backend;

  if (!core.counted(ctx.ring.connect_with_timeout(
                        core.peer_fd(), target_.sa(), target_.len, &connect_ts_,
                        core.tag(OpKind::Connect),
                        core.tag(OpKind::LinkTimeout), IORING_TIMEOUT_ABS),
                    2)) {
    lease_.reset();
    fail(Errc::Overloaded); // SQ exhausted: shed
    return;
  }
  pending_cqes_ = 2;
  connect_pending_ = true;
  connect_res_ = 0;
  kernel_timed_out_ = false;
  timer_.kind = DeadlineKind::UpstreamConnect;
  timer_.owner = core.handle();
  timer_.pool = core.self().pool;
  // The kernel enforces the per-attempt slice. The wheel enforces the
  // overall budget even when a link or its CQE has not reached the worker.
  ctx.timers.schedule(timer_, deadline_);
}

DialStatus UpstreamDialer::on_cqe(IoContext &ctx, ConnCore &core,
                                  const Cqe &cqe) {
  if (!pending() || (cqe.tag.kind() != OpKind::Connect &&
                     cqe.tag.kind() != OpKind::LinkTimeout)) {
    return status_;
  }
  if (cqe.tag.kind() == OpKind::Connect) {
    connect_pending_ = false;
  }
  --pending_cqes_;
  if (status_ != DialStatus::Pending) {
    return status_; // only retire the operation after a logical outcome
  }
  // Give the overall deadline precedence over completion results, including
  // a broken link. Retire this CQE first so cancellation sees the right target.
  if (expire(ctx)) {
    return status_;
  }
  switch (cqe.tag.kind()) {
  case OpKind::Connect:
    connect_res_ = cqe.res;
    break;
  case OpKind::LinkTimeout:
    // On expiry Linux can return the cancellation attempt's result instead
    // of -ETIME when CONNECT is already completing.
    kernel_timed_out_ =
        cqe.res == -ETIME || cqe.res == -ENOENT || cqe.res == -EALREADY;
    if (cqe.res != -ECANCELED && !kernel_timed_out_) {
      // A short submit can leave an orphan LINK_TIMEOUT (-EINVAL).
      // Fail closed even if CONNECT succeeded. ConnCore owns all remaining
      // CQEs.
      inc(ctx.metrics.upstream_connect_fail);
      fail(Errc::Internal);
      core.close(ctx, Errc::Internal);
      return status_;
    }
    if (kernel_timed_out_ && attempts_ == max_attempts_) {
      // The kernel can observe expiry after the worker sampled ctx.now.
      // With no further attempt, publish the timeout while CONNECT drains.
      return timeout(ctx);
    }
    break;
  default:
    return status_;
  }
  if (!pending()) {
    timer_.cancel();
    settle(ctx, core);
  }
  return status_;
}

void UpstreamDialer::settle(IoContext &ctx, ConnCore &core) {
  const int err = kernel_timed_out_ ||
                          (connect_res_ == 0 && ctx.now >= attempt_deadline_)
                      ? ETIMEDOUT
                      : (connect_res_ < 0 ? -connect_res_ : 0);
  if (err == 0) {
    pool_->report(lease_.ref(), true, ctx.now);
    inc(ctx.metrics.upstream_connect_ok);
    status_ = DialStatus::Connected;
    return;
  }

  inc(ctx.metrics.upstream_connect_fail);
  if (is_local_exhaustion(err)) {
    lease_.reset();
    fail(Errc::Overloaded);
    return;
  }
  // Refused, unreachable, reset and timed out all count against the backend.
  if (!is_transient(err) && pool_->report(lease_.ref(), false, ctx.now)) {
    inc(ctx.metrics.upstream_ejections);
  }
  lease_.reset();

  if (attempts_ < max_attempts_ &&
      core.state() == ConnCore::State::Active) {
    inc(ctx.metrics.upstream_retries);
    attempt(ctx, core);
    return;
  }
  fail(err == ETIMEDOUT ? Errc::Timeout : Errc::UpstreamUnavailable);
}

void UpstreamDialer::on_deadline(IoContext &ctx, ConnCore &core) {
  if (expire(ctx)) {
    core.close(ctx, Errc::Timeout);
  }
}

bool UpstreamDialer::expire(IoContext &ctx) {
  if (status_ != DialStatus::Pending || ctx.now < deadline_) {
    return false;
  }
  timeout(ctx);
  return true;
}

DialStatus UpstreamDialer::timeout(IoContext &ctx) {
  inc(ctx.metrics.upstream_connect_fail);
  if (pool_->report(lease_.ref(), false, ctx.now)) {
    inc(ctx.metrics.upstream_ejections);
  }
  return fail(Errc::Timeout);
}

DialedUpstream UpstreamDialer::take(ConnCore &core) noexcept {
  assert(status_ == DialStatus::Connected && "take() before Connected");
  status_ = DialStatus::Failed; // single use: a second take() is a bug
  failure_ = Errc::Internal;
  return DialedUpstream{core.take_peer(), std::move(lease_)};
}

} // namespace Coring5
