#pragma once

#include "coring5/config/Snapshot.hpp"
#include <expected>
#include <toml++/toml.hpp>

namespace Coring5 {

[[nodiscard]] std::expected<std::vector<CertificateSetSpec>, std::string>
parse_certificate_sets(const toml::table &root);

[[nodiscard]] std::expected<void, std::string>
validate_certificate_sets(const ParsedConfig &cfg);

} // namespace Coring5
