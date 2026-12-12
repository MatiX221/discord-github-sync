#ifndef SYNCBOT_CONFIG_APP_CONFIG_HPP
#define SYNCBOT_CONFIG_APP_CONFIG_HPP

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "logging/Logger.hpp"

namespace syncbot {

struct AppConfig {
  std::string discord_token;
  std::string github_webhook_secret;
  uint16_t port = 8080;
  std::string webhook_host = "0.0.0.0";
  std::string db_driver = "auto";
  std::string db_uri = "/data/sync.db";
  std::string public_base_url;

  std::string github_pat;
  std::string github_app_id;
  std::filesystem::path github_app_private_key_path;
  std::string github_client_id;
  std::string github_client_secret;

  int outbox_max_retries = 10;

  LogLevel log_level = LogLevel::Info;
  std::optional<std::filesystem::path> log_file;
  int log_max_size_mb = 10;

  bool has_pat() const noexcept {
    return !github_pat.empty();
  }

  bool has_github_app() const noexcept {
    return !github_app_id.empty() &&
           !github_app_private_key_path.empty() &&
           !github_client_id.empty() &&
           !github_client_secret.empty() &&
           !public_base_url.empty();
  }
};

}  // namespace syncbot

#endif  // SYNCBOT_CONFIG_APP_CONFIG_HPP

