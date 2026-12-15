#ifndef SYNCBOT_STORAGE_MYSQL_SYNC_DATABASE_HPP
#define SYNCBOT_STORAGE_MYSQL_SYNC_DATABASE_HPP

#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "storage/ISyncDatabase.hpp"

namespace syncbot {

struct MySqlConnectionConfig {
  std::string host = "127.0.0.1";
  uint16_t port = 3306;
  std::string user;
  std::string password;
  std::string database;
  std::string ssl_mode;
  std::string ssl_ca;
  unsigned int connect_timeout_sec = 10;
};

MySqlConnectionConfig parse_mysql_uri(const std::string& uri);

class MySqlSyncDatabase final : public ISyncDatabase {
public:
  explicit MySqlSyncDatabase(std::string uri);
  ~MySqlSyncDatabase() override;

  MySqlSyncDatabase(const MySqlSyncDatabase&) = delete;
  MySqlSyncDatabase& operator=(const MySqlSyncDatabase&) = delete;

  void initialize() override;
  void shutdown() override;

  void insert(const RepoBinding& binding) override;
  void insert(const ChannelRoute& route) override;
  void insert(const SyncedThread& thread) override;
  void insert(const SyncedMessage& message) override;
  void insert(const ForumWebhook& webhook) override;
  int64_t insert(const OutboxJob& job) override;

  void update(const SyncedThread& thread) override;
  void update(const SyncedMessage& message) override;
  void update_job_retry(int64_t job_id, int attempts, int64_t next_run_at,
                        const std::string& last_error) override;

  void upsert_repo_installation(const std::string& repo_full_name,
                                int64_t installation_id) override;
  void remove_repo_installation(const std::string& repo_full_name) override;
  std::optional<int64_t> find_installation_id(const std::string& repo_full_name) override;

  std::optional<RepoBinding> find_binding(uint64_t guild_id,
                                          const std::string& repo_full_name) override;
  std::vector<RepoBinding> find_bindings_by_guild(uint64_t guild_id) override;
  std::vector<RepoBinding> find_bindings_by_repo(const std::string& repo_full_name) override;
  std::vector<std::string> list_bound_repos() override;
  std::vector<uint64_t> list_bound_guilds() override;

  std::vector<ChannelRoute> find_active_routes(const std::string& repo_full_name,
                                               EntityType type) override;
  std::vector<ChannelRoute> find_routes_by_forum(uint64_t forum_channel_id) override;
  std::vector<ChannelRoute> find_routes_by_guild(uint64_t guild_id) override;

  std::optional<SyncedThread> find_thread_by_id(uint64_t thread_id) override;
  std::optional<SyncedThread> find_thread_by_issue(const std::string& repo_full_name, int number,
                                                   uint64_t forum_channel_id) override;
  std::vector<SyncedThread> find_threads_by_issue(const std::string& repo_full_name,
                                                  int number) override;
  std::vector<SyncedThread> find_threads_by_forum(uint64_t forum_channel_id) override;
  std::vector<SyncedThread> find_threads_by_guild(uint64_t guild_id, size_t limit = 50) override;
  std::vector<SyncedThread> find_open_threads(size_t limit = 200) override;
  void update_thread_last_message(uint64_t thread_id, uint64_t message_id) override;

  std::optional<SyncedMessage> find_message_by_discord_id(uint64_t discord_msg_id) override;
  std::optional<SyncedMessage> find_message_by_github_id(uint64_t thread_id,
                                                         int64_t github_comment_id) override;
  std::vector<SyncedMessage> find_messages_by_github_id(int64_t github_comment_id) override;
  std::optional<SyncedMessage> find_starter_message(uint64_t thread_id) override;

  std::optional<ForumWebhook> find_forum_webhook(uint64_t forum_channel_id) override;
  void delete_forum_webhook(uint64_t forum_channel_id) override;

  std::optional<uint64_t> find_discord_tag(uint64_t forum_channel_id,
                                           const std::string& github_label) override;
  std::optional<std::string> find_github_label(uint64_t forum_channel_id,
                                               uint64_t discord_tag_id) override;
  void upsert_tag_mapping(uint64_t forum_channel_id, const std::string& github_label,
                          uint64_t discord_tag_id) override;

  void save_pending_verification(const PendingVerification& pending) override;
  std::optional<PendingVerification> consume_pending_verification(const std::string& nonce,
                                                                  int64_t now_epoch_sec) override;

  void upsert_linked_user(const LinkedGitHubUser& user) override;
  std::optional<LinkedGitHubUser> find_linked_user(uint64_t discord_user_id) override;
  void delete_linked_user(uint64_t discord_user_id) override;

  void upsert_role_permission(const RolePermissionRule& rule) override;
  void delete_role_permission(uint64_t guild_id, uint64_t role_id,
                              const std::string& repo_full_name) override;
  std::vector<RolePermissionRule> find_role_permissions_by_guild(uint64_t guild_id) override;

  int64_t get_repo_sync_checkpoint(const std::string& repo_full_name) override;
  void upsert_repo_sync_checkpoint(const std::string& repo_full_name, int64_t epoch_sec) override;

  void delete_thread(uint64_t thread_id) override;
  void delete_message(uint64_t discord_msg_id) override;
  void delete_route(uint64_t guild_id, const std::string& repo_full_name,
                    std::optional<EntityType> type) override;
  void delete_binding_if_unused(uint64_t guild_id, const std::string& repo_full_name) override;

  std::optional<OutboxJob> claim_next_ready_job(int64_t now_epoch_sec, int max_attempts) override;
  void complete_job(int64_t job_id) override;
  size_t pending_job_count(
      std::optional<uint64_t> guild_id = std::nullopt,
      const std::optional<std::string>& repo_full_name = std::nullopt) override;
  size_t failed_job_count(int max_attempts, std::optional<uint64_t> guild_id = std::nullopt,
                          const std::optional<std::string>& repo_full_name = std::nullopt) override;
  std::vector<OutboxJob> find_failed_jobs(
      int max_attempts, size_t limit = 5, std::optional<uint64_t> guild_id = std::nullopt,
      const std::optional<std::string>& repo_full_name = std::nullopt) override;
  std::vector<OutboxJob> find_jobs_without_metadata(size_t limit = 200) override;
  void update_job_metadata(int64_t job_id, uint64_t guild_id,
                           const std::string& repo_full_name) override;
  bool retry_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) override;
  size_t retry_failed_jobs(
      uint64_t guild_id, int max_attempts,
      const std::optional<std::string>& repo_full_name = std::nullopt) override;
  bool delete_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) override;
  size_t delete_failed_jobs(
      uint64_t guild_id, int max_attempts,
      const std::optional<std::string>& repo_full_name = std::nullopt) override;

private:
  struct Impl;

  void connect_locked();
  void ensure_connected();
  void exec_sql(const char* sql);
  void ensure_column_exists(const char* table_name, const char* column_name, const char* alter_sql);

  MySqlConnectionConfig config_;
  std::unique_ptr<Impl> impl_;
  std::mutex mtx_;
};

}  // namespace syncbot

#endif  // SYNCBOT_STORAGE_MYSQL_SYNC_DATABASE_HPP
