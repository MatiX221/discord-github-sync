#include <sqlite3.h>

#include <cassert>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "models/ChannelRoute.hpp"
#include "models/OutboxJob.hpp"
#include "models/RepoBinding.hpp"
#include "models/RolePermission.hpp"
#include "models/SyncedTypes.hpp"
#include "storage/SqliteSyncDatabase.hpp"

namespace fs = std::filesystem;

namespace {

void exec_raw_sqlite(const std::string& path, const char* sql) {
  sqlite3* raw = nullptr;
  assert(sqlite3_open(path.c_str(), &raw) == SQLITE_OK);
  char* err = nullptr;
  const int rc = sqlite3_exec(raw, sql, nullptr, nullptr, &err);
  if (rc != SQLITE_OK) {
    std::cerr << "Raw SQLite failed: " << (err ? err : "unknown") << "\n";
    sqlite3_free(err);
    assert(false);
  }
  sqlite3_close(raw);
}

void test_legacy_migration_and_recovery_fields() {
  const fs::path temp_dir = fs::temp_directory_path() / "syncbot_sqlite_unit_test";
  fs::create_directories(temp_dir);
  const fs::path db_path = temp_dir / "legacy_sync.db";
  fs::remove(db_path);
  fs::remove(fs::path(db_path.string() + "-wal"));
  fs::remove(fs::path(db_path.string() + "-shm"));

  exec_raw_sqlite(db_path.string(), R"sql(
    CREATE TABLE repo_bindings (
      guild_id INTEGER NOT NULL,
      repo_full_name TEXT NOT NULL,
      auth_mode TEXT NOT NULL,
      installation_id INTEGER,
      verified_by_discord_user INTEGER NOT NULL DEFAULT 0,
      created_at INTEGER NOT NULL,
      updated_at INTEGER NOT NULL,
      PRIMARY KEY (guild_id, repo_full_name)
    );
    CREATE TABLE channel_routes (
      guild_id INTEGER NOT NULL,
      repo_full_name TEXT NOT NULL,
      entity_type TEXT NOT NULL,
      forum_channel_id INTEGER NOT NULL,
      enabled INTEGER NOT NULL DEFAULT 1,
      PRIMARY KEY (guild_id, repo_full_name, entity_type)
    );
    CREATE TABLE synced_threads (
      thread_id INTEGER PRIMARY KEY,
      guild_id INTEGER NOT NULL,
      forum_channel_id INTEGER NOT NULL,
      repo_full_name TEXT NOT NULL,
      number INTEGER NOT NULL,
      entity_type TEXT NOT NULL,
      state TEXT NOT NULL DEFAULT 'open',
      title TEXT NOT NULL DEFAULT '',
      applied_tags_json TEXT NOT NULL DEFAULT '[]',
      creator_discord_id INTEGER NOT NULL DEFAULT 0
    );
    CREATE TABLE synced_messages (
      discord_message_id INTEGER PRIMARY KEY,
      thread_id INTEGER NOT NULL,
      github_comment_id INTEGER,
      webhook_id INTEGER,
      is_starter INTEGER NOT NULL DEFAULT 0,
      content_hash TEXT NOT NULL,
      author_discord_id INTEGER NOT NULL DEFAULT 0,
      posted_via_user_oauth INTEGER NOT NULL DEFAULT 0,
      author_username TEXT NOT NULL DEFAULT '',
      author_avatar_url TEXT NOT NULL DEFAULT ''
    );
    INSERT INTO synced_threads
      (thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title)
    VALUES (1001, 10, 20, 'owner/legacy', 7, 'issue', 'open', '[#7] Legacy open');
  )sql");

  syncbot::SqliteSyncDatabase db(db_path.string());
  db.initialize();

  auto legacy = db.find_thread_by_id(1001);
  assert(legacy.has_value());
  assert(legacy->last_discord_message_id == 0);
  assert(legacy->head_sha.empty());
  assert(legacy->repo_full_name == "owner/legacy");

  assert(db.get_repo_sync_checkpoint("owner/repo") == 0);
  db.upsert_repo_sync_checkpoint("owner/repo", 1000);
  assert(db.get_repo_sync_checkpoint("owner/repo") == 1000);
  db.upsert_repo_sync_checkpoint("owner/repo", 900);
  assert(db.get_repo_sync_checkpoint("owner/repo") == 1000);
  db.upsert_repo_sync_checkpoint("owner/repo", 1500);
  assert(db.get_repo_sync_checkpoint("owner/repo") == 1500);

  db.shutdown();
  fs::remove_all(temp_dir);
}

void test_threads_messages_routes_and_verifications() {
  syncbot::SqliteSyncDatabase db(":memory:");
  db.initialize();

  syncbot::RepoBinding binding;
  binding.guild_id = 10;
  binding.repo_full_name = "MatiX221/discord-github-sync";
  binding.auth_mode = syncbot::AuthMode::GitHubApp;
  binding.installation_id = 42;
  binding.verified_by_discord_user = 777;
  db.insert(binding);

  syncbot::ChannelRoute route;
  route.guild_id = 10;
  route.repo_full_name = "MatiX221/discord-github-sync";
  route.entity_type = syncbot::EntityType::PullRequest;
  route.forum_channel_id = 200;
  route.enabled = true;
  db.insert(route);

  syncbot::ChannelRoute issue_route = route;
  issue_route.entity_type = syncbot::EntityType::Issue;
  db.insert(issue_route);

  assert(db.list_bound_repos() == std::vector<std::string>{"MatiX221/discord-github-sync"});
  assert(db.list_bound_guilds() == std::vector<uint64_t>{10});

  // Deleting PR route keeps Issue route and RepoBinding active.
  db.delete_route(10, "MatiX221/discord-github-sync", syncbot::EntityType::PullRequest);
  db.delete_binding_if_unused(10, "MatiX221/discord-github-sync");
  assert(db.find_binding(10, "MatiX221/discord-github-sync").has_value());
  assert(db.find_active_routes("MatiX221/discord-github-sync", syncbot::EntityType::PullRequest)
             .empty());
  assert(db.find_active_routes("MatiX221/discord-github-sync", syncbot::EntityType::Issue).size() ==
         1);
  db.insert(route);

  syncbot::SyncedThread th;
  th.thread_id = 5001;
  th.guild_id = 10;
  th.forum_channel_id = 200;
  th.repo_full_name = "MatiX221/discord-github-sync";
  th.number = 99;
  th.entity_type = syncbot::EntityType::PullRequest;
  th.state = syncbot::IssueState::Open;
  th.title = "[#99] PR title";
  th.head_sha = "1111111111111111111111111111111111111111";
  th.last_discord_message_id = 9000;
  db.insert(th);

  const auto forum_threads = db.find_threads_by_forum(200);
  assert(forum_threads.size() == 1);
  assert(forum_threads.front().thread_id == 5001);

  th.head_sha.clear();
  db.update(th);
  auto loaded = db.find_thread_by_id(5001);
  assert(loaded.has_value());
  assert(loaded->head_sha == "1111111111111111111111111111111111111111");

  th.head_sha = "2222222222222222222222222222222222222222";
  db.update(th);
  loaded = db.find_thread_by_id(5001);
  assert(loaded.has_value());
  assert(loaded->head_sha == "2222222222222222222222222222222222222222");

  db.update_thread_last_message(5001, 8500);
  assert(db.find_thread_by_id(5001)->last_discord_message_id == 9000);
  db.update_thread_last_message(5001, 9500);
  assert(db.find_thread_by_id(5001)->last_discord_message_id == 9500);

  syncbot::SyncedMessage msg;
  msg.discord_message_id = 9500;
  msg.thread_id = 5001;
  msg.github_comment_id = 7777;
  msg.content_hash = "hash-1";
  db.insert(msg);
  assert(db.find_message_by_discord_id(9500).has_value());
  assert(db.find_message_by_github_id(5001, 7777).has_value());

  db.delete_thread(5001);
  assert(!db.find_thread_by_id(5001).has_value());
  assert(!db.find_message_by_discord_id(9500).has_value());

  syncbot::PendingVerification pv;
  pv.nonce = "nonce-1";
  pv.purpose = "bind";
  pv.guild_id = 10;
  pv.discord_user_id = 777;
  pv.repo_full_name = "MatiX221/discord-github-sync";
  pv.issues_channel_id = 200;
  pv.expires_at = 2000;
  db.save_pending_verification(pv);

  auto consumed = db.consume_pending_verification("nonce-1", 1500);
  assert(consumed.has_value());
  assert(consumed->repo_full_name == "MatiX221/discord-github-sync");
  assert(!db.consume_pending_verification("nonce-1", 1500).has_value());

  db.delete_route(10, "MatiX221/discord-github-sync", std::nullopt);
  db.delete_binding_if_unused(10, "MatiX221/discord-github-sync");
  assert(!db.find_binding(10, "MatiX221/discord-github-sync").has_value());

  db.shutdown();
}

void test_outbox_fifo_and_halt() {
  syncbot::SqliteSyncDatabase db(":memory:");
  db.initialize();

  syncbot::OutboxJob j1;
  j1.ordering_key = "dc2gh:100";
  j1.platform = syncbot::TargetPlatform::GitHub;
  j1.action = syncbot::OutboxAction::SetIssueState;
  j1.payload_json = "{}";
  const int64_t id1 = db.insert(j1);

  syncbot::OutboxJob j2;
  j2.ordering_key = "dc2gh:100";
  j2.platform = syncbot::TargetPlatform::GitHub;
  j2.action = syncbot::OutboxAction::CreateComment;
  j2.payload_json = "{}";
  const int64_t id2 = db.insert(j2);

  syncbot::OutboxJob j3;
  j3.ordering_key = "dc2dc:100";
  j3.platform = syncbot::TargetPlatform::Discord;
  j3.action = syncbot::OutboxAction::UpdateDiscordThread;
  j3.payload_json = "{}";
  const int64_t id3 = db.insert(j3);

  auto first = db.claim_next_ready_job(1000, 3);
  assert(first.has_value() && first->id == id1);

  db.update_job_retry(id1, 1, 2000, "rate limited");
  auto while_backing_off = db.claim_next_ready_job(1000, 3);
  assert(while_backing_off.has_value() && while_backing_off->id == id3);
  db.complete_job(id3);

  db.update_job_retry(id1, 3, 1000, "HTTP 403: Resource not accessible");
  auto after_halt = db.claim_next_ready_job(1000, 3);
  assert(after_halt.has_value() && after_halt->id == id2);
  db.complete_job(id2);

  auto failed = db.find_failed_jobs(3, 5);
  assert(failed.size() == 1);
  assert(failed[0].id == id1);
  assert(failed[0].last_error == "HTTP 403: Resource not accessible");
  assert(db.failed_job_count(3) == 1);
  assert(db.pending_job_count() == 1);

  db.shutdown();
}

void test_role_permissions_crud() {
  syncbot::SqliteSyncDatabase db(":memory:");
  db.initialize();

  syncbot::RolePermissionRule server_rule;
  server_rule.guild_id = 42;
  server_rule.role_id = 9001;
  server_rule.repo_full_name = "";
  server_rule.allow_mask = syncbot::perm_bit(syncbot::BotPerm::TriageAny) |
                           syncbot::perm_bit(syncbot::BotPerm::ViewStatus);
  server_rule.deny_mask = syncbot::perm_bit(syncbot::BotPerm::CreateIssues);
  server_rule.updated_at = 100;
  db.upsert_role_permission(server_rule);

  syncbot::RolePermissionRule repo_rule;
  repo_rule.guild_id = 42;
  repo_rule.role_id = 9001;
  repo_rule.repo_full_name = "owner/repo-a";
  repo_rule.allow_mask = syncbot::perm_bit(syncbot::BotPerm::Import);
  repo_rule.deny_mask = 0;
  repo_rule.updated_at = 200;
  db.upsert_role_permission(repo_rule);

  auto found = db.find_role_permissions_by_guild(42);
  assert(found.size() == 2);

  // Upsert existing key updates masks cleanly without duplicating.
  repo_rule.allow_mask |= syncbot::perm_bit(syncbot::BotPerm::ManageBindings);
  repo_rule.updated_at = 250;
  db.upsert_role_permission(repo_rule);

  found = db.find_role_permissions_by_guild(42);
  assert(found.size() == 2);
  bool saw_repo_update = false;
  for (const auto& r : found) {
    if (r.repo_full_name == "owner/repo-a") {
      saw_repo_update =
          (r.allow_mask & syncbot::perm_bit(syncbot::BotPerm::ManageBindings)) != 0;
    }
  }
  assert(saw_repo_update);

  db.delete_role_permission(42, 9001, "owner/repo-a");
  found = db.find_role_permissions_by_guild(42);
  assert(found.size() == 1);
  assert(found[0].repo_full_name.empty());

  db.delete_role_permission(42, 9001, "");
  assert(db.find_role_permissions_by_guild(42).empty());

  db.shutdown();
}

}  // namespace

int main() {
  test_legacy_migration_and_recovery_fields();
  test_threads_messages_routes_and_verifications();
  test_outbox_fifo_and_halt();
  test_role_permissions_crud();
  std::cout << "test_sqlite_storage: ALL PASSED\n";
  return 0;
}
