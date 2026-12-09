#ifndef SYNCBOT_AUTH_I_GITHUB_AUTH_PROVIDER_HPP
#define SYNCBOT_AUTH_I_GITHUB_AUTH_PROVIDER_HPP

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>

#include "models/RepoBinding.hpp"

namespace syncbot {

struct AuthHeaderResult {
  std::string authorization_header;
  AuthMode mode = AuthMode::Pat;
};

using TokenExchangePostFn = std::function<std::pair<int, std::string>(
    const std::string& url,
    const std::string& bearer_jwt,
    const std::string& body)>;

class IGitHubAuthProvider {
public:
  virtual ~IGitHubAuthProvider() = default;

  virtual bool supports_mode(AuthMode mode) const noexcept = 0;

  virtual AuthHeaderResult get_auth_header(
      const std::string& repo_full_name,
      std::optional<AuthMode> preferred_mode = std::nullopt,
      std::optional<int64_t> installation_id = std::nullopt) = 0;
};

}  // namespace syncbot

#endif  // SYNCBOT_AUTH_I_GITHUB_AUTH_PROVIDER_HPP
