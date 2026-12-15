#include "config/ConfigLoader.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "config/AppConfig.hpp"
#include "logging/Logger.hpp"

namespace syncbot {

namespace {

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string trim_ascii(std::string_view sv) {
  std::size_t start = 0;
  while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start]))) {
    ++start;
  }
  std::size_t end = sv.size();
  while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1]))) {
    --end;
  }
  return std::string(sv.substr(start, end - start));
}

bool starts_with_icase(std::string_view sv, std::string_view prefix) {
  if (sv.size() < prefix.size()) {
    return false;
  }
  return to_lower_ascii(sv.substr(0, prefix.size())) == to_lower_ascii(prefix);
}

std::filesystem::path resolve_default_log_file(const AppConfig& cfg) {
  std::string driver = to_lower_ascii(trim_ascii(cfg.db_driver));
  if (driver.empty() || driver == "auto") {
    if (starts_with_icase(cfg.db_uri, "postgres://") ||
        starts_with_icase(cfg.db_uri, "postgresql://")) {
      driver = "postgres";
    } else if (starts_with_icase(cfg.db_uri, "mysql://") ||
               starts_with_icase(cfg.db_uri, "mariadb://")) {
      driver = "mysql";
    } else if (starts_with_icase(cfg.db_uri, "mongodb://") ||
               starts_with_icase(cfg.db_uri, "mongodb+srv://")) {
      driver = "mongodb";
    } else {
      driver = "sqlite";
    }
  }

  if (driver == "sqlite" || driver == "sqlite3") {
    std::string raw_path = cfg.db_uri;
    if (starts_with_icase(raw_path, "sqlite://")) {
      raw_path.erase(0, 9);
    }
    if (!raw_path.empty() && raw_path != ":memory:") {
      const std::filesystem::path p(raw_path);
      const std::filesystem::path parent = p.parent_path();
      return parent.empty() ? std::filesystem::path("sync.log") : (parent / "sync.log");
    }
  }

  std::error_code ec;
  if (std::filesystem::is_directory("/data", ec)) {
    return std::filesystem::path("/data/sync.log");
  }
  return std::filesystem::path("sync.log");
}

}  // namespace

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
  if (trim_ascii(cfg.discord_token).empty()) {
    throw std::runtime_error("Environment variable DISCORD_TOKEN must not be blank");
  }
  cfg.github_webhook_secret = get_required_env<std::string>("GITHUB_WEBHOOK_SECRET");
  if (trim_ascii(cfg.github_webhook_secret).empty()) {
    throw std::runtime_error("Environment variable GITHUB_WEBHOOK_SECRET must not be blank");
  }
  cfg.port = get_env_with_default<uint16_t>("PORT", 8080);
  cfg.webhook_host = trim_ascii(get_env_with_default<std::string>("WEBHOOK_HOST", "0.0.0.0"));
  if (cfg.webhook_host.empty()) {
    throw std::runtime_error("Environment variable WEBHOOK_HOST must not be blank");
  }
  cfg.db_driver = get_env_with_default<std::string>("DB_DRIVER", "auto");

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

  const std::string raw_level = trim_ascii(get_env_with_default<std::string>("LOG_LEVEL", "info"));
  const auto parsed_level = parse_log_level(raw_level);
  if (!parsed_level.has_value()) {
    throw std::runtime_error("Invalid LOG_LEVEL '" + raw_level +
                             "' (expected debug, info, warn, error, or none)");
  }
  cfg.log_level = *parsed_level;

  cfg.log_max_size_mb = get_env_with_default<int>("LOG_MAX_SIZE_MB", 10);
  if (cfg.log_max_size_mb < 0) {
    throw std::runtime_error("LOG_MAX_SIZE_MB must be 0 or greater");
  }

  const auto raw_log_file = read_env_raw("LOG_FILE");
  const std::string trimmed_log_file = raw_log_file.has_value() ? trim_ascii(*raw_log_file) : "";
  const std::string lower_log_file = to_lower_ascii(trimmed_log_file);
  if (lower_log_file == "none" || lower_log_file == "off") {
    cfg.log_file = std::nullopt;
  } else if (!trimmed_log_file.empty()) {
    cfg.log_file = std::filesystem::path(trimmed_log_file);
  } else {
    cfg.log_file = resolve_default_log_file(cfg);
  }

  if (cfg.port == 0) {
    throw std::runtime_error("PORT must be greater than 0");
  }
  if (cfg.outbox_max_retries < 1) {
    throw std::runtime_error("OUTBOX_MAX_RETRIES must be at least 1");
  }

  const bool any_app_field = !cfg.github_app_id.empty() ||
                             !cfg.github_app_private_key_path.empty() ||
                             !cfg.github_client_id.empty() || !cfg.github_client_secret.empty();

  if (any_app_field && !cfg.has_github_app()) {
    std::vector<std::string> missing;
    if (cfg.github_app_id.empty()) missing.emplace_back("GITHUB_APP_ID");
    if (cfg.github_app_private_key_path.empty())
      missing.emplace_back("GITHUB_APP_PRIVATE_KEY_PATH");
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
