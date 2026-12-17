#include "coring5/config/Diff.hpp"
#include "coring5/config/Loader.hpp"
#include <format>
#include <gtest/gtest.h>

using namespace Coring5;

namespace {
constexpr const char *kGood = R"(
[runtime]
workers = 2
buffer_count = 256
buffer_size = 4096

[limits]
idle_timeout_ms = 5000

[[listener]]
name = "echo"
address = "127.0.0.1:0"
protocol = "echo"

[[listener]]
name = "echo2"
address = "127.0.0.1:18081"
)";
} // namespace

TEST(Config, ParsesAndValidates) {
  auto p = parse_config(kGood);
  ASSERT_TRUE(p) << p.error();
  EXPECT_EQ(p->runtime.workers, 2U);
  EXPECT_EQ(p->limits.idle_timeout, Millis{5000});
  ASSERT_EQ(p->listeners.size(), 2U);
  EXPECT_EQ(p->listeners[1].endpoint.port(), 18081);
  EXPECT_TRUE(validate_config(*p));
}

TEST(Config, EmptyDocumentIsValidWithDefaults) {
  auto p = parse_config("");
  ASSERT_TRUE(p);
  EXPECT_TRUE(validate_config(*p));
  EXPECT_TRUE(p->listeners.empty());
}

TEST(Config, SyntaxAndTypeErrorsAreReported) {
  EXPECT_FALSE(parse_config("[runtime\nworkers = 1"));
  EXPECT_FALSE(parse_config("[runtime]\nworkers = \"two\""));
  EXPECT_FALSE(parse_config("[runtime]\nworkers = -1"));
  EXPECT_FALSE(parse_config("runtime = 3"));
  EXPECT_FALSE(
      parse_config("[[listener]]\naddress = \"1.2.3.4:80\"")); // no name
  EXPECT_FALSE(parse_config(
      "[[listener]]\nname = \"a\"\naddress = \"bad\"")); // bad addr
  EXPECT_FALSE(parse_config(
      "[[listener]]\nname = \"a\"\naddress = \":80\"\nprotocol = \"gopher\""));
  EXPECT_FALSE(parse_config(
      "[[listener]]\nname = \"web\"\naddress = \":443\"\n"
      "protocol = \"http1\"\ntls = true"));
}

TEST(Config, SemanticValidation) {
  auto bad = [](const char *text) {
    auto p = parse_config(text);
    return p && !validate_config(*p);
  };
  EXPECT_TRUE(bad("[runtime]\nworkers = 0"));
  EXPECT_TRUE(bad("[runtime]\nbuffer_count = 100")); // not a power of two
  EXPECT_TRUE(bad("[runtime]\nbuffer_size = 10"));
  EXPECT_TRUE(bad("[runtime]\nworkers = 4\ncpus = [0,1]"));
  EXPECT_TRUE(
      bad("[limits]\nqueue_low_watermark = 100\nqueue_high_watermark = 100"));
  EXPECT_TRUE(bad("[[listener]]\nname=\"a\"\naddress=\":80\"\n[[listener]]"
                  "\nname=\"a\"\naddress=\":81\""));
  EXPECT_TRUE(bad("[[listener]]\nname=\"a\"\naddress=\":80\"\n[[listener]]"
                  "\nname=\"b\"\naddress=\":80\""));
  // http2 etc. are accepted by the parser but rejected until implemented:
  EXPECT_TRUE(
      bad("[[listener]]\nname=\"a\"\naddress=\":80\"\nprotocol=\"http2\""));
}

TEST(Config, MissingFile) {
  EXPECT_FALSE(load_config_file("/nonexistent/coring.toml"));
}

TEST(Config, CertificateSetsValidateWithoutOpeningFiles) {
  auto parsed = parse_config(R"(
[runtime]
tls_sessions_per_worker = 1

[[listener]]
name = "web"
address = "127.0.0.1:0"
protocol = "http1"
tls = "edge"

[[certificate_set]]
name = "edge"
cert_file = "/nonexistent/default.pem"
key_file = "/nonexistent/default.key"

[[certificate_set.sni]]
name = "Site.example"
cert_file = "/nonexistent/site.pem"
key_file = "/nonexistent/site.key"
)");
  ASSERT_TRUE(parsed);
  ASSERT_TRUE(validate_config(*parsed));
  auto without_limit = *parsed;
  without_limit.runtime.tls_sessions_per_worker = 0;
  EXPECT_FALSE(validate_config(without_limit));
  EXPECT_EQ(parsed->listeners.front().tls, "edge");
  ASSERT_EQ(parsed->certificate_sets.size(), 1U);
  ASSERT_EQ(parsed->certificate_sets.front().sni.size(), 1U);
  EXPECT_EQ(parsed->certificate_sets.front().sni.front().name, "Site.example");
}

TEST(Config, TlsLimitFitsStartupHttp1Capacity) {
  auto config = parse_config(R"(
[runtime]
tls_sessions_per_worker = 2

[[listener]]
name = "web"
address = "127.0.0.1:0"
protocol = "http1"
max_connections = 2
)");
  ASSERT_TRUE(config) << config.error();
  ASSERT_TRUE(validate_config(*config));
  EXPECT_EQ(config->runtime.tls_sessions_per_worker, 2U);
  const auto startup = config->runtime;

  config->runtime.tls_sessions_per_worker = 3;
  EXPECT_FALSE(validate_config(*config));
  EXPECT_FALSE(config->runtime == startup);
  config->runtime = startup;
  config->listeners.clear();
  EXPECT_FALSE(validate_config(*config));
  EXPECT_TRUE(validate_config(*config, &startup));
  config->runtime.tls_sessions_per_worker = 65;
  EXPECT_FALSE(validate_config(*config, &startup));
}

TEST(Config, RejectsInvalidCertificateSetsAndBindings) {
  auto parsed = parse_config(R"(
[[listener]]
name = "web"
address = "127.0.0.1:0"
protocol = "http1"
tls = "edge"
)");
  ASSERT_TRUE(parsed);
  const auto error_contains = [](const ParsedConfig &config,
                                 std::string_view what) {
    const auto valid = validate_config(config);
    ASSERT_FALSE(valid);
    EXPECT_TRUE(valid.error().contains(what)) << valid.error();
  };
  error_contains(*parsed, "unknown certificate_set");

  const CertificateFiles files{"cert.pem", "key.pem"};
  auto &set = parsed->certificate_sets.emplace_back();
  set.name = "edge";
  error_contains(*parsed, "default requires");
  set.fallback = files;
  set.sni = {{"site.example", files}, {"Site.Example", files}};
  error_contains(*parsed, "duplicate SNI");
  set.sni.pop_back();
  set.sni.front().name = "*.example";
  error_contains(*parsed, "exact ASCII DNS hostname");
  set.sni.resize(17);
  error_contains(*parsed, "at most 16 SNI entries");
  set.sni.clear();
  parsed->certificate_sets.push_back(CertificateSetSpec{"edge", files, {}});
  error_contains(*parsed, "duplicate certificate_set");
  parsed->certificate_sets.pop_back();
  parsed->certificate_sets.resize(33);
  error_contains(*parsed, "at most 32 certificate sets");
  parsed->certificate_sets.resize(1);
  parsed->listeners.front().protocol = ProtocolKind::Echo;
  error_contains(*parsed, "tls requires protocol http1");
}

// ---- M4.1 S0: session limits ------------------------------------------------

TEST(Config, SessionLimitDefaults) {
  auto p = parse_config("");
  ASSERT_TRUE(p) << p.error();
  EXPECT_EQ(p->limits.max_requests, 1000U);
  EXPECT_EQ(p->limits.max_request_body_bytes, 0U);
}

TEST(Config, SessionLimitsParse) {
  auto p = parse_config("[limits]\nmax_requests = 0\n"
                        "max_request_body_bytes = 1048576\n");
  ASSERT_TRUE(p) << p.error();
  EXPECT_EQ(p->limits.max_requests, 0U); // 0 = unlimited
  EXPECT_EQ(p->limits.max_request_body_bytes, 1048576U);
  EXPECT_TRUE(validate_config(*p));

  // 0 = unlimited is a valid, meaningful value for both keys.
  auto z = parse_config("[limits]\nmax_requests = 0\n"
                        "max_request_body_bytes = 0\n");
  ASSERT_TRUE(z) << z.error();
  EXPECT_EQ(z->limits.max_requests, 0U);
  EXPECT_EQ(z->limits.max_request_body_bytes, 0U);
  EXPECT_TRUE(validate_config(*z));
}

TEST(Config, SessionLimitsRejectBadTypes) {
  EXPECT_FALSE(parse_config("[limits]\nmax_requests = -1"));
  EXPECT_FALSE(parse_config("[limits]\nmax_requests = \"many\""));
  EXPECT_FALSE(parse_config("[limits]\nmax_request_body_bytes = -1"));
  // max_request_body_bytes is 64-bit; a value beyond uint32 still parses.
  auto big = parse_config("[limits]\nmax_request_body_bytes = 4294967296");
  ASSERT_TRUE(big) << big.error();
  EXPECT_EQ(big->limits.max_request_body_bytes, 4294967296ULL);
}

TEST(Config, QueueHighWatermarkMustCoverBufferSize) {
  auto bad = [](const char *text) {
    auto p = parse_config(text);
    return p && !validate_config(*p);
  };
  // high watermark below buffer_size is rejected (the session stage chunk
  // needs at least one full buffer).
  EXPECT_TRUE(bad("[runtime]\nbuffer_size = 4096\n[limits]\n"
                  "queue_high_watermark = 2048\nqueue_low_watermark = 1024"));
  // equal to buffer_size is the boundary and is accepted.
  auto ok = parse_config("[runtime]\nbuffer_size = 4096\n[limits]\n"
                         "queue_high_watermark = 4096\n"
                         "queue_low_watermark = 1024");
  ASSERT_TRUE(ok) << ok.error();
  EXPECT_TRUE(validate_config(*ok));
}

TEST(Config, StageChunkSizeCap) {
  auto bad = [](const char *text) {
    auto p = parse_config(text);
    return p && !validate_config(*p);
  };
  // max_head_bytes + buffer_size must be <= 8 MiB (the stage chunk size).
  EXPECT_TRUE(bad("[runtime]\nbuffer_size = 1048576\n[limits]\n"
                  "max_head_bytes = 8388608\n"
                  "queue_high_watermark = 1048576\n"
                  "queue_low_watermark = 1024"));
  // exactly 8 MiB is the boundary and is accepted.
  auto ok = parse_config("[runtime]\nbuffer_size = 1048576\n[limits]\n"
                         "max_head_bytes = 7340032\n"
                         "queue_high_watermark = 1048576\n"
                         "queue_low_watermark = 1024");
  ASSERT_TRUE(ok) << ok.error();
  EXPECT_TRUE(validate_config(*ok));
}

TEST(Diff, SessionLimitsChangeIsDetected) {
  auto mk = [](uint32_t max_requests, uint64_t max_body) {
    ConfigSnapshot s;
    s.limits.max_requests = max_requests;
    s.limits.max_request_body_bytes = max_body;
    return s;
  };
  EXPECT_TRUE(diff_snapshots(mk(1000, 0), mk(1000, 0)).empty());
  EXPECT_TRUE(diff_snapshots(mk(1000, 0), mk(0, 0)).limits_changed);
  EXPECT_TRUE(diff_snapshots(mk(1000, 0), mk(1000, 4096)).limits_changed);
}

TEST(Diff, AddedRemovedKeptAndLimits) {
  auto mk = [](std::initializer_list<uint32_t> ids, uint32_t idle_ms) {
    ConfigSnapshot s;
    s.limits.idle_timeout = Millis{idle_ms};
    for (auto id : ids) {
      ListenerSpec l;
      l.id = ListenerId{id};
      s.listeners.push_back(l);
    }
    return s;
  };
  const auto d = diff_snapshots(mk({1, 2, 3}, 1000), mk({2, 3, 4}, 2000));
  EXPECT_EQ(d.added, (std::vector<ListenerId>{ListenerId{4}}));
  EXPECT_EQ(d.removed, (std::vector<ListenerId>{ListenerId{1}}));
  EXPECT_EQ(d.kept.size(), 2U);
  EXPECT_TRUE(d.limits_changed);
  EXPECT_FALSE(d.empty());

  EXPECT_TRUE(diff_snapshots(mk({1}, 1000), mk({1}, 1000)).empty());
}

TEST(ConfigLimits, ExactNumericTypesAndBounds) {
  struct Case {
    const char *table;
    const char *key;
    const char *value;
    bool parses;
    bool valid;
  };
  for (const Case &c :
       {Case{"runtime", "workers", "true", false, false},
        {"runtime", "workers", "1.0", false, false},
        {"runtime", "workers", "-1", false, false},
        {"runtime", "workers", "4294967296", false, false},
        {"runtime", "workers", "0", true, false},
        {"runtime", "workers", "1", true, true},
        {"runtime", "workers", "1023", true, true},
        {"runtime", "workers", "1024", true, true},
        {"runtime", "workers", "1025", true, false},
        {"runtime", "cpus", "42", false, false},
        {"runtime", "cpus", "[4095]", true, true},
        {"runtime", "cpus", "[4096]", false, false},
        {"runtime", "cpus", "[false]", false, false},
        {"runtime", "ring_sq_entries", "1", true, false},
        {"runtime", "ring_sq_entries", "2", true, true},
        {"runtime", "ring_sq_entries", "3", true, false},
        {"runtime", "ring_cq_entries", "2047", true, false},
        {"runtime", "ring_cq_entries", "2048", true, true},
        {"runtime", "ring_cq_entries", "65536", true, true},
        {"runtime", "ring_cq_entries", "65537", true, false},
        {"runtime", "buffer_count", "1", true, false},
        {"runtime", "buffer_count", "2", true, true},
        {"runtime", "buffer_count", "32768", true, true},
        {"runtime", "buffer_count", "32769", true, false},
        {"runtime", "buffer_size", "511", true, false},
        {"runtime", "buffer_size", "512", true, true},
        {"runtime", "buffer_size", "513", true, true},
        {"runtime", "tick_ms", "0", true, false},
        {"runtime", "tick_ms", "1", true, true},
        {"runtime", "tick_ms", "999", true, true},
        {"runtime", "tick_ms", "1000", true, true},
        {"runtime", "tick_ms", "1001", true, false},
        {"runtime", "reload_ack_timeout_ms", "0", true, false},
        {"runtime", "reload_ack_timeout_ms", "1", true, true},
        {"runtime", "drain_timeout_ms", "0", true, true},
        {"runtime", "drain_timeout_ms", "4294967295", true, true},
        {"runtime", "drain_timeout_ms", "4294967296", false, false},
        {"limits", "max_headers", "0", true, false},
        {"limits", "max_headers", "1", true, true},
        {"limits", "max_headers", "127", true, true},
        {"limits", "max_headers", "128", true, true},
        {"limits", "max_headers", "129", true, false},
        {"limits", "max_head_bytes", "255", true, false},
        {"limits", "max_head_bytes", "256", true, true},
        {"limits", "max_uri_bytes", "0", true, false},
        {"limits", "max_uri_bytes", "1", true, true},
        {"limits", "max_request_body_bytes", "9223372036854775807", true, true},
        {"limits", "max_request_body_bytes", "9223372036854775808", false,
         false},
        {"limits", "keepalive_timeout_ms", "0", true, true},
        {"limits", "idle_timeout_ms", "49", true, false},
        {"limits", "idle_timeout_ms", "50", true, true},
        {"limits", "idle_timeout_ms", "51", true, true}}) {
    SCOPED_TRACE(std::string(c.table) + "." + c.key + "=" + c.value);
    const auto config = parse_config(std::string("[") + c.table + "]\n" +
                                     c.key + " = " + c.value + "\n");
    EXPECT_EQ(config.has_value(), c.parses);
    if (!config) {
      EXPECT_NE(config.error().find(c.key), std::string::npos)
          << config.error();
      continue;
    }
    const auto result = validate_config(*config);
    EXPECT_EQ(result.has_value(), c.valid);
    if (!result) {
      EXPECT_NE(result.error().find(c.key), std::string::npos)
          << result.error();
    }
  }
}

TEST(ConfigLimits, WideArithmeticAndPhysicalPoolFit) {
  const auto excessive = parse_config("[[listener]]\nname='edge'\naddress='127."
                                      "0.0.1:0'\nmax_connections=1048577");
  ASSERT_FALSE(excessive);
  EXPECT_TRUE(excessive.error().contains("max_connections = 1048577"));
  EXPECT_TRUE(excessive.error().contains("0..1048576"));
  auto valid = [](std::string_view input) {
    const auto parsed = parse_config(input);
    return parsed && validate_config(*parsed);
  };
  auto pools = [&](uint32_t count, std::string_view override = "") {
    return valid(std::format(R"(
[runtime]
max_connections_per_worker = 1048576
{}
[[listener]]
name="a"
address="127.0.0.1:0"
max_connections=524288
[[listener]]
name="b"
address="127.0.0.1:0"
max_connections={}
)",
                             override, count));
  };
  EXPECT_TRUE(pools(524287));
  EXPECT_TRUE(pools(524288));
  EXPECT_FALSE(pools(524289));
  EXPECT_TRUE(pools(2, "[runtime.pools]\necho=524290"));
  EXPECT_FALSE(pools(3, "[runtime.pools]\necho=524290"));
  for (uint32_t sq : {32767U, 32768U, 32769U}) {
    EXPECT_EQ(valid(std::format("[runtime]\nring_sq_entries={}\n"
                                "ring_cq_entries=65536",
                                sq)),
              sq == 32768U);
  }
  EXPECT_FALSE(valid("[runtime]\nhttp1_stage_bytes=4294967295\n"
                     "[limits]\nmax_head_bytes=4294967295"));
  EXPECT_FALSE(valid("[runtime]\nrelay_memory_mib=1\nbuffer_size=262145\n"
                     "[limits]\nqueue_high_watermark=262145"));
  EXPECT_TRUE(valid("[runtime]\nrelay_memory_mib=1\nbuffer_size=262144"));
  EXPECT_TRUE(valid("[runtime]\nrelay_memory_mib=1\nbuffer_size=262143"));

  const auto l4 = R"(
[[upstream]]
name="origin"
backends=["127.0.0.1:1"]
[[listener]]
name="relay"
address="127.0.0.1:0"
protocol="l4"
upstream="origin"
)";
  for (uint32_t high : {UINT32_MAX - 512, UINT32_MAX - 511, UINT32_MAX - 510}) {
    EXPECT_EQ(valid(std::format("[runtime]\nbuffer_size=512\n[limits]\n"
                                "queue_high_watermark={}\n{}",
                                high, l4)),
              high <= UINT32_MAX - 511);
  }
}

TEST(ConfigLimits, StaticEndpointCoverageAndListenerSlots) {
  std::string text;
  for (uint32_t i = 0; i <= 1024; ++i) {
    text += std::format("[[listener]]\nname='l{}'\naddress='127.0.0.1:0'\n", i);
    if (i >= 1022) {
      const auto parsed = parse_config(text);
      ASSERT_TRUE(parsed) << parsed.error();
      EXPECT_EQ(validate_config(*parsed).has_value(), i < 1024);
    }
  }
  const auto conflict = parse_config(R"(
[[listener]]
name="a"
address="[::]:1234"
[[listener]]
name="b"
address="127.0.0.1:1234"
)");
  ASSERT_TRUE(conflict);
  const auto result = validate_config(*conflict);
  ASSERT_FALSE(result);
  EXPECT_TRUE(result.error().contains("overlaps candidate"));
}

TEST(ConfigLimits, PresentWrongTypesAndEmbeddedNulNeverSelectDefaults) {
  const std::string listener =
      "[[listener]]\nname='l'\naddress='127.0.0.1:0'\n";
  const std::string upstream =
      "[[upstream]]\nname='u'\nbackends=['127.0.0.1:1']\n";
  const auto defaults = parse_config(listener + upstream);
  ASSERT_TRUE(defaults);
  EXPECT_EQ(defaults->listeners[0].protocol, ProtocolKind::Echo);
  EXPECT_EQ(defaults->upstreams[0].policy, LbPolicy::RoundRobin);
  for (const auto key : {"protocol", "route", "tls", "upstream", "policy"}) {
    const auto parsed = parse_config(std::string_view(key) == "policy"
                                         ? upstream + "policy=1.5"
                                         : listener + key + "=true");
    ASSERT_FALSE(parsed) << key;
    EXPECT_TRUE(parsed.error().contains(key)) << parsed.error();
    EXPECT_TRUE(parsed.error().contains("string")) << parsed.error();
  }
  for (const auto ip : {"127.0.0.1", "[::1"}) {
    auto literal = std::string(ip) + '\0' + "ignored";
    literal += literal.front() == '[' ? "]:42" : ":42";
    EXPECT_FALSE(Endpoint::parse(literal));
    literal.replace(literal.find('\0'), 1, "\\u0000");
    const auto backend =
        parse_config("[[upstream]]\nname='u'\nbackends=[\"" + literal + "\"]");
    ASSERT_FALSE(backend);
    EXPECT_TRUE(backend.error().contains("backends[0]"));
    const auto addr =
        parse_config("[[listener]]\nname='l'\naddress=\"" + literal + "\"");
    ASSERT_FALSE(addr);
    EXPECT_TRUE(addr.error().contains("address"));
  }
}

TEST(ConfigLimits, CertificatePathsRequireStringsWithoutNul) {
  const std::string fallback =
      "[[certificate_set]]\nname='set'\ncert_file='cert'\n";
  for (const auto &prefix :
       {fallback, fallback + "key_file='key'\n"
                             "[[certificate_set.sni]]\nname='example.org'"
                             "\ncert_file='cert'\n"}) {
    const auto wrong = parse_config(prefix + "key_file=false");
    ASSERT_FALSE(wrong);
    EXPECT_TRUE(wrong.error().contains("key_file must be a string"));
    const auto nul = parse_config(prefix + R"(key_file="prefix\u0000suffix")");
    ASSERT_TRUE(nul);
    const auto valid = validate_config(*nul);
    ASSERT_FALSE(valid);
    EXPECT_TRUE(valid.error().contains("key_file"));
  }
}
