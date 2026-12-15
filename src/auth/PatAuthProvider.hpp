#ifndef SYNCBOT_AUTH_PAT_AUTH_PROVIDER_HPP
#define SYNCBOT_AUTH_PAT_AUTH_PROVIDER_HPP

#include <cstdint>
#include <optional>
#include <string>

#include "auth/IGitHubAuthProvider.hpp"
#include "models/RepoBinding.hpp"

namespace syncbot {

class PatAuthProvider final : public IGitHubAuthProvider {
public:
  explicit PatAuthProvider(std::string pat_token);

  bool supports_mode(AuthMode mode) const noexcept override;

  AuthHeaderResult get_auth_header(const std::string& repo_full_name,
                                   std::optional<AuthMode> preferred_mode = std::nullopt,
                                   std::optional<int64_t> installation_id = std::nullopt) override;

private:
  std::string pat_token_;
};

}  // namespace syncbot

#endif  // SYNCBOT_AUTH_PAT_AUTH_PROVIDER_HPP
