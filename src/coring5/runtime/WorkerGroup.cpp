#include "coring5/runtime/WorkerGroup.hpp"

#include <condition_variable>
#include <exception>
#include <future>
#include <mutex>

namespace Coring5 {

WorkerGroup::~WorkerGroup() { shutdown(Millis{1000}); }

std::expected<void, std::string>
WorkerGroup::start(const RuntimeConfig &rt,
                   std::span<AccessLogRing> access_logs) {
  return start_workers(rt, access_logs, kStartupTimeout, {});
}

std::expected<void, std::string>
WorkerGroup::start_workers(const RuntimeConfig &rt,
                           std::span<AccessLogRing> access_logs,
                           Millis startup_timeout, StartupHooks hooks) {
  if (running_) {
    return std::unexpected("workers already started");
  }
  const std::size_t n = rt.workers;
  if (!access_logs.empty() && access_logs.size() != n) {
    return std::unexpected("expected one access-log ring per worker");
  }
  IoRecoveryDeadline startup;
  startup.arm(startup_timeout);
  metrics_ = std::make_unique<WorkerMetrics[]>(n);
  mailboxes_.clear();
  for (std::size_t i = 0; i < n; ++i) {
    mailboxes_.push_back(std::make_unique<Mailbox>());
    if (!mailboxes_.back()->valid()) {
      mailboxes_.clear();
      return std::unexpected("eventfd creation failed");
    }
  }

  // Two-phase start: every worker reports init() through a promise, then waits
  // on `go` so nobody runs until ALL initialised successfully.
  std::promise<bool> go;
  std::shared_future<bool> go_future = go.get_future().share();
  struct InitState {
    std::mutex mutex;
    std::condition_variable changed;
    std::size_t ready{};
    std::string error;
    std::exception_ptr exception;
  } state;

  auto rollback = [&] {
    go.set_value(false);
    for (auto &t : threads_) {
      t.join();
    }
    threads_.clear();
    mailboxes_.clear();
    metrics_.reset();
  };
  std::string first_error;
  try {
    for (std::size_t i = 0; i < n; ++i) {
      if (hooks.before_launch) {
        hooks.before_launch(i);
      }
      WorkerInit wi{.id = WorkerId{static_cast<uint16_t>(i)},
                    .runtime = rt,
                    .cpu = rt.cpus.empty() ? -1 : rt.cpus[i],
                    .mailbox = mailboxes_[i].get(),
                    .metrics = &metrics_[i],
                    .access_log =
                        access_logs.empty() ? nullptr : &access_logs[i]};
      threads_.emplace_back(
          [wi = std::move(wi), go_future, &state, hooks]() mutable {
            const auto id = wi.id;
            Worker w(std::move(wi)); // constructed on its own thread
            bool initialized = false;
            try {
              if (hooks.before_init) {
                hooks.before_init(id);
              }
              auto result = w.init();
              initialized = result.has_value();
              std::lock_guard lock(state.mutex);
              if (initialized) {
                ++state.ready;
              } else if (state.error.empty()) {
                state.error = std::move(result.error());
              }
              state.changed
                  .notify_one(); // no further access after releasing the lock
            } catch (...) {
              std::lock_guard lock(state.mutex);
              state.exception = std::current_exception();
              state.changed.notify_one();
            }
            if (initialized) {
              try {
                if (go_future.get()) {
                  w.run();
                } else {
                  w.abort_start();
                  if (hooks.after_rollback) {
                    hooks.after_rollback(id);
                  }
                }
              } catch (...) {
                io_fail_stop("coring5: fail-stop after startup barrier\n");
              }
            }
          });
    }
    std::unique_lock lock(state.mutex);
    state.changed.wait(lock, [&] {
      return state.ready == n || !state.error.empty() || state.exception;
    });
    if (state.exception) {
      std::rethrow_exception(state.exception);
    }
    first_error = std::move(state.error);
  } catch (const std::exception &e) {
    rollback();
    return std::unexpected(e.what());
  } catch (...) {
    rollback();
    return std::unexpected("worker startup failed with an unknown exception");
  }
  if (!first_error.empty()) {
    rollback();
    return std::unexpected(std::move(first_error));
  }
  go.set_value(true);
  running_ = true;
  return {};
}

void WorkerGroup::shutdown(Millis drain_timeout) {
  if (!running_) {
    return;
  }
  IoRecoveryDeadline deadline;
  drain_timeout = drain_budget(drain_timeout);
  deadline.arm(drain_timeout + kIoRecoveryGrace + Millis{1000});
  for (auto &mb : mailboxes_) {
    mb->post(Shutdown{drain_timeout});
  }
  for (auto &t : threads_) {
    if (t.joinable()) {
      t.join();
    }
  }
  threads_.clear();
  if (tls_initialized_) {
    auto control = OpenSslControlScope::acquire();
    retired_tickets_.reset();
    tickets_.reset();
    tls_generations_.clear();
  }
  tls_initialized_ = false;
  for (std::size_t i = 0; i < mailboxes_.size(); ++i) {
    (void)reclaim_openssl_worker(i);
  }
  running_ = false;
}

} // namespace Coring5
