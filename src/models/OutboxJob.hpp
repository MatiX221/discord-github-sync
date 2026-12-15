#ifndef SYNCBOT_MODELS_OUTBOX_JOB_HPP
#define SYNCBOT_MODELS_OUTBOX_JOB_HPP

#include <cstdint>
#include <string>

#include "models/EnumCodec.hpp"

namespace syncbot {

#define SYNCBOT_TARGET_PLATFORM_ITEMS(X) \
  X(GitHub, "github")                    \
  X(Discord, "discord")

SYNCBOT_DEFINE_STRING_ENUM(TargetPlatform, target_platform, SYNCBOT_TARGET_PLATFORM_ITEMS)
#undef SYNCBOT_TARGET_PLATFORM_ITEMS

#define SYNCBOT_OUTBOX_ACTION_ITEMS(X)              \
  X(CreateIssue, "create_issue")                    \
  X(CreateComment, "create_comment")                \
  X(EditIssueOrStarter, "edit_issue_or_starter")    \
  X(EditComment, "edit_comment")                    \
  X(DeleteComment, "delete_comment")                \
  X(SetIssueState, "set_issue_state")               \
  X(SyncLabels, "sync_labels")                      \
  X(CreateThread, "create_thread")                  \
  X(PostDiscordMessage, "post_discord_message")     \
  X(EditDiscordMessage, "edit_discord_message")     \
  X(DeleteDiscordMessage, "delete_discord_message") \
  X(UpdateDiscordThread, "update_discord_thread")   \
  X(DeleteDiscordThread, "delete_discord_thread")

SYNCBOT_DEFINE_STRING_ENUM(OutboxAction, outbox_action, SYNCBOT_OUTBOX_ACTION_ITEMS)
#undef SYNCBOT_OUTBOX_ACTION_ITEMS

struct OutboxJob {
  int64_t id = 0;
  uint64_t guild_id = 0;
  std::string repo_full_name;
  std::string ordering_key;
  TargetPlatform platform = TargetPlatform::GitHub;
  OutboxAction action = OutboxAction::CreateComment;
  std::string payload_json;
  int attempts = 0;
  int64_t next_run_at = 0;
  std::string last_error;
  int64_t created_at = 0;
};

}  // namespace syncbot

#endif  // SYNCBOT_MODELS_OUTBOX_JOB_HPP
