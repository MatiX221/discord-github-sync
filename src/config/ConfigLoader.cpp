#include "config/ConfigLoader.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "config/AppConfig.hpp"

namespace syncbot {

std::optional<std::string> ConfigLoader::read_env_raw(std::string_view name) {
  std::string key(name);
  const char* value = std::getenv(key.c_str());
  if (value == nullptr) {
    return std::nullopt;
  }
  return std::string(value);
}

AppConfig ConfigLoader::load() {
  AppConfig cfg;
  cfg.discord_token = get_required_env<std::string>("DISCORD_TOKEN");
  cfg.github_webhook_secret = get_required_env<std::string>("GITHUB_WEBHOOK_SECRET");
  cfg.port = get_env_with_default<uint16_t>("PORT", 8080);
  cfg.webhook_host = get_env_with_default<std::string>("WEBHOOK_HOST", "0.0.0.0");
  cfg.db_driver = get_env_with_default<std::string>("DB_DRIVER", "sqlite");

  if (auto db_uri = read_env_raw("DB_URI"); db_uri.has_value() && !db_uri->empty()) {
    cfg.db_uri = *db_uri;
  } else {
    cfg.db_uri = get_env_with_default<std::string>("DB_PATH", "/data/sync.db");
  }

  cfg.public_base_url = get_env_with_default<std::string>("PUBLIC_BASE_URL", "");
  while (!cfg.public_base_url.empty() && cfg.public_base_url.back() == '/') {
    cfg.public_base_url.pop_back();
  }

  cfg.github_pat = get_env_with_default<std::string>("GITHUB_PAT", "");
  cfg.github_app_id = get_env_with_default<std::string>("GITHUB_APP_ID", "");
  cfg.github_app_private_key_path = get_env_with_default<std::filesystem::path>(
      "GITHUB_APP_PRIVATE_KEY_PATH", std::filesystem::path{});
  cfg.github_client_id = get_env_with_default<std::string>("GITHUB_CLIENT_ID", "");
  cfg.github_client_secret = get_env_with_default<std::string>("GITHUB_CLIENT_SECRET", "");
  cfg.outbox_max_retries = get_env_with_default<int>("OUTBOX_MAX_RETRIES", 10);

  if (cfg.port == 0) {
    throw std::runtime_error("PORT must be greater than 0");
  }
  if (cfg.outbox_max_retries < 1) {
    throw std::runtime_error("OUTBOX_MAX_RETRIES must be at least 1");
  }

  const bool any_app_field =
      !cfg.github_app_id.empty() ||
      !cfg.github_app_private_key_path.empty() ||
      !cfg.github_client_id.empty() ||
      !cfg.github_client_secret.empty();

  if (any_app_field && !cfg.has_github_app()) {
    std::vector<std::string> missing;
    if (cfg.github_app_id.empty()) missing.emplace_back("GITHUB_APP_ID");
    if (cfg.github_app_private_key_path.empty()) missing.emplace_back("GITHUB_APP_PRIVATE_KEY_PATH");
    if (cfg.github_client_id.empty()) missing.emplace_back("GITHUB_CLIENT_ID");
    if (cfg.github_client_secret.empty()) missing.emplace_back("GITHUB_CLIENT_SECRET");
    if (cfg.public_base_url.empty()) missing.emplace_back("PUBLIC_BASE_URL");

    std::string msg = "Incomplete GitHub App configuration; missing: ";
    for (size_t i = 0; i < missing.size(); ++i) {
      if (i > 0) msg += ", ";
      msg += missing[i];
    }
    throw std::runtime_error(msg);
  }

  if (!cfg.has_pat() && !cfg.has_github_app()) {
    throw std::runtime_error(
        "No GitHub authentication configured: set GITHUB_PAT or configure GitHub App credentials "
        "(GITHUB_APP_ID, GITHUB_APP_PRIVATE_KEY_PATH, GITHUB_CLIENT_ID, GITHUB_CLIENT_SECRET, "
        "PUBLIC_BASE_URL)");
  }

  return cfg;
}

}  // namespace syncbot
