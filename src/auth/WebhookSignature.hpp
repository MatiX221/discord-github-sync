#ifndef SYNCBOT_AUTH_WEBHOOK_SIGNATURE_HPP
#define SYNCBOT_AUTH_WEBHOOK_SIGNATURE_HPP

#include <string>
#include <string_view>

namespace syncbot {

class WebhookSignature {
public:
  // Verifies GitHub's "X-Hub-Signature-256: sha256=<hex>" header in constant time.
  static bool verify_sha256(std::string_view secret,
                            std::string_view payload,
                            std::string_view signature_header);

  // Computes lowercase hex HMAC-SHA256 digest of payload under secret.
  static std::string compute_hmac_sha256_hex(std::string_view secret,
                                             std::string_view payload);
};

}  // namespace syncbot

#endif  // SYNCBOT_AUTH_WEBHOOK_SIGNATURE_HPP
