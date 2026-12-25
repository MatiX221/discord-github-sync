#ifndef SYNCBOT_SYNC_SYNC_COORDINATOR_HPP
#define SYNCBOT_SYNC_SYNC_COORDINATOR_HPP

#include <dpp/dpp.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "adapters/DiscordAdapter.hpp"
#include "adapters/GitHubClient.hpp"
#include "auth/HybridAuthProvider.hpp"
#include "config/AppConfig.hpp"
#include "models/OutboxJob.hpp"
#include "models/RolePermission.hpp"
#include "models/SyncedTypes.hpp"
#include "storage/ISyncDatabase.hpp"
#include "sync/OutboxWorker.hpp"
#include "sync/TagSyncMapper.hpp"

namespace syncbot {

class SyncCoordinator {
public:
  struct ManualPostRepoMatch {
    enum class Status { Matched, MissingPrefix, AmbiguousPrefix };
    Status status = Status::MissingPrefix;
    std::string repo_full_name;
    std::string clean_title;
    std::string matched_token;
    std::vector<std::string> matching_repos;
  };

  SyncCoordinator(const AppConfig& config, ISyncDatabase& db, HybridAuthProvider& auth_provider,
                  GitHubClient& github_client, DiscordAdapter& discord_adapter,
                  TagSyncMapper& tag_mapper, OutboxWorker& outbox_worker);
  ~SyncCoordinator();

  static std::string format_thread_title_parts(const std::string& repo_full_name, EntityType type,
                                               int number, const std::string& raw_title,
                                               bool shared_forum, bool multi_repo_forum);
  static std::string strip_thread_title_prefixes(const std::string& thread_title, int number,
                                                 const std::string& repo_full_name = {});
  static ManualPostRepoMatch resolve_manual_post_repo_target(
      const std::string& raw_title, const std::vector<std::string>& candidate_repos);

  void wire_discord_events();
  void start_recovery();
  void stop_recovery();
  void handle_sync_event(SyncEvent event);
  std::pair<bool, std::string> handle_oauth_callback(const std::string& code,
                                                     const std::string& state);
  JobExecutionResult execute_outbox_job(const OutboxJob& job);

private:
  struct PendingThreadCreate {
    uint64_t guild_id = 0;
    uint64_t forum_channel_id = 0;
    uint64_t creator_discord_id = 0;
    std::string repo_full_name;
    std::string title;
    std::vector<uint64_t> applied_tags;
  };

  struct ReconcileRouteRequest {
    uint64_t guild_id = 0;
    std::string repo_full_name;
    EntityType entity_type = EntityType::Issue;
    uint64_t forum_channel_id = 0;
  };

  void on_ready(const dpp::ready_t& event);
  void on_slash_command(const dpp::slashcommand_t& event);
  void on_autocomplete(const dpp::autocomplete_t& event);
  void on_discord_thread_create(const DiscordThreadEvent& event);
  void on_discord_thread_update(const DiscordThreadEvent& event);
  void on_discord_thread_delete(const DiscordThreadDeleteEvent& event);
  void on_discord_message_create(const DiscordMessageEvent& event);
  void on_discord_message_update(const DiscordMessageEvent& event);
  void on_discord_message_delete(const DiscordMessageDeleteEvent& event);

  void handle_bind_command(const dpp::slashcommand_t& event);
  void handle_unbind_command(const dpp::slashcommand_t& event);
  void handle_link_command(const dpp::slashcommand_t& event);
  void handle_create_command(const dpp::slashcommand_t& event);
  void handle_mark_command(const dpp::slashcommand_t& event);
  void handle_close_or_reopen_command(const dpp::slashcommand_t& event, bool closing);
  void handle_status_command(const dpp::slashcommand_t& event);
  void handle_outbox_command(const dpp::slashcommand_t& event);
  void handle_import_command(const dpp::slashcommand_t& event);
  void handle_ranks_command(const dpp::slashcommand_t& event);
  void handle_help_command(const dpp::slashcommand_t& event);

  void handle_issue_opened(const IssueOpenedEvent& ev);
  void handle_issue_edited(const IssueEditedEvent& ev);
  void handle_issue_state_changed(const IssueStateChangedEvent& ev);
  void handle_issue_labels_changed(const IssueLabelsChangedEvent& ev);
  void handle_issue_deleted(const IssueDeletedEvent& ev);
  void handle_pull_request_synchronized(const PullRequestSynchronizedEvent& ev);
  void handle_comment_created(const CommentCreatedEvent& ev);
  void handle_comment_edited(const CommentEditedEvent& ev);
  void handle_comment_deleted(const CommentDeletedEvent& ev);
  void handle_installation(const InstallationEvent& ev);

  JobExecutionResult run_create_issue(const OutboxJob& job);
  JobExecutionResult run_create_comment(const OutboxJob& job);
  JobExecutionResult run_edit_issue_or_starter(const OutboxJob& job);
  JobExecutionResult run_edit_comment(const OutboxJob& job);
  JobExecutionResult run_delete_comment(const OutboxJob& job);
  JobExecutionResult run_set_issue_state(const OutboxJob& job);
  JobExecutionResult run_sync_labels(const OutboxJob& job);
  JobExecutionResult run_create_thread(const OutboxJob& job);
  JobExecutionResult run_post_discord_message(const OutboxJob& job);
  JobExecutionResult run_edit_discord_message(const OutboxJob& job);
  JobExecutionResult run_delete_discord_message(const OutboxJob& job);
  JobExecutionResult run_update_discord_thread(const OutboxJob& job);
  JobExecutionResult run_delete_discord_thread(const OutboxJob& job);

  std::optional<std::string> resolve_guild_repo(const dpp::slashcommand_t& event,
                                                const std::optional<std::string>& repo_opt,
                                                std::string* error_out);
  std::optional<SyncedThread> resolve_thread_target(uint64_t guild_id,
                                                    const std::optional<std::string>& target_opt,
                                                    const std::optional<std::string>& repo_opt,
                                                    std::optional<uint64_t> fallback_channel_id,
                                                    std::string* error_out);

  std::pair<std::optional<AuthMode>, std::optional<int64_t>> resolve_repo_auth(
      uint64_t guild_id, const std::string& repo_full_name);
  std::optional<std::string> resolve_linked_user_token(uint64_t discord_user_id,
                                                       bool force_refresh = false);

  bool is_slash_guild_admin(const dpp::slashcommand_t& event) const;
  bool member_has_bot_perm(const dpp::slashcommand_t& event, BotPerm perm,
                           const std::string& repo_full_name = {}) const;
  bool member_has_bot_perm_message(uint64_t guild_id, uint64_t user_id, bool has_hinted_roles,
                                   const std::vector<uint64_t>& hinted_roles, BotPerm perm,
                                   const std::string& repo_full_name = {}) const;
  bool has_thread_control_permission(const dpp::slashcommand_t& event,
                                     const SyncedThread& th) const;

  std::string format_thread_title(uint64_t guild_id, const std::string& repo_full_name,
                                  EntityType type, int number, const std::string& raw_title);
  DiscordToGitHubContext build_discord_md_context(const DiscordMessageEvent& event) const;
  std::string translate_discord_message_with_reply(const DiscordMessageEvent& event);

  void enqueue_github_to_discord_issue(const IssueOpenedEvent& ev, const ChannelRoute& route);
  void enqueue_starter_body_edit(const SyncedThread& th, const std::string& repo_full_name,
                                 std::string_view raw_body, const std::string& order_key);
  bool enqueue_github_comment_to_route(const CommentCreatedEvent& ev, const ChannelRoute& route);
  std::vector<uint64_t> compute_lifecycle_tags(uint64_t forum_channel_id,
                                               const std::vector<uint64_t>& existing_tag_ids,
                                               bool strip_workflow,
                                               const std::optional<std::string>& add_lifecycle_tag,
                                               const std::vector<std::string>& extra_labels = {});
  bool is_route_active(uint64_t guild_id, const std::string& repo_full_name, EntityType type,
                       uint64_t forum_channel_id) const;
  bool is_thread_route_active(const SyncedThread& th) const;
  void reconcile_forum_thread_titles(uint64_t forum_channel_id);
  std::vector<ChannelRoute> save_bound_routes(uint64_t guild_id, const std::string& repo_full_name,
                                              std::optional<uint64_t> issues_ch,
                                              std::optional<uint64_t> prs_ch);
  void post_github_state_notice(const SyncedThread& th, const IssueStateChangedEvent& ev,
                                const std::optional<int>& canonical_issue_num, bool is_duplicate,
                                bool merged_pr,
                                const std::optional<std::vector<uint64_t>>& updated_tags);
  void process_pending_reconciles();
  void reconcile_route_from_github(const ReconcileRouteRequest& req);
  void trigger_recovery();
  void recovery_loop();
  void recover_github_deltas();
  void recover_discord_deltas();
  void recover_missed_thread_messages(const SyncedThread& th, uint64_t after_message_id);

  void suppress_unarchive_sync(uint64_t thread_id, int seconds = 10);
  bool is_unarchive_sync_suppressed(uint64_t thread_id);
  void clear_unarchive_sync_suppression(uint64_t thread_id);

  void resolve_outbox_job_metadata(const OutboxJob& job, uint64_t& guild_id,
                                   std::string& repo_full_name) const;
  void backfill_outbox_job_metadata();

  const AppConfig& config_;
  ISyncDatabase& db_;
  HybridAuthProvider& auth_provider_;
  GitHubClient& github_client_;
  DiscordAdapter& discord_adapter_;
  TagSyncMapper& tag_mapper_;
  OutboxWorker& outbox_worker_;

  std::mutex pending_mtx_;
  std::condition_variable inflight_cv_;
  std::unordered_map<std::string, int> inflight_repo_creates_;
  std::unordered_map<std::string, int> inflight_repo_comments_;
  std::unordered_map<uint64_t, PendingThreadCreate> pending_thread_creates_;
  std::unordered_set<uint64_t> creating_threads_;
  std::unordered_map<uint64_t, std::chrono::steady_clock::time_point>
      suppress_unarchive_sync_until_;

  std::mutex recovery_mtx_;
  std::condition_variable recovery_cv_;
  std::thread recovery_thread_;
  bool recovery_stop_ = false;
  bool recovery_requested_ = false;
  std::vector<ReconcileRouteRequest> pending_reconciles_;
  std::atomic<bool> ready_seen_{false};
  std::unordered_set<std::string> recently_queued_gh_issues_;
  std::unordered_set<std::string> recently_queued_gh_comments_;
};

}  // namespace syncbot

#endif  // SYNCBOT_SYNC_SYNC_COORDINATOR_HPP
