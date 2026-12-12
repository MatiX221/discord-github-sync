#include <cassert>
#include <cstdlib>
#include <iostream>
#include <stdexcept>
#include <string>

#include "auth/WebhookSignature.hpp"
#include "config/ConfigLoader.hpp"

namespace {

void set_env(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value ? value : "");
#else
  if (value) {
    setenv(name, value, 1);
  } else {
    unsetenv(name);
  }
#endif
}

void test_config_loader() {
  set_env("DISCORD_TOKEN", "disc_tok");
  set_env("GITHUB_WEBHOOK_SECRET", "wh_sec");
  set_env("GITHUB_PAT", "ghp_123");
  set_env("PORT", "3000");
  set_env("DB_DRIVER", nullptr);
  set_env("DB_URI", nullptr);
  set_env("DB_PATH", nullptr);

  const auto cfg = syncbot::ConfigLoader::load();
  assert(cfg.discord_token == "disc_tok");
  assert(cfg.github_webhook_secret == "wh_sec");
  assert(cfg.port == 3000);
  assert(cfg.db_driver == "auto");
  assert(cfg.db_uri == "/data/sync.db");
  assert(cfg.has_pat());
  assert(!cfg.has_github_app());

  assert(syncbot::ConfigLoader::get_env_with_default<bool>("FLAG_MISSING", true) == true);
  set_env("FLAG_TRUE", "yes");
  assert(syncbot::ConfigLoader::get_env_with_default<bool>("FLAG_TRUE", false) == true);

  bool threw = false;
  set_env("PORT", "8080abc");
  try {
    (void)syncbot::ConfigLoader::get_env_with_default<uint16_t>("PORT", 8080);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  assert(threw);

  threw = false;
  set_env("PORT", "99999");
  try {
    (void)syncbot::ConfigLoader::get_env_with_default<uint16_t>("PORT", 8080);
  } catch (const std::runtime_error&) {
    threw = true;
  }
  assert(threw);
}

void test_webhook_signature() {
  const std::string secret = "super_secret_key";
  const std::string payload = R"({"action":"opened","number":1})";
  const std::string hex = syncbot::WebhookSignature::compute_hmac_sha256_hex(secret, payload);
  assert(hex.size() == 64);

  const std::string header = "sha256=" + hex;
  assert(syncbot::WebhookSignature::verify_sha256(secret, payload, header));
  assert(!syncbot::WebhookSignature::verify_sha256(secret, payload + " ", header));
  assert(!syncbot::WebhookSignature::verify_sha256("wrong_secret", payload, header));
  assert(!syncbot::WebhookSignature::verify_sha256(secret, payload, "sha1=" + hex));
  assert(!syncbot::WebhookSignature::verify_sha256(secret, payload, ""));
}

}  // namespace

int main() {
  test_config_loader();
  test_webhook_signature();
  std::cout << "test_config_and_auth: ALL PASSED\n";
  return 0;
}
