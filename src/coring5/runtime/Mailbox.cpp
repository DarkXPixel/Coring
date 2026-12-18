#include "coring5/runtime/Mailbox.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <sys/eventfd.h>
#include <unistd.h>

namespace Coring5 {

InstallationStatus ListenerReload::installation_status() const noexcept {
  const bool all_applied = std::ranges::all_of(workers, [](const auto &worker) {
    return worker.state == ReloadState::Applied;
  });
  if (all_applied) {
    return InstallationStatus::Applied;
  }
  const bool all_terminal = std::ranges::all_of(workers, [](const auto &worker) {
    return worker.state == ReloadState::Applied ||
           worker.state == ReloadState::Stopped ||
           worker.state == ReloadState::Aborted;
  });
  return all_terminal ? InstallationStatus::Incomplete
                      : InstallationStatus::Pending;
}

void ListenerReload::release_runtime() noexcept {
  roots.reset();
  certificates.reset();
  tls_reservation.reset();
  tickets = nullptr;
  for (auto &worker : workers) {
    worker.upstreams = {};
    std::vector<FdOwner>().swap(worker.fds);
  }
}

Mailbox::Mailbox() : efd_(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)) {}
Mailbox::~Mailbox() = default;

void Mailbox::update_pending() noexcept {
  pending_.store(reload_ || tickets_ || shutdown_, std::memory_order_release);
}

bool Mailbox::reserve_reload(const std::shared_ptr<ListenerReload> &attempt) {
  std::lock_guard lock(mtx_);
  if (closed_ || reload_) {
    return false;
  }
  reload_ = attempt;
  update_pending();
  return true;
}

void Mailbox::release_reload(const ListenerReload *attempt) {
  std::lock_guard lock(mtx_);
  if (reload_.get() == attempt) {
    reload_.reset();
    update_pending();
  }
}

std::shared_ptr<ListenerReload> Mailbox::reload() {
  std::lock_guard lock(mtx_);
  return reload_;
}

bool Mailbox::post_tickets(ApplyTickets update) {
  {
    std::lock_guard lock(mtx_);
    if (closed_ || tickets_) {
      return false;
    }
    tickets_.emplace(std::move(update));
    update_pending();
  }
  (void)notify(); // The worker loop can consume the lane without the wakeup.
  return true;
}

std::optional<ApplyTickets> Mailbox::take_tickets() {
  std::lock_guard lock(mtx_);
  auto result = std::exchange(tickets_, {});
  update_pending();
  return result;
}

void Mailbox::post(Shutdown shutdown) {
  {
    std::lock_guard lock(mtx_);
    if (closed_) {
      return;
    }
    if (!shutdown_ || shutdown.drain_timeout < shutdown_->drain_timeout) {
      shutdown_ = shutdown;
    }
    update_pending();
  }
  (void)notify();
}

std::optional<Shutdown> Mailbox::take_shutdown() {
  std::lock_guard lock(mtx_);
  auto result = std::exchange(shutdown_, {});
  update_pending();
  return result;
}

void Mailbox::close() {
  std::lock_guard lock(mtx_);
  closed_ = true;
  shutdown_.reset();
  update_pending();
}

bool Mailbox::notify() noexcept {
  const uint64_t one = 1;
  ssize_t result;
  do {
    result = ::write(efd_.get(), &one, sizeof(one));
  } while (result < 0 && errno == EINTR);
  return result == sizeof(one) || (result < 0 && errno == EAGAIN);
}

void Mailbox::clear_notification() noexcept {
  uint64_t counter;
  while (::read(efd_.get(), &counter, sizeof(counter)) < 0 && errno == EINTR) {
  }
}

#ifdef CORING5_FAKE_RING
void Mailbox::post(Message message) {
  {
    std::lock_guard lock(mtx_);
    fixtures_.push_back(std::move(message));
  }
  (void)notify();
}

void Mailbox::drain(std::vector<Message> &out) {
  clear_notification();
  std::lock_guard lock(mtx_);
  out.swap(fixtures_);
}
#endif

} // namespace Coring5
