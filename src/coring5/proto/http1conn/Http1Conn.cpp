#include "coring5/proto/http1conn/Http1Conn.hpp"

#include <algorithm>
#include <cerrno>
#include <limits>

namespace Coring5 {

namespace {

using Http1::SessionDeadline;

class Http1TlsPlaintext final : public TlsPlaintext {
public:
  explicit Http1TlsPlaintext(Http1::ServerSession &session,
                             bool drain_timeout_response, uint32_t epoch,
                             TimePoint deadline, const Limits &current) noexcept
      : session_(session), drain_timeout_response_(drain_timeout_response),
        epoch_(epoch), deadline_(deadline), current_(current) {}

  bool receiving() const noexcept override {
    return !drain_timeout_response_ && session_.rx() != Http1::RxState::Stopped;
  }
  uint32_t receive_credit() noexcept override {
    return drain_timeout_response_ ? 0 : session_.prepare_recv();
  }
  void on_plaintext(std::span<const std::byte> bytes) noexcept override {
    session_.on_data(
        {reinterpret_cast<const char *>(bytes.data()), bytes.size()});
  }
  std::span<const std::byte> pending_send() noexcept override {
    return session_.next_send();
  }
  WriteBudget write_budget(TimePoint now) const noexcept override {
    const auto &wait = session_.deadline();
    const auto interval = session_.rx() == Http1::RxState::Idle &&
                                  wait.kind != SessionDeadline::WriteStall
                              ? current_.idle_timeout
                              : session_.request_limits().idle_timeout;
    const bool transfer =
        wait.kind == SessionDeadline::WriteStall && wait.epoch == epoch_;
    return {interval, transfer ? deadline_ : now + interval};
  }
  void on_staged(uint32_t bytes) noexcept override { session_.on_sent(bytes); }
  std::optional<CloseRequest> close_request() const noexcept override {
    if (!session_.should_close()) {
      return std::nullopt;
    }
    return CloseRequest{session_.close_reason(), session_.hard_failed()};
  }
  Errc on_peer_close() noexcept override {
    session_.on_eof();
    return session_.hard_failed() ? session_.close_reason() : Errc::Eof;
  }

private:
  Http1::ServerSession &session_;
  bool drain_timeout_response_;
  uint32_t epoch_;
  TimePoint deadline_;
  const Limits &current_;
};

DeadlineKind to_kind(SessionDeadline k) noexcept {
  switch (k) {
  case SessionDeadline::KeepAlive:
    return DeadlineKind::KeepAlive;
  case SessionDeadline::HeaderRead:
    return DeadlineKind::HeaderRead;
  case SessionDeadline::BodyIdle:
    return DeadlineKind::BodyIdle;
  case SessionDeadline::WriteStall:
    return DeadlineKind::WriteStall;
  case SessionDeadline::UpstreamFirstByte:
    return DeadlineKind::UpstreamFirstByte;
  case SessionDeadline::MaxLifetime:
    return DeadlineKind::MaxLifetime;
  case SessionDeadline::None:
    break;
  }
  return DeadlineKind::Idle;
}

SessionDeadline from_kind(DeadlineKind k) noexcept {
  switch (k) {
  case DeadlineKind::KeepAlive:
    return SessionDeadline::KeepAlive;
  case DeadlineKind::HeaderRead:
    return SessionDeadline::HeaderRead;
  case DeadlineKind::BodyIdle:
    return SessionDeadline::BodyIdle;
  case DeadlineKind::WriteStall:
    return SessionDeadline::WriteStall;
  case DeadlineKind::UpstreamFirstByte:
    return SessionDeadline::UpstreamFirstByte;
  case DeadlineKind::MaxLifetime:
    return SessionDeadline::MaxLifetime;
  default:
    return SessionDeadline::None;
  }
}

} // namespace

void Http1Conn::start(
    IoContext &ctx, TlsTransportPool *tls_pool,
    const std::shared_ptr<const OpenSslCertificateSet> &certificates) {
  if (tls_pool) {
    auto transport =
        tls_pool->claim(core.self(), certificates, ctx.accepted.listener);
    if (!transport) {
      TlsTransport::reject(ctx, core, transport.error().code);
      return;
    }
    tls_ = std::move(*transport);
  }
  context_ = &ctx;
  listener_ = ctx.accepted.listener;
  routing_listener_ = ctx.accepted.routing_listener.value
                          ? ctx.accepted.routing_listener
                          : listener_;
  Http1::RequestObserver observer{
      this, [](void *self, const Http1::RequestHead &head) noexcept {
        static_cast<Http1Conn *>(self)->select_route(head);
      }};
  observer.current_limits = [](void *self) noexcept -> const Limits & {
    return *static_cast<Http1Conn *>(self)->context_->limits;
  };
  observer.on_trailers = [](void *self, uint32_t forwarded, uint32_t dropped,
                            bool rejected) noexcept {
    auto &metrics = static_cast<Http1Conn *>(self)->context_->metrics;
    if (forwarded != 0) {
      inc(metrics.trailers_forwarded, forwarded);
    }
    if (dropped != 0) {
      inc(metrics.trailers_dropped, dropped);
    }
    if (rejected) {
      inc(metrics.trailers_rejected);
    }
  };
  if (ctx.access_log) {
    observer.on_begin = [](void *self) noexcept {
      static_cast<Http1Conn *>(self)->begin_request();
    };
    observer.on_parsed = [](void *self,
                            const Http1::RequestHead &head) noexcept {
      static_cast<Http1Conn *>(self)->capture_request_head(head);
    };
    observer.on_complete = [](void *self,
                              const Http1::RequestOutcome &outcome) noexcept {
      static_cast<Http1Conn *>(self)->log_request(outcome);
    };
  }
  s_.emplace(*ctx.exchanges, *ctx.stage, *ctx.limits, ctx.buffers.buf_size(),
             SideRef{core.self(), 0}, observer);
  if (tls_) {
    tls_->start(ctx, core);
  } else {
    sync(ctx);
  }
}

void Http1Conn::begin_request() noexcept {
  request_started_ = Clock::now();
  const auto wall = std::chrono::duration_cast<Millis>(
      std::chrono::system_clock::now().time_since_epoch());
  access_record_ = {};
  access_record_.unix_ms =
      static_cast<uint64_t>(std::max(wall, Millis{0}).count());
  access_record_.listener = listener_.value;
}

void Http1Conn::capture_request_head(const Http1::RequestHead &head) noexcept {
  const auto method = head.method.substr(0, access_record_.method.size());
  const auto target = head.target.substr(0, access_record_.target.size());
  std::ranges::copy(method, access_record_.method.begin());
  std::ranges::copy(target, access_record_.target.begin());
  access_record_.method_len = static_cast<uint8_t>(method.size());
  access_record_.target_len = static_cast<uint8_t>(target.size());
}

void Http1Conn::log_request(const Http1::RequestOutcome &outcome) noexcept {
  const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
      Clock::now() - request_started_);
  access_record_.duration_us = static_cast<uint32_t>(
      std::min<int64_t>(elapsed.count(), std::numeric_limits<uint32_t>::max()));
  access_record_.bytes_in = outcome.bytes_in;
  access_record_.bytes_out = outcome.bytes_out;
  access_record_.status = outcome.status;
  if (!context_->access_log->push(access_record_)) {
    inc(context_->metrics.access_log_dropped);
  }
}

void Http1Conn::select_route(const Http1::RequestHead &head) noexcept {
  adapter_.emplace<std::monostate>();
  response_text_.reset();
  location_ = {};
  cursor_ = {};
  response_kind_ = ResponseKind::Synthetic;
  response_status_ = 501;

  const auto *snapshot = context_->snapshot;
  const auto *listener =
      snapshot ? snapshot->find_connection_listener(routing_listener_)
               : nullptr;
  if (!listener || listener->route.empty()) {
    return;
  }

  const auto match = snapshot->match(listener->id, head.host, head.target,
                                     context_->route_scratch);
  if (!match.action) {
    response_status_ = 404;
  } else if (const auto *respond = std::get_if<RespondRoute>(match.action)) {
    response_kind_ = ResponseKind::Respond;
    response_status_ = respond->status;
    response_text_ = respond->text;
  } else if (const auto *redirect = std::get_if<RedirectRoute>(match.action)) {
    response_kind_ = ResponseKind::Redirect;
    response_status_ = redirect->status;
    response_text_ = redirect->text;
    location_ = {"Location", redirect->target()};
  } else {
    auto &ctx = *context_;
    auto &ex = *ctx.exchanges->get(s_->exchange());
    response_status_ = 0;
    if (!watching_disconnect_) {
      watching_disconnect_ = core.counted(
          ctx.ring.poll_disconnect(core.fd(), core.tag(OpKind::Disconnect)));
      if (!watching_disconnect_) {
        core.close(ctx, Errc::Overloaded);
        return;
      }
    }
    if (const auto *file = std::get_if<StaticRoute>(match.action)) {
      adapter_.emplace<FileResponder>(ctx).start(ctx, core, ex, head, *file);
    } else if (ctx.upstreams && ctx.chunks) {
      adapter_
          .emplace<ProxyResponder>(
              ctx, std::get<ProxyRoute>(*match.action).upstream_id,
              s_->request_limits())
          .start(ctx, core, ex, head, tls_ != nullptr);
    } else {
      (void)ex.respond_synthetic(503);
    }
  }
}

void Http1Conn::apply_response(Exchange &ex) noexcept {
  if (response_kind_ == ResponseKind::Synthetic) {
    (void)ex.respond_synthetic(response_status_);
    response_status_ = 0;
    return;
  }

  const auto result = response_kind_ == ResponseKind::Redirect
      ? Redirect::apply(ex, cursor_, response_status_, location_)
      : Respond::apply(ex, cursor_, response_status_,
                       response_text_ ? std::string_view(*response_text_)
                                      : std::string_view{});
  if (!result) {
    if (ex.head_published()) {
      ex.abort(StreamId::Res, result.error().code);
    } else {
      (void)ex.respond_synthetic(500);
    }
  }
  if (!result || *result == ApplyStatus::Done) {
    response_status_ = 0;
    if (response_kind_ == ResponseKind::Respond) {
      response_text_.reset();
    }
  }
}

void Http1Conn::arm_deadline(IoContext &ctx) {
  if (tls_ && !tls_->serving_plaintext()) {
    return; // handshake and shutdown have their own transport deadlines
  }
  const auto &d = s_->deadline();
  const auto wire = tls_ ? tls_->write_deadline() : std::nullopt;
  if (wire &&
      (d.kind == SessionDeadline::WriteStall ||
       (d.kind == SessionDeadline::KeepAlive && d.epoch != armed_epoch_))) {
    // The socket, not staging, determines write progress. The next idle
    // interval cannot start until this response has left the wire.
    armed_epoch_ = 0;
    core.arm_timer_at(ctx, DeadlineKind::TlsWriteStall, *wire);
    return;
  }
  if (d.epoch != armed_epoch_) {
    armed_epoch_ = d.epoch;
    http_deadline_ = ctx.now + d.after;
  } else if (!tls_) {
    return;
  }
  if (wire && (d.kind == SessionDeadline::None || *wire <= http_deadline_)) {
    core.arm_timer_at(ctx, DeadlineKind::TlsWriteStall, *wire);
  } else if (d.kind == SessionDeadline::None) {
    core.cancel_timer();
  } else {
    core.arm_timer_at(ctx, to_kind(d.kind), http_deadline_);
  }
}

bool Http1Conn::stop_if_closing(IoContext &ctx) {
  if (core.closing()) {
    return true;
  }
  if (s_->hard_failed()) {
    // A session abort takes effect even when the ring cannot queue cancels.
    core.close(ctx, s_->close_reason());
    return true;
  }
  return false;
}

void Http1Conn::sync(IoContext &ctx) {
  if (stop_if_closing(ctx)) {
    return;
  }
  auto *proxy = std::get_if<ProxyResponder>(&adapter_);
  if (tls_ && !tls_->serving_plaintext()) {
    if (proxy && proxy->dial_timed_out()) {
      tls_->wake(); // no HTTP output to prioritize over peer cancellation
    }
    return;
  }
  const Handle fresh = s_->take_new_exchange();
  if (!s_->exchange().valid()) {
    response_text_.reset();
    response_status_ = 0;
    if (!s_->closing() && !(proxy && proxy->dial_timed_out())) {
      adapter_.emplace<std::monostate>();
      proxy = nullptr;
    }
  } else if (auto *file = std::get_if<FileResponder>(&adapter_)) {
    file->pump(ctx, core, *ctx.exchanges->get(s_->exchange()));
  } else if (proxy) {
    proxy->pump(ctx, core, *ctx.exchanges->get(s_->exchange()));
    // A final response can overtake an upload. Let the downstream finish,
    // then drain the outstanding peer CQE before reusing its send storage.
    if (proxy->retiring()) {
      s_->on_drain();
    }
  } else if (!send_inflight_ && response_status_ != 0) {
    if (auto *ex = ctx.exchanges->get(s_->exchange())) {
      // Resume the local producer when downstream consumption returns credit.
      if (fresh.valid() ||
          (ex->take_events(Side::Responder) & ExEvent::kResWritable) != 0) {
        apply_response(*ex);
      }
    }
  }

  if (core.closing()) {
    return;
  }
  if (proxy && proxy->take_dial_timeout()) {
    // Keep the responder in place while the peer operations retire.
    s_->on_drain();
    s_->on_exchange_events();
  }
  if (tls_) {
    arm_deadline(ctx);
    tls_->wake();
    return;
  }
  const bool timeout_response = proxy && proxy->dial_timed_out();
  if (!send_inflight_) {
    const auto out = s_->next_send();
    if (!out.empty()) {
      if (!core.counted(ctx.ring.send(core.fd(), out.data(),
                                      static_cast<uint32_t>(out.size()),
                                      core.tag(OpKind::Send)))) {
        if (timeout_response) {
          arm_deadline(ctx);
          proxy->schedule_dial_retry(ctx, core);
        } else {
          core.close(ctx, Errc::Overloaded); // SQ exhausted: shed
        }
        return;
      }
      send_inflight_ = true;
    }
  }

  if (s_->should_close()) {
    core.close(ctx, s_->close_reason());
    return;
  }

  if (!timeout_response && !recv_inflight_ && s_->prepare_recv() > 0) {
    if (!core.counted(ctx.ring.recv_provided(core.fd(), ctx.buffers.bgid(),
                                             core.tag(OpKind::Recv)))) {
      core.close(ctx, Errc::Overloaded);
      return;
    }
    recv_inflight_ = true;
  }

  arm_deadline(ctx);
  if (timeout_response) {
    proxy->cancel_expired_connect(ctx, core);
  }
}

void Http1Conn::on_tls(IoContext &ctx) {
  if (stop_if_closing(ctx)) {
    return;
  }
  auto *proxy = std::get_if<ProxyResponder>(&adapter_);
  const bool timeout_response =
      proxy && proxy->dial_timed_out() && tls_->serving_plaintext();
  if (timeout_response && !ctx.ring.has_sq_space()) {
    arm_deadline(ctx);
    proxy->schedule_dial_retry(ctx, core);
    return;
  }
  Http1TlsPlaintext application(*s_, timeout_response, armed_epoch_,
                                http_deadline_, *ctx.limits);
  if (tls_->pump(ctx, core, application)) {
    sync(ctx);
  }
  if (!core.closing()) {
    arm_deadline(ctx);
    proxy = std::get_if<ProxyResponder>(&adapter_);
    if (proxy && proxy->dial_timed_out()) {
      proxy->cancel_expired_connect(ctx, core);
    }
  }
}

void Http1Conn::on_cqe(IoContext &ctx, const Cqe &cqe,
                       IoBufferRing::Lease &lease) {
  const auto kind = cqe.tag.kind();
  if (tls_ && cqe.tag.aux() == kAuxConnection &&
      (kind == OpKind::Recv || kind == OpKind::Send)) {
    tls_->complete(ctx, core, cqe, lease);
    if (!core.closing() && kind == OpKind::Send) {
      arm_deadline(ctx);
    }
    return;
  }
  if (kind == OpKind::Connect || kind == OpKind::LinkTimeout ||
      (kind == OpKind::Cancel && cqe.tag.aux() == kAuxDialCancel)) {
    if (auto *proxy = std::get_if<ProxyResponder>(&adapter_)) {
      auto *ex = s_->hard_failed() || (tls_ && !tls_->serving_plaintext())
                     ? nullptr
                     : ctx.exchanges->get(s_->exchange());
      proxy->complete_dial(ctx, core, ex, cqe);
    }
    sync(ctx);
    return;
  }
  if (kind == OpKind::FileOpen || kind == OpKind::FileStat ||
      kind == OpKind::Read || cqe.tag.aux() == kAuxPeer) {
    auto *ex = tls_ && !tls_->serving_plaintext()
                   ? nullptr
                   : ctx.exchanges->get(s_->exchange());
    if (ex) {
      if (auto *file = std::get_if<FileResponder>(&adapter_)) {
        file->complete(ctx, core, *ex, cqe);
      } else {
        std::get<ProxyResponder>(adapter_).complete(ctx, core, *ex, cqe);
      }
    } else if (kind == OpKind::FileOpen && cqe.res >= 0) {
      ::close(cqe.res);
    }
    sync(ctx);
    return;
  }
  switch (cqe.tag.kind()) {
  case OpKind::Disconnect:
    core.close(ctx, Errc::Reset);
    return;
  case OpKind::Recv: {
    recv_inflight_ = false;
    if (cqe.res == -ENOBUFS) {
      inc(ctx.metrics.nobufs);
      core.close(ctx, Errc::NoBuffers);
      return;
    }
    if (cqe.res == 0) {
      s_->on_eof(Errc::Eof);
    } else if (cqe.res < 0 || !lease.valid()) {
      s_->on_eof(Errc::Reset);
    } else {
      inc(ctx.metrics.bytes_in, static_cast<uint64_t>(cqe.res));
      const auto b = lease.bytes();
      s_->on_data({reinterpret_cast<const char *>(b.data()), b.size()});
    }
    // The lease recycles when the worker's frame unwinds (I10): nothing parked.
    sync(ctx);
    return;
  }
  case OpKind::Send: {
    send_inflight_ = false;
    if (cqe.res <= 0) {
      core.close(ctx, Errc::Reset);
      return;
    }
    inc(ctx.metrics.bytes_out, static_cast<uint64_t>(cqe.res));
    s_->on_sent(static_cast<uint32_t>(cqe.res));
    sync(ctx);
    return;
  }
  default:
    return;
  }
}

void Http1Conn::on_timer(IoContext &ctx, DeadlineKind kind) {
  if (kind == DeadlineKind::UpstreamConnect) {
    if (auto *proxy = std::get_if<ProxyResponder>(&adapter_)) {
      auto *ex = s_->hard_failed() || (tls_ && !tls_->serving_plaintext())
                     ? nullptr
                     : ctx.exchanges->get(s_->exchange());
      proxy->on_connect_deadline(ctx, core, ex);
      if (proxy->dial_timed_out()) {
        sync(ctx);
      }
    }
    return;
  }
  if (tls_ && tls_->on_timer(ctx, core, kind)) {
    return;
  }
  if (tls_ && !tls_->serving_plaintext()) {
    return;
  }
  if (kind == DeadlineKind::UpstreamRead ||
      kind == DeadlineKind::UpstreamWrite) {
    auto *ex = ctx.exchanges->get(s_->exchange());
    if (auto *proxy = std::get_if<ProxyResponder>(&adapter_); proxy && ex) {
      proxy->on_timeout(ctx, core, *ex);
      sync(ctx);
    }
    return;
  }
  const SessionDeadline k = from_kind(kind);
  if (k == SessionDeadline::None) {
    return;
  }
  s_->on_deadline(k);
  sync(ctx);
}

void Http1Conn::on_drain(IoContext &ctx) {
  if (tls_ && tls_->handshaking()) {
    core.close(ctx, Errc::Shutdown);
    return;
  }
  if (tls_ && !tls_->serving_plaintext()) {
    return;
  }
  s_->on_drain();
  sync(ctx);
}

void Http1Conn::on_exchange(IoContext &ctx) {
  if (core.closing()) {
    // Nothing may still read the exchange's buffers once no CQE is pending.
    if (s_ && core.inflight() == 0) {
      s_->release();
    }
    return;
  }
  if (tls_ && !tls_->serving_plaintext()) {
    return;
  }
  s_->on_exchange_events();
  sync(ctx);
}

} // namespace Coring5
