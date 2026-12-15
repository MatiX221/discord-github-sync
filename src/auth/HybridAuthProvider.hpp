#ifndef SYNCBOT_AUTH_HYBRID_AUTH_PROVIDER_HPP
#define SYNCBOT_AUTH_HYBRID_AUTH_PROVIDER_HPP

#include <cstdint>
#include <memory>
#include <optional>
#include <string>

#include "auth/GitHubAppAuthProvider.hpp"
#include "auth/IGitHubAuthProvider.hpp"
#include "auth/PatAuthProvider.hpp"
#include "models/RepoBinding.hpp"
#include "storage/ISyncDatabase.hpp"

namespace syncbot {

class HybridAuthProvider final : public IGitHubAuthProvider {
public:
  HybridAuthProvider(std::unique_ptr<PatAuthProvider> pat_provider,
                     std::unique_ptr<GitHubAppAuthProvider> app_provider, ISyncDatabase& db);

  bool supports_mode(AuthMode mode) const noexcept override;

  AuthHeaderResult get_auth_header(const std::string& repo_full_name,
                                   std::optional<AuthMode> preferred_mode = std::nullopt,
                                   std::optional<int64_t> installation_id = std::nullopt) override;

  GitHubAppAuthProvider* app_provider() const noexcept { return app_provider_.get(); }
  PatAuthProvider* pat_provider() const noexcept { return pat_provider_.get(); }

private:
  std::unique_ptr<PatAuthProvider> pat_provider_;
  std::unique_ptr<GitHubAppAuthProvider> app_provider_;
  ISyncDatabase& db_;
};

}  // namespace syncbot

#endif  // SYNCBOT_AUTH_HYBRID_AUTH_PROVIDER_HPP
