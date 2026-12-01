#include "coring5/net/IdleUpstreams.hpp"
#include "http1_conn_harness.hpp"
#include <arpa/inet.h>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <poll.h>

using namespace Coring5;
using namespace Coring5::Test;

namespace {
using Op = ConnHarness::Outstanding;

ConfigSnapshot routes() {
  ConfigSnapshot config;
  auto &listener = config.listeners.emplace_back();
  listener.id = kHttpListener;
  listener.route = "site";
  auto &site = config.routes["site"];
  site.hosts.emplace("", 0);
  auto &host = site.vhosts.emplace_back();
  host.exact = {
      {"/file", StaticRoute{"/files"}},
      {"/proxy", ProxyRoute{"origin", UpstreamId{1}}}};
  host.prefix.emplace("/app", StaticRoute{
      "/files", std::make_shared<const StaticFileOptions>(StaticFileOptions{
          .index = "home.html", .try_files = {"$uri", "$uri/", "/spa.html"}})});
  auto &up = config.upstreams.emplace_back();
  up.id = UpstreamId{1};
  up.backends.push_back(*Endpoint::parse("127.0.0.1:8000"));
  return config;
}

FdOwner loopback() {
  FdOwner listener(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  FdOwner client(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  auto *sa = reinterpret_cast<sockaddr *>(&addr);
  socklen_t size = sizeof(addr);
  if (::bind(listener.get(), sa, size) || ::listen(listener.get(), 1) ||
      ::getsockname(listener.get(), sa, &size) ||
      ::connect(client.get(), sa, size)) {
    throw std::runtime_error("loopback setup failed");
  }
  return FdOwner(::accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC));
}

class AdapterIo : public ::testing::Test {
protected:
  ConfigSnapshot config = routes();
  StaticRoots roots;
  UpstreamPool upstreams;
  std::unique_ptr<ConnHarness> harness;
  size_t initial_fds{};
  size_t fd_count() const {
    return static_cast<size_t>(std::distance(
        std::filesystem::directory_iterator("/proc/self/fd"), {}));
  }
  void SetUp() override {
    initial_fds = fd_count();
    auto root = StaticFileRoot::open("/tmp");
    ASSERT_TRUE(root);
    roots.directories.emplace("/files", std::move(*root));
    upstreams.apply_config(config);
    harness = std::make_unique<ConnHarness>(8, 8, ConnHarness::base_limits(),
                                            &config, kStageChunk, loopback());
    harness->ctx().upstreams = &upstreams;
    harness->ctx().static_roots = &roots;
  }
  void TearDown() override {
    if (harness) {
      harness->c().core.close(harness->ctx(), Errc::Shutdown);
      harness->reconcile();
      harness->flush_pending();
      ASSERT_TRUE(harness->closed());
      harness->reap_closed();
      harness->expect_clean_end();
      EXPECT_EQ(harness->buffers().free_count(), harness->buffers().count());
      harness.reset();
    }
    roots.directories.clear();
    EXPECT_EQ(fd_count(), initial_fds);
  }
  bool pending(OpKind kind, uint8_t aux = 0) const {
    return std::ranges::any_of(harness->outstanding_, [&](const auto &op) {
      return op.kind == kind && op.tag.aux() == aux;
    });
  }
  Op operation(OpKind kind, uint8_t aux = 0) {
    for (auto op : harness->outstanding_) {
      if (op.kind == kind && op.tag.aux() == aux) {
        return op;
      }
    }
    throw std::runtime_error("missing submission kind " +
                             std::to_string(static_cast<int>(kind)));
  }
  void done(Op op, int result) {
    harness->deliver_op(op, result);
    harness->drain_exchanges();
  }
  void request(std::string_view raw) {
    while (!raw.empty()) {
      auto part = raw.substr(0, kBuffer);
      ASSERT_TRUE(pending(OpKind::Recv));
      harness->deliver_recv(part);
      harness->drain_exchanges();
      raw.remove_prefix(part.size());
    }
  }
  std::string sent(uint8_t aux = 0) {
    std::string bytes;
    while (pending(OpKind::Send, aux)) {
      auto op = operation(OpKind::Send, aux);
      const auto n =
          std::min(op.len, 9U); // short completions, including chunk framing
      bytes.append(static_cast<const char *>(op.buf), n);
      done(op, static_cast<int>(n));
    }
    return bytes;
  }
  void connected(int result = 0) {
    done(operation(OpKind::LinkTimeout), -ECANCELED);
    done(operation(OpKind::Connect), result);
  }
  void upstream(std::string_view bytes) {
    while (!bytes.empty()) {
      auto op = operation(OpKind::Recv, kAuxPeer);
      auto part = bytes.substr(0, op.len);
      std::memcpy(const_cast<void *>(op.buf), part.data(), part.size());
      done(op, static_cast<int>(part.size()));
      bytes.remove_prefix(part.size());
    }
  }
  Op file_open(std::string_view path) {
    auto open = operation(OpKind::FileOpen);
    EXPECT_EQ(std::string_view(static_cast<const char *>(open.buf)), path);
    return open;
  }
  void opened(uint64_t size, std::string_view path = "file", unsigned type = S_IFREG) {
    const int fd = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
    ASSERT_GE(fd, 0);
    done(file_open(path), fd);
    auto stat = operation(OpKind::FileStat);
    EXPECT_EQ(stat.fd, fd);
    auto *out = static_cast<struct statx *>(const_cast<void *>(stat.buf));
    out->stx_mask = StaticFileRoot::stat_fields;
    out->stx_mode = static_cast<uint16_t>(type | 0444);
    out->stx_size = size;
    done(stat, 0);
  }
};

TEST_F(AdapterIo, FileReadStopsAtCreditAndSurvivesRootRetirement) {
  request(req("GET", "/file", "Range: bytes=5-104\r\n"));
  roots.directories.clear();
  harness->ctx().snapshot = nullptr;
  opened(120);
  auto first = operation(OpKind::Read);
  EXPECT_EQ(first.offset, 5u);
  ASSERT_EQ(first.len, kHigh);
  std::memset(const_cast<void *>(first.buf), 'a', first.len);
  done(first, static_cast<int>(first.len));
  EXPECT_FALSE(pending(OpKind::Read));
  auto wire = sent();
  auto last = operation(OpKind::Read);
  EXPECT_EQ(last.offset, 5u + kHigh);
  EXPECT_EQ(last.len, 100u - kHigh);
  std::memset(const_cast<void *>(last.buf), 'b', last.len);
  done(last, static_cast<int>(last.len));
  wire += sent();
  EXPECT_TRUE(wire.starts_with("HTTP/1.1 206"));
  EXPECT_TRUE(wire.contains("Content-Range: bytes 5-104/120\r\n"));
  EXPECT_TRUE(
      wire.ends_with(std::string(kHigh, 'a') + std::string(last.len, 'b')));
}

TEST_F(AdapterIo, FileOpenWinningCloseRaceReleasesReturnedFd) {
  request(req("GET", "/file"));
  auto op = operation(OpKind::FileOpen);
  harness->c().core.close(harness->ctx(), Errc::Shutdown);
  harness->reconcile();
  auto late = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(late, 0);
  done(op, late);
  EXPECT_EQ(::fcntl(late, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
}

TEST_F(AdapterIo, StaticFallbackKeepsLookupPolicyAcrossReload) {
  request(req("HEAD", "/app/client?q=1", "If-None-Match: *\r\n"));
  const auto first = file_open("app/client");
  auto next = routes();
  auto &route = std::get<StaticRoute>(next.routes.at("site").vhosts.front().prefix.at("/app"));
  route.options = std::make_shared<const StaticFileOptions>(StaticFileOptions{
      .index = "updated.html", .try_files = {"$uri/", "/updated.html"}});
  config = std::move(next);
  roots.directories.clear();
  auto root = StaticFileRoot::open("/tmp");
  ASSERT_TRUE(root);
  roots.directories.emplace("/files", std::move(*root));

  done(first, -ENOENT);
  const auto directory = file_open("app/client/home.html");
  EXPECT_EQ(directory.fd, first.fd);
  EXPECT_GE(::fcntl(directory.fd, F_GETFD), 0);
  done(directory, -ENOENT);
  EXPECT_EQ(file_open("spa.html").fd, first.fd);
  opened(10, "spa.html");
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 304"));
  EXPECT_FALSE(pending(OpKind::Read));

  request(req("HEAD", "/app/client"));
  done(file_open("app/client/updated.html"), -ENOENT);
  opened(16, "updated.html");
  const auto wire = sent();
  EXPECT_TRUE(wire.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(wire.ends_with("Content-Length: 16\r\n\r\n"));
  EXPECT_FALSE(pending(OpKind::Read));
}

TEST_F(AdapterIo, StaticDirectoryWithoutIndexReturnsForbidden) {
  request(req("GET", "/file"));
  opened(0, "file", S_IFDIR);
  done(file_open("file/index.html"), -ENOENT);
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 403"));
  EXPECT_FALSE(pending(OpKind::FileOpen));
}

TEST_F(AdapterIo, StaticFallbackRangeUsesFinalFileSize) {
  request(req("GET", "/app/client", "Range: bytes=2-4\r\n"));
  done(file_open("app/client"), -ENOENT);
  done(file_open("app/client/home.html"), -ENOENT);
  opened(8, "spa.html");
  const auto read = operation(OpKind::Read);
  EXPECT_EQ(read.offset, 2u);
  ASSERT_EQ(read.len, 3u);
  std::memcpy(const_cast<void *>(read.buf), "spa", 3);
  done(read, 3);
  const auto wire = sent();
  EXPECT_TRUE(wire.starts_with("HTTP/1.1 206"));
  EXPECT_TRUE(wire.contains("Content-Range: bytes 2-4/8\r\n"));
  EXPECT_TRUE(wire.ends_with("\r\n\r\nspa"));
}

TEST_F(AdapterIo, StaticFallbackDoesNotRetrySymlinkFailure) {
  request(req("GET", "/app/linked"));
  done(file_open("app/linked"), -ELOOP);
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 404"));
  EXPECT_FALSE(pending(OpKind::FileOpen));
}

TEST_F(AdapterIo, StaticFallbackOpenWinningCloseRaceReleasesReturnedFd) {
  request(req("GET", "/app/missing"));
  done(file_open("app/missing"), -ENOENT);
  const auto op = file_open("app/missing/home.html");
  harness->c().core.close(harness->ctx(), Errc::Shutdown);
  harness->reconcile();
  const int late = ::open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(late, 0);
  done(op, late);
  EXPECT_EQ(::fcntl(late, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
}

TEST_F(AdapterIo, FileTruncationAbortsAfterHead) {
  request(req("GET", "/file"));
  opened(300);
  auto wire = sent();
  ASSERT_TRUE(wire.starts_with("HTTP/1.1 200"));
  done(operation(OpKind::Read), 0);
  EXPECT_TRUE(harness->closing());
}

TEST_F(AdapterIo, ProxyStreamsChunkedUploadAndFiltersBothHeadsAcrossReload) {
  request(
      req("POST", "/proxy",
          "Transfer-Encoding: chunked\r\nExpect: 100-continue\r\nConnection: "
          "private\r\nPrivate: secret\r\nX-Forwarded-For: fake\r\n"));
  connected();
  auto head = sent(kAuxPeer);
  EXPECT_TRUE(head.starts_with("POST /proxy HTTP/1.1"));
  EXPECT_TRUE(head.contains("X-Forwarded-For: 127.0.0.1\r\n"));
  EXPECT_TRUE(head.contains("X-Forwarded-Proto: http\r\n"));
  EXPECT_TRUE(head.contains("X-Forwarded-Host: a\r\n"));
  EXPECT_FALSE(head.contains("fake"));
  EXPECT_FALSE(head.contains("secret"));
  upstream("HTTP/1.1 100 Continue\r\n\r\n");
  EXPECT_EQ(sent(), "HTTP/1.1 100 Continue\r\n\r\n");
  request("4\r\nbody\r\n0\r\n\r\n");
  EXPECT_EQ(sent(kAuxPeer), "4\r\nbody\r\n0\r\n\r\n");
  harness->ctx().snapshot = nullptr;
  upstreams.apply_config(ConfigSnapshot{});
  upstream("HTTP/1.1 201 Created\r\nTransfer-Encoding: chunked\r\nConnection: "
           "hidden\r\nHidden: secret\r\nX-Origin: "
           "one\r\n\r\n4\r\n1234\r\n0\r\n\r\n");
  auto wire = sent();
  EXPECT_TRUE(wire.starts_with("HTTP/1.1 201"));
  EXPECT_TRUE(wire.contains("X-Origin: one\r\n"));
  EXPECT_FALSE(wire.contains("secret"));
  EXPECT_TRUE(wire.ends_with("4\r\n1234\r\n0\r\n\r\n"));
}

TEST_F(AdapterIo, ForwardsOnlyPermittedTrailersToOptedInClients) {
  request(req("GET", "/proxy", "Connection: TE\r\nTE: Trailers\r\n"));
  connected();
  const auto head = sent(kAuxPeer);
  EXPECT_TRUE(head.contains("Connection: close, TE\r\n"));
  EXPECT_TRUE(head.contains("TE: trailers\r\n"));
  upstream("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n"
           "4\r\nbody\r\n0\r\nX-Checksum: abc\r\nSet-Cookie: secret\r\n\r\n");
  const auto wire = sent();
  EXPECT_TRUE(wire.ends_with("4\r\nbody\r\n0\r\nX-Checksum: abc\r\n\r\n"));
  EXPECT_FALSE(wire.contains("secret"));
  EXPECT_EQ(get(harness->metrics().trailers_forwarded), 1U);
  EXPECT_EQ(get(harness->metrics().trailers_dropped), 1U);
}

TEST_F(AdapterIo, RejectsTrailerNominatedByUpstreamConnection) {
  request(req("GET", "/proxy"));
  connected();
  sent(kAuxPeer);
  upstream("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n"
           "Connection: X-Private\r\n\r\n");
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 200"));
  upstream("0\r\nX-Private: data\r\n\r\n");
  EXPECT_TRUE(sent().empty());
  EXPECT_TRUE(harness->closing());
  EXPECT_EQ(get(harness->metrics().trailers_rejected), 1U);
}

TEST_F(AdapterIo, UpgradeRelaysRawBytesAndDrainsOnPeerEof) {
  request(req("GET", "/proxy",
              "Connection: Upgrade\r\nUpgrade: WebSocket\r\n"
              "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
              "Sec-WebSocket-Version: 13\r\n") + "client-tail");
  connected();
  const auto handshake = sent(kAuxPeer);
  EXPECT_TRUE(handshake.contains("Upgrade: websocket\r\n"));
  EXPECT_TRUE(handshake.contains("Connection: Upgrade\r\n"));
  EXPECT_TRUE(handshake.contains("Sec-WebSocket-Version: 13\r\n"));
  EXPECT_FALSE(handshake.contains("client-tail"));

  upstream("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n"
           "Upgrade: websocket\r\n"
           "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\nserver-tail");
  EXPECT_EQ(sent(kAuxPeer), "client-tail");
  const auto wire = sent();
  EXPECT_TRUE(wire.starts_with("HTTP/1.1 101 Switching Protocols\r\n"));
  EXPECT_TRUE(wire.contains("Upgrade: websocket\r\n"));
  EXPECT_TRUE(wire.contains("Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n"));
  EXPECT_TRUE(wire.ends_with("\r\n\r\nserver-tail"));
  EXPECT_FALSE(wire.contains("Transfer-Encoding"));
  request("more-client-data");
  EXPECT_EQ(sent(kAuxPeer), "more-client-data");
  upstream("more-server-data");
  EXPECT_EQ(sent(), "more-server-data");
  done(operation(OpKind::Recv, kAuxPeer), 0);
  EXPECT_TRUE(harness->closing());
}

TEST_F(AdapterIo, UnsolicitedUpgradeIsRejectedBeforeSwitching) {
  request(req("GET", "/proxy"));
  connected();
  sent(kAuxPeer);
  upstream("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\n"
           "Upgrade: websocket\r\n\r\n");
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 502"));
}

TEST_F(AdapterIo, RetryUnsentGetButNeverReplayShortWrite) {
  request(req("GET", "/proxy"));
  connected();
  done(operation(OpKind::Send, kAuxPeer), -EPIPE);
  EXPECT_EQ(get(harness->metrics().upstream_retries), 1U);
  connected();
  done(operation(OpKind::Send, kAuxPeer), 1);
  done(operation(OpKind::Send, kAuxPeer), -EPIPE);
  EXPECT_FALSE(pending(OpKind::Connect));
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 502"));
}

TEST_F(AdapterIo, PeerCloseAfterIdleProbeRetriesOnlyUnsentRequest) {
  IdleUpstreams idle;
  harness->ctx().idle_upstreams = &idle;
  int pair[2];
  ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
  FdOwner server(pair[1]);
  const auto ref = upstreams.pick(UpstreamId{1}, harness->ctx().now);
  ASSERT_TRUE(ref);
  idle.park(*ref, harness->ctx().now + Millis(1000), FdOwner(pair[0]));
  EXPECT_EQ(upstreams.active(*ref), 0U);

  request(req("GET", "/proxy"));
  EXPECT_FALSE(pending(OpKind::Connect));
  EXPECT_EQ(upstreams.active(*ref), 1U);
  server.reset();
  done(operation(OpKind::Send, kAuxPeer), -EPIPE);
  EXPECT_EQ(get(harness->metrics().upstream_retries), 1U);
  connected();
  done(operation(OpKind::Send, kAuxPeer), 1);
  done(operation(OpKind::Send, kAuxPeer), -EPIPE);
  EXPECT_FALSE(pending(OpKind::Connect));
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 502"));
  EXPECT_EQ(upstreams.active(*ref), 0U);
  harness->ctx().idle_upstreams = nullptr;
}

TEST_F(AdapterIo, DirtyOrClosedIdleSocketsAreEvictedBeforeSend) {
  IdleUpstreams idle;
  const auto ref = upstreams.pick(UpstreamId{1}, harness->ctx().now);
  ASSERT_TRUE(ref);
  for (bool closed : {false, true}) {
    int pair[2];
    ASSERT_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair), 0);
    FdOwner peer(pair[1]);
    if (closed) {
      peer.reset();
    } else {
      ASSERT_EQ(::send(peer.get(), "x", 1, MSG_NOSIGNAL), 1);
    }
    idle.park(*ref, harness->ctx().now + Millis(1000), FdOwner(pair[0]));
    EXPECT_FALSE(idle.take(*ref, harness->ctx().now));
  }
}

TEST_F(AdapterIo, FailedPostDialIsNeverRetried) {
  request(req("POST", "/proxy"));
  connected(-ECONNREFUSED);
  EXPECT_FALSE(pending(OpKind::Connect));
  EXPECT_EQ(get(harness->metrics().upstream_retries), 0U);
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 503"));
}

TEST_F(AdapterIo, InvalidUpstreamFramingFailsBeforeFinalHead) {
  request(req("GET", "/proxy"));
  connected();
  sent(kAuxPeer);
  upstream("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nTransfer-Encoding: "
           "chunked\r\n\r\n");
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 502"));
}

TEST_F(AdapterIo, ProxyEarlyFinalWithUploadInFlightDrainsBothFds) {
  request(req("PUT", "/proxy", "Content-Length: 20\r\n") + "abc");
  connected();
  auto head = operation(OpKind::Send, kAuxPeer);
  done(head, static_cast<int>(head.len));
  const auto upload = operation(OpKind::Send, kAuxPeer);
  upstream("HTTP/1.1 413 Too Large\r\nContent-Length: 0\r\n\r\n");
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 413"));
  EXPECT_TRUE(harness->closing());
  EXPECT_EQ(std::string_view(static_cast<const char *>(upload.buf), upload.len),
            "abc");
  done(upload, -EPIPE);
}

TEST_F(AdapterIo, UpstreamTimeoutWithReceiveInFlightReturns504) {
  request(req("GET", "/proxy"));
  connected();
  sent(kAuxPeer);
  auto read = operation(OpKind::Recv, kAuxPeer);
  harness->c().on_timer(harness->ctx(), DeadlineKind::UpstreamRead);
  harness->drain_exchanges();
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 504"));
  done(read, -ECANCELED);
}

TEST_F(AdapterIo, ProxyStopsReceivingAtResponseWatermarkAndFinishesAtEof) {
  request(req("GET", "/proxy"));
  connected();
  sent(kAuxPeer);
  upstream("HTTP/1.0 200 OK\r\n\r\n");
  upstream(std::string(kHigh, 'x'));
  EXPECT_FALSE(pending(OpKind::Recv, kAuxPeer));
  auto wire = sent();
  ASSERT_TRUE(pending(OpKind::Recv, kAuxPeer));
  done(operation(OpKind::Recv, kAuxPeer), 0);
  wire += sent();
  EXPECT_TRUE(wire.contains("Transfer-Encoding: chunked"));
  EXPECT_EQ(std::ranges::count(wire, 'x'), kHigh);
  EXPECT_TRUE(wire.ends_with("0\r\n\r\n"));
}

TEST_F(AdapterIo, DisconnectDuringLinkedDialWaitsForBothCompletions) {
  request(req("GET", "/proxy"));
  auto connect = operation(OpKind::Connect);
  auto timeout = operation(OpKind::LinkTimeout);
  done(operation(OpKind::Disconnect), POLLERR);
  EXPECT_TRUE(harness->closing());
  done(timeout, -ECANCELED);
  done(connect, 0);
  EXPECT_FALSE(pending(OpKind::Send, kAuxPeer));
}

TEST_F(AdapterIo, TruncatedProxyBodyCannotRecycleAnInflightPayloadSend) {
  request(req("GET", "/proxy"));
  connected();
  sent(kAuxPeer);
  upstream("HTTP/1.1 200 OK\r\nContent-Length: 1000\r\n\r\n");
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 200"));
  upstream("0123456789abcdef");
  auto payload = operation(OpKind::Send);
  done(operation(OpKind::Recv, kAuxPeer), 0);
  // The Exchange has already returned its chunks to the pool.
  EXPECT_EQ(harness->chunk_pool_.in_use(), 1u); // responder's recv buffer
  EXPECT_EQ(
      std::string_view(static_cast<const char *>(payload.buf), payload.len),
      "0123456789abcdef");
  done(payload, static_cast<int>(payload.len));
  EXPECT_TRUE(harness->closing());
}

TEST_F(AdapterIo, UploadPausesClientReceivesUntilUpstreamConsumesCredit) {
  request(req("PUT", "/proxy", "Content-Length: 128\r\n"));
  request(std::string(kHigh, 'z'));
  EXPECT_FALSE(pending(OpKind::Recv));
  connected();
  auto head = operation(OpKind::Send, kAuxPeer);
  done(head, static_cast<int>(head.len));
  EXPECT_EQ(sent(kAuxPeer), std::string(kHigh, 'z'));
  EXPECT_TRUE(pending(OpKind::Recv));
  request(std::string(kHigh, 'x'));
  EXPECT_EQ(sent(kAuxPeer), std::string(kHigh, 'x'));
  upstream("HTTP/1.1 204 No Content\r\n\r\n");
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 204"));
}

TEST_F(AdapterIo, MissingFileCanBeFollowedByAnotherRequest) {
  request(req("GET", "/file"));
  done(operation(OpKind::FileOpen), -ENOENT);
  EXPECT_TRUE(sent().starts_with("HTTP/1.1 404"));
  request(req("HEAD", "/file"));
  opened(10);
  auto head = sent();
  EXPECT_TRUE(head.starts_with("HTTP/1.1 200"));
  EXPECT_TRUE(head.ends_with("Content-Length: 10\r\n\r\n"));
  EXPECT_FALSE(pending(OpKind::Read));
}
} // namespace

namespace {

class DialDeadline : public AdapterIo {
protected:
  void advance_to(TimePoint time) {
    harness->ctx().now = time;
    harness->ctx().timers.advance(time, [this](TimerNode &timer) {
      if (!harness->c().core.closing()) {
        harness->c().on_timer(harness->ctx(), timer.kind);
      }
    });
    harness->drain_exchanges();
  }

  static TimePoint queued_deadline(Op timeout) {
    const auto *ts = static_cast<const __kernel_timespec *>(timeout.buf);
    return TimePoint{std::chrono::seconds{ts->tv_sec} + Nanos{ts->tv_nsec}};
  }

  void expect_one_timeout() {
    EXPECT_FALSE(pending(OpKind::Send, kAuxPeer));
    auto wire = sent();
    EXPECT_TRUE(wire.starts_with("HTTP/1.1 504")) << wire;
    EXPECT_EQ(wire.find("HTTP/1.1", 1), std::string::npos);
    EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 1U);
  }
};

class FractionalDialRetry : public DialDeadline,
                            public ::testing::WithParamInterface<int> {};

TEST_P(FractionalDialRetry, OriginalDeadlineWinsWithoutWheelDispatch) {
  using namespace std::chrono_literals;
  const auto original = harness->ctx().now;
  const auto deadline = original + harness->ctx().limits->connect_timeout;
  request(req("GET", "/proxy"));
  connected();
  harness->ctx().now = original + 500us;
  done(operation(OpKind::Send, kAuxPeer), -EPIPE);
  EXPECT_EQ(get(harness->metrics().upstream_retries), 1U);
  ASSERT_EQ(queued_deadline(operation(OpKind::LinkTimeout)), deadline);
  harness->ctx().now = deadline + Nanos{GetParam()};
  connected();
  if (GetParam() < 0) {
    EXPECT_TRUE(pending(OpKind::Send, kAuxPeer));
    EXPECT_EQ(get(harness->metrics().upstream_connect_ok), 2U);
  } else {
    expect_one_timeout();
    EXPECT_EQ(get(harness->metrics().upstream_connect_ok), 1U);
  }
  EXPECT_EQ(get(harness->metrics().upstream_retries), 1U);
  advance_to(deadline + 2ms);
  EXPECT_TRUE(sent().empty());
}

INSTANTIATE_TEST_SUITE_P(ConnectBoundary, FractionalDialRetry,
                         ::testing::Values(-1, 0, 1));

TEST_F(DialDeadline, InternalRetriesSliceTheSameAbsoluteBudget) {
  using namespace std::chrono_literals;
  auto &ctx = harness->ctx();
  const auto original = ctx.now;
  const auto deadline = original + 3ms;
  auto &spec = config.upstreams.front();
  spec.backends.push_back(*Endpoint::parse("127.0.0.1:8001"));
  spec.backends.push_back(*Endpoint::parse("127.0.0.1:8002"));
  upstreams.apply_config(config);
  ConnCore peer(FdOwner{});
  peer.bind({PoolId::L4, Handle{2, 1}});
  UpstreamDialer dialer;
  ASSERT_EQ(dialer.start(ctx, peer, upstreams, spec.id, 3, deadline),
            DialStatus::Pending);
  const auto complete = [&](int res, OpKind kind) {
    const Cqe cqe{peer.tag(kind), res, 0U};
    EXPECT_TRUE(peer.begin_cqe(cqe));
    const auto result = dialer.on_cqe(ctx, peer, cqe);
    peer.end_cqe(ctx);
    return result;
  };
  for (auto observed : {500us, 1300us}) {
    EXPECT_LT(queued_deadline(Op{harness->ring().pending.back()}), deadline);
    ctx.now = original + observed;
    EXPECT_EQ(complete(-ECONNREFUSED, OpKind::Connect), DialStatus::Pending);
    EXPECT_EQ(complete(-ECANCELED, OpKind::LinkTimeout), DialStatus::Pending);
  }
  EXPECT_EQ(queued_deadline(Op{harness->ring().pending.back()}), deadline);
  ctx.now = deadline;
  EXPECT_EQ(complete(0, OpKind::Connect), DialStatus::Failed);
  EXPECT_TRUE(dialer.pending());
  EXPECT_EQ(complete(-ECANCELED, OpKind::LinkTimeout), DialStatus::Failed);
  EXPECT_EQ(peer.inflight(), 0U);
  EXPECT_EQ(get(harness->metrics().upstream_connect_ok), 0U);
  EXPECT_EQ(get(harness->metrics().upstream_retries), 2U);
}

enum class FirstEvent { Wheel, Connect, Link, CqeBatch };
enum class CancelOrder { BeforeTarget, AfterTarget, Failure };
enum class Outcome { Timeout, Connected, BrokenLink, Unavailable };

struct DialOrder {
  const char *name;
  FirstEvent first;
  Nanos observed;
  int connect;
  int link;
  Outcome outcome = Outcome::Timeout;
  CancelOrder cancel = CancelOrder::BeforeTarget;
  bool full_sq = false;
};

class ConnectTimeoutOrder : public DialDeadline,
                            public ::testing::WithParamInterface<DialOrder> {};

TEST_P(ConnectTimeoutOrder, DeadlineOutcomeAndOwnership) {
  using namespace std::chrono_literals;
  const auto order = GetParam();
  auto &ctx = harness->ctx();
  const auto deadline = ctx.now + ctx.limits->connect_timeout;
  request(req(order.outcome == Outcome::Unavailable ? "POST" : "GET",
              "/proxy"));
  const auto connect = operation(OpKind::Connect);
  const auto timeout = operation(OpKind::LinkTimeout);
  const auto *address = static_cast<const sockaddr *>(connect.buf);
  auto &ring = harness->ring();
  bool connect_pending = true;
  bool link_pending = true;
  const auto connect_done = [&] {
    harness->deliver_op(connect, order.connect);
    connect_pending = false;
  };
  const auto link_done = [&] {
    harness->deliver_op(timeout, order.link);
    link_pending = false;
  };

  // An early/obsolete notification cannot establish a timeout.
  harness->c().on_timer(ctx, DeadlineKind::UpstreamConnect);
  EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 0U);
  if (order.full_sq) {
    ring.sq_capacity = 0;
  }
  ctx.now = deadline + order.observed;
  switch (order.first) {
  case FirstEvent::Wheel:
    advance_to(ctx.now);
    break;
  case FirstEvent::Connect:
    connect_done();
    break;
  case FirstEvent::Link:
    link_done();
    break;
  case FirstEvent::CqeBatch:
    // Worker reaps the entire batch before advancing timers and ready exchanges.
    connect_done();
    link_done();
    break;
  }
  harness->drain_exchanges();

  if (order.outcome == Outcome::BrokenLink) {
    EXPECT_TRUE(harness->closing());
    EXPECT_TRUE(sent().empty());
    EXPECT_TRUE(connect_pending);
    EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
    connect_done();
    EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 1U);
    EXPECT_EQ(get(harness->metrics().upstream_connect_ok), 0U);
    EXPECT_EQ(get(harness->metrics().closes[static_cast<size_t>(Errc::Internal)]),
              1U);
    return;
  }
  if (order.outcome == Outcome::Connected) {
    EXPECT_FALSE(harness->closing());
    EXPECT_TRUE(pending(OpKind::Send, kAuxPeer));
    EXPECT_EQ(get(harness->metrics().upstream_connect_ok), 1U);
    EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 0U);
    return;
  }
  if (order.outcome == Outcome::Unavailable) {
    EXPECT_TRUE(sent().starts_with("HTTP/1.1 503"));
    EXPECT_FALSE(pending(OpKind::Send, kAuxPeer));
    EXPECT_EQ(get(harness->metrics().upstream_connect_ok), 0U);
    EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 1U);
    return;
  }

  EXPECT_FALSE(pending(OpKind::Send, kAuxPeer));
  EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 1U);
  if (connect_pending || link_pending) {
    EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
    EXPECT_EQ(address->sa_family, AF_INET);
  }

  if (order.full_sq) {
    EXPECT_FALSE(harness->closing());
    EXPECT_FALSE(pending(OpKind::Send));
    EXPECT_FALSE(pending(OpKind::Cancel, kAuxDialCancel));
    const auto write = harness->session().deadline();
    EXPECT_EQ(write.kind, Http1::SessionDeadline::WriteStall);
    advance_to(deadline + 4ms); // another SQ miss
    EXPECT_FALSE(pending(OpKind::Send));
    EXPECT_EQ(harness->session().deadline().epoch, write.epoch);
    ring.sq_capacity = static_cast<uint32_t>(ring.pending.size() + 1);
    advance_to(deadline + 6ms); // only one SQE available: response wins
    ASSERT_TRUE(pending(OpKind::Send));
    EXPECT_FALSE(pending(OpKind::Cancel, kAuxDialCancel));
    ring.sq_capacity = ~0U;
    advance_to(deadline + 8ms);
  }
  ASSERT_TRUE(pending(OpKind::Send));
  ASSERT_EQ(pending(OpKind::Cancel, kAuxDialCancel), connect_pending);

  if (connect_pending && order.cancel != CancelOrder::AfterTarget) {
    const auto cancel = operation(OpKind::Cancel, kAuxDialCancel);
    done(cancel, order.cancel == CancelOrder::Failure ? -ENOENT : 0);
    EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
    if (order.cancel == CancelOrder::Failure) {
      EXPECT_FALSE(pending(OpKind::Cancel, kAuxDialCancel));
      advance_to(deadline + 12ms);
      ASSERT_TRUE(pending(OpKind::Cancel, kAuxDialCancel));
      done(operation(OpKind::Cancel, kAuxDialCancel), 0);
    }
  }
  if (connect_pending) {
    connect_done();
  }
  if (link_pending) {
    link_done();
  }
  if (pending(OpKind::Cancel, kAuxDialCancel)) {
    EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
    done(operation(OpKind::Cancel, kAuxDialCancel), 0);
  }
  EXPECT_EQ(::fcntl(connect.fd, F_GETFD), -1);
  EXPECT_EQ(get(harness->metrics().upstream_connect_ok), 0U);
  EXPECT_EQ(get(harness->metrics().upstream_retries), 0U);
  advance_to(deadline + 16ms); // any obsolete dial retry must be harmless
  expect_one_timeout();
  EXPECT_TRUE(sent().empty());
  harness->flush_pending();
  EXPECT_TRUE(harness->closed());
}

using enum FirstEvent;
using enum CancelOrder;
using namespace std::chrono_literals;
INSTANTIATE_TEST_SUITE_P(
    CqeOrders, ConnectTimeoutOrder,
    ::testing::Values(
        DialOrder{"WheelThenOrphan", Wheel, 2ms, 0, -EINVAL},
        DialOrder{"OrphanAtDeadlineThenWheel", Link, 0ns, 0, -EINVAL},
        DialOrder{"ConnectAtDeadlineThenWheel", Connect, 0ns, 0, -ECANCELED},
        DialOrder{"CancelFailureThenTarget", Wheel, 2ms, 0, -ECANCELED,
                  Outcome::Timeout, Failure},
        DialOrder{"TargetsThenCancel", Wheel, 2ms, 0, -ECANCELED,
                  Outcome::Timeout, AfterTarget},
        DialOrder{"WheelThenExpiredBatchWithFullSq", Wheel, 2ms, -ECANCELED,
                  -ETIME, Outcome::Timeout, BeforeTarget, true},
        DialOrder{"ExpiredBatchWithFullSq", CqeBatch, 2ms, -ECANCELED, -ETIME,
                  Outcome::Timeout, BeforeTarget, true},
        DialOrder{"ExpiredOrphanWithFullSq", Link, 2ms, 0, -EINVAL,
                  Outcome::Timeout, BeforeTarget, true},
        DialOrder{"KernelExpiryWithClockSampleBeforeDeadline", Link, -1ns,
                  -ECANCELED, -ETIME},
        DialOrder{"BothCanceledBeforeDeadline", CqeBatch, -1ns, -ECANCELED,
                  -ECANCELED, Outcome::Unavailable},
        DialOrder{"BrokenLinkBeforeDeadline", Link, -1ns, 0, -EINVAL,
                  Outcome::BrokenLink},
        DialOrder{"SuccessBeforeDeadline", CqeBatch, -1ns, 0, -ECANCELED,
                  Outcome::Connected}),
    [](const auto &info) { return info.param.name; });

TEST_F(DialDeadline, ResponseCanFinishBeforeAnyUpstreamTerminalCqe) {
  using namespace std::chrono_literals;
  constexpr std::string_view pipelined =
      "GET /proxy HTTP/1.1\r\nHost:a\r\n\r\n"
      "GET /proxy HTTP/1.1\r\nHost:a\r\n\r\n";
  request(pipelined);
  EXPECT_GT(harness->session().staged(), 0U);
  const auto connect = operation(OpKind::Connect);
  const auto timeout = operation(OpKind::LinkTimeout);
  const auto deadline =
      harness->ctx().now + harness->ctx().limits->connect_timeout;
  advance_to(deadline + 2ms);
  ASSERT_TRUE(pending(OpKind::Cancel, kAuxDialCancel));
  const auto cancel = operation(OpKind::Cancel, kAuxDialCancel);
  expect_one_timeout();
  EXPECT_TRUE(harness->closing());
  EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
  done(cancel, 0);
  done(connect, 0);
  EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
  done(timeout, -ECANCELED);
  harness->flush_pending();
  EXPECT_EQ(::fcntl(connect.fd, F_GETFD), -1);
  EXPECT_EQ(get(harness->metrics().upstream_connect_ok), 0U);
  EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 1U);
  EXPECT_TRUE(sent().empty());
}

TEST_F(DialDeadline, DisconnectDuringDeferredTimeoutResponseKeepsPeerPinned) {
  using namespace std::chrono_literals;
  request(req("GET", "/proxy"));
  const auto connect = operation(OpKind::Connect);
  const auto timeout = operation(OpKind::LinkTimeout);
  auto &ring = harness->ring();
  ring.sq_capacity = static_cast<uint32_t>(ring.pending.size());
  const auto deadline =
      harness->ctx().now + harness->ctx().limits->connect_timeout;
  advance_to(deadline + 2ms);
  EXPECT_FALSE(pending(OpKind::Send));
  ring.sq_capacity = ~0U;
  done(operation(OpKind::Disconnect), POLLERR);
  EXPECT_TRUE(harness->closing());
  advance_to(deadline + 4ms);
  EXPECT_FALSE(pending(OpKind::Send));
  for (auto op : harness->outstanding_) {
    if (op.kind == OpKind::Cancel) {
      done(op, -ENOENT);
      break;
    }
  }
  EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
  done(connect, 0);
  EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
  done(timeout, -ECANCELED);
  harness->flush_pending();
  EXPECT_EQ(::fcntl(connect.fd, F_GETFD), -1);
  EXPECT_EQ(get(harness->metrics().upstream_connect_ok), 0U);
  EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 1U);
  EXPECT_TRUE(sent().empty());
}

TEST_F(DialDeadline, InitialSqRejectionDoesNotBecomeAConnectTimeout) {
  auto &ring = harness->ring();
  // The disconnect poll fits. The connect pair must be queued atomically.
  ring.sq_capacity = static_cast<uint32_t>(ring.pending.size() + 1);
  request(req("GET", "/proxy"));
  EXPECT_TRUE(harness->closing());
  EXPECT_FALSE(pending(OpKind::Connect));
  EXPECT_FALSE(pending(OpKind::LinkTimeout));
  EXPECT_EQ(get(harness->metrics().closes[static_cast<size_t>(Errc::Overloaded)]),
            1U);
  EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 0U);
  EXPECT_TRUE(sent().empty());
  ring.sq_capacity = ~0U;
}

TEST_F(DialDeadline, ResponseRetryStopsAtWriteDeadline) {
  using namespace std::chrono_literals;
  auto &ctx = harness->ctx();
  const auto expiry = ctx.now + ctx.limits->connect_timeout + 2ms;
  request(req("GET", "/proxy"));
  const auto connect = operation(OpKind::Connect);
  const auto timeout = operation(OpKind::LinkTimeout);
  harness->ring().sq_capacity = 0;
  advance_to(expiry);
  EXPECT_FALSE(harness->closing());
  advance_to(expiry + ctx.limits->idle_timeout + 2ms);
  EXPECT_TRUE(harness->closing());
  EXPECT_TRUE(sent().empty());
  EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
  done(connect, 0);
  EXPECT_NE(::fcntl(connect.fd, F_GETFD), -1);
  done(timeout, -ECANCELED);
  harness->flush_pending();
  EXPECT_TRUE(harness->closed());
  EXPECT_EQ(get(harness->metrics().upstream_connect_fail), 1U);
  harness->ring().sq_capacity = ~0U;
}

} // namespace
