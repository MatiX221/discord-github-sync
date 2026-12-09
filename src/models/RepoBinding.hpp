#ifndef SYNCBOT_MODELS_REPO_BINDING_HPP
#define SYNCBOT_MODELS_REPO_BINDING_HPP

#include <cstdint>
#include <optional>
#include <string>

#include "models/EnumCodec.hpp"

namespace syncbot {

#define SYNCBOT_AUTH_MODE_ITEMS(X) \
  X(Pat, "pat")                    \
  X(GitHubApp, "app")

SYNCBOT_DEFINE_STRING_ENUM(AuthMode, auth_mode, SYNCBOT_AUTH_MODE_ITEMS)
#undef SYNCBOT_AUTH_MODE_ITEMS

struct RepoBinding {
  uint64_t guild_id = 0;
  std::string repo_full_name;
  AuthMode auth_mode = AuthMode::Pat;
  std::optional<int64_t> installation_id;
  uint64_t verified_by_discord_user = 0;
  int64_t created_at = 0;
  int64_t updated_at = 0;
};

}  // namespace syncbot

#endif  // SYNCBOT_MODELS_REPO_BINDING_HPP
