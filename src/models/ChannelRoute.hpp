#ifndef SYNCBOT_MODELS_CHANNEL_ROUTE_HPP
#define SYNCBOT_MODELS_CHANNEL_ROUTE_HPP

#include <cstdint>
#include <string>

#include "models/EnumCodec.hpp"

namespace syncbot {

#define SYNCBOT_ENTITY_TYPE_ITEMS(X) \
  X(Issue, "issue")                  \
  X(PullRequest, "pr")

SYNCBOT_DEFINE_STRING_ENUM(EntityType, entity_type, SYNCBOT_ENTITY_TYPE_ITEMS)
#undef SYNCBOT_ENTITY_TYPE_ITEMS

struct ChannelRoute {
  uint64_t guild_id = 0;
  std::string repo_full_name;
  EntityType entity_type = EntityType::Issue;
  uint64_t forum_channel_id = 0;
  bool enabled = true;
};

}  // namespace syncbot

#endif  // SYNCBOT_MODELS_CHANNEL_ROUTE_HPP
