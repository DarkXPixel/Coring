#include "coring5/net/ListenSocket.hpp"

#include <cerrno>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>

namespace Coring5 {

namespace {
bool set_opt(int fd, int level, int name, int value) noexcept {
  return ::setsockopt(fd, level, name, &value, sizeof(value)) == 0;
}
} // namespace

Result<FdOwner> bind_tcp_listener(const Endpoint &ep,
                                  const ListenOptions &opts) {
  FdOwner fd(
      ::socket(ep.family(), SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!fd) {
    return unexpected_error(Errc::Internal, errno);
  }
  if (opts.reuse_addr && !set_opt(fd.get(), SOL_SOCKET, SO_REUSEADDR, 1)) {
    return unexpected_error(Errc::Internal, errno);
  }
  if (opts.reuse_port && !set_opt(fd.get(), SOL_SOCKET, SO_REUSEPORT, 1)) {
    return unexpected_error(Errc::Internal, errno);
  }
  if (ep.family() == AF_INET6 &&
      !set_opt(fd.get(), IPPROTO_IPV6, IPV6_V6ONLY, opts.v6only ? 1 : 0)) {
    return unexpected_error(Errc::Internal, errno);
  }
  if (opts.tcp_nodelay && !set_opt(fd.get(), IPPROTO_TCP, TCP_NODELAY, 1)) {
    return unexpected_error(Errc::Internal, errno);
  }
  if (::bind(fd.get(), ep.sa(), ep.len) != 0) {
    return unexpected_error(Errc::InvalidArgument, errno);
  }
  return fd;
}

Result<void> start_listening(int fd, const ListenOptions &opts) {
  if (::listen(fd, opts.backlog) != 0) {
    return unexpected_error(Errc::Internal, errno);
  }
  return {};
}

Result<FdOwner> create_tcp_listener(const Endpoint &ep,
                                    const ListenOptions &opts) {
  auto fd = bind_tcp_listener(ep, opts);
  if (!fd) {
    return fd;
  }
  if (auto result = start_listening(fd->get(), opts); !result) {
    return std::unexpected(result.error());
  }
  return fd;
}

bool listener_overlap(const Endpoint &a, const Endpoint &b) noexcept {
  if (a.port() != b.port() || a.port() == 0) {
    return false;
  }
  struct Coverage {
    bool v4;
    bool v6;
    uint32_t ipv4;
    in6_addr ipv6;
  };
  const auto coverage = [](const Endpoint &ep) {
    if (ep.family() == AF_INET) {
      const auto &addr =
          reinterpret_cast<const sockaddr_in *>(ep.sa())->sin_addr;
      return Coverage{true, false, addr.s_addr, {}};
    }
    if (ep.family() != AF_INET6) {
      return Coverage{true, true, 0, {}};
    }
    const auto &addr =
        reinterpret_cast<const sockaddr_in6 *>(ep.sa())->sin6_addr;
    if (IN6_IS_ADDR_V4MAPPED(&addr)) {
      uint32_t mapped;
      std::memcpy(&mapped, addr.s6_addr + 12, sizeof(mapped));
      return Coverage{true, false, mapped, {}};
    }
    return Coverage{IN6_IS_ADDR_UNSPECIFIED(&addr) != 0, true, 0, addr};
  };
  const auto left = coverage(a);
  const auto right = coverage(b);
  return (left.v4 && right.v4 &&
          (left.ipv4 == 0 || right.ipv4 == 0 || left.ipv4 == right.ipv4)) ||
         (left.v6 && right.v6 &&
          (IN6_IS_ADDR_UNSPECIFIED(&left.ipv6) ||
           IN6_IS_ADDR_UNSPECIFIED(&right.ipv6) ||
           IN6_ARE_ADDR_EQUAL(&left.ipv6, &right.ipv6)));
}

Result<Endpoint> local_endpoint(int fd) {
  Endpoint ep;
  ep.len = sizeof(ep.addr);
  if (::getsockname(fd, reinterpret_cast<sockaddr *>(&ep.addr), &ep.len) != 0) {
    return unexpected_error(Errc::Internal, errno);
  }
  return ep;
}

} // namespace Coring5
