// coringd: the Coring5 daemon.
//
//   coringd --config /etc/coring/coring.toml [--control
//   /run/coring/control.sock]
//           [--check-config]
//
// Signals (handled by this thread only, through signalfd; workers block all):
//   SIGTERM/SIGINT  graceful shutdown (drain)
//   SIGHUP          reload configuration

#include "coring5/runtime/Daemon.hpp"

#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <string_view>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <unistd.h>

namespace {

void usage() {
  std::fputs(
      "usage: coringd --config FILE [--control SOCKET] [--check-config]\n",
      stderr);
}

} // namespace

int main(int argc, char **argv) {
  Coring5::DaemonOptions opts;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--config" && i + 1 < argc) {
      opts.config_path = argv[++i];
    } else if (a == "--control" && i + 1 < argc) {
      opts.control_socket = argv[++i];
    } else if (a == "--check-config") {
      opts.check_only = true;
    } else {
      usage();
      return 2;
    }
  }
  if (opts.config_path.empty()) {
    usage();
    return 2;
  }

  // Block before any thread is created so every worker inherits the mask.
  sigset_t set;
  sigemptyset(&set);
  sigaddset(&set, SIGINT);
  sigaddset(&set, SIGTERM);
  sigaddset(&set, SIGHUP);
  ::pthread_sigmask(SIG_BLOCK, &set, nullptr);
  std::signal(SIGPIPE, SIG_IGN);
  const int sfd = ::signalfd(-1, &set, SFD_CLOEXEC);
  if (sfd < 0) {
    std::perror("signalfd");
    return 1;
  }

  // A reload rejection must also be reportable without opening an FD.
  const Coring5::FdOwner diagnostic(::open(
      "/proc/self/fd/2", O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_APPEND | O_NOCTTY));
  const auto log_line = [&](std::string_view message) {
    if (diagnostic) {
      (void)::write(diagnostic.get(), message.data(), message.size());
    } else {
      (void)::send(STDERR_FILENO, message.data(), message.size(),
                   MSG_DONTWAIT | MSG_NOSIGNAL);
    }
  };
  Coring5::Daemon daemon(opts);
  if (auto r = daemon.start(); !r) {
    log_line("coringd: " + r.error() + "\n");
    return 1;
  }
  if (opts.check_only) {
    std::puts("configuration OK");
    return 0;
  }
  log_line("coringd: " + daemon.status() + "\n");

  auto next_ticket_check = Coring5::Clock::now();
  while (!daemon.stop_requested()) {
    if (const auto now = Coring5::Clock::now(); now >= next_ticket_check) {
      next_ticket_check = now + std::chrono::seconds{1};
      if (auto rotation = daemon.rotate_tickets(); !rotation) {
        log_line("coringd: " + rotation.error() + "\n");
      }
    }
    pollfd p{sfd, POLLIN, 0};
    if (::poll(&p, 1, 200) <= 0) {
      continue; // timeout also lets a control-socket shutdown be noticed
    }
    signalfd_siginfo si{};
    if (::read(sfd, &si, sizeof(si)) != static_cast<ssize_t>(sizeof(si))) {
      continue;
    }
    if (si.ssi_signo == SIGHUP) {
      log_line("coringd: reload: " + daemon.reload() + "\n");
    } else {
      break;
    }
  }

  if (auto r = daemon.stop(); !r) {
    log_line(std::string("coringd: access log: ") +
             std::strerror(r.error().sys) + "\n");
    return 1;
  }
  return 0;
}
