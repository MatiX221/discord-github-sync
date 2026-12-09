#include "auth/WebhookSignature.hpp"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/hmac.h>

#include <cctype>
#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>

namespace syncbot {

namespace {

constexpr std::string_view kSha256Prefix = "sha256=";

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

}  // namespace

std::string WebhookSignature::compute_hmac_sha256_hex(std::string_view secret,
                                                      std::string_view payload) {
  unsigned char digest[EVP_MAX_MD_SIZE] = {};
  unsigned int digest_len = 0;

  unsigned char* res = HMAC(
      EVP_sha256(),
      secret.data(),
      static_cast<int>(secret.size()),
      reinterpret_cast<const unsigned char*>(payload.data()),
      payload.size(),
      digest,
      &digest_len);
  if (res == nullptr || digest_len == 0) {
    throw std::runtime_error("OpenSSL HMAC-SHA256 computation failed");
  }

  static constexpr char kHexDigits[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(digest_len * 2);
  for (unsigned int i = 0; i < digest_len; ++i) {
    hex.push_back(kHexDigits[(digest[i] >> 4) & 0x0F]);
    hex.push_back(kHexDigits[digest[i] & 0x0F]);
  }
  return hex;
}

bool WebhookSignature::verify_sha256(std::string_view secret,
                                     std::string_view payload,
                                     std::string_view signature_header) {
  if (secret.empty() || signature_header.size() <= kSha256Prefix.size()) {
    return false;
  }
  if (signature_header.substr(0, kSha256Prefix.size()) != kSha256Prefix) {
    return false;
  }

  const std::string expected_hex = compute_hmac_sha256_hex(secret, payload);
  const std::string provided_hex = to_lower_ascii(signature_header.substr(kSha256Prefix.size()));

  if (expected_hex.size() != provided_hex.size()) {
    return false;
  }
  return CRYPTO_memcmp(expected_hex.data(), provided_hex.data(), expected_hex.size()) == 0;
}

}  // namespace syncbot
