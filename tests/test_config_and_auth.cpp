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
  set_env("LOG_LEVEL", nullptr);
  set_env("LOG_FILE", nullptr);
  set_env("LOG_MAX_SIZE_MB", nullptr);

  const auto cfg = syncbot::ConfigLoader::load();
  assert(cfg.discord_token == "disc_tok");
  assert(cfg.github_webhook_secret == "wh_sec");
  assert(cfg.port == 3000);
  assert(cfg.db_driver == "auto");
  assert(cfg.db_uri == "/data/sync.db");
  assert(cfg.log_level == syncbot::LogLevel::Info);
  assert(cfg.log_file.has_value());
  assert(*cfg.log_file == std::filesystem::path("/data/sync.log"));
  assert(cfg.log_max_size_mb == 10);
  assert(cfg.has_pat());
  assert(!cfg.has_github_app());

  // Empty LOG_FILE resolves to default alongside custom SQLite path.
  set_env("DB_URI", "./custom_data/my.db");
  set_env("LOG_FILE", "");
  set_env("LOG_LEVEL", "warn");
  set_env("LOG_MAX_SIZE_MB", "25");
  const auto cfg_sqlite_custom = syncbot::ConfigLoader::load();
  assert(cfg_sqlite_custom.log_level == syncbot::LogLevel::Warn);
  assert(cfg_sqlite_custom.log_max_size_mb == 25);
  assert(cfg_sqlite_custom.log_file.has_value());
  assert(*cfg_sqlite_custom.log_file == std::filesystem::path("./custom_data/sync.log"));

  // LOG_FILE=none disables file logging; LOG_LEVEL=NONE suppresses logs.
  set_env("LOG_FILE", "none");
  set_env("LOG_LEVEL", "NONE");
  const auto cfg_console = syncbot::ConfigLoader::load();
  assert(cfg_console.log_level == syncbot::LogLevel::None);
  assert(!cfg_console.log_file.has_value());

  // Explicit LOG_FILE path overrides default even for remote DB URIs.
  set_env("DB_URI", "mysql://u:p@host:3306/db");
  set_env("LOG_FILE", "/var/log/syncbot.log");
  set_env("LOG_LEVEL", "debug");
  const auto cfg_remote = syncbot::ConfigLoader::load();
  assert(cfg_remote.log_level == syncbot::LogLevel::Debug);
  assert(cfg_remote.log_file == std::filesystem::path("/var/log/syncbot.log"));

  bool threw_log = false;
  set_env("LOG_LEVEL", "verbose");
  try {
    (void)syncbot::ConfigLoader::load();
  } catch (const std::runtime_error&) {
    threw_log = true;
  }
  assert(threw_log);

  set_env("LOG_LEVEL", nullptr);
  set_env("LOG_FILE", nullptr);
  set_env("LOG_MAX_SIZE_MB", nullptr);
  set_env("DB_URI", nullptr);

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

  auto expect_load_throws = [](const char* label) {
    bool did_throw = false;
    try {
      (void)syncbot::ConfigLoader::load();
    } catch (const std::runtime_error&) {
      did_throw = true;
    }
    if (!did_throw) {
      std::cerr << "Expected ConfigLoader::load() to throw for: " << label << "\n";
      assert(false);
    }
  };

  set_env("PORT", "8080");
  set_env("DISCORD_TOKEN", "   ");
  expect_load_throws("blank DISCORD_TOKEN");
  set_env("DISCORD_TOKEN", "disc_tok");

  set_env("GITHUB_WEBHOOK_SECRET", "\t ");
  expect_load_throws("blank GITHUB_WEBHOOK_SECRET");
  set_env("GITHUB_WEBHOOK_SECRET", "wh_sec");

  set_env("WEBHOOK_HOST", "   ");
  expect_load_throws("blank WEBHOOK_HOST");
  set_env("WEBHOOK_HOST", nullptr);

  set_env("PORT", "0");
  expect_load_throws("zero PORT");
  set_env("PORT", "8080");

  set_env("OUTBOX_MAX_RETRIES", "0");
  expect_load_throws("zero OUTBOX_MAX_RETRIES");
  set_env("OUTBOX_MAX_RETRIES", nullptr);

  set_env("GITHUB_PAT", nullptr);
  expect_load_throws("missing GitHub auth");

  set_env("GITHUB_APP_ID", "123456");
  expect_load_throws("incomplete GitHub App config");
  set_env("GITHUB_APP_ID", nullptr);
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
