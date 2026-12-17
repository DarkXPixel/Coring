#include "CertificateLoader.hpp"
#include "RouteLoader.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <format>
#include <limits.h>
#include <set>

namespace Coring5 {
namespace {

constexpr std::size_t kMaxCertificateSets = 32;
constexpr std::size_t kMaxSniPerSet = 16;
constexpr std::size_t kMaxSetNameBytes = 64;

bool valid_set_name(std::string_view name) noexcept {
  constexpr std::string_view kNameChars =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.";
  return !name.empty() && name.size() <= kMaxSetNameBytes &&
         name.find_first_not_of(kNameChars) == std::string_view::npos;
}

std::expected<CertificateFiles, std::string>
read_certificate_files(const toml::table &table, std::string_view section) {
  auto cert = table["cert_file"].value_exact<std::string>();
  auto key = table["key_file"].value_exact<std::string>();
  if (!cert || !key) {
    return std::unexpected(std::format("{}: {} must be a string", section,
                                       !cert ? "cert_file" : "key_file"));
  }
  return CertificateFiles{std::move(*cert), std::move(*key)};
}

bool valid_certificate_path(std::string_view path) noexcept {
  return !path.empty() && path.size() < PATH_MAX &&
         path.find('\0') == std::string_view::npos;
}

bool valid_certificate_files(const CertificateFiles &files) noexcept {
  return valid_certificate_path(files.cert_file) &&
         valid_certificate_path(files.key_file);
}

} // namespace

std::expected<std::vector<CertificateSetSpec>, std::string>
parse_certificate_sets(const toml::table &root) {
  std::vector<CertificateSetSpec> sets;
  const auto *sets_node = root.get("certificate_set");
  if (sets_node == nullptr) {
    return sets;
  }
  const auto *entries = sets_node->as_array();
  if (entries == nullptr) {
    return std::unexpected("'certificate_set' must be an array of tables");
  }
  for (const auto &entry : *entries) {
    const auto *table = entry.as_table();
    if (table == nullptr) {
      return std::unexpected("certificate_set entry must be a table");
    }
    auto name = (*table)["name"].value_exact<std::string>();
    if (!name) {
      return std::unexpected("certificate_set: name must be a string");
    }
    auto files = read_certificate_files(*table, "certificate_set");
    if (!files) {
      return std::unexpected(files.error());
    }
    CertificateSetSpec set{std::move(*name), std::move(*files), {}};
    if (const auto *sni_node = table->get("sni")) {
      const auto *sni_entries = sni_node->as_array();
      if (sni_entries == nullptr) {
        return std::unexpected(std::format(
            "certificate_set '{}': 'sni' must be an array of tables",
            set.name));
      }
      for (const auto &sni : *sni_entries) {
        const auto *host = sni.as_table();
        if (host == nullptr) {
          return std::unexpected(std::format(
              "certificate_set '{}': sni entry must be a table", set.name));
        }
        auto hostname = (*host)["name"].value_exact<std::string>();
        if (!hostname) {
          return std::unexpected("certificate_set.sni: name must be a string");
        }
        auto named = read_certificate_files(*host, "certificate_set.sni");
        if (!named) {
          return std::unexpected(named.error());
        }
        set.sni.push_back({std::move(*hostname), std::move(*named)});
      }
    }
    sets.push_back(std::move(set));
  }
  return sets;
}

std::expected<void, std::string>
validate_certificate_sets(const ParsedConfig &cfg) {
  if (cfg.certificate_sets.size() > kMaxCertificateSets) {
    return std::unexpected(std::format("requested {} certificate sets: at most "
                                       "{} certificate sets are allowed",
                                       cfg.certificate_sets.size(),
                                       kMaxCertificateSets));
  }
  std::set<std::string_view> names;
  for (const auto &set : cfg.certificate_sets) {
    if (!valid_set_name(set.name)) {
      return std::unexpected(std::format(
          "certificate_set name '{:.64}' has {} bytes: expected 1..{} ASCII "
          "letters, digits, '-', '_' or '.'",
          set.name, set.name.size(), kMaxSetNameBytes));
    }
    if (!names.insert(set.name).second) {
      return std::unexpected(
          std::format("duplicate certificate_set name '{}'", set.name));
    }
    if (!valid_certificate_files(set.fallback)) {
      return std::unexpected(std::format(
          "certificate_set '{}': default requires valid cert_file and "
          "key_file paths ({} and {} bytes, expected 1..{} each)",
          set.name, set.fallback.cert_file.size(), set.fallback.key_file.size(),
          PATH_MAX - 1));
    }
    if (set.sni.size() > kMaxSniPerSet) {
      return std::unexpected(std::format(
          "certificate_set '{}': requested {} SNI entries, at most {} SNI "
          "entries are allowed",
          set.name, set.sni.size(), kMaxSniPerSet));
    }
    std::set<std::string> hosts;
    for (const auto &entry : set.sni) {
      in_addr ipv4{};
      if (!valid_route_host(entry.name) ||
          ::inet_pton(AF_INET, entry.name.c_str(), &ipv4) == 1) {
        return std::unexpected(std::format(
            "certificate_set '{}': SNI requires an exact ASCII DNS hostname, "
            "got '{:.64}' ({} bytes, expected 1..253 and 1..63 per label)",
            set.name, entry.name, entry.name.size()));
      }
      auto host = entry.name;
      std::ranges::transform(host, host.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c + ('a' - 'A')) : c;
      });
      if (!hosts.insert(std::move(host)).second) {
        return std::unexpected(
            std::format("certificate_set '{}': duplicate SNI name '{}'",
                        set.name, entry.name));
      }
      if (!valid_certificate_files(entry.files)) {
        return std::unexpected(std::format(
            "certificate_set '{}' SNI '{}': requires valid cert_file and "
            "key_file paths ({} and {} bytes, expected 1..{} each)",
            set.name, entry.name, entry.files.cert_file.size(),
            entry.files.key_file.size(), PATH_MAX - 1));
      }
    }
  }
  for (const auto &listener : cfg.listeners) {
    if (listener.tls.empty()) {
      continue;
    }
    if (listener.protocol != ProtocolKind::Http1) {
      return std::unexpected(std::format(
          "listener '{}': tls requires protocol http1", listener.name));
    }
    if (!valid_set_name(listener.tls)) {
      return std::unexpected(std::format(
          "listener '{}': invalid tls certificate_set name", listener.name));
    }
    if (!names.contains(listener.tls)) {
      return std::unexpected(
          std::format("listener '{}': unknown certificate_set '{}'",
                      listener.name, listener.tls));
    }
  }
  return {};
}

} // namespace Coring5
