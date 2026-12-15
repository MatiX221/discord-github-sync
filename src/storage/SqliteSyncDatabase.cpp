#include "storage/SqliteSyncDatabase.hpp"

#include <sqlite3.h>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "logging/Logger.hpp"
#include "models/ChannelRoute.hpp"
#include "models/OutboxJob.hpp"
#include "models/RepoBinding.hpp"
#include "models/SyncedTypes.hpp"

namespace syncbot {

namespace {

[[noreturn]] void throw_sqlite_error(const std::string& msg) {
  Logger::error("[sqlite] " + msg);
  throw std::runtime_error(msg);
}

class Statement {
public:
  Statement(sqlite3* db, const char* sql) : db_(db) {
    if (sqlite3_prepare_v2(db_, sql, -1, &stmt_, nullptr) != SQLITE_OK) {
      throw_sqlite_error(std::string("SQLite prepare failed: ") + sqlite3_errmsg(db_));
    }
  }

  ~Statement() {
    if (stmt_ != nullptr) {
      sqlite3_finalize(stmt_);
    }
  }

  Statement(const Statement&) = delete;
  Statement& operator=(const Statement&) = delete;

  void bind_text(int idx, const std::string& val) {
    if (sqlite3_bind_text(stmt_, idx, val.c_str(), static_cast<int>(val.size()),
                          SQLITE_TRANSIENT) != SQLITE_OK) {
      throw_sqlite_error(std::string("SQLite bind_text failed: ") + sqlite3_errmsg(db_));
    }
  }

  void bind_int64(int idx, int64_t val) {
    if (sqlite3_bind_int64(stmt_, idx, val) != SQLITE_OK) {
      throw_sqlite_error(std::string("SQLite bind_int64 failed: ") + sqlite3_errmsg(db_));
    }
  }

  void bind_uint64(int idx, uint64_t val) { bind_int64(idx, static_cast<int64_t>(val)); }

  void bind_int(int idx, int val) {
    if (sqlite3_bind_int(stmt_, idx, val) != SQLITE_OK) {
      throw_sqlite_error(std::string("SQLite bind_int failed: ") + sqlite3_errmsg(db_));
    }
  }

  void bind_null(int idx) {
    if (sqlite3_bind_null(stmt_, idx) != SQLITE_OK) {
      throw_sqlite_error(std::string("SQLite bind_null failed: ") + sqlite3_errmsg(db_));
    }
  }

  bool step_row() {
    int rc = sqlite3_step(stmt_);
    if (rc == SQLITE_ROW) {
      return true;
    }
    if (rc == SQLITE_DONE) {
      return false;
    }
    throw_sqlite_error(std::string("SQLite step failed: ") + sqlite3_errmsg(db_));
  }

  void step_done() {
    if (step_row()) {
      throw_sqlite_error("Unexpected row returned by non-query statement");
    }
  }

  std::string col_text(int idx) const {
    const unsigned char* text = sqlite3_column_text(stmt_, idx);
    if (text == nullptr) {
      return {};
    }
    return reinterpret_cast<const char*>(text);
  }

  int64_t col_int64(int idx) const { return sqlite3_column_int64(stmt_, idx); }
  uint64_t col_uint64(int idx) const {
    return static_cast<uint64_t>(sqlite3_column_int64(stmt_, idx));
  }
  int col_int(int idx) const { return sqlite3_column_int(stmt_, idx); }
  bool col_is_null(int idx) const { return sqlite3_column_type(stmt_, idx) == SQLITE_NULL; }

private:
  sqlite3* db_ = nullptr;
  sqlite3_stmt* stmt_ = nullptr;
};

int64_t current_epoch_seconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

RepoBinding read_binding(const Statement& st) {
  RepoBinding b;
  b.guild_id = st.col_uint64(0);
  b.repo_full_name = st.col_text(1);
  b.auth_mode = auth_mode_from_string(st.col_text(2));
  if (!st.col_is_null(3)) {
    b.installation_id = st.col_int64(3);
  }
  b.verified_by_discord_user = st.col_uint64(4);
  b.created_at = st.col_int64(5);
  b.updated_at = st.col_int64(6);
  return b;
}

ChannelRoute read_route(const Statement& st) {
  ChannelRoute r;
  r.guild_id = st.col_uint64(0);
  r.repo_full_name = st.col_text(1);
  r.entity_type = entity_type_from_string(st.col_text(2));
  r.forum_channel_id = st.col_uint64(3);
  r.enabled = st.col_int(4) != 0;
  return r;
}

SyncedThread read_thread(const Statement& st) {
  SyncedThread t;
  t.thread_id = st.col_uint64(0);
  t.guild_id = st.col_uint64(1);
  t.forum_channel_id = st.col_uint64(2);
  t.repo_full_name = st.col_text(3);
  t.number = st.col_int(4);
  t.entity_type = entity_type_from_string(st.col_text(5));
  t.state = issue_state_from_string(st.col_text(6));
  t.title = st.col_text(7);
  t.applied_tags_json = st.col_text(8);
  t.creator_discord_id = st.col_uint64(9);
  t.last_discord_message_id = st.col_uint64(10);
  t.head_sha = st.col_text(11);
  return t;
}

SyncedMessage read_message(const Statement& st) {
  SyncedMessage m;
  m.discord_message_id = st.col_uint64(0);
  m.thread_id = st.col_uint64(1);
  if (!st.col_is_null(2)) {
    m.github_comment_id = st.col_int64(2);
  }
  if (!st.col_is_null(3)) {
    m.webhook_id = st.col_uint64(3);
  }
  m.is_starter = st.col_int(4) != 0;
  m.content_hash = st.col_text(5);
  m.author_discord_id = st.col_uint64(6);
  m.posted_via_user_oauth = st.col_int(7) != 0;
  m.author_username = st.col_text(8);
  m.author_avatar_url = st.col_text(9);
  return m;
}

OutboxJob read_outbox_job(Statement& st) {
  OutboxJob job;
  job.id = st.col_int64(0);
  job.ordering_key = st.col_text(1);
  job.platform = target_platform_from_string(st.col_text(2));
  job.action = outbox_action_from_string(st.col_text(3));
  job.payload_json = st.col_text(4);
  job.attempts = st.col_int(5);
  job.next_run_at = st.col_int64(6);
  job.last_error = st.col_text(7);
  job.created_at = st.col_int64(8);
  job.guild_id = st.col_uint64(9);
  job.repo_full_name = st.col_text(10);
  return job;
}

void ensure_column_exists(sqlite3* db, const char* table_name, const char* column_name,
                          const char* alter_sql) {
  std::string pragma = std::string("PRAGMA table_info(") + table_name + ");";
  Statement st(db, pragma.c_str());
  while (st.step_row()) {
    if (st.col_text(1) == column_name) {
      return;
    }
  }
  char* err_msg = nullptr;
  if (sqlite3_exec(db, alter_sql, nullptr, nullptr, &err_msg) != SQLITE_OK) {
    std::string msg = err_msg ? err_msg : "unknown SQLite error";
    sqlite3_free(err_msg);
    throw_sqlite_error("SQLite alter failed: " + msg);
  }
}

}  // namespace

SqliteSyncDatabase::SqliteSyncDatabase(std::string db_path) : db_path_(std::move(db_path)) {
}

SqliteSyncDatabase::~SqliteSyncDatabase() {
  shutdown();
}

void SqliteSyncDatabase::exec_sql(const char* sql) {
  char* err_msg = nullptr;
  int rc = sqlite3_exec(db_, sql, nullptr, nullptr, &err_msg);
  if (rc != SQLITE_OK) {
    std::string msg = err_msg ? err_msg : "unknown SQLite error";
    sqlite3_free(err_msg);
    Logger::error("[sqlite] Query failed: " + msg);
    throw std::runtime_error("SQLite exec failed: " + msg);
  }
}

void SqliteSyncDatabase::initialize() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (db_ != nullptr) {
    return;
  }

  if (db_path_ != ":memory:" && db_path_.rfind("file:", 0) != 0) {
    std::filesystem::path p(db_path_);
    if (p.has_parent_path()) {
      std::filesystem::create_directories(p.parent_path());
    }
  }

  if (sqlite3_open_v2(db_path_.c_str(), &db_,
                      SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                      nullptr) != SQLITE_OK) {
    std::string msg = db_ ? sqlite3_errmsg(db_) : "unable to open SQLite";
    if (db_) {
      sqlite3_close(db_);
      db_ = nullptr;
    }
    throw_sqlite_error("Failed to open SQLite database at " + db_path_ + ": " + msg);
  }
  Logger::info("[sqlite] Opened database at '" + db_path_ + "'");

  exec_sql("PRAGMA journal_mode=WAL;");
  exec_sql("PRAGMA synchronous=NORMAL;");
  exec_sql("PRAGMA foreign_keys=ON;");
  exec_sql("PRAGMA busy_timeout=5000;");

  exec_sql(R"sql(
    CREATE TABLE IF NOT EXISTS repo_bindings (
      guild_id INTEGER NOT NULL,
      repo_full_name TEXT NOT NULL,
      auth_mode TEXT NOT NULL,
      installation_id INTEGER,
      verified_by_discord_user INTEGER NOT NULL DEFAULT 0,
      created_at INTEGER NOT NULL,
      updated_at INTEGER NOT NULL,
      PRIMARY KEY (guild_id, repo_full_name)
    );
    CREATE INDEX IF NOT EXISTS idx_repo_bindings_repo ON repo_bindings(repo_full_name);

    CREATE TABLE IF NOT EXISTS channel_routes (
      guild_id INTEGER NOT NULL,
      repo_full_name TEXT NOT NULL,
      entity_type TEXT NOT NULL,
      forum_channel_id INTEGER NOT NULL,
      enabled INTEGER NOT NULL DEFAULT 1,
      PRIMARY KEY (guild_id, repo_full_name, entity_type)
    );
    CREATE INDEX IF NOT EXISTS idx_channel_routes_repo_type ON channel_routes(repo_full_name, entity_type);
    CREATE INDEX IF NOT EXISTS idx_channel_routes_forum ON channel_routes(forum_channel_id);

    CREATE TABLE IF NOT EXISTS app_installations (
      repo_full_name TEXT PRIMARY KEY,
      installation_id INTEGER NOT NULL,
      updated_at INTEGER NOT NULL
    );

    CREATE TABLE IF NOT EXISTS forum_webhooks (
      forum_channel_id INTEGER PRIMARY KEY,
      webhook_id INTEGER NOT NULL,
      webhook_token TEXT NOT NULL
    );

    CREATE TABLE IF NOT EXISTS synced_threads (
      thread_id INTEGER PRIMARY KEY,
      guild_id INTEGER NOT NULL,
      forum_channel_id INTEGER NOT NULL,
      repo_full_name TEXT NOT NULL,
      number INTEGER NOT NULL,
      entity_type TEXT NOT NULL,
      state TEXT NOT NULL DEFAULT 'open',
      title TEXT NOT NULL,
      applied_tags_json TEXT NOT NULL DEFAULT '[]',
      creator_discord_id INTEGER NOT NULL DEFAULT 0,
      last_discord_message_id INTEGER NOT NULL DEFAULT 0,
      head_sha TEXT NOT NULL DEFAULT '',
      UNIQUE (repo_full_name, number, forum_channel_id)
    );
    CREATE INDEX IF NOT EXISTS idx_synced_threads_issue ON synced_threads(repo_full_name, number);

    CREATE TABLE IF NOT EXISTS synced_messages (
      discord_message_id INTEGER PRIMARY KEY,
      thread_id INTEGER NOT NULL,
      github_comment_id INTEGER,
      webhook_id INTEGER,
      is_starter INTEGER NOT NULL DEFAULT 0,
      content_hash TEXT NOT NULL,
      author_discord_id INTEGER NOT NULL DEFAULT 0,
      posted_via_user_oauth INTEGER NOT NULL DEFAULT 0,
      author_username TEXT NOT NULL DEFAULT '',
      author_avatar_url TEXT NOT NULL DEFAULT '',
      FOREIGN KEY (thread_id) REFERENCES synced_threads(thread_id) ON DELETE CASCADE
    );
    CREATE INDEX IF NOT EXISTS idx_synced_messages_gh ON synced_messages(github_comment_id);
    CREATE INDEX IF NOT EXISTS idx_synced_messages_thread ON synced_messages(thread_id);

    CREATE TABLE IF NOT EXISTS tag_mappings (
      forum_channel_id INTEGER NOT NULL,
      github_label TEXT NOT NULL,
      discord_tag_id INTEGER NOT NULL,
      PRIMARY KEY (forum_channel_id, github_label)
    );
    CREATE INDEX IF NOT EXISTS idx_tag_mappings_tag ON tag_mappings(forum_channel_id, discord_tag_id);

    CREATE TABLE IF NOT EXISTS pending_verifications (
      nonce TEXT PRIMARY KEY,
      purpose TEXT NOT NULL DEFAULT 'bind',
      guild_id INTEGER NOT NULL,
      discord_user_id INTEGER NOT NULL,
      repo_full_name TEXT NOT NULL,
      issues_channel_id INTEGER,
      prs_channel_id INTEGER,
      expires_at INTEGER NOT NULL
    );

    CREATE TABLE IF NOT EXISTS linked_github_users (
      discord_user_id INTEGER PRIMARY KEY,
      github_login TEXT NOT NULL,
      access_token TEXT NOT NULL,
      refresh_token TEXT NOT NULL DEFAULT '',
      expires_at INTEGER NOT NULL DEFAULT 0,
      updated_at INTEGER NOT NULL
    );

    CREATE TABLE IF NOT EXISTS sync_checkpoints (
      repo_full_name TEXT PRIMARY KEY,
      last_github_synced_at INTEGER NOT NULL DEFAULT 0
    );

    CREATE TABLE IF NOT EXISTS role_permissions (
      guild_id INTEGER NOT NULL,
      role_id INTEGER NOT NULL,
      repo_full_name TEXT NOT NULL DEFAULT '',
      allow_mask INTEGER NOT NULL DEFAULT 0,
      deny_mask INTEGER NOT NULL DEFAULT 0,
      updated_at INTEGER NOT NULL,
      PRIMARY KEY (guild_id, role_id, repo_full_name)
    );
    CREATE INDEX IF NOT EXISTS idx_role_perms_guild ON role_permissions(guild_id);

    CREATE TABLE IF NOT EXISTS outbox_jobs (
      id INTEGER PRIMARY KEY AUTOINCREMENT,
      guild_id INTEGER NOT NULL DEFAULT 0,
      repo_full_name TEXT NOT NULL DEFAULT '',
      ordering_key TEXT NOT NULL,
      platform TEXT NOT NULL,
      action TEXT NOT NULL,
      payload_json TEXT NOT NULL,
      attempts INTEGER NOT NULL DEFAULT 0,
      next_run_at INTEGER NOT NULL DEFAULT 0,
      last_error TEXT NOT NULL DEFAULT '',
      created_at INTEGER NOT NULL
    );
    CREATE INDEX IF NOT EXISTS idx_outbox_ready ON outbox_jobs(next_run_at, id);
    CREATE INDEX IF NOT EXISTS idx_outbox_ordering ON outbox_jobs(ordering_key, id);
  )sql");

  ensure_column_exists(
      db_, "synced_threads", "creator_discord_id",
      "ALTER TABLE synced_threads ADD COLUMN creator_discord_id INTEGER NOT NULL DEFAULT 0;");
  ensure_column_exists(
      db_, "synced_threads", "last_discord_message_id",
      "ALTER TABLE synced_threads ADD COLUMN last_discord_message_id INTEGER NOT NULL DEFAULT 0;");
  ensure_column_exists(db_, "synced_threads", "head_sha",
                       "ALTER TABLE synced_threads ADD COLUMN head_sha TEXT NOT NULL DEFAULT '';");
  ensure_column_exists(
      db_, "synced_messages", "author_discord_id",
      "ALTER TABLE synced_messages ADD COLUMN author_discord_id INTEGER NOT NULL DEFAULT 0;");
  ensure_column_exists(
      db_, "synced_messages", "posted_via_user_oauth",
      "ALTER TABLE synced_messages ADD COLUMN posted_via_user_oauth INTEGER NOT NULL DEFAULT 0;");
  ensure_column_exists(
      db_, "synced_messages", "author_username",
      "ALTER TABLE synced_messages ADD COLUMN author_username TEXT NOT NULL DEFAULT '';");
  ensure_column_exists(
      db_, "synced_messages", "author_avatar_url",
      "ALTER TABLE synced_messages ADD COLUMN author_avatar_url TEXT NOT NULL DEFAULT '';");
  ensure_column_exists(
      db_, "pending_verifications", "purpose",
      "ALTER TABLE pending_verifications ADD COLUMN purpose TEXT NOT NULL DEFAULT 'bind';");
  ensure_column_exists(db_, "outbox_jobs", "guild_id",
                       "ALTER TABLE outbox_jobs ADD COLUMN guild_id INTEGER NOT NULL DEFAULT 0;");
  ensure_column_exists(
      db_, "outbox_jobs", "repo_full_name",
      "ALTER TABLE outbox_jobs ADD COLUMN repo_full_name TEXT NOT NULL DEFAULT '';");
  exec_sql(
      "CREATE INDEX IF NOT EXISTS idx_outbox_guild_repo ON outbox_jobs(guild_id, repo_full_name);");
  Logger::info("[sqlite] Schema verified");
}

void SqliteSyncDatabase::shutdown() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (db_ != nullptr) {
    Logger::debug("[sqlite] Checkpointing WAL and closing database");
    sqlite3_wal_checkpoint_v2(db_, nullptr, SQLITE_CHECKPOINT_TRUNCATE, nullptr, nullptr);
    sqlite3_close(db_);
    db_ = nullptr;
  }
}

void SqliteSyncDatabase::insert(const RepoBinding& binding) {
  std::lock_guard<std::mutex> lock(mtx_);
  const int64_t now = current_epoch_seconds();
  const int64_t created = binding.created_at > 0 ? binding.created_at : now;
  const int64_t updated = binding.updated_at > 0 ? binding.updated_at : now;

  Statement st(db_, R"sql(
    INSERT INTO repo_bindings (guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at)
    VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)
    ON CONFLICT(guild_id, repo_full_name) DO UPDATE SET
      auth_mode = excluded.auth_mode,
      installation_id = COALESCE(excluded.installation_id, repo_bindings.installation_id),
      verified_by_discord_user = excluded.verified_by_discord_user,
      updated_at = excluded.updated_at;
  )sql");

  st.bind_uint64(1, binding.guild_id);
  st.bind_text(2, binding.repo_full_name);
  st.bind_text(3, auth_mode_to_string(binding.auth_mode));
  if (binding.installation_id.has_value()) {
    st.bind_int64(4, *binding.installation_id);
  } else {
    st.bind_null(4);
  }
  st.bind_uint64(5, binding.verified_by_discord_user);
  st.bind_int64(6, created);
  st.bind_int64(7, updated);
  st.step_done();
  Logger::debug("[sqlite] Upserted repo binding: " + binding.repo_full_name +
                " (guild=" + std::to_string(binding.guild_id) +
                ", auth=" + auth_mode_to_string(binding.auth_mode) + ")");
}

void SqliteSyncDatabase::insert(const ChannelRoute& route) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    INSERT INTO channel_routes (guild_id, repo_full_name, entity_type, forum_channel_id, enabled)
    VALUES (?1, ?2, ?3, ?4, ?5)
    ON CONFLICT(guild_id, repo_full_name, entity_type) DO UPDATE SET
      forum_channel_id = excluded.forum_channel_id,
      enabled = excluded.enabled;
  )sql");
  st.bind_uint64(1, route.guild_id);
  st.bind_text(2, route.repo_full_name);
  st.bind_text(3, entity_type_to_string(route.entity_type));
  st.bind_uint64(4, route.forum_channel_id);
  st.bind_int(5, route.enabled ? 1 : 0);
  st.step_done();
}

void SqliteSyncDatabase::insert(const SyncedThread& thread) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    INSERT INTO synced_threads (thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha)
    VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12)
    ON CONFLICT(thread_id) DO UPDATE SET
      state = excluded.state,
      title = excluded.title,
      applied_tags_json = excluded.applied_tags_json,
      creator_discord_id = CASE
        WHEN synced_threads.creator_discord_id != 0 THEN synced_threads.creator_discord_id
        ELSE excluded.creator_discord_id
      END,
      last_discord_message_id = MAX(synced_threads.last_discord_message_id, excluded.last_discord_message_id),
      head_sha = CASE
        WHEN excluded.head_sha != '' THEN excluded.head_sha
        ELSE synced_threads.head_sha
      END;
  )sql");
  st.bind_uint64(1, thread.thread_id);
  st.bind_uint64(2, thread.guild_id);
  st.bind_uint64(3, thread.forum_channel_id);
  st.bind_text(4, thread.repo_full_name);
  st.bind_int(5, thread.number);
  st.bind_text(6, entity_type_to_string(thread.entity_type));
  st.bind_text(7, issue_state_to_string(thread.state));
  st.bind_text(8, thread.title);
  st.bind_text(9, thread.applied_tags_json);
  st.bind_uint64(10, thread.creator_discord_id);
  st.bind_uint64(11, thread.last_discord_message_id);
  st.bind_text(12, thread.head_sha);
  st.step_done();
}

void SqliteSyncDatabase::insert(const SyncedMessage& message) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    INSERT INTO synced_messages (
      discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
      author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    )
    VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10)
    ON CONFLICT(discord_message_id) DO UPDATE SET
      github_comment_id = COALESCE(excluded.github_comment_id, synced_messages.github_comment_id),
      webhook_id = COALESCE(excluded.webhook_id, synced_messages.webhook_id),
      content_hash = excluded.content_hash,
      author_discord_id = CASE
        WHEN synced_messages.author_discord_id != 0 THEN synced_messages.author_discord_id
        ELSE excluded.author_discord_id
      END,
      posted_via_user_oauth = excluded.posted_via_user_oauth,
      author_username = CASE
        WHEN excluded.author_username != '' THEN excluded.author_username
        ELSE synced_messages.author_username
      END,
      author_avatar_url = CASE
        WHEN excluded.author_avatar_url != '' THEN excluded.author_avatar_url
        ELSE synced_messages.author_avatar_url
      END;
  )sql");
  st.bind_uint64(1, message.discord_message_id);
  st.bind_uint64(2, message.thread_id);
  if (message.github_comment_id.has_value()) {
    st.bind_int64(3, *message.github_comment_id);
  } else {
    st.bind_null(3);
  }
  if (message.webhook_id.has_value()) {
    st.bind_uint64(4, *message.webhook_id);
  } else {
    st.bind_null(4);
  }
  st.bind_int(5, message.is_starter ? 1 : 0);
  st.bind_text(6, message.content_hash);
  st.bind_uint64(7, message.author_discord_id);
  st.bind_int(8, message.posted_via_user_oauth ? 1 : 0);
  st.bind_text(9, message.author_username);
  st.bind_text(10, message.author_avatar_url);
  st.step_done();
}

void SqliteSyncDatabase::insert(const ForumWebhook& webhook) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    INSERT INTO forum_webhooks (forum_channel_id, webhook_id, webhook_token)
    VALUES (?1, ?2, ?3)
    ON CONFLICT(forum_channel_id) DO UPDATE SET
      webhook_id = excluded.webhook_id,
      webhook_token = excluded.webhook_token;
  )sql");
  st.bind_uint64(1, webhook.forum_channel_id);
  st.bind_uint64(2, webhook.webhook_id);
  st.bind_text(3, webhook.webhook_token);
  st.step_done();
}

int64_t SqliteSyncDatabase::insert(const OutboxJob& job) {
  std::lock_guard<std::mutex> lock(mtx_);
  const int64_t created = job.created_at > 0 ? job.created_at : current_epoch_seconds();
  Statement st(db_, R"sql(
    INSERT INTO outbox_jobs (
      guild_id, repo_full_name, ordering_key, platform, action, payload_json,
      attempts, next_run_at, last_error, created_at
    )
    VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10);
  )sql");
  st.bind_uint64(1, job.guild_id);
  st.bind_text(2, job.repo_full_name);
  st.bind_text(3, job.ordering_key);
  st.bind_text(4, target_platform_to_string(job.platform));
  st.bind_text(5, outbox_action_to_string(job.action));
  st.bind_text(6, job.payload_json);
  st.bind_int(7, job.attempts);
  st.bind_int64(8, job.next_run_at);
  st.bind_text(9, job.last_error);
  st.bind_int64(10, created);
  st.step_done();
  return sqlite3_last_insert_rowid(db_);
}

void SqliteSyncDatabase::update(const SyncedThread& thread) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    UPDATE synced_threads
    SET state = ?1, title = ?2, applied_tags_json = ?3,
        last_discord_message_id = MAX(last_discord_message_id, ?4),
        head_sha = CASE WHEN ?5 != '' THEN ?5 ELSE head_sha END
    WHERE thread_id = ?6;
  )sql");
  st.bind_text(1, issue_state_to_string(thread.state));
  st.bind_text(2, thread.title);
  st.bind_text(3, thread.applied_tags_json);
  st.bind_uint64(4, thread.last_discord_message_id);
  st.bind_text(5, thread.head_sha);
  st.bind_uint64(6, thread.thread_id);
  st.step_done();
}

void SqliteSyncDatabase::update(const SyncedMessage& message) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    UPDATE synced_messages
    SET github_comment_id = ?1, webhook_id = ?2, content_hash = ?3,
        author_discord_id = ?4, posted_via_user_oauth = ?5,
        author_username = ?6, author_avatar_url = ?7
    WHERE discord_message_id = ?8;
  )sql");
  if (message.github_comment_id.has_value()) {
    st.bind_int64(1, *message.github_comment_id);
  } else {
    st.bind_null(1);
  }
  if (message.webhook_id.has_value()) {
    st.bind_uint64(2, *message.webhook_id);
  } else {
    st.bind_null(2);
  }
  st.bind_text(3, message.content_hash);
  st.bind_uint64(4, message.author_discord_id);
  st.bind_int(5, message.posted_via_user_oauth ? 1 : 0);
  st.bind_text(6, message.author_username);
  st.bind_text(7, message.author_avatar_url);
  st.bind_uint64(8, message.discord_message_id);
  st.step_done();
}

void SqliteSyncDatabase::update_job_retry(int64_t job_id, int attempts, int64_t next_run_at,
                                          const std::string& last_error) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    UPDATE outbox_jobs
    SET attempts = ?1, next_run_at = ?2, last_error = ?3
    WHERE id = ?4;
  )sql");
  st.bind_int(1, attempts);
  st.bind_int64(2, next_run_at);
  st.bind_text(3, last_error);
  st.bind_int64(4, job_id);
  st.step_done();
}

void SqliteSyncDatabase::upsert_repo_installation(const std::string& repo_full_name,
                                                  int64_t installation_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  const int64_t now = current_epoch_seconds();
  Statement st(db_, R"sql(
    INSERT INTO app_installations (repo_full_name, installation_id, updated_at)
    VALUES (?1, ?2, ?3)
    ON CONFLICT(repo_full_name) DO UPDATE SET
      installation_id = excluded.installation_id,
      updated_at = excluded.updated_at;
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_int64(2, installation_id);
  st.bind_int64(3, now);
  st.step_done();

  Statement update_bindings(db_, R"sql(
    UPDATE repo_bindings SET installation_id = ?1, updated_at = ?2 WHERE repo_full_name = ?3;
  )sql");
  update_bindings.bind_int64(1, installation_id);
  update_bindings.bind_int64(2, now);
  update_bindings.bind_text(3, repo_full_name);
  update_bindings.step_done();
}

void SqliteSyncDatabase::remove_repo_installation(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, "DELETE FROM app_installations WHERE repo_full_name = ?1;");
  st.bind_text(1, repo_full_name);
  st.step_done();
}

std::optional<int64_t> SqliteSyncDatabase::find_installation_id(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, "SELECT installation_id FROM app_installations WHERE repo_full_name = ?1;");
  st.bind_text(1, repo_full_name);
  if (st.step_row()) {
    return st.col_int64(0);
  }
  return std::nullopt;
}

std::optional<RepoBinding> SqliteSyncDatabase::find_binding(uint64_t guild_id,
                                                            const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at
    FROM repo_bindings
    WHERE guild_id = ?1 AND repo_full_name = ?2;
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_text(2, repo_full_name);
  if (st.step_row()) {
    return read_binding(st);
  }
  return std::nullopt;
}

std::vector<RepoBinding> SqliteSyncDatabase::find_bindings_by_guild(uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at
    FROM repo_bindings
    WHERE guild_id = ?1
    ORDER BY repo_full_name ASC;
  )sql");
  st.bind_uint64(1, guild_id);
  std::vector<RepoBinding> result;
  while (st.step_row()) {
    result.push_back(read_binding(st));
  }
  return result;
}

std::vector<RepoBinding> SqliteSyncDatabase::find_bindings_by_repo(
    const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at
    FROM repo_bindings
    WHERE repo_full_name = ?1;
  )sql");
  st.bind_text(1, repo_full_name);
  std::vector<RepoBinding> result;
  while (st.step_row()) {
    result.push_back(read_binding(st));
  }
  return result;
}

std::vector<std::string> SqliteSyncDatabase::list_bound_repos() {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_,
               "SELECT DISTINCT repo_full_name FROM channel_routes WHERE enabled = 1 ORDER BY "
               "repo_full_name ASC;");
  std::vector<std::string> result;
  while (st.step_row()) {
    result.push_back(st.col_text(0));
  }
  return result;
}

std::vector<uint64_t> SqliteSyncDatabase::list_bound_guilds() {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, "SELECT DISTINCT guild_id FROM channel_routes WHERE enabled = 1;");
  std::vector<uint64_t> result;
  while (st.step_row()) {
    result.push_back(st.col_uint64(0));
  }
  return result;
}

std::vector<ChannelRoute> SqliteSyncDatabase::find_active_routes(const std::string& repo_full_name,
                                                                 EntityType type) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT guild_id, repo_full_name, entity_type, forum_channel_id, enabled
    FROM channel_routes
    WHERE repo_full_name = ?1 AND entity_type = ?2 AND enabled = 1;
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_text(2, entity_type_to_string(type));
  std::vector<ChannelRoute> result;
  while (st.step_row()) {
    result.push_back(read_route(st));
  }
  return result;
}

std::vector<ChannelRoute> SqliteSyncDatabase::find_routes_by_forum(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT guild_id, repo_full_name, entity_type, forum_channel_id, enabled
    FROM channel_routes
    WHERE forum_channel_id = ?1 AND enabled = 1;
  )sql");
  st.bind_uint64(1, forum_channel_id);
  std::vector<ChannelRoute> result;
  while (st.step_row()) {
    result.push_back(read_route(st));
  }
  return result;
}

std::vector<ChannelRoute> SqliteSyncDatabase::find_routes_by_guild(uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT guild_id, repo_full_name, entity_type, forum_channel_id, enabled
    FROM channel_routes
    WHERE guild_id = ?1
    ORDER BY repo_full_name ASC, entity_type ASC;
  )sql");
  st.bind_uint64(1, guild_id);
  std::vector<ChannelRoute> result;
  while (st.step_row()) {
    result.push_back(read_route(st));
  }
  return result;
}

std::optional<SyncedThread> SqliteSyncDatabase::find_thread_by_id(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE thread_id = ?1;
  )sql");
  st.bind_uint64(1, thread_id);
  if (st.step_row()) {
    return read_thread(st);
  }
  return std::nullopt;
}

std::optional<SyncedThread> SqliteSyncDatabase::find_thread_by_issue(
    const std::string& repo_full_name, int number, uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE repo_full_name = ?1 AND number = ?2 AND forum_channel_id = ?3;
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_int(2, number);
  st.bind_uint64(3, forum_channel_id);
  if (st.step_row()) {
    return read_thread(st);
  }
  return std::nullopt;
}

std::vector<SyncedThread> SqliteSyncDatabase::find_threads_by_issue(
    const std::string& repo_full_name, int number) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE repo_full_name = ?1 AND number = ?2;
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_int(2, number);
  std::vector<SyncedThread> result;
  while (st.step_row()) {
    result.push_back(read_thread(st));
  }
  return result;
}

std::vector<SyncedThread> SqliteSyncDatabase::find_threads_by_forum(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE forum_channel_id = ?1;
  )sql");
  st.bind_uint64(1, forum_channel_id);
  std::vector<SyncedThread> result;
  while (st.step_row()) {
    result.push_back(read_thread(st));
  }
  return result;
}

std::vector<SyncedThread> SqliteSyncDatabase::find_threads_by_guild(uint64_t guild_id,
                                                                    size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE guild_id = ?1
    ORDER BY number DESC
    LIMIT ?2;
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_int64(2, static_cast<int64_t>(limit));
  std::vector<SyncedThread> result;
  while (st.step_row()) {
    result.push_back(read_thread(st));
  }
  return result;
}

std::vector<SyncedThread> SqliteSyncDatabase::find_open_threads(size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE state = 'open'
    ORDER BY thread_id DESC
    LIMIT ?1;
  )sql");
  st.bind_int64(1, static_cast<int64_t>(limit));
  std::vector<SyncedThread> result;
  while (st.step_row()) {
    result.push_back(read_thread(st));
  }
  return result;
}

void SqliteSyncDatabase::update_thread_last_message(uint64_t thread_id, uint64_t message_id) {
  if (thread_id == 0 || message_id == 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    UPDATE synced_threads
    SET last_discord_message_id = MAX(last_discord_message_id, ?1)
    WHERE thread_id = ?2;
  )sql");
  st.bind_uint64(1, message_id);
  st.bind_uint64(2, thread_id);
  st.step_done();
}

std::optional<SyncedMessage> SqliteSyncDatabase::find_message_by_discord_id(
    uint64_t discord_msg_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE discord_message_id = ?1;
  )sql");
  st.bind_uint64(1, discord_msg_id);
  if (st.step_row()) {
    return read_message(st);
  }
  return std::nullopt;
}

std::optional<SyncedMessage> SqliteSyncDatabase::find_message_by_github_id(
    uint64_t thread_id, int64_t github_comment_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE thread_id = ?1 AND github_comment_id = ?2;
  )sql");
  st.bind_uint64(1, thread_id);
  st.bind_int64(2, github_comment_id);
  if (st.step_row()) {
    return read_message(st);
  }
  return std::nullopt;
}

std::vector<SyncedMessage> SqliteSyncDatabase::find_messages_by_github_id(
    int64_t github_comment_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE github_comment_id = ?1;
  )sql");
  st.bind_int64(1, github_comment_id);
  std::vector<SyncedMessage> result;
  while (st.step_row()) {
    result.push_back(read_message(st));
  }
  return result;
}

std::optional<SyncedMessage> SqliteSyncDatabase::find_starter_message(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE thread_id = ?1 AND is_starter = 1
    LIMIT 1;
  )sql");
  st.bind_uint64(1, thread_id);
  if (st.step_row()) {
    return read_message(st);
  }
  return std::nullopt;
}

std::optional<ForumWebhook> SqliteSyncDatabase::find_forum_webhook(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT forum_channel_id, webhook_id, webhook_token
    FROM forum_webhooks
    WHERE forum_channel_id = ?1;
  )sql");
  st.bind_uint64(1, forum_channel_id);
  if (st.step_row()) {
    ForumWebhook fw;
    fw.forum_channel_id = st.col_uint64(0);
    fw.webhook_id = st.col_uint64(1);
    fw.webhook_token = st.col_text(2);
    return fw;
  }
  return std::nullopt;
}

void SqliteSyncDatabase::delete_forum_webhook(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, "DELETE FROM forum_webhooks WHERE forum_channel_id = ?1;");
  st.bind_uint64(1, forum_channel_id);
  st.step_done();
}

std::optional<uint64_t> SqliteSyncDatabase::find_discord_tag(uint64_t forum_channel_id,
                                                             const std::string& github_label) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT discord_tag_id FROM tag_mappings WHERE forum_channel_id = ?1 AND github_label = ?2;
  )sql");
  st.bind_uint64(1, forum_channel_id);
  st.bind_text(2, github_label);
  if (st.step_row()) {
    return st.col_uint64(0);
  }
  return std::nullopt;
}

std::optional<std::string> SqliteSyncDatabase::find_github_label(uint64_t forum_channel_id,
                                                                 uint64_t discord_tag_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT github_label FROM tag_mappings WHERE forum_channel_id = ?1 AND discord_tag_id = ?2;
  )sql");
  st.bind_uint64(1, forum_channel_id);
  st.bind_uint64(2, discord_tag_id);
  if (st.step_row()) {
    return st.col_text(0);
  }
  return std::nullopt;
}

void SqliteSyncDatabase::upsert_tag_mapping(uint64_t forum_channel_id,
                                            const std::string& github_label,
                                            uint64_t discord_tag_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    INSERT INTO tag_mappings (forum_channel_id, github_label, discord_tag_id)
    VALUES (?1, ?2, ?3)
    ON CONFLICT(forum_channel_id, github_label) DO UPDATE SET
      discord_tag_id = excluded.discord_tag_id;
  )sql");
  st.bind_uint64(1, forum_channel_id);
  st.bind_text(2, github_label);
  st.bind_uint64(3, discord_tag_id);
  st.step_done();
}

void SqliteSyncDatabase::save_pending_verification(const PendingVerification& pending) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    INSERT OR REPLACE INTO pending_verifications
      (nonce, purpose, guild_id, discord_user_id, repo_full_name, issues_channel_id, prs_channel_id, expires_at)
    VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8);
  )sql");
  st.bind_text(1, pending.nonce);
  st.bind_text(2, pending.purpose.empty() ? "bind" : pending.purpose);
  st.bind_uint64(3, pending.guild_id);
  st.bind_uint64(4, pending.discord_user_id);
  st.bind_text(5, pending.repo_full_name);
  if (pending.issues_channel_id.has_value()) {
    st.bind_uint64(6, *pending.issues_channel_id);
  } else {
    st.bind_null(6);
  }
  if (pending.prs_channel_id.has_value()) {
    st.bind_uint64(7, *pending.prs_channel_id);
  } else {
    st.bind_null(7);
  }
  st.bind_int64(8, pending.expires_at);
  st.step_done();
}

std::optional<PendingVerification> SqliteSyncDatabase::consume_pending_verification(
    const std::string& nonce, int64_t now_epoch_sec) {
  std::lock_guard<std::mutex> lock(mtx_);
  exec_sql("BEGIN IMMEDIATE;");
  try {
    Statement purge(db_, "DELETE FROM pending_verifications WHERE expires_at < ?1;");
    purge.bind_int64(1, now_epoch_sec);
    purge.step_done();

    Statement sel(db_, R"sql(
      SELECT nonce, purpose, guild_id, discord_user_id, repo_full_name, issues_channel_id, prs_channel_id, expires_at
      FROM pending_verifications
      WHERE nonce = ?1;
    )sql");
    sel.bind_text(1, nonce);

    std::optional<PendingVerification> found;
    if (sel.step_row()) {
      PendingVerification pv;
      pv.nonce = sel.col_text(0);
      pv.purpose = sel.col_text(1);
      pv.guild_id = sel.col_uint64(2);
      pv.discord_user_id = sel.col_uint64(3);
      pv.repo_full_name = sel.col_text(4);
      if (!sel.col_is_null(5)) {
        pv.issues_channel_id = sel.col_uint64(5);
      }
      if (!sel.col_is_null(6)) {
        pv.prs_channel_id = sel.col_uint64(6);
      }
      pv.expires_at = sel.col_int64(7);
      found = std::move(pv);
    }

    if (found.has_value()) {
      Statement del(db_, "DELETE FROM pending_verifications WHERE nonce = ?1;");
      del.bind_text(1, nonce);
      del.step_done();
    }

    exec_sql("COMMIT;");
    return found;
  } catch (const std::exception& ex) {
    Logger::error(std::string("[sqlite] consume_pending_verification failed; rolling back: ") +
                  ex.what());
    sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    throw;
  } catch (...) {
    Logger::error("[sqlite] consume_pending_verification failed with unknown error; rolling back");
    sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    throw;
  }
}

void SqliteSyncDatabase::upsert_linked_user(const LinkedGitHubUser& user) {
  std::lock_guard<std::mutex> lock(mtx_);
  const int64_t now = current_epoch_seconds();
  Statement st(db_, R"sql(
    INSERT INTO linked_github_users (discord_user_id, github_login, access_token, refresh_token, expires_at, updated_at)
    VALUES (?1, ?2, ?3, ?4, ?5, ?6)
    ON CONFLICT(discord_user_id) DO UPDATE SET
      github_login = excluded.github_login,
      access_token = excluded.access_token,
      refresh_token = CASE
        WHEN excluded.refresh_token != '' THEN excluded.refresh_token
        ELSE linked_github_users.refresh_token
      END,
      expires_at = excluded.expires_at,
      updated_at = excluded.updated_at;
  )sql");
  st.bind_uint64(1, user.discord_user_id);
  st.bind_text(2, user.github_login);
  st.bind_text(3, user.access_token);
  st.bind_text(4, user.refresh_token);
  st.bind_int64(5, user.expires_at);
  st.bind_int64(6, user.updated_at > 0 ? user.updated_at : now);
  st.step_done();
}

std::optional<LinkedGitHubUser> SqliteSyncDatabase::find_linked_user(uint64_t discord_user_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT discord_user_id, github_login, access_token, refresh_token, expires_at, updated_at
    FROM linked_github_users
    WHERE discord_user_id = ?1;
  )sql");
  st.bind_uint64(1, discord_user_id);
  if (st.step_row()) {
    LinkedGitHubUser u;
    u.discord_user_id = st.col_uint64(0);
    u.github_login = st.col_text(1);
    u.access_token = st.col_text(2);
    u.refresh_token = st.col_text(3);
    u.expires_at = st.col_int64(4);
    u.updated_at = st.col_int64(5);
    return u;
  }
  return std::nullopt;
}

void SqliteSyncDatabase::delete_linked_user(uint64_t discord_user_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, "DELETE FROM linked_github_users WHERE discord_user_id = ?1;");
  st.bind_uint64(1, discord_user_id);
  st.step_done();
}

void SqliteSyncDatabase::delete_thread(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  exec_sql("BEGIN IMMEDIATE;");
  try {
    {
      Statement del_msgs(db_, "DELETE FROM synced_messages WHERE thread_id = ?1;");
      del_msgs.bind_uint64(1, thread_id);
      del_msgs.step_done();
    }
    {
      Statement del_th(db_, "DELETE FROM synced_threads WHERE thread_id = ?1;");
      del_th.bind_uint64(1, thread_id);
      del_th.step_done();
    }
    exec_sql("COMMIT;");
    Logger::debug(
        "[sqlite] Deleted synced thread and messages (thread=" + std::to_string(thread_id) + ")");
  } catch (const std::exception& ex) {
    Logger::error("[sqlite] delete_thread failed for thread=" + std::to_string(thread_id) +
                  "; rolling back: " + ex.what());
    sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    throw;
  } catch (...) {
    Logger::error("[sqlite] delete_thread failed for thread=" + std::to_string(thread_id) +
                  " with unknown error; rolling back");
    sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, nullptr);
    throw;
  }
}

void SqliteSyncDatabase::delete_message(uint64_t discord_msg_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, "DELETE FROM synced_messages WHERE discord_message_id = ?1;");
  st.bind_uint64(1, discord_msg_id);
  st.step_done();
}

void SqliteSyncDatabase::delete_route(uint64_t guild_id, const std::string& repo_full_name,
                                      std::optional<EntityType> type) {
  std::lock_guard<std::mutex> lock(mtx_);
  if (type.has_value()) {
    Statement st(db_, R"sql(
      DELETE FROM channel_routes
      WHERE guild_id = ?1 AND repo_full_name = ?2 AND entity_type = ?3;
    )sql");
    st.bind_uint64(1, guild_id);
    st.bind_text(2, repo_full_name);
    st.bind_text(3, entity_type_to_string(*type));
    st.step_done();
  } else {
    Statement st(db_, R"sql(
      DELETE FROM channel_routes
      WHERE guild_id = ?1 AND repo_full_name = ?2;
    )sql");
    st.bind_uint64(1, guild_id);
    st.bind_text(2, repo_full_name);
    st.step_done();
  }
  Logger::debug("[sqlite] Deleted channel route(s) for " + repo_full_name +
                " (guild=" + std::to_string(guild_id) + ")");
}

void SqliteSyncDatabase::delete_binding_if_unused(uint64_t guild_id,
                                                  const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement count_st(db_, R"sql(
    SELECT COUNT(*) FROM channel_routes WHERE guild_id = ?1 AND repo_full_name = ?2 AND enabled = 1;
  )sql");
  count_st.bind_uint64(1, guild_id);
  count_st.bind_text(2, repo_full_name);
  int remaining = 0;
  if (count_st.step_row()) {
    remaining = count_st.col_int(0);
  }
  if (remaining == 0) {
    Statement del(db_, R"sql(
      DELETE FROM repo_bindings WHERE guild_id = ?1 AND repo_full_name = ?2;
    )sql");
    del.bind_uint64(1, guild_id);
    del.bind_text(2, repo_full_name);
    del.step_done();
    Logger::debug("[sqlite] Removed unused repo binding: " + repo_full_name +
                  " (guild=" + std::to_string(guild_id) + ")");
  }
}

std::optional<OutboxJob> SqliteSyncDatabase::claim_next_ready_job(int64_t now_epoch_sec,
                                                                  int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT j.id, j.ordering_key, j.platform, j.action, j.payload_json, j.attempts, j.next_run_at,
           j.last_error, j.created_at, j.guild_id, j.repo_full_name
    FROM outbox_jobs j
    WHERE j.id = (
      SELECT MIN(j2.id) FROM outbox_jobs j2
      WHERE j2.ordering_key = j.ordering_key AND j2.attempts < ?1
    )
    AND j.attempts < ?1
    AND j.next_run_at <= ?2
    ORDER BY j.next_run_at ASC, j.id ASC
    LIMIT 1;
  )sql");
  st.bind_int(1, max_attempts);
  st.bind_int64(2, now_epoch_sec);
  if (!st.step_row()) {
    return std::nullopt;
  }
  return read_outbox_job(st);
}

void SqliteSyncDatabase::complete_job(int64_t job_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, "DELETE FROM outbox_jobs WHERE id = ?1;");
  st.bind_int64(1, job_id);
  st.step_done();
}

size_t SqliteSyncDatabase::pending_job_count(std::optional<uint64_t> guild_id,
                                             const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT COUNT(*) FROM outbox_jobs
    WHERE (?1 = 0 OR guild_id = ?2)
      AND (?3 = 0 OR LOWER(repo_full_name) = LOWER(?4));
  )sql");
  st.bind_int(1, guild_id.has_value() ? 1 : 0);
  st.bind_uint64(2, guild_id.value_or(0));
  st.bind_int(3, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(4, repo_full_name.value_or(""));
  if (st.step_row()) {
    return static_cast<size_t>(st.col_int64(0));
  }
  return 0;
}

size_t SqliteSyncDatabase::failed_job_count(int max_attempts, std::optional<uint64_t> guild_id,
                                            const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT COUNT(*) FROM outbox_jobs
    WHERE attempts >= ?1
      AND (?2 = 0 OR guild_id = ?3)
      AND (?4 = 0 OR LOWER(repo_full_name) = LOWER(?5));
  )sql");
  st.bind_int(1, max_attempts);
  st.bind_int(2, guild_id.has_value() ? 1 : 0);
  st.bind_uint64(3, guild_id.value_or(0));
  st.bind_int(4, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(5, repo_full_name.value_or(""));
  if (st.step_row()) {
    return static_cast<size_t>(st.col_int64(0));
  }
  return 0;
}

std::vector<OutboxJob> SqliteSyncDatabase::find_failed_jobs(
    int max_attempts, size_t limit, std::optional<uint64_t> guild_id,
    const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT id, ordering_key, platform, action, payload_json, attempts, next_run_at, last_error,
           created_at, guild_id, repo_full_name
    FROM outbox_jobs
    WHERE attempts >= ?1
      AND (?2 = 0 OR guild_id = ?3)
      AND (?4 = 0 OR LOWER(repo_full_name) = LOWER(?5))
    ORDER BY id DESC
    LIMIT ?6;
  )sql");
  st.bind_int(1, max_attempts);
  st.bind_int(2, guild_id.has_value() ? 1 : 0);
  st.bind_uint64(3, guild_id.value_or(0));
  st.bind_int(4, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(5, repo_full_name.value_or(""));
  st.bind_int64(6, static_cast<int64_t>(limit));

  std::vector<OutboxJob> out;
  while (st.step_row()) {
    out.push_back(read_outbox_job(st));
  }
  return out;
}

std::vector<OutboxJob> SqliteSyncDatabase::find_jobs_without_metadata(size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT id, ordering_key, platform, action, payload_json, attempts, next_run_at, last_error,
           created_at, guild_id, repo_full_name
    FROM outbox_jobs
    WHERE guild_id = 0 OR repo_full_name = ''
    ORDER BY id ASC
    LIMIT ?1;
  )sql");
  st.bind_int64(1, static_cast<int64_t>(limit));

  std::vector<OutboxJob> out;
  while (st.step_row()) {
    out.push_back(read_outbox_job(st));
  }
  return out;
}

void SqliteSyncDatabase::update_job_metadata(int64_t job_id, uint64_t guild_id,
                                             const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    UPDATE outbox_jobs
    SET guild_id = CASE WHEN ?1 != 0 THEN ?1 ELSE guild_id END,
        repo_full_name = CASE WHEN ?2 != '' THEN ?2 ELSE repo_full_name END
    WHERE id = ?3;
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_text(2, repo_full_name);
  st.bind_int64(3, job_id);
  st.step_done();
}

bool SqliteSyncDatabase::retry_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    UPDATE outbox_jobs
    SET attempts = 0, next_run_at = 0, last_error = ''
    WHERE id = ?1 AND guild_id = ?2 AND attempts >= ?3;
  )sql");
  st.bind_int64(1, job_id);
  st.bind_uint64(2, guild_id);
  st.bind_int(3, max_attempts);
  st.step_done();
  return sqlite3_changes(db_) > 0;
}

size_t SqliteSyncDatabase::retry_failed_jobs(uint64_t guild_id, int max_attempts,
                                             const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    UPDATE outbox_jobs
    SET attempts = 0, next_run_at = 0, last_error = ''
    WHERE guild_id = ?1
      AND attempts >= ?2
      AND (?3 = 0 OR LOWER(repo_full_name) = LOWER(?4));
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_int(2, max_attempts);
  st.bind_int(3, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(4, repo_full_name.value_or(""));
  st.step_done();
  return static_cast<size_t>(sqlite3_changes(db_));
}

bool SqliteSyncDatabase::delete_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    DELETE FROM outbox_jobs
    WHERE id = ?1 AND guild_id = ?2 AND attempts >= ?3;
  )sql");
  st.bind_int64(1, job_id);
  st.bind_uint64(2, guild_id);
  st.bind_int(3, max_attempts);
  st.step_done();
  return sqlite3_changes(db_) > 0;
}

size_t SqliteSyncDatabase::delete_failed_jobs(uint64_t guild_id, int max_attempts,
                                              const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    DELETE FROM outbox_jobs
    WHERE guild_id = ?1
      AND attempts >= ?2
      AND (?3 = 0 OR LOWER(repo_full_name) = LOWER(?4));
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_int(2, max_attempts);
  st.bind_int(3, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(4, repo_full_name.value_or(""));
  st.step_done();
  return static_cast<size_t>(sqlite3_changes(db_));
}

int64_t SqliteSyncDatabase::get_repo_sync_checkpoint(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT last_github_synced_at
    FROM sync_checkpoints
    WHERE repo_full_name = ?1;
  )sql");
  st.bind_text(1, repo_full_name);
  if (st.step_row()) {
    return st.col_int64(0);
  }
  return 0;
}

void SqliteSyncDatabase::upsert_repo_sync_checkpoint(const std::string& repo_full_name,
                                                     int64_t epoch_sec) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    INSERT INTO sync_checkpoints (repo_full_name, last_github_synced_at)
    VALUES (?1, ?2)
    ON CONFLICT(repo_full_name) DO UPDATE SET
      last_github_synced_at = MAX(sync_checkpoints.last_github_synced_at, excluded.last_github_synced_at);
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_int64(2, epoch_sec);
  st.step_done();
}

void SqliteSyncDatabase::upsert_role_permission(const RolePermissionRule& rule) {
  std::lock_guard<std::mutex> lock(mtx_);
  const int64_t updated_at = rule.updated_at != 0 ? rule.updated_at : std::time(nullptr);
  Statement st(db_, R"sql(
    INSERT INTO role_permissions
      (guild_id, role_id, repo_full_name, allow_mask, deny_mask, updated_at)
    VALUES (?1, ?2, ?3, ?4, ?5, ?6)
    ON CONFLICT(guild_id, role_id, repo_full_name) DO UPDATE SET
      allow_mask = excluded.allow_mask,
      deny_mask = excluded.deny_mask,
      updated_at = excluded.updated_at;
  )sql");
  st.bind_uint64(1, rule.guild_id);
  st.bind_uint64(2, rule.role_id);
  st.bind_text(3, rule.repo_full_name);
  st.bind_int64(4, static_cast<int64_t>(rule.allow_mask));
  st.bind_int64(5, static_cast<int64_t>(rule.deny_mask));
  st.bind_int64(6, updated_at);
  st.step_done();
}

void SqliteSyncDatabase::delete_role_permission(uint64_t guild_id, uint64_t role_id,
                                                const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    DELETE FROM role_permissions
    WHERE guild_id = ?1 AND role_id = ?2 AND repo_full_name = ?3;
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_uint64(2, role_id);
  st.bind_text(3, repo_full_name);
  st.step_done();
}

std::vector<RolePermissionRule> SqliteSyncDatabase::find_role_permissions_by_guild(
    uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  Statement st(db_, R"sql(
    SELECT guild_id, role_id, repo_full_name, allow_mask, deny_mask, updated_at
    FROM role_permissions
    WHERE guild_id = ?1
    ORDER BY role_id ASC, repo_full_name ASC;
  )sql");
  st.bind_uint64(1, guild_id);
  std::vector<RolePermissionRule> result;
  while (st.step_row()) {
    RolePermissionRule r;
    r.guild_id = st.col_uint64(0);
    r.role_id = st.col_uint64(1);
    r.repo_full_name = st.col_text(2);
    r.allow_mask = static_cast<uint32_t>(st.col_int64(3));
    r.deny_mask = static_cast<uint32_t>(st.col_int64(4));
    r.updated_at = st.col_int64(5);
    result.push_back(std::move(r));
  }
  return result;
}

}  // namespace syncbot
