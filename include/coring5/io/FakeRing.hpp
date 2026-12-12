#pragma once

// Scripted stand-in for Ring / BufferRing (io/RingSeam.hpp, CORING5_FAKE_RING).
// Every prep_* records the submission (tag + kind) and returns true unless the
// test sets `sq_capacity`; completions are injected with complete(). No kernel,
// no fds are touched. Single-threaded, like the real ring.

#include "coring5/base/Result.hpp"
#include "coring5/io/Cqe.hpp"
#include "coring5/io/RingConfig.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <linux/openat2.h>
#include <memory>
#include <span>
#include <stdexcept>
#include <sys/socket.h>
#include <sys/stat.h>
#include <utility>
#include <vector>

namespace Coring5 {

struct FakeSubmission {
  OpKind kind{OpKind::Nop};
  OpTag tag{};
  int fd{-1};
  const void *buf{nullptr};
  uint32_t len{0};
  uint64_t offset{};
  const void *argument{nullptr};
  uint16_t bgid{};
  bool multishot{false};
  bool notification_pending{false};
};

class FakeBufferRing;

class FakeRing {
public:
  [[nodiscard]] static Result<std::unique_ptr<FakeRing>>
  create(const RingConfig &cfg) {
    auto ring = std::make_unique<FakeRing>();
    ring->sq_capacity = cfg.sq_entries;
    return ring;
  }

  ~FakeRing() {
    if (before_destroy) {
      before_destroy();
    }
  }
  std::function<void()> before_destroy;

  // SQ capacity before prep_* start failing (shed-load paths); ~0 = unlimited.
  uint32_t sq_capacity{~0U};
  uint64_t sq_full{0};

  bool open_file(int dir, const char *path, open_how *how, OpTag t) noexcept {
    if (!rec(OpKind::FileOpen, t, dir, path)) {
      return false;
    }
    pending.back().argument = how;
    return true;
  }
  bool stat_file(int fd, unsigned fields, struct statx *out, OpTag t) noexcept {
    return rec(OpKind::FileStat, t, fd, out, fields);
  }
  bool read_file(int fd, void *buf, uint32_t len, uint64_t offset,
                 OpTag t) noexcept {
    if (!rec(OpKind::Read, t, fd, buf, len)) {
      return false;
    }
    pending.back().offset = offset;
    return true;
  }
  bool cancel_tag(OpTag target, OpTag t) noexcept {
    if (!rec(OpKind::Cancel, t, -1)) {
      return false;
    }
    pending.back().offset = target.raw;
    return true;
  }
  [[nodiscard]] bool accept_multishot(int fd, OpTag t) noexcept {
    return rec(OpKind::Accept, t, fd, nullptr, 0, 0, true);
  }
  [[nodiscard]] bool accept_once(int fd, OpTag t) noexcept {
    return rec(OpKind::Accept, t, fd);
  }
  bool poll_disconnect(int fd, OpTag t) noexcept {
    return rec(OpKind::Disconnect, t, fd);
  }
  [[nodiscard]] bool poll_multishot(int fd, OpTag t) noexcept {
    return rec(OpKind::Mailbox, t, fd, nullptr, 0, 0, true);
  }
  [[nodiscard]] bool recv_provided(int fd, uint16_t bgid, OpTag t) noexcept {
    return rec(OpKind::Recv, t, fd, nullptr, 0, bgid);
  }
  [[nodiscard]] bool recv(int fd, void *b, uint32_t n, OpTag t) noexcept {
    return rec(OpKind::Recv, t, fd, b, n);
  }
  [[nodiscard]] bool recv_multishot_provided(int fd, uint16_t bgid,
                                             OpTag t) noexcept {
    return rec(OpKind::Recv, t, fd, nullptr, 0, bgid, true);
  }
  [[nodiscard]] bool send(int fd, const void *b, uint32_t n,
                          OpTag t) noexcept {
    return rec(OpKind::Send, t, fd, b, n);
  }
  [[nodiscard]] bool send_zc(int fd, const void *b, uint32_t n,
                             OpTag t) noexcept {
    return rec(OpKind::SendZc, t, fd, b, n);
  }
  [[nodiscard]] bool connect(int fd, const sockaddr *address, socklen_t len,
                             OpTag t) noexcept {
    return rec(OpKind::Connect, t, fd, address, len);
  }
  [[nodiscard]] bool connect_with_timeout(int fd, const sockaddr *address,
                                          socklen_t len,
                                          const __kernel_timespec *ts, OpTag t,
                                          OpTag lt, unsigned = 0) noexcept {
    if (pending.size() + 2 > sq_capacity) {
      ++sq_full;
      return false;
    }
    if (!connect(fd, address, len, t) ||
        !rec(OpKind::LinkTimeout, lt, -1, ts)) {
      return false;
    }
    pending.back().offset = t.raw;
    return true;
  }
  [[nodiscard]] bool shutdown(int fd, int, OpTag t) noexcept {
    return rec(OpKind::Shutdown, t, fd);
  }
  [[nodiscard]] bool cancel_fd(int fd, OpTag t) noexcept {
    return rec(OpKind::Cancel, t, fd);
  }
  [[nodiscard]] bool timeout(const __kernel_timespec *ts, OpTag t) noexcept {
    return rec(OpKind::Tick, t, -1, ts);
  }

  // Test side: queue a completion for reap().
  void complete(OpTag t, int32_t res, uint32_t flags = 0) {
    auto &dest =
        cq_.size() < cq_capacity && overflow_.empty() ? cq_ : overflow_;
    dest.push_back(Cqe{t, res, flags});
  }
  [[nodiscard]] bool completion_queued(OpTag tag) const {
    const auto matches = [tag](const Cqe &cqe) {
      return cqe.tag.raw == tag.raw;
    };
    return std::ranges::any_of(cq_, matches) ||
           std::ranges::any_of(overflow_, matches);
  }
  template <class F> unsigned reap(F &&f) {
    unsigned n = 0;
    while (!cq_.empty()) {
      const Cqe c = cq_.front();
      cq_.pop_front();
      if (track_operations) {
        const auto it = std::ranges::find(
            outstanding, c.tag.raw, [](const auto &op) { return op.tag.raw; });
        if (it == outstanding.end() ||
            (c.is_notif() != it->notification_pending) ||
            (c.more() && !(it->multishot ||
                           (it->kind == OpKind::SendZc && !c.is_notif())))) {
          ++ledger_errors;
        } else if (c.more() && it->kind == OpKind::SendZc) {
          it->notification_pending = true;
        } else if (!c.more()) {
          outstanding.erase(it);
        }
      }
      f(c);
      ++n;
    }
    if (after_batch) {
      after_batch();
    }
    return n;
  }
  // "Submitting" moves recorded ops to `submitted` and frees SQ space.
  void flush() { submit_prefix(pending.size()); }
  [[nodiscard]] Result<unsigned> submit_nowait() {
    auto n = pending.size();
    int error = 0;
    if (!submit_script.empty()) {
      n = std::min(n, submit_script.front().prefix);
      error = submit_script.front().error;
      submit_script.pop_front();
    }
    submit_prefix(n);
    flush_events();
    if (error != 0) {
      return unexpected_error(Errc::Internal, error);
    }
    return static_cast<unsigned>(n);
  }
  [[nodiscard]] Result<unsigned> submit_and_wait_bounded() {
    return submit_nowait();
  }
  [[nodiscard]] bool has_sq_space() const noexcept {
    return pending.size() < sq_capacity;
  }
  [[nodiscard]] bool queues_drained() const noexcept {
    return pending.empty() && cq_.empty() && overflow_.empty();
  }
  [[nodiscard]] bool lost_entries() const noexcept {
    return lost_entries_fault;
  }
  bool lost_entries_fault{false};
  unsigned ledger_errors{0};
  [[nodiscard]] bool operations_retired() const noexcept {
    return pending.empty() && outstanding.empty() && ledger_errors == 0;
  }
  struct SubmitOutcome {
    std::size_t prefix;
    int error = 0;
  };
  std::deque<SubmitOutcome> submit_script;
  std::size_t cq_capacity{std::numeric_limits<std::size_t>::max()};
  bool track_operations{false};
  std::vector<FakeSubmission> outstanding;
  // A blocking wait needs a scripted batch. Fail the test at an unexpected
  // wait (e.g. if the worker tries to sleep with a ready Exchange).
  [[nodiscard]] Result<unsigned> submit_and_wait(unsigned min_complete) {
    if (cq_.size() < min_complete && overflow_.empty() &&
        submit_script.empty()) {
      throw std::logic_error("FakeRing: waiting for an unscripted completion");
    }
    return submit_nowait();
  }
  void flush_events() {
    while (!overflow_.empty() && cq_.size() < cq_capacity) {
      cq_.push_back(overflow_.front());
      overflow_.pop_front();
    }
  }
  [[nodiscard]] bool cq_overflowed() const noexcept {
    return !overflow_.empty();
  }
  [[nodiscard]] uint64_t sq_full_events() const noexcept { return sq_full; }

  // Inspect closed connections at the CQ batch boundary, before worker reaping.
  std::function<void()> after_batch;
  std::vector<FakeSubmission> pending;
  std::vector<FakeSubmission> submitted;

private:
  void submit_prefix(std::size_t n) {
    const auto end = pending.begin() + static_cast<std::ptrdiff_t>(n);
    submitted.insert(submitted.end(), pending.begin(), end);
    if (track_operations) {
      outstanding.insert(outstanding.end(), pending.begin(), end);
    }
    for (std::size_t i = 0; i < n; ++i) {
      const auto &op = pending[i];
      if (op.kind == OpKind::LinkTimeout &&
          (i == 0 || pending[i - 1].tag.raw != op.offset)) {
        complete(op.tag,
                 -EINVAL); // kernel discarded the link at the batch boundary
      }
    }
    pending.erase(pending.begin(), end);
  }

  bool rec(OpKind k, OpTag t, int fd, const void *b = nullptr, uint32_t n = 0,
           uint16_t bgid = 0, bool multishot = false) {
    if (pending.size() >= sq_capacity) {
      ++sq_full;
      return false;
    }
    pending.push_back(
        FakeSubmission{k, t, fd, b, n, 0, nullptr, bgid, multishot});
    return true;
  }
  std::deque<Cqe> cq_;
  std::deque<Cqe> overflow_;
};

class FakeBufferRing {
public:
  class Lease {
  public:
    Lease() = default;
    Lease(const Lease &) = delete;
    Lease &operator=(const Lease &) = delete;
    Lease(Lease &&o) noexcept
        : ring_(std::exchange(o.ring_, nullptr)), bid_(o.bid_), len_(o.len_) {}
    Lease &operator=(Lease &&o) noexcept {
      if (this != &o) {
        release();
        ring_ = std::exchange(o.ring_, nullptr);
        bid_ = o.bid_;
        len_ = o.len_;
      }
      return *this;
    }
    ~Lease() { release(); }
    [[nodiscard]] bool valid() const noexcept { return ring_ != nullptr; }
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept;
    [[nodiscard]] uint32_t size() const noexcept { return len_; }
    [[nodiscard]] uint16_t id() const noexcept { return bid_; }
    void release() noexcept;

  private:
    friend class FakeBufferRing;
    Lease(FakeBufferRing *r, uint16_t b, uint32_t n) noexcept
        : ring_(r), bid_(b), len_(n) {}
    FakeBufferRing *ring_{nullptr};
    uint16_t bid_{0};
    uint32_t len_{0};
  };

  enum class BidState : uint8_t { Available, Selected, Leased, Returned };

  [[nodiscard]] static Result<std::unique_ptr<FakeBufferRing>>
  create(FakeRing &, uint16_t bgid, uint32_t count, uint32_t buf_size) {
    return std::make_unique<FakeBufferRing>(count, buf_size, bgid);
  }
  FakeBufferRing(uint32_t count, uint32_t buf_size, uint16_t bgid = 0)
      : buf_size_(buf_size), slab_(static_cast<std::size_t>(count) * buf_size),
        states_(count, BidState::Available), available_(count), count_(count),
        bgid_(bgid) {}
  ~FakeBufferRing() {
    if (before_destroy) {
      before_destroy();
    }
  }
  FakeBufferRing(const FakeBufferRing &) = delete;
  FakeBufferRing &operator=(const FakeBufferRing &) = delete;

  // Simulate kernel selection for a CQE that has yet to be dispatched.
  bool select(uint16_t bid, std::span<const std::byte> data) noexcept {
    if (data.size() > buf_size_ ||
        !transition(bid, BidState::Available, BidState::Selected)) {
      return false;
    }
    std::copy(data.begin(), data.end(),
              slab_.begin() + static_cast<std::ptrdiff_t>(bid) * buf_size_);
    ++selected_;
    return true;
  }
  [[nodiscard]] Lease take(uint16_t bid, uint32_t len) noexcept {
    if (len > buf_size_ ||
        !transition(bid, BidState::Selected, BidState::Leased)) {
      return {};
    }
    --selected_;
    --available_;
    return Lease(this, bid, len);
  }
  [[nodiscard]] std::span<const std::byte> view(uint16_t bid,
                                                uint32_t len) const noexcept {
    return {slab_.data() + static_cast<std::size_t>(bid) * buf_size_, len};
  }
  // Public only in the fake so tests can inject invalid returns.
  bool recycle(uint16_t bid, const Lease &lease) noexcept {
    if (lease.ring_ != this || lease.bid_ != bid) {
      ++invalid_transitions;
      return false;
    }
    if (!transition(bid, BidState::Leased, BidState::Returned)) {
      return false;
    }
    ++pending_;
    ++available_;
    return true;
  }
  void publish() noexcept {
    if (pending_ != 0) {
      std::ranges::replace(states_, BidState::Returned, BidState::Available);
      pending_ = 0;
    }
  }
  [[nodiscard]] Result<> unregister() noexcept {
    if (!registered) {
      return {};
    }
    if (unregister_error != 0) {
      return unexpected_error(Errc::Internal, unregister_error);
    }
    if (available_ != count_ || selected_ != 0 || pending_ != 0) {
      return unexpected_error(Errc::Internal, EBUSY);
    }
    if (before_unregister) {
      before_unregister();
    }
    registered = false;
    return {};
  }
  std::function<void()> before_unregister;
  std::function<void()> before_destroy;
  int unregister_error{0};
  bool registered{true};
  unsigned invalid_transitions{0};
  [[nodiscard]] uint16_t bgid() const noexcept { return bgid_; }
  [[nodiscard]] uint32_t count() const noexcept { return count_; }
  [[nodiscard]] uint32_t buf_size() const noexcept { return buf_size_; }
  [[nodiscard]] uint32_t free_count() const noexcept { return available_; }
  [[nodiscard]] unsigned pending_count() const noexcept { return pending_; }

private:
  bool transition(uint16_t bid, BidState from, BidState to) noexcept {
    if (!registered || bid >= count_ || states_[bid] != from) {
      ++invalid_transitions;
      return false;
    }
    states_[bid] = to;
    return true;
  }

  uint32_t buf_size_;
  std::vector<std::byte> slab_;
  std::vector<BidState> states_;
  uint32_t available_;
  uint32_t count_;
  uint16_t bgid_;
  unsigned selected_{0};
  unsigned pending_{0};
};

inline std::span<const std::byte>
FakeBufferRing::Lease::bytes() const noexcept {
  return ring_ ? ring_->view(bid_, len_) : std::span<const std::byte>{};
}
inline void FakeBufferRing::Lease::release() noexcept {
  if (ring_ != nullptr) {
    ring_->recycle(bid_, *this);
    ring_ = nullptr;
  }
}

} // namespace Coring5
