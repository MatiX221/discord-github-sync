#include "auth/PatAuthProvider.hpp"

#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>

#include "auth/IGitHubAuthProvider.hpp"
#include "models/RepoBinding.hpp"

namespace syncbot {

PatAuthProvider::PatAuthProvider(std::string pat_token)
    : pat_token_(std::move(pat_token)) {}

bool PatAuthProvider::supports_mode(AuthMode mode) const noexcept {
  return mode == AuthMode::Pat && !pat_token_.empty();
}

AuthHeaderResult PatAuthProvider::get_auth_header(
    const std::string& /*repo_full_name*/,
    std::optional<AuthMode> preferred_mode,
    std::optional<int64_t> /*installation_id*/) {
  if (pat_token_.empty()) {
    throw std::runtime_error("PAT authentication is not configured");
  }
  if (preferred_mode.has_value() && *preferred_mode != AuthMode::Pat) {
    throw std::runtime_error("PatAuthProvider does not support GitHub App authentication");
  }
  return AuthHeaderResult{"Bearer " + pat_token_, AuthMode::Pat};
}

}  // namespace syncbot
