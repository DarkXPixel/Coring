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

CertificateFiles read_certificate_files(const toml::table &table) {
  return {table["cert_file"].value_or(std::string{}),
          table["key_file"].value_or(std::string{})};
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
    CertificateSetSpec set{(*table)["name"].value_or(std::string{}),
                           read_certificate_files(*table),
                           {}};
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
        set.sni.push_back({(*host)["name"].value_or(std::string{}),
                           read_certificate_files(*host)});
      }
    }
    sets.push_back(std::move(set));
  }
  return sets;
}

std::expected<void, std::string>
validate_certificate_sets(const ParsedConfig &cfg) {
  if (cfg.certificate_sets.size() > kMaxCertificateSets) {
    return std::unexpected(std::format(
        "at most {} certificate sets are allowed", kMaxCertificateSets));
  }
  std::set<std::string_view> names;
  for (const auto &set : cfg.certificate_sets) {
    if (!valid_set_name(set.name)) {
      return std::unexpected(
          "certificate_set name must have 1..64 ASCII letters, digits, '-', "
          "'_' or '.'");
    }
    if (!names.insert(set.name).second) {
      return std::unexpected(
          std::format("duplicate certificate_set name '{}'", set.name));
    }
    if (!valid_certificate_files(set.fallback)) {
      return std::unexpected(std::format(
          "certificate_set '{}': default requires valid cert_file and "
          "key_file paths",
          set.name));
    }
    if (set.sni.size() > kMaxSniPerSet) {
      return std::unexpected(std::format(
          "certificate_set '{}': at most {} SNI entries are allowed", set.name,
          kMaxSniPerSet));
    }
    std::set<std::string> hosts;
    for (const auto &entry : set.sni) {
      in_addr ipv4{};
      if (!valid_route_host(entry.name) ||
          ::inet_pton(AF_INET, entry.name.c_str(), &ipv4) == 1) {
        return std::unexpected(std::format(
            "certificate_set '{}': SNI requires an exact ASCII DNS hostname",
            set.name));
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
            "key_file paths",
            set.name, entry.name));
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
