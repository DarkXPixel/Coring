#pragma once

#include <cstdio>
#include <memory>
#include <openssl/pem.h>

namespace Coring5::testing {

struct CloseTestPem {
  void operator()(FILE *file) const noexcept { std::fclose(file); }
};

using TestPem = std::unique_ptr<FILE, CloseTestPem>;

// Requires an active OpenSSL control scope. The temp file holds both PEMs.
inline TestPem make_test_pem(long serial = 1) {
  std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key{
      EVP_EC_gen("prime256v1"), EVP_PKEY_free};
  std::unique_ptr<X509, decltype(&X509_free)> cert{X509_new(), X509_free};
  std::unique_ptr<X509_NAME, decltype(&X509_NAME_free)> name{X509_NAME_new(),
                                                             X509_NAME_free};
  TestPem pem{std::tmpfile()};
  static constexpr unsigned char common_name[] = "test";
  if (!key || !cert || !name || !pem ||
      ASN1_INTEGER_set(X509_get_serialNumber(cert.get()), serial) != 1 ||
      !X509_gmtime_adj(X509_getm_notBefore(cert.get()), -60) ||
      !X509_gmtime_adj(X509_getm_notAfter(cert.get()), 60) ||
      X509_set_pubkey(cert.get(), key.get()) != 1 ||
      X509_NAME_add_entry_by_txt(name.get(), "CN", MBSTRING_ASC, common_name,
                                 -1, -1, 0) != 1 ||
      X509_set_subject_name(cert.get(), name.get()) != 1 ||
      X509_set_issuer_name(cert.get(), name.get()) != 1 ||
      X509_sign(cert.get(), key.get(), EVP_sha256()) <= 0 ||
      PEM_write_X509(pem.get(), cert.get()) != 1 ||
      PEM_write_PrivateKey(pem.get(), key.get(), nullptr, nullptr, 0, nullptr,
                           nullptr) != 1 ||
      std::fflush(pem.get()) != 0) {
    return {};
  }
  return pem;
}

} // namespace Coring5::testing
