#include "coring5/config/Loader.hpp"

#include "CertificateLoader.hpp"
#include "RouteLoader.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <bit>
#include <format>
#include <fstream>
#include <limits.h>
#include <netinet/in.h>
#include <set>
#include <sstream>
#include <toml++/toml.hpp>

namespace Coring5 {

namespace {

std::expected<ProtocolKind, std::string> parse_protocol(std::string_view s) {
  if (s == "echo") {
    return ProtocolKind::Echo;
  }
  if (s == "l4" || s == "tcp") {
    return ProtocolKind::L4;
  }
  if (s == "http1") {
    return ProtocolKind::Http1;
  }
  if (s == "http2") {
    return ProtocolKind::Http2;
  }
  if (s == "http3") {
    return ProtocolKind::Http3;
  }
  return std::unexpected(std::format("unknown protocol '{}'", s));
}

// Which protocols a listener may use today (docs/ROADMAP.md). l4 relays, and
// http1 runs the server session and local route handlers. http2/http3 pools
// exist for future protocol support.
bool protocol_implemented(ProtocolKind p) {
  return p == ProtocolKind::Echo || p == ProtocolKind::L4 ||
         p == ProtocolKind::Http1;
}

std::expected<LbPolicy, std::string> parse_policy(std::string_view s) {
  if (s == "round_robin" || s == "rr") {
    return LbPolicy::RoundRobin;
  }
  if (s == "least_conn" || s == "least_connections") {
    return LbPolicy::LeastConnections;
  }
  return std::unexpected(
      std::format("unknown policy '{}' (round_robin, least_conn)", s));
}

// 0.0.0.0 / :: : connecting there reaches the local host by accident.
bool is_unspecified(const Endpoint &e) {
  if (e.family() == AF_INET) {
    return reinterpret_cast<const sockaddr_in *>(&e.addr)->sin_addr.s_addr ==
           htonl(INADDR_ANY);
  }
  if (e.family() == AF_INET6) {
    return IN6_IS_ADDR_UNSPECIFIED(
        &reinterpret_cast<const sockaddr_in6 *>(&e.addr)->sin6_addr);
  }
  return true;
}

bool is_loopback(const Endpoint &e) {
  if (e.family() == AF_INET) {
    return (ntohl(reinterpret_cast<const sockaddr_in *>(&e.addr)
                      ->sin_addr.s_addr) >>
            24) == 127U;
  }
  if (e.family() == AF_INET6) {
    return IN6_IS_ADDR_LOOPBACK(
        &reinterpret_cast<const sockaddr_in6 *>(&e.addr)->sin6_addr);
  }
  return false;
}

constexpr std::size_t kMaxBackendsPerUpstream = 64;

std::expected<PoolId, std::string> parse_pool_key(std::string_view k) {
  if (k == "echo") {
    return PoolId::Echo;
  }
  if (k == "l4") {
    return PoolId::L4;
  }
  if (k == "http1") {
    return PoolId::Http1;
  }
  if (k == "http2") {
    return PoolId::Http2;
  }
  if (k == "http3") {
    return PoolId::Http3;
  }
  return std::unexpected(
      std::format("[runtime.pools] unknown pool '{}' (echo, l4, http1, http2, "
                  "http3)",
                  k));
}

std::unexpected<std::string> out_of_range(std::string_view key, uint64_t value,
                                          uint64_t min, uint64_t max) {
  return std::unexpected(
      std::format("{} = {}: expected {}..{}", key, value, min, max));
}

template <class T>
std::expected<void, std::string> read_uint_node(
    const toml::node &node, std::string_view key, std::string_view section,
    T &out,
    uint64_t max = std::min<uint64_t>(INT64_MAX,
                                      std::numeric_limits<T>::max())) {
  const auto v = node.value_exact<int64_t>();
  if (!v || *v < 0 || static_cast<uint64_t>(*v) > max) {
    std::ostringstream value;
    if (node.is_value()) {
      value << toml::toml_formatter{node};
    } else {
      value << node.type();
    }
    return std::unexpected(
        std::format("[{}] {} = {:.96}: expected integer in 0..{}", section, key,
                    value.str(), max));
  }
  out = static_cast<T>(*v);
  return {};
}

template <class T>
std::expected<void, std::string> read_uint(const toml::table &t,
                                           std::string_view key, T &out,
                                           std::string_view section) {
  if (const auto *node = t.get(key)) {
    return read_uint_node(*node, key, section, out);
  }
  return {};
}

std::expected<void, std::string> read_ms(const toml::table &t,
                                         std::string_view key, Millis &out,
                                         std::string_view section) {
  uint32_t v = static_cast<uint32_t>(out.count());
  if (auto r = read_uint(t, key, v, section); !r) {
    return r;
  }
  out = Millis{v};
  return {};
}

using WidePoolCapacities = std::array<uint64_t, kPoolCount>;

WidePoolCapacities
derive_pool_capacities(const RuntimeConfig &rt,
                       std::span<const ListenerSpec> listeners);

uint64_t stage_bytes(const RuntimeConfig &runtime, const Limits &limits) {
  return runtime.http1_stage_bytes != 0
             ? runtime.http1_stage_bytes
             : uint64_t{limits.max_head_bytes} + runtime.buffer_size;
}

#define C5_TRY(expr)                                                           \
  if (auto _r = (expr); !_r) {                                                 \
    return std::unexpected(std::move(_r.error()));                             \
  }

} // namespace

ConfigResult parse_config(std::string_view text) {
  toml::table root;
  try {
    root = toml::parse(text);
  } catch (const toml::parse_error &e) {
    const auto at = e.source().begin;
    const auto reason = e.description();
    if (reason.find("integer") != reason.npos &&
        (reason.find("not representable") != reason.npos ||
         reason.find("out of range") != reason.npos)) {
      std::string_view line = text;
      for (toml::source_index i = 1; i < at.line && !line.empty(); ++i) {
        const auto end = line.find('\n');
        line = end == line.npos ? std::string_view{} : line.substr(end + 1);
      }
      line = line.substr(0, line.find_first_of("\n#"));
      return std::unexpected(std::format("config syntax error at {}:{}: {} "
                                         "(TOML integer range {}..{}): {:.160}",
                                         at.line, at.column, reason, INT64_MIN,
                                         INT64_MAX, line));
    }
    return std::unexpected(std::format("config syntax error at {}:{}: {}",
                                       at.line, at.column, reason));
  }

  ParsedConfig out;
  auto routes = parse_routes(root);
  if (!routes) {
    return std::unexpected(std::move(routes.error()));
  }
  out.routes = std::move(*routes);
  auto sets = parse_certificate_sets(root);
  if (!sets) {
    return std::unexpected(std::move(sets.error()));
  }
  out.certificate_sets = std::move(*sets);

  if (const auto *rt = root["runtime"].as_table()) {
    auto &r = out.runtime;
    C5_TRY(read_uint(*rt, "workers", r.workers, "runtime"));
    C5_TRY(read_uint(*rt, "max_connections_per_worker",
                     r.max_connections_per_worker, "runtime"));
    C5_TRY(read_uint(*rt, "buffer_count", r.buffer_count, "runtime"));
    C5_TRY(read_uint(*rt, "buffer_size", r.buffer_size, "runtime"));
    C5_TRY(read_uint(*rt, "ring_sq_entries", r.ring_sq_entries, "runtime"));
    C5_TRY(read_uint(*rt, "ring_cq_entries", r.ring_cq_entries, "runtime"));
    C5_TRY(read_uint(*rt, "relay_memory_mib", r.relay_memory_mib, "runtime"));
    C5_TRY(read_uint(*rt, "http1_stage_bytes", r.http1_stage_bytes, "runtime"));
    C5_TRY(read_ms(*rt, "tick_ms", r.tick, "runtime"));
    C5_TRY(read_uint(*rt, "tls_sessions_per_worker", r.tls_sessions_per_worker,
                     "runtime"));
    C5_TRY(read_ms(*rt, "drain_timeout_ms", r.drain_timeout, "runtime"));
    C5_TRY(
        read_ms(*rt, "reload_ack_timeout_ms", r.reload_ack_timeout, "runtime"));
    if (const auto *pools = (*rt)["pools"].as_table()) {
      for (const auto &[key, node] : *pools) {
        auto id = parse_pool_key(key.str());
        if (!id) {
          return std::unexpected(std::move(id.error()));
        }
        C5_TRY(read_uint_node(node, key.str(), "runtime.pools",
                              r.pools[pool_index(*id)], kMaxPoolCapacity));
      }
    } else if (rt->contains("pools")) {
      return std::unexpected("[runtime] 'pools' must be a table");
    }
    if (const auto *cpus = (*rt)["cpus"].as_array()) {
      for (const auto &c : *cpus) {
        uint32_t cpu{};
        C5_TRY(read_uint_node(c, std::format("cpus[{}]", r.cpus.size()),
                              "runtime", cpu, kCpuIdCount - 1));
        r.cpus.push_back(static_cast<int>(cpu));
      }
    } else if (rt->contains("cpus")) {
      return std::unexpected(
          "[runtime] cpus: expected array of integer CPU IDs");
    }
  } else if (root.contains("runtime")) {
    return std::unexpected("'runtime' must be a table");
  }

  if (const auto *log = root["access_log"].as_table()) {
    for (const auto &[key, node] : *log) {
      const auto name = key.str();
      if (name != "path" && name != "rotate_bytes" && name != "rotate_files") {
        return std::unexpected(
            std::format("[access_log] unknown key '{}'", name));
      }
    }
    auto path = (*log)["path"].value<std::string>();
    if (!path || path->empty()) {
      return std::unexpected("[access_log] 'path' must be a non-empty string");
    }
    out.access_log.path = std::move(*path);
    C5_TRY(read_uint(*log, "rotate_bytes", out.access_log.rotate_bytes,
                    "access_log"));
    C5_TRY(read_uint(*log, "rotate_files", out.access_log.rotate_files,
                    "access_log"));
  } else if (root.contains("access_log")) {
    return std::unexpected("'access_log' must be a table");
  }

  if (const auto *lt = root["limits"].as_table()) {
    auto &l = out.limits;
    C5_TRY(read_ms(*lt, "idle_timeout_ms", l.idle_timeout, "limits"));
    C5_TRY(read_ms(*lt, "header_timeout_ms", l.header_timeout, "limits"));
    C5_TRY(read_ms(*lt, "connect_timeout_ms", l.connect_timeout, "limits"));
    C5_TRY(read_ms(*lt, "keepalive_timeout_ms", l.keepalive_timeout, "limits"));
    C5_TRY(read_uint(*lt, "max_head_bytes", l.max_head_bytes, "limits"));
    C5_TRY(read_uint(*lt, "max_headers", l.max_headers, "limits"));
    C5_TRY(read_uint(*lt, "max_uri_bytes", l.max_uri_bytes, "limits"));
    C5_TRY(read_uint(*lt, "queue_high_watermark", l.queue_high_watermark,
                     "limits"));
    C5_TRY(
        read_uint(*lt, "queue_low_watermark", l.queue_low_watermark, "limits"));
    C5_TRY(read_uint(*lt, "max_requests", l.max_requests, "limits"));
    C5_TRY(read_uint(*lt, "max_request_body_bytes", l.max_request_body_bytes,
                     "limits"));
  } else if (root.contains("limits")) {
    return std::unexpected("'limits' must be a table");
  }

  if (const auto *arr = root["upstream"].as_array()) {
    std::size_t i = 0;
    for (const auto &node : *arr) {
      const auto *t = node.as_table();
      if (t == nullptr) {
        return std::unexpected(std::format("upstream #{} must be a table", i));
      }
      UpstreamSpec u;
      auto name = (*t)["name"].value_exact<std::string>();
      if (!name || name->empty()) {
        return std::unexpected(
            std::format("upstream #{}: name must be a nonempty string", i));
      }
      u.name = std::move(*name);
      const auto *bs = (*t)["backends"].as_array();
      if (bs == nullptr) {
        return std::unexpected(std::format(
            "upstream '{}': 'backends' must be an array of \"ip:port\"",
            u.name));
      }
      for (const auto &b : *bs) {
        const auto addr_text = b.value<std::string_view>();
        if (!addr_text || addr_text->contains('\0')) {
          return std::unexpected(
              std::format("upstream '{}': backends[{}] must be a numeric "
                          "IP:port string without NUL",
                          u.name, u.backends.size()));
        }
        auto ep = Endpoint::parse(*addr_text);
        if (!ep) {
          return std::unexpected(
              std::format("upstream '{}': invalid backend address '{:.96}' "
                          "(numeric ip:port "
                          "with port 1..65535 expected)",
                          u.name, *addr_text));
        }
        u.backends.push_back(*ep);
      }
      const auto policy_name = (*t)["policy"].value_exact<std::string_view>();
      if (t->contains("policy") && !policy_name) {
        return std::unexpected(
            std::format("upstream '{}': policy must be a string", u.name));
      }
      auto policy = parse_policy(policy_name.value_or("round_robin"));
      if (!policy) {
        return std::unexpected(
            std::format("upstream '{}': {}", u.name, policy.error()));
      }
      u.policy = *policy;
      C5_TRY(read_ms(*t, "connect_timeout_ms", u.connect_timeout, "upstream"));
      C5_TRY(read_uint(*t, "max_fails", u.max_fails, "upstream"));
      C5_TRY(read_ms(*t, "eject_time_ms", u.eject_time, "upstream"));
      out.upstreams.push_back(std::move(u));
      ++i;
    }
  } else if (root.contains("upstream")) {
    return std::unexpected(
        "'upstream' must be an array of tables ([[upstream]])");
  }

  if (const auto *arr = root["listener"].as_array()) {
    std::size_t i = 0;
    for (const auto &node : *arr) {
      const auto *t = node.as_table();
      if (t == nullptr) {
        return std::unexpected(std::format("listener #{} must be a table", i));
      }
      ListenerSpec spec;
      const auto read_string =
          [&](std::string_view key, std::string &destination,
              bool required = false) -> std::expected<void, std::string> {
        if (!required && !t->contains(key)) {
          return {};
        }
        auto value = (*t)[key].value_exact<std::string>();
        if (!value || value->contains('\0') || (required && value->empty())) {
          return std::unexpected(
              std::format("listener #{}: {} must be a {}string without NUL", i,
                          key, required ? "nonempty " : ""));
        }
        destination = std::move(*value);
        return {};
      };
      C5_TRY(read_string("name", spec.name, true));
      C5_TRY(read_string("address", spec.address, true));
      C5_TRY(read_string("route", spec.route));
      C5_TRY(read_string("upstream", spec.upstream));
      C5_TRY(read_string("tls", spec.tls));
      auto ep = Endpoint::parse(spec.address);
      if (!ep) {
        return std::unexpected(std::format(
            "listener '{}': invalid address '{}' (expected numeric IP:port, "
            "port 0..65535)",
            spec.name, spec.address));
      }
      spec.endpoint = *ep;
      std::string protocol = "echo";
      C5_TRY(read_string("protocol", protocol));
      auto proto = parse_protocol(protocol);
      if (!proto) {
        return std::unexpected(
            std::format("listener '{}': {}", spec.name, proto.error()));
      }
      spec.protocol = *proto;
      if (const auto *count = t->get("max_connections")) {
        C5_TRY(read_uint_node(*count, "max_connections",
                              std::format("listener '{}'", spec.name),
                              spec.max_connections, kMaxPoolCapacity));
      }
      out.listeners.push_back(std::move(spec));
      ++i;
    }
  } else if (root.contains("listener")) {
    return std::unexpected(
        "'listener' must be an array of tables ([[listener]])");
  }

  // Populate the effective fields only with values in their supported
  // representation. Semantic validation below recomputes the wide values.
  const auto stage = stage_bytes(out.runtime, out.limits);
  if (stage <= kMaxHttp1StageBytes) {
    out.runtime.http1_stage_effective = static_cast<uint32_t>(stage);
  }
  const auto pools = derive_pool_capacities(out.runtime, out.listeners);
  for (std::size_t p = 0; p < kPoolCount; ++p) {
    if (pools[p] <= kMaxPoolCapacity) {
      out.runtime.pool_capacity[p] = static_cast<uint32_t>(pools[p]);
    }
  }
  return out;
}

namespace {

WidePoolCapacities
derive_pool_capacities(const RuntimeConfig &rt,
                       std::span<const ListenerSpec> listeners) {
  std::array<uint64_t, kPoolCount> explicit_sum{};
  std::array<bool, kPoolCount> unspecified{};
  for (const auto &l : listeners) {
    const auto p = pool_index(pool_for(l.protocol));
    if (l.max_connections > 0) {
      explicit_sum[p] += l.max_connections;
    } else {
      unspecified[p] = true;
    }
  }

  uint64_t used = 0;
  uint64_t flexible = 0; // protocols that share the remaining budget
  for (std::size_t p = 0; p < kPoolCount; ++p) {
    used += rt.pools[p] > 0 ? rt.pools[p] : explicit_sum[p];
    if (rt.pools[p] == 0 && unspecified[p]) {
      ++flexible;
    }
  }
  const uint64_t budget = rt.max_connections_per_worker;
  const uint64_t remaining = budget > used ? budget - used : 0;
  const uint64_t share = flexible > 0 ? remaining / flexible : 0;

  WidePoolCapacities cap{};
  for (std::size_t p = 0; p < kPoolCount; ++p) {
    uint64_t c = rt.pools[p];
    if (c == 0) {
      c = explicit_sum[p] + (unspecified[p] ? share : 0);
    }
    cap[p] = c;
  }
  return cap;
}

template <class Capacities>
std::expected<void, std::string>
check_pools_fit(const Capacities &capacity,
                std::span<const ListenerSpec> listeners,
                std::string_view context) {
  std::array<uint64_t, kPoolCount> explicit_sum{};
  for (const auto &l : listeners) {
    const auto p = pool_index(pool_for(l.protocol));
    if (capacity[p] == 0) {
      return std::unexpected(
          std::format("listener '{}': '{}' protocol pool capacity is 0{}",
                      l.name, to_string(pool_for(l.protocol)), context));
    }
    explicit_sum[p] += l.max_connections;
  }
  for (std::size_t p = 0; p < kPoolCount; ++p) {
    if (explicit_sum[p] > capacity[p]) {
      return std::unexpected(
          std::format("'{}' listeners request {} connections per worker via "
                      "max_connections "
                      "but the pool capacity is {}{}",
                      to_string(static_cast<PoolId>(p)), explicit_sum[p],
                      capacity[p], context));
    }
  }
  return {};
}

} // namespace

ConfigResult load_config_file(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    return std::unexpected(std::format("cannot open config file '{}'", path));
  }
  std::ostringstream ss;
  ss << f.rdbuf();
  return parse_config(ss.str());
}

std::expected<void, std::string> validate_config(const ParsedConfig &cfg,
                                                 const RuntimeConfig *running) {
  C5_TRY(validate_certificate_sets(cfg));
  const auto &log = cfg.access_log;
  if ((log.rotate_bytes == 0) != (log.rotate_files == 0) ||
      (log.path.empty() && log.rotate_bytes != 0)) {
    return std::unexpected(std::format(
        "[access_log] rotate_bytes = {}, rotate_files = {}: rotation requires "
        "path, positive rotate_bytes and rotate_files in 1..255, or both zero",
        log.rotate_bytes, log.rotate_files));
  }
  if (!log.path.empty()) {
    const auto basename =
        std::string_view(log.path).substr(log.path.find_last_of('/') + 1);
    const std::size_t suffix =
        log.rotate_files == 0 ? 0 : 1 + std::to_string(log.rotate_files).size();
    if (log.path.find('\0') != std::string::npos || basename.empty() ||
        basename == "." || basename == ".." ||
        basename.size() + suffix > NAME_MAX ||
        log.path.size() + suffix >= PATH_MAX) {
      return std::unexpected(std::format(
          "[access_log] invalid path or archive name: path {} bytes, basename "
          "{} bytes, suffix {} bytes: need a filename and at most {} path "
          "bytes and {} basename bytes including suffix",
          log.path.size(), basename.size(), suffix, PATH_MAX - 1, NAME_MAX));
    }
  }
  const auto &r = cfg.runtime;
  if (r.workers == 0 || r.workers > kMaxWorkers) {
    return out_of_range("[runtime] workers", r.workers, 1, kMaxWorkers);
  }
  if (!r.cpus.empty() && r.cpus.size() < r.workers) {
    return std::unexpected(std::format(
        "[runtime] cpus has {} entries: need at least {} for workers",
        r.cpus.size(), r.workers));
  }
  for (const int cpu : r.cpus) {
    if (cpu < 0 || cpu >= static_cast<int>(kCpuIdCount)) {
      return std::unexpected(std::format("[runtime] cpus: CPU {} outside 0..{}",
                                         cpu, kCpuIdCount - 1));
    }
  }
  if (r.max_connections_per_worker == 0 ||
      r.max_connections_per_worker > kMaxPoolCapacity) {
    return out_of_range("[runtime] max_connections_per_worker",
                        r.max_connections_per_worker, 1, kMaxPoolCapacity);
  }
  if (!std::has_single_bit(r.buffer_count) || r.buffer_count < 2 ||
      r.buffer_count > kMaxProvidedBuffers) {
    return std::unexpected(std::format(
        "[runtime] buffer_count = {}: expected a power of two in 2..{}",
        r.buffer_count, kMaxProvidedBuffers));
  }
  if (r.buffer_size < 512 || r.buffer_size > kMaxReceiveBufferBytes) {
    return out_of_range("[runtime] buffer_size", r.buffer_size, 512,
                        kMaxReceiveBufferBytes);
  }
  const auto timeout = [](std::string_view key, Millis value,
                          Millis minimum) -> std::expected<void, std::string> {
    if (value < minimum || value.count() > UINT32_MAX) {
      return std::unexpected(std::format("{} = {} ms: expected {}..{} ms", key,
                                         value.count(), minimum.count(),
                                         UINT32_MAX));
    }
    return {};
  };
  if (r.tick < Millis{1} || r.tick > Millis{1000}) {
    return std::unexpected(std::format(
        "[runtime] tick_ms = {}: expected 1..1000 ms", r.tick.count()));
  }
  C5_TRY(timeout("[runtime] drain_timeout_ms", r.drain_timeout, Millis{0}));
  C5_TRY(timeout("[runtime] reload_ack_timeout_ms", r.reload_ack_timeout,
                 Millis{1}));
  if (!std::has_single_bit(r.ring_sq_entries) || r.ring_sq_entries < 2 ||
      r.ring_sq_entries > kMaxRingSqEntries) {
    return std::unexpected(std::format(
        "[runtime] ring_sq_entries = {}: expected a power of two in 2..{}",
        r.ring_sq_entries, kMaxRingSqEntries));
  }
  if (!std::has_single_bit(r.ring_cq_entries) ||
      r.ring_cq_entries < r.ring_sq_entries ||
      r.ring_cq_entries > kMaxRingCqEntries) {
    return std::unexpected(std::format(
        "[runtime] ring_cq_entries = {}: expected a power of two in {}..{}",
        r.ring_cq_entries, r.ring_sq_entries, kMaxRingCqEntries));
  }
  if (cfg.listeners.size() > kMaxListenersPerWorker) {
    return std::unexpected(std::format(
        "[[listener]] count = {}: listener slot capacity is {} per worker",
        cfg.listeners.size(), kMaxListenersPerWorker));
  }

  const auto cap = derive_pool_capacities(r, cfg.listeners);
  if (running) {
    C5_TRY(check_pools_fit(running->pool_capacity, cfg.listeners,
                           " at startup: restart required"));
  } else {
    uint64_t total = 0;
    for (const auto c : cap) {
      total += c;
    }
    if (total > r.max_connections_per_worker) {
      return std::unexpected(
          std::format("pools need {} connections per worker but "
                      "[runtime] max_connections_per_worker is {}",
                      total, r.max_connections_per_worker));
    }
    C5_TRY(check_pools_fit(cap, cfg.listeners, ""));
  }
  const auto http = pool_index(PoolId::Http1);
  const auto tls_cap = std::min<uint64_t>(
      kMaxTlsSlots, running ? running->pool_capacity[http] : cap[http]);
  const bool tls_listener =
      std::ranges::any_of(cfg.listeners, [](const ListenerSpec &spec) {
        return !spec.tls.empty();
      });
  const uint32_t tls_min = tls_listener ? 1 : 0;
  if (r.tls_sessions_per_worker < tls_min ||
      r.tls_sessions_per_worker > tls_cap) {
    if (tls_cap == 0 && tls_listener) {
      return std::unexpected(
          "[runtime] tls_sessions_per_worker requires an HTTP/1 pool for TLS");
    }
    return out_of_range("[runtime] tls_sessions_per_worker",
                        r.tls_sessions_per_worker, tls_min, tls_cap);
  }

  const auto &l = cfg.limits;
  if (l.queue_high_watermark < r.buffer_size) {
    return out_of_range("[limits] queue_high_watermark", l.queue_high_watermark,
                        r.buffer_size, UINT32_MAX);
  }
  const auto l4 = pool_index(PoolId::L4);
  if (running ? running->pool_capacity[l4] > 0 : cap[l4] > 0) {
    // L4 pauses after a receive. At most one full buffer can be added to a
    // direction that was one byte below the high watermark.
    const auto high_max = UINT32_MAX - (r.buffer_size - 1);
    if (l.queue_high_watermark > high_max) {
      return out_of_range("[limits] queue_high_watermark (L4 receive margin)",
                          l.queue_high_watermark, r.buffer_size, high_max);
    }
  }
  if (l.queue_low_watermark >= l.queue_high_watermark) {
    return out_of_range("[limits] queue_low_watermark", l.queue_low_watermark,
                        0, l.queue_high_watermark - 1);
  }
  C5_TRY(timeout("[limits] idle_timeout_ms", l.idle_timeout, r.tick));
  C5_TRY(timeout("[limits] header_timeout_ms", l.header_timeout, r.tick));
  C5_TRY(timeout("[limits] connect_timeout_ms", l.connect_timeout, r.tick));
  C5_TRY(
      timeout("[limits] keepalive_timeout_ms", l.keepalive_timeout, Millis{0}));
  const auto stage_cap =
      running ? running->http1_stage_effective : kMaxHttp1StageBytes;
  const auto stage = stage_bytes(r, l);
  const auto need = uint64_t{l.max_head_bytes} + r.buffer_size;
  if (l.max_head_bytes < 256 || need > stage_cap) {
    return out_of_range(running ? "[limits] max_head_bytes (restart required)"
                                : "[limits] max_head_bytes",
                        l.max_head_bytes, 256,
                        stage_cap > r.buffer_size ? stage_cap - r.buffer_size
                                                  : 0);
  }
  if (l.max_headers == 0 || l.max_headers > kHttp1HeaderSlots) {
    return out_of_range("[limits] max_headers", l.max_headers, 1,
                        kHttp1HeaderSlots);
  }
  if (l.max_uri_bytes == 0) {
    return out_of_range("[limits] max_uri_bytes", l.max_uri_bytes, 1,
                        UINT32_MAX);
  }
  if (stage < need || stage > kMaxHttp1StageBytes) {
    return out_of_range("[runtime] http1_stage_bytes (effective bytes)", stage,
                        need, kMaxHttp1StageBytes);
  }

  if (r.relay_memory_mib == 0 || r.relay_memory_mib > 65536) {
    return out_of_range("[runtime] relay_memory_mib", r.relay_memory_mib, 1,
                        65536);
  }
  const uint64_t chunks = (uint64_t{r.relay_memory_mib} << 20) / r.buffer_size;
  if (chunks < 4 || chunks >= UINT32_MAX) {
    return out_of_range("[runtime] relay_memory_mib (effective chunks)", chunks,
                        4, UINT32_MAX - 1);
  }

  std::set<std::string> upstream_names;
  for (const auto &u : cfg.upstreams) {
    if (!upstream_names.insert(u.name).second) {
      return std::unexpected(
          std::format("duplicate upstream name '{}'", u.name));
    }
    if (u.backends.empty() || u.backends.size() > kMaxBackendsPerUpstream) {
      return std::unexpected(
          std::format("upstream '{}': {} backends, expected 1..{}", u.name,
                      u.backends.size(), kMaxBackendsPerUpstream));
    }
    for (const auto &b : u.backends) {
      if (b.port() == 0 || is_unspecified(b)) {
        return std::unexpected(std::format(
            "upstream '{}': backend '{}' needs a concrete address and a "
            "non-zero port",
            u.name, b.to_string()));
      }
    }
    if (u.connect_timeout.count() != 0) {
      C5_TRY(timeout(std::format("upstream '{}' connect_timeout_ms", u.name),
                     u.connect_timeout, r.tick));
    }
    C5_TRY(timeout(std::format("upstream '{}' eject_time_ms", u.name),
                   u.eject_time, Millis{1}));
  }

  std::set<std::string> names;
  std::vector<const ListenerSpec *> fixed_endpoints;
  for (const auto &s : cfg.listeners) {
    if (s.protocol == ProtocolKind::L4 && s.upstream.empty()) {
      return std::unexpected(std::format(
          "listener '{}': protocol l4 needs `upstream = \"<name>\"`", s.name));
    }
    if (!s.upstream.empty()) {
      const auto it = std::find_if(
          cfg.upstreams.begin(), cfg.upstreams.end(),
          [&](const UpstreamSpec &u) { return u.name == s.upstream; });
      if (it == cfg.upstreams.end()) {
        return std::unexpected(std::format(
            "listener '{}': unknown upstream '{}'", s.name, s.upstream));
      }
      // A proxy that dials itself loops until the pool is exhausted.
      for (const auto &b : it->backends) {
        if (s.endpoint.port() != 0 && b.port() == s.endpoint.port() &&
            (b == s.endpoint ||
             (is_unspecified(s.endpoint) && is_loopback(b)))) {
          return std::unexpected(std::format(
              "listener '{}': upstream '{}' contains the listener's own "
              "address {}",
              s.name, s.upstream, b.to_string()));
        }
      }
    }
    if (!names.insert(s.name).second) {
      return std::unexpected(
          std::format("duplicate listener name '{}'", s.name));
    }
    if (s.endpoint.port() != 0) {
      for (const auto *other : fixed_endpoints) {
        if (listener_overlap(s.endpoint, other->endpoint)) {
          return std::unexpected(std::format(
              "listener '{}' ({}) overlaps candidate listener '{}' ({})",
              s.name, s.address, other->name, other->address));
        }
      }
      fixed_endpoints.push_back(&s);
    }
    if (!protocol_implemented(s.protocol)) {
      return std::unexpected(std::format(
          "listener '{}': protocol not implemented yet (see docs/ROADMAP.md)",
          s.name));
    }
  }
  return validate_routes(cfg);
}

} // namespace Coring5
