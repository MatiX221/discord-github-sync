#include "auth/HybridAuthProvider.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "auth/GitHubAppAuthProvider.hpp"
#include "auth/IGitHubAuthProvider.hpp"
#include "auth/PatAuthProvider.hpp"
#include "logging/Logger.hpp"
#include "models/RepoBinding.hpp"
#include "storage/ISyncDatabase.hpp"

namespace syncbot {

HybridAuthProvider::HybridAuthProvider(std::unique_ptr<PatAuthProvider> pat_provider,
                                       std::unique_ptr<GitHubAppAuthProvider> app_provider,
                                       ISyncDatabase& db)
    : pat_provider_(std::move(pat_provider)), app_provider_(std::move(app_provider)), db_(db) {
  if (!pat_provider_ && !app_provider_) {
    Logger::error("[auth] HybridAuthProvider requires at least one auth provider");
    throw std::runtime_error("HybridAuthProvider requires at least one auth provider");
  }
  Logger::info(std::string("[auth] Initialized HybridAuthProvider (pat=") +
               (pat_provider_ ? "yes" : "no") + ", github_app=" + (app_provider_ ? "yes" : "no") +
               ")");
}

bool HybridAuthProvider::supports_mode(AuthMode mode) const noexcept {
  if (mode == AuthMode::GitHubApp) {
    return app_provider_ != nullptr && app_provider_->supports_mode(AuthMode::GitHubApp);
  }
  return pat_provider_ != nullptr && pat_provider_->supports_mode(AuthMode::Pat);
}

AuthHeaderResult HybridAuthProvider::get_auth_header(const std::string& repo_full_name,
                                                     std::optional<AuthMode> preferred_mode,
                                                     std::optional<int64_t> installation_id) {
  if (preferred_mode.has_value()) {
    if (*preferred_mode == AuthMode::GitHubApp) {
      if (!app_provider_) {
        Logger::error("[auth] GitHub App authentication is not configured (repo=" + repo_full_name +
                      ")");
        throw std::runtime_error("GitHub App authentication is not configured");
      }
      return app_provider_->get_auth_header(repo_full_name, AuthMode::GitHubApp, installation_id);
    }
    if (!pat_provider_) {
      Logger::error("[auth] PAT authentication is not configured (repo=" + repo_full_name + ")");
      throw std::runtime_error("PAT authentication is not configured");
    }
    return pat_provider_->get_auth_header(repo_full_name, AuthMode::Pat, installation_id);
  }

  if (app_provider_) {
    std::optional<int64_t> resolved_id = installation_id;
    if (!resolved_id.has_value()) {
      resolved_id = db_.find_installation_id(repo_full_name);
    }
    if (resolved_id.has_value()) {
      Logger::debug("[auth] Using GitHub App auth for " + repo_full_name);
      return app_provider_->get_auth_header(repo_full_name, AuthMode::GitHubApp, resolved_id);
    }
  }

  if (pat_provider_) {
    Logger::debug("[auth] Using PAT auth fallback for " + repo_full_name);
    return pat_provider_->get_auth_header(repo_full_name, AuthMode::Pat, std::nullopt);
  }

  Logger::error("[auth] No usable GitHub auth method for repository: " + repo_full_name);
  throw std::runtime_error("No usable GitHub authentication method for repository: " +
                           repo_full_name);
}

}  // namespace syncbot
