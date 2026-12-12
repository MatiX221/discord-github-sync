#ifndef SYNCBOT_MODELS_SYNCED_TYPES_HPP
#define SYNCBOT_MODELS_SYNCED_TYPES_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "models/ChannelRoute.hpp"
#include "models/EnumCodec.hpp"

namespace syncbot {

#define SYNCBOT_ISSUE_STATE_ITEMS(X) \
  X(Open, "open")                    \
  X(Closed, "closed")

SYNCBOT_DEFINE_STRING_ENUM(IssueState, issue_state, SYNCBOT_ISSUE_STATE_ITEMS)
#undef SYNCBOT_ISSUE_STATE_ITEMS

struct SyncedThread {
  uint64_t thread_id = 0;
  uint64_t guild_id = 0;
  uint64_t forum_channel_id = 0;
  std::string repo_full_name;
  int number = 0;
  EntityType entity_type = EntityType::Issue;
  IssueState state = IssueState::Open;
  std::string title;
  std::string applied_tags_json = "[]";
  uint64_t creator_discord_id = 0;
  uint64_t last_discord_message_id = 0;
  std::string head_sha;
};

struct SyncedMessage {
  uint64_t discord_message_id = 0;
  uint64_t thread_id = 0;
  std::optional<int64_t> github_comment_id;
  std::optional<uint64_t> webhook_id;
  bool is_starter = false;
  std::string content_hash;
  uint64_t author_discord_id = 0;
  bool posted_via_user_oauth = false;
  std::string author_username;
  std::string author_avatar_url;
};

struct LinkedGitHubUser {
  uint64_t discord_user_id = 0;
  std::string github_login;
  std::string access_token;
  std::string refresh_token;
  int64_t expires_at = 0;
  int64_t updated_at = 0;
};

struct ForumWebhook {
  uint64_t forum_channel_id = 0;
  uint64_t webhook_id = 0;
  std::string webhook_token;
};

struct TagMapping {
  uint64_t forum_channel_id = 0;
  std::string github_label;
  uint64_t discord_tag_id = 0;
};

struct PendingVerification {
  std::string nonce;
  std::string purpose = "bind";  // "bind" or "link"
  uint64_t guild_id = 0;
  uint64_t discord_user_id = 0;
  std::string repo_full_name;
  std::optional<uint64_t> issues_channel_id;
  std::optional<uint64_t> prs_channel_id;
  int64_t expires_at = 0;
};

struct IssueOpenedEvent {
  std::string repo_full_name;
  int number = 0;
  EntityType entity_type = EntityType::Issue;
  std::string title;
  std::string body;
  std::string author;
  std::string author_avatar_url;
  std::string html_url;
  std::vector<std::string> labels;
  std::optional<int64_t> installation_id;
  std::string head_sha;
};

struct IssueEditedEvent {
  std::string repo_full_name;
  int number = 0;
  EntityType entity_type = EntityType::Issue;
  std::string title;
  std::string body;
  std::string author;
  std::vector<std::string> labels;
};

struct IssueStateChangedEvent {
  std::string repo_full_name;
  int number = 0;
  EntityType entity_type = EntityType::Issue;
  IssueState new_state = IssueState::Open;
  std::optional<std::string> state_reason;
  std::string actor;
  bool merged = false;
  std::string actor_url;
  std::string merge_commit_sha;
  std::string base_branch_label;
};

struct IssueLabelsChangedEvent {
  std::string repo_full_name;
  int number = 0;
  EntityType entity_type = EntityType::Issue;
  std::vector<std::string> labels;
};

struct IssueDeletedEvent {
  std::string repo_full_name;
  int number = 0;
  EntityType entity_type = EntityType::Issue;
  std::string actor;
};

struct CommentCreatedEvent {
  std::string repo_full_name;
  int number = 0;
  EntityType entity_type = EntityType::Issue;
  int64_t comment_id = 0;
  std::string body;
  std::string author;
  std::string author_avatar_url;
  std::string html_url;
};

struct CommentEditedEvent {
  std::string repo_full_name;
  int number = 0;
  int64_t comment_id = 0;
  std::string body;
  std::string author;
};

struct CommentDeletedEvent {
  std::string repo_full_name;
  int number = 0;
  int64_t comment_id = 0;
};

struct PullRequestSynchronizedEvent {
  std::string repo_full_name;
  int number = 0;
  std::string before_sha;
  std::string after_sha;
  std::string head_label;
  std::string head_owner;
  std::string actor;
  std::string actor_url;
};

struct InstallationEvent {
  int64_t installation_id = 0;
  std::string action;
  std::vector<std::string> repositories_added;
  std::vector<std::string> repositories_removed;
};

using SyncEvent = std::variant<
    IssueOpenedEvent,
    IssueEditedEvent,
    IssueStateChangedEvent,
    IssueLabelsChangedEvent,
    IssueDeletedEvent,
    PullRequestSynchronizedEvent,
    CommentCreatedEvent,
    CommentEditedEvent,
    CommentDeletedEvent,
    InstallationEvent>;

}  // namespace syncbot

#endif  // SYNCBOT_MODELS_SYNCED_TYPES_HPP
