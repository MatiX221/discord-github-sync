#ifndef SYNCBOT_STORAGE_I_SYNC_DATABASE_HPP
#define SYNCBOT_STORAGE_I_SYNC_DATABASE_HPP

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "models/ChannelRoute.hpp"
#include "models/OutboxJob.hpp"
#include "models/RepoBinding.hpp"
#include "models/RolePermission.hpp"
#include "models/SyncedTypes.hpp"

namespace syncbot {

class ISyncDatabase {
public:
  virtual ~ISyncDatabase() = default;

  virtual void initialize() = 0;
  virtual void shutdown() = 0;

  // Overloaded domain inserts (upserts where appropriate)
  virtual void insert(const RepoBinding& binding) = 0;
  virtual void insert(const ChannelRoute& route) = 0;
  virtual void insert(const SyncedThread& thread) = 0;
  virtual void insert(const SyncedMessage& message) = 0;
  virtual void insert(const ForumWebhook& webhook) = 0;
  virtual int64_t insert(const OutboxJob& job) = 0;

  // Domain updates
  virtual void update(const SyncedThread& thread) = 0;
  virtual void update(const SyncedMessage& message) = 0;
  virtual void update_job_retry(int64_t job_id, int attempts, int64_t next_run_at,
                                const std::string& last_error) = 0;

  // GitHub App installation tracking
  virtual void upsert_repo_installation(const std::string& repo_full_name,
                                        int64_t installation_id) = 0;
  virtual void remove_repo_installation(const std::string& repo_full_name) = 0;
  virtual std::optional<int64_t> find_installation_id(const std::string& repo_full_name) = 0;

  // Typed queries
  virtual std::optional<RepoBinding> find_binding(uint64_t guild_id,
                                                  const std::string& repo_full_name) = 0;
  virtual std::vector<RepoBinding> find_bindings_by_guild(uint64_t guild_id) = 0;
  virtual std::vector<RepoBinding> find_bindings_by_repo(const std::string& repo_full_name) = 0;
  virtual std::vector<std::string> list_bound_repos() = 0;
  virtual std::vector<uint64_t> list_bound_guilds() = 0;

  virtual std::vector<ChannelRoute> find_active_routes(const std::string& repo_full_name,
                                                       EntityType type) = 0;
  virtual std::vector<ChannelRoute> find_routes_by_forum(uint64_t forum_channel_id) = 0;
  virtual std::vector<ChannelRoute> find_routes_by_guild(uint64_t guild_id) = 0;

  virtual std::optional<SyncedThread> find_thread_by_id(uint64_t thread_id) = 0;
  virtual std::optional<SyncedThread> find_thread_by_issue(const std::string& repo_full_name,
                                                           int number,
                                                           uint64_t forum_channel_id) = 0;
  virtual std::vector<SyncedThread> find_threads_by_issue(const std::string& repo_full_name,
                                                          int number) = 0;
  virtual std::vector<SyncedThread> find_threads_by_forum(uint64_t forum_channel_id) = 0;
  virtual std::vector<SyncedThread> find_threads_by_guild(uint64_t guild_id, size_t limit = 50) = 0;
  virtual std::vector<SyncedThread> find_open_threads(size_t limit = 200) = 0;
  virtual void update_thread_last_message(uint64_t thread_id, uint64_t message_id) = 0;

  virtual std::optional<SyncedMessage> find_message_by_discord_id(uint64_t discord_msg_id) = 0;
  virtual std::optional<SyncedMessage> find_message_by_github_id(uint64_t thread_id,
                                                                 int64_t github_comment_id) = 0;
  virtual std::vector<SyncedMessage> find_messages_by_github_id(int64_t github_comment_id) = 0;
  virtual std::optional<SyncedMessage> find_starter_message(uint64_t thread_id) = 0;

  virtual std::optional<ForumWebhook> find_forum_webhook(uint64_t forum_channel_id) = 0;
  virtual void delete_forum_webhook(uint64_t forum_channel_id) = 0;

  // Tag mappings & OAuth verification state
  virtual std::optional<uint64_t> find_discord_tag(uint64_t forum_channel_id,
                                                   const std::string& github_label) = 0;
  virtual std::optional<std::string> find_github_label(uint64_t forum_channel_id,
                                                       uint64_t discord_tag_id) = 0;
  virtual void upsert_tag_mapping(uint64_t forum_channel_id, const std::string& github_label,
                                  uint64_t discord_tag_id) = 0;

  virtual void save_pending_verification(const PendingVerification& pending) = 0;
  virtual std::optional<PendingVerification> consume_pending_verification(
      const std::string& nonce, int64_t now_epoch_sec) = 0;

  virtual void upsert_linked_user(const LinkedGitHubUser& user) = 0;
  virtual std::optional<LinkedGitHubUser> find_linked_user(uint64_t discord_user_id) = 0;
  virtual void delete_linked_user(uint64_t discord_user_id) = 0;

  // Guild role permissions (/ranks)
  virtual void upsert_role_permission(const RolePermissionRule& rule) = 0;
  virtual void delete_role_permission(uint64_t guild_id, uint64_t role_id,
                                      const std::string& repo_full_name) = 0;
  virtual std::vector<RolePermissionRule> find_role_permissions_by_guild(uint64_t guild_id) = 0;

  // Incremental recovery checkpoints
  virtual int64_t get_repo_sync_checkpoint(const std::string& repo_full_name) = 0;
  virtual void upsert_repo_sync_checkpoint(const std::string& repo_full_name,
                                           int64_t epoch_sec) = 0;

  // Deletions & atomic queue operations
  virtual void delete_thread(uint64_t thread_id) = 0;
  virtual void delete_message(uint64_t discord_msg_id) = 0;
  virtual void delete_route(uint64_t guild_id, const std::string& repo_full_name,
                            std::optional<EntityType> type) = 0;
  virtual void delete_binding_if_unused(uint64_t guild_id, const std::string& repo_full_name) = 0;

  virtual std::optional<OutboxJob> claim_next_ready_job(int64_t now_epoch_sec,
                                                        int max_attempts) = 0;
  virtual void complete_job(int64_t job_id) = 0;
  virtual size_t pending_job_count(
      std::optional<uint64_t> guild_id = std::nullopt,
      const std::optional<std::string>& repo_full_name = std::nullopt) = 0;
  virtual size_t failed_job_count(
      int max_attempts, std::optional<uint64_t> guild_id = std::nullopt,
      const std::optional<std::string>& repo_full_name = std::nullopt) = 0;
  virtual std::vector<OutboxJob> find_failed_jobs(
      int max_attempts, size_t limit = 5, std::optional<uint64_t> guild_id = std::nullopt,
      const std::optional<std::string>& repo_full_name = std::nullopt) = 0;
  virtual std::vector<OutboxJob> find_jobs_without_metadata(size_t limit = 200) = 0;
  virtual void update_job_metadata(int64_t job_id, uint64_t guild_id,
                                   const std::string& repo_full_name) = 0;
  virtual bool retry_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) = 0;
  virtual size_t retry_failed_jobs(
      uint64_t guild_id, int max_attempts,
      const std::optional<std::string>& repo_full_name = std::nullopt) = 0;
  virtual bool delete_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) = 0;
  virtual size_t delete_failed_jobs(
      uint64_t guild_id, int max_attempts,
      const std::optional<std::string>& repo_full_name = std::nullopt) = 0;
};

}  // namespace syncbot

#endif  // SYNCBOT_STORAGE_I_SYNC_DATABASE_HPP
