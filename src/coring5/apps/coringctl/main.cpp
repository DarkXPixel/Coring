// coringctl: talks to coringd's control socket.
//   coringctl [--socket PATH]
//   ping|reload|stats|loop-histograms|status|limits|shutdown

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

namespace {
using Clock = std::chrono::steady_clock;

bool wait_ready(int fd, short events, Clock::time_point deadline) {
  pollfd pfd{fd, events, 0};
  for (;;) {
    const auto left = deadline - Clock::now();
    if (left <= Clock::duration::zero()) {
      errno = ETIMEDOUT;
      return false;
    }
    const auto ms = std::chrono::ceil<std::chrono::milliseconds>(left);
    const int rc = ::poll(&pfd, 1, static_cast<int>(ms.count()));
    if (rc > 0) {
      return true; // the nonblocking syscall also handles hangup and errors
    }
    if (rc < 0 && errno != EINTR) {
      return false;
    }
  }
}

bool read_limits(int fd, sockaddr_un &addr, std::string &response) {
  // A single budget includes connection, request, dispatch and all fragments.
  const auto deadline = Clock::now() + std::chrono::seconds{1};
  const auto timely = [&] {
    if (Clock::now() < deadline) {
      return true;
    }
    errno = ETIMEDOUT;
    return false;
  };
  if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    // AF_UNIX returns EAGAIN for a full listen backlog. Fail busy immediately.
    if (errno != EINPROGRESS && errno != EINTR) {
      return false;
    }
    if (!wait_ready(fd, POLLOUT, deadline)) {
      return false;
    }
    int error{};
    socklen_t len = sizeof(error);
    if (::getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) != 0) {
      return false;
    }
    if (error != 0) {
      errno = error;
      return false;
    }
  }
  std::string_view request = "limits\n";
  while (!request.empty()) {
    if (!timely()) {
      return false;
    }
    const auto n = ::send(fd, request.data(), request.size(), MSG_NOSIGNAL);
    if (n > 0) {
      request.remove_prefix(static_cast<std::size_t>(n));
      continue;
    }
    if (n == 0) {
      errno = EPIPE;
      return false;
    }
    if (errno != EINTR &&
        (errno != EAGAIN || !wait_ready(fd, POLLOUT, deadline))) {
      return false;
    }
  }
  constexpr std::size_t max_bytes = 16U << 20;
  char buf[4096];
  while (timely()) {
    const auto n = ::recv(fd, buf, sizeof(buf), 0);
    if (n == 0) {
      if (!timely()) {
        return false;
      }
      if (!response.contains('\0') &&
          response.starts_with("limits_version=1 ") &&
          response.ends_with("\nlimits_end=1\n")) {
        return true;
      }
      errno = EPROTO;
      return false;
    }
    if (n < 0) {
      if (errno == EINTR ||
          (errno == EAGAIN && wait_ready(fd, POLLIN, deadline))) {
        continue;
      }
      return false;
    }
    if (static_cast<std::size_t>(n) > max_bytes - response.size()) {
      errno = EMSGSIZE;
      return false;
    }
    response.append(buf, static_cast<std::size_t>(n));
  }
  return false;
}
} // namespace

int main(int argc, char **argv) {
  std::string path = "/run/coring/control.sock";
  std::string command;
  for (int i = 1; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--socket" && i + 1 < argc) {
      path = argv[++i];
    } else if (command.empty()) {
      command = a;
    } else {
      command.clear();
      break;
    }
  }
  if (command.empty()) {
    std::fputs("usage: coringctl [--socket PATH] "
               "ping|reload|stats|loop-histograms|status|limits|shutdown\n",
               stderr);
    return 2;
  }

  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  if (path.size() >= sizeof(addr.sun_path)) {
    std::fputs("socket path too long\n", stderr);
    return 2;
  }
  std::memcpy(addr.sun_path, path.c_str(), path.size() + 1);

  const bool limits = command == "limits";
  const int fd = ::socket(
      AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | (limits ? SOCK_NONBLOCK : 0), 0);
  if (limits) {
    std::string snapshot;
    const bool ok = fd >= 0 && read_limits(fd, addr, snapshot);
    const int error = errno;
    if (fd >= 0) {
      ::close(fd);
    }
    if (!ok) {
      std::fprintf(stderr, "coringctl: limits unavailable: %s\n",
                   error == ETIMEDOUT ? "timeout after 1000 ms"
                                      : std::strerror(error));
      return 1;
    }
    std::fputs(snapshot.c_str(), stdout);
    return 0;
  }
  if (fd < 0 ||
      ::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0) {
    std::perror(("coringctl: connect " + path).c_str());
    return 1;
  }
  command.push_back('\n');
  if (::send(fd, command.data(), command.size(), MSG_NOSIGNAL) < 0) {
    std::perror("coringctl: send");
    return 1;
  }
  char buf[4096];
  std::string response;
  ssize_t n = 0;
  while ((n = ::recv(fd, buf, sizeof(buf), 0)) > 0) {
    response.append(buf, static_cast<std::size_t>(n));
  }
  std::fputs(response.c_str(), stdout);
  ::close(fd);
  return response.starts_with("ERR") ? 1 : 0;
}
