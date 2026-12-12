#ifndef SYNCBOT_ADAPTERS_DISCORD_ADAPTER_HPP
#define SYNCBOT_ADAPTERS_DISCORD_ADAPTER_HPP

#include <dpp/dpp.h>

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "models/SyncedTypes.hpp"
#include "storage/ISyncDatabase.hpp"
#include "sync/MarkdownTranslator.hpp"
#include "sync/TagSyncMapper.hpp"

namespace syncbot {

struct DiscordThreadEvent {
  uint64_t thread_id = 0;
  uint64_t guild_id = 0;
  uint64_t forum_channel_id = 0;
  uint64_t owner_id = 0;
  std::string name;
  bool archived = false;
  bool locked = false;
  std::vector<uint64_t> applied_tags;
};

struct DiscordThreadDeleteEvent {
  uint64_t thread_id = 0;
  uint64_t guild_id = 0;
  uint64_t forum_channel_id = 0;
};

struct DiscordMessageEvent {
  uint64_t message_id = 0;
  uint64_t channel_id = 0;
  uint64_t parent_id = 0;
  uint64_t guild_id = 0;
  uint64_t author_id = 0;
  std::string author_username;
  std::string author_avatar_url;
  bool is_bot = false;
  std::optional<uint64_t> webhook_id;
  std::optional<uint64_t> reply_to_message_id;
  std::optional<uint64_t> reply_to_channel_id;
  std::string content;
  std::vector<DiscordAttachmentRef> attachments;
  std::vector<uint64_t> author_roles;
  bool author_has_roles = false;
};

struct DiscordMemberContext {
  bool is_guild_admin = false;
  std::vector<uint64_t> role_ids;
};

struct DiscordMessageDeleteEvent {
  uint64_t message_id = 0;
  uint64_t channel_id = 0;
};

struct DiscordThreadCreateResult {
  bool ok = false;
  bool retryable = false;
  std::optional<int64_t> retry_after_seconds;
  uint64_t thread_id = 0;
  uint64_t starter_message_id = 0;
  std::string error_message;
};

struct DiscordMessageResult {
  bool ok = false;
  bool retryable = false;
  bool webhook_missing = false;
  bool thread_archived = false;
  std::optional<int64_t> retry_after_seconds;
  uint64_t message_id = 0;
  std::string error_message;
};

struct DiscordSimpleResult {
  bool ok = false;
  bool retryable = false;
  bool webhook_missing = false;
  bool thread_archived = false;
  std::optional<int64_t> retry_after_seconds;
  std::string error_message;
};

struct DiscordThreadFetchResult {
  bool ok = false;
  bool not_found = false;
  DiscordThreadEvent thread;
};

struct DiscordEventCallbacks {
  std::function<void(const dpp::ready_t&)> on_ready;
  std::function<void(const dpp::slashcommand_t&)> on_slash_command;
  std::function<void(const dpp::autocomplete_t&)> on_autocomplete;
  std::function<void(const DiscordThreadEvent&)> on_thread_create;
  std::function<void(const DiscordThreadEvent&)> on_thread_update;
  std::function<void(const DiscordThreadDeleteEvent&)> on_thread_delete;
  std::function<void(const DiscordMessageEvent&)> on_message_create;
  std::function<void(const DiscordMessageEvent&)> on_message_update;
  std::function<void(const DiscordMessageDeleteEvent&)> on_message_delete;
};

class DiscordAdapter {
public:
  explicit DiscordAdapter(dpp::cluster& cluster);

  void attach_callbacks(DiscordEventCallbacks callbacks);
  void register_global_commands(const std::vector<dpp::slashcommand>& commands);
  void reply_autocomplete(const dpp::autocomplete_t& event,
                          const std::vector<dpp::command_option_choice>& choices);

  DiscordThreadCreateResult create_forum_thread(
      uint64_t forum_channel_id,
      const std::string& title,
      const std::string& initial_body,
      const std::vector<uint64_t>& applied_tags);

  DiscordSimpleResult edit_thread(uint64_t thread_id,
                                  uint64_t guild_id,
                                  const std::optional<std::string>& name,
                                  std::optional<bool> archived,
                                  std::optional<bool> locked,
                                  const std::optional<std::vector<uint64_t>>& applied_tags);
  DiscordSimpleResult delete_thread(uint64_t thread_id);

  DiscordMessageResult post_message(uint64_t thread_id, const std::string& content);
  DiscordSimpleResult edit_message(uint64_t thread_id,
                                   uint64_t message_id,
                                   const std::string& content);
  DiscordSimpleResult delete_message(uint64_t thread_id, uint64_t message_id);

  // Forum channel webhook support (author-attributed GitHub -> Discord messages)
  std::optional<ForumWebhook> get_or_create_forum_webhook(uint64_t forum_channel_id,
                                                          ISyncDatabase& db);

  DiscordMessageResult execute_webhook_in_thread(const ForumWebhook& webhook,
                                                 uint64_t thread_id,
                                                 const std::string& content,
                                                 const std::string& username,
                                                 const std::string& avatar_url,
                                                 const std::string& embed_image_url = "");

  DiscordSimpleResult edit_webhook_message_in_thread(const ForumWebhook& webhook,
                                                     uint64_t thread_id,
                                                     uint64_t message_id,
                                                     const std::string& content,
                                                     const std::string& embed_image_url = "");

  DiscordSimpleResult delete_webhook_message_in_thread(const ForumWebhook& webhook,
                                                       uint64_t thread_id,
                                                       uint64_t message_id);

  std::vector<ForumTagInfo> get_forum_tags(uint64_t forum_channel_id);
  std::optional<uint64_t> create_forum_tag(uint64_t forum_channel_id, const std::string& name);

  DiscordThreadFetchResult get_thread(uint64_t thread_id);
  std::optional<DiscordMessageEvent> get_message(uint64_t channel_id, uint64_t message_id);
  std::optional<std::vector<DiscordMessageEvent>> get_messages_after(uint64_t channel_id,
                                                                     uint64_t after_message_id,
                                                                     uint64_t limit = 100);
  std::optional<std::vector<DiscordThreadEvent>> get_active_threads(uint64_t guild_id);

  std::optional<std::string> resolve_username(uint64_t user_id) const;
  std::optional<std::string> resolve_channel_name(uint64_t channel_id) const;
  std::optional<std::string> resolve_role_name(uint64_t role_id) const;
  DiscordMemberContext get_member_context(
      uint64_t guild_id,
      uint64_t user_id,
      bool has_hinted_roles = false,
      const std::vector<uint64_t>& hinted_roles = {});

  dpp::cluster& cluster() noexcept { return cluster_; }

private:
  dpp::cluster& cluster_;
  DiscordEventCallbacks callbacks_;
};

}  // namespace syncbot

#endif  // SYNCBOT_ADAPTERS_DISCORD_ADAPTER_HPP
