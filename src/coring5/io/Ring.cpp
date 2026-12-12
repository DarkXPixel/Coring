#include "coring5/io/Ring.hpp"

#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <new>
#include <liburing.h>
#include <poll.h>
#include <sys/utsname.h>

namespace Coring5 {

namespace {

void probe_kernel(RingCaps &caps) {
  utsname u{};
  if (::uname(&u) == 0) {
    unsigned maj = 0;
    unsigned min = 0;
    if (std::sscanf(u.release, "%u.%u", &maj, &min) == 2) {
      caps.kernel_major = maj;
      caps.kernel_minor = min;
    }
  }
  const unsigned v = caps.kernel_major * 100 + caps.kernel_minor;
  caps.buf_ring = v >= 519;
  caps.multishot_recv = v >= 600;
}

void probe_ops(io_uring &ring, RingCaps &caps) {
  // Probe on this worker's stack. liburing can recycle a probe mapping's
  // address for another worker's buffer ring during concurrent startup.
  constexpr unsigned op_count = 256;
  alignas(io_uring_probe) std::byte storage[
      sizeof(io_uring_probe) + op_count * sizeof(io_uring_probe_op)]{};
  auto *p = ::new (storage) io_uring_probe;
  if (io_uring_register_probe(&ring, p, op_count) < 0) {
    return;
  }
  caps.send_zc = io_uring_opcode_supported(p, IORING_OP_SEND_ZC) != 0;
  caps.splice = io_uring_opcode_supported(p, IORING_OP_SPLICE) != 0;
}

} // namespace

Result<std::unique_ptr<Ring>> Ring::create(const RingConfig &cfg) {
  std::unique_ptr<Ring> r(new Ring());
  probe_kernel(r->caps_);
  if (cfg.enforce_min_kernel &&
      (r->caps_.kernel_major * 100 + r->caps_.kernel_minor) < 601) {
    return unexpected_error(Errc::Unsupported, ENOSYS);
  }

  auto init = [&](bool defer) {
    io_uring_params p{};
    p.flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_CQSIZE;
    if (defer) {
      p.flags |= IORING_SETUP_DEFER_TASKRUN;
    }
    p.cq_entries = cfg.cq_entries;
    return io_uring_queue_init_params(cfg.sq_entries, &r->ring_, &p);
  };

  bool defer = cfg.defer_taskrun;
  int rc = init(defer);
  if (rc == -EINVAL && defer) {
    defer = false;
    rc = init(false);
  }
  if (rc < 0) {
    // EPERM/ENOSYS: io_uring blocked by seccomp / kernel.io_uring_disabled.
    const bool blocked = (rc == -EPERM || rc == -ENOSYS);
    return unexpected_error(blocked ? Errc::Unsupported : Errc::Internal, -rc);
  }
  r->initialized_ = true;
  constexpr unsigned required = IORING_FEAT_NODROP | IORING_FEAT_EXT_ARG;
  if ((r->ring_.features & required) != required) {
    return unexpected_error(Errc::Unsupported, EOPNOTSUPP);
  }
  r->caps_.defer_taskrun = defer;
  probe_ops(r->ring_, r->caps_);
  return r;
}

Ring::~Ring() {
  if (initialized_) {
    io_uring_queue_exit(&ring_);
  }
}

void Ring::submit_for_space() noexcept {
  const int rc = io_uring_submit(&ring_);
  if (rc < 0 && rc != -EINTR && rc != -EAGAIN && rc != -EBUSY && rc != -EBADR) {
    submit_error_ = -rc;
  }
}

io_uring_sqe *Ring::sqe() noexcept {
  io_uring_sqe *s = io_uring_get_sqe(&ring_);
  if (s == nullptr) [[unlikely]] {
    ++sq_full_;
    submit_for_space();
    s = io_uring_get_sqe(&ring_);
  }
  return s;
}

bool Ring::accept_multishot(int listen_fd, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_multishot_accept(s, listen_fd, nullptr, nullptr,
                                 SOCK_NONBLOCK | SOCK_CLOEXEC);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::accept_once(int listen_fd, OpTag tag) noexcept {
  // The worker batches accept retries after protocol and infrastructure work.
  // Leave saturation recovery to the next loop instead of forcing an enter.
  auto *s = io_uring_get_sqe(&ring_);
  if (!s) {
    ++sq_full_;
    return false;
  }
  io_uring_prep_accept(s, listen_fd, nullptr, nullptr,
                       SOCK_NONBLOCK | SOCK_CLOEXEC);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::poll_disconnect(int fd, OpTag tag) noexcept {
  auto *s = sqe();
  if (!s) {
    return false;
  }
  // Read half-close alone still permits delivery of the HTTP response.
  io_uring_prep_poll_add(s, fd, POLLERR | POLLHUP);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::poll_multishot(int fd, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_poll_multishot(s, fd, POLLIN);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::recv_provided(int fd, uint16_t bgid, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_recv(s, fd, nullptr, 0, 0);
  s->flags |= IOSQE_BUFFER_SELECT;
  s->buf_group = bgid;
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::recv(int fd, void *buf, uint32_t len, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_recv(s, fd, buf, len, 0);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::recv_multishot_provided(int fd, uint16_t bgid, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_recv_multishot(s, fd, nullptr, 0, 0);
  s->flags |= IOSQE_BUFFER_SELECT;
  s->buf_group = bgid;
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::open_file(int dir, const char *path, open_how *how,
                     OpTag tag) noexcept {
  auto *s = sqe();
  if (!s) {
    return false;
  }
  io_uring_prep_openat2(s, dir, path, how);
  s->flags |= IOSQE_ASYNC;
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::stat_file(int fd, unsigned fields, struct statx *out,
                     OpTag tag) noexcept {
  auto *s = sqe();
  if (!s) {
    return false;
  }
  io_uring_prep_statx(s, fd, "", AT_EMPTY_PATH, fields, out);
  s->flags |= IOSQE_ASYNC;
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::read_file(int fd, void *buf, uint32_t len, uint64_t offset,
                     OpTag tag) noexcept {
  auto *s = sqe();
  if (!s) {
    return false;
  }
  io_uring_prep_read(s, fd, buf, len, offset);
  s->flags |= IOSQE_ASYNC;
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::cancel_tag(OpTag target, OpTag tag) noexcept {
  auto *s = sqe();
  if (!s) {
    return false;
  }
  io_uring_prep_cancel64(s, target.raw, 0);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::send(int fd, const void *buf, uint32_t len, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_send(s, fd, buf, len, MSG_NOSIGNAL);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::send_zc(int fd, const void *buf, uint32_t len, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_send_zc(s, fd, buf, len, MSG_NOSIGNAL, 0);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::connect(int fd, const sockaddr *sa, socklen_t len,
                   OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_connect(s, fd, sa, len);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::connect_with_timeout(int fd, const sockaddr *sa, socklen_t len,
                                const __kernel_timespec *ts, OpTag connect_tag,
                                OpTag timeout_tag,
                                unsigned timeout_flags) noexcept {
  // The two SQEs must be adjacent in ONE submission: a link flag set on an SQE
  // that a forced submit already handed to the kernel is silently ignored, and
  // the connect would then run without its deadline. So make room for both
  // BEFORE taking either (submitting first if needed), then prepare the pair.
  if (io_uring_sq_space_left(&ring_) < 2) [[unlikely]] {
    ++sq_full_;
    submit_for_space();
    if (io_uring_sq_space_left(&ring_) < 2) {
      return false; // nothing was prepared: caller must not count anything
    }
  }
  io_uring_sqe *c = io_uring_get_sqe(&ring_);
  io_uring_sqe *t = io_uring_get_sqe(&ring_);
  if (c == nullptr || t == nullptr) [[unlikely]] {
    // Cannot happen after the check above. If it ever did, `c` is a valid but
    // unprepared SQE: turn it into a harmless NOP so the kernel never sees
    // garbage, and report failure (the caller counts nothing, the stray NOP CQE
    // carries a zero tag and is ignored by the worker).
    if (c != nullptr) {
      ++fallback_nops_;
      io_uring_prep_nop(c);
      io_uring_sqe_set_data64(c, 0);
    }
    return false;
  }
  io_uring_prep_connect(c, fd, sa, len);
  io_uring_sqe_set_data64(c, connect_tag.raw);
  c->flags |= IOSQE_IO_LINK;
  io_uring_prep_link_timeout(t, const_cast<__kernel_timespec *>(ts),
                             timeout_flags);
  io_uring_sqe_set_data64(t, timeout_tag.raw);
  return true;
}

bool Ring::shutdown(int fd, int how, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_shutdown(s, fd, how);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::timeout(const __kernel_timespec *ts, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_timeout(s, const_cast<__kernel_timespec *>(ts), 0, 0);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

bool Ring::cancel_fd(int fd, OpTag tag) noexcept {
  io_uring_sqe *s = sqe();
  if (s == nullptr) {
    return false;
  }
  io_uring_prep_cancel_fd(s, fd, IORING_ASYNC_CANCEL_ALL);
  io_uring_sqe_set_data64(s, tag.raw);
  return true;
}

Result<unsigned> Ring::submit_and_wait(unsigned min_complete) noexcept {
  if (submit_error_ != 0) [[unlikely]] {
    return unexpected_error(Errc::Internal, submit_error_);
  }
  const int rc = io_uring_submit_and_wait(&ring_, min_complete);
  if (rc < 0) {
    return unexpected_error(Errc::Internal, -rc);
  }
  return static_cast<unsigned>(rc);
}

Result<unsigned> Ring::submit_and_wait_bounded() noexcept {
  if (submit_error_ != 0) [[unlikely]] {
    return unexpected_error(Errc::Internal, submit_error_);
  }
  __kernel_timespec wait{.tv_sec = 0, .tv_nsec = 10'000'000};
  io_uring_cqe *cqe = nullptr;
  // EXT_ARG is required at setup. liburing therefore never queues its own
  // timeout SQE, and the normal reap path still owns every returned CQE.
  const int rc =
      io_uring_submit_and_wait_timeout(&ring_, &cqe, 1, &wait, nullptr);
  if (rc < 0 && rc != -ETIME) {
    return unexpected_error(Errc::Internal, -rc);
  }
  return 0U;
}

bool Ring::queues_drained() const noexcept {
  return fallback_nops_ == 0 && io_uring_sq_ready(&ring_) == 0 &&
         io_uring_cq_ready(&ring_) == 0 && !cq_overflowed();
}

bool Ring::lost_entries() const noexcept {
  return IO_URING_READ_ONCE(*ring_.sq.kdropped) != 0 ||
         IO_URING_READ_ONCE(*ring_.cq.koverflow) != 0;
}

Result<unsigned> Ring::submit() noexcept {
  if (submit_error_ != 0) [[unlikely]] {
    return unexpected_error(Errc::Internal, submit_error_);
  }
  const int rc = io_uring_submit(&ring_);
  if (rc < 0) {
    return unexpected_error(Errc::Internal, -rc);
  }
  return static_cast<unsigned>(rc);
}

Result<unsigned> Ring::submit_nowait() noexcept {
  if (submit_error_ != 0) [[unlikely]] {
    return unexpected_error(Errc::Internal, submit_error_);
  }
  const int rc = io_uring_submit_and_get_events(&ring_);
  if (rc < 0) {
    return unexpected_error(Errc::Internal, -rc);
  }
  return static_cast<unsigned>(rc);
}

void Ring::flush_events() noexcept { (void)io_uring_get_events(&ring_); }

bool Ring::cq_overflowed() const noexcept {
  return (IO_URING_READ_ONCE(*ring_.sq.kflags) & IORING_SQ_CQ_OVERFLOW) != 0U;
}

} // namespace Coring5
