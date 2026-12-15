#include "storage/PostgresSyncDatabase.hpp"

#include <libpq-fe.h>

#include <cctype>
#include <charconv>
#include <ctime>
#include <deque>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "logging/Logger.hpp"
#include "models/EnumCodec.hpp"

namespace syncbot {
namespace {

[[noreturn]] void throw_pg_error(const std::string& msg) {
  Logger::error("[postgres] " + msg);
  throw std::runtime_error(msg);
}

bool starts_with_icase(std::string_view s, std::string_view prefix) {
  if (s.size() < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(s[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

std::string to_lower_ascii(std::string_view s) {
  std::string out(s);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string url_decode(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (std::size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      const int hi = hex_val(s[i + 1]);
      const int lo = hex_val(s[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

class PgResultPtr {
public:
  explicit PgResultPtr(PGresult* res = nullptr) noexcept : res_(res) {}
  ~PgResultPtr() {
    if (res_) {
      PQclear(res_);
    }
  }

  PgResultPtr(const PgResultPtr&) = delete;
  PgResultPtr& operator=(const PgResultPtr&) = delete;

  PgResultPtr(PgResultPtr&& other) noexcept : res_(other.res_) { other.res_ = nullptr; }
  PgResultPtr& operator=(PgResultPtr&& other) noexcept {
    if (this != &other) {
      if (res_) {
        PQclear(res_);
      }
      res_ = other.res_;
      other.res_ = nullptr;
    }
    return *this;
  }

  PGresult* get() const noexcept { return res_; }

  int rows() const { return res_ ? PQntuples(res_) : 0; }
  bool is_null(int row, int col) const { return PQgetisnull(res_, row, col) != 0; }

  std::string col_text(int row, int col) const {
    if (is_null(row, col)) {
      return {};
    }
    const char* val = PQgetvalue(res_, row, col);
    const int len = PQgetlength(res_, row, col);
    return val ? std::string(val, static_cast<std::size_t>(len)) : std::string{};
  }

  int64_t col_int64(int row, int col) const {
    if (is_null(row, col)) {
      return 0;
    }
    const std::string s = col_text(row, col);
    if (s.empty()) {
      return 0;
    }
    int64_t v = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
      throw_pg_error("Invalid signed integer value from PostgreSQL: '" + s + "'");
    }
    return v;
  }

  uint64_t col_uint64(int row, int col) const {
    if (is_null(row, col)) {
      return 0;
    }
    const std::string s = col_text(row, col);
    if (s.empty()) {
      return 0;
    }
    uint64_t v = 0;
    const auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (ec != std::errc{} || ptr != s.data() + s.size()) {
      throw_pg_error("Invalid unsigned integer value from PostgreSQL: '" + s + "'");
    }
    return v;
  }

  int col_int(int row, int col) const { return static_cast<int>(col_int64(row, col)); }

  size_t affected_rows() const {
    if (!res_) {
      return 0;
    }
    const char* tuples = PQcmdTuples(res_);
    if (tuples == nullptr || *tuples == '\0') {
      return 0;
    }
    size_t count = 0;
    const std::string_view sv(tuples);
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), count);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
      return 0;
    }
    return count;
  }

private:
  PGresult* res_ = nullptr;
};

class PgParams {
public:
  void add_text(std::string val) {
    storage_.push_back(std::move(val));
    ptrs_.push_back(storage_.back().c_str());
  }

  void add_int(int val) { add_text(std::to_string(val)); }
  void add_int64(int64_t val) { add_text(std::to_string(val)); }
  void add_uint64(uint64_t val) { add_text(std::to_string(val)); }

  void add_null() { ptrs_.push_back(nullptr); }

  PgResultPtr exec(PGconn* conn, const char* sql) const {
    PgResultPtr res(PQexecParams(conn, sql, static_cast<int>(ptrs_.size()), nullptr,
                                 ptrs_.empty() ? nullptr : ptrs_.data(), nullptr, nullptr, 0));
    if (!res.get()) {
      throw_pg_error(std::string("PostgreSQL out of memory executing query: ") +
                     PQerrorMessage(conn));
    }
    const ExecStatusType st = PQresultStatus(res.get());
    if (st != PGRES_COMMAND_OK && st != PGRES_TUPLES_OK) {
      throw_pg_error(std::string("PostgreSQL query failed: ") + PQresultErrorMessage(res.get()));
    }
    return res;
  }

private:
  // std::deque keeps c_str() pointers stable across push_back calls.
  std::deque<std::string> storage_;
  std::vector<const char*> ptrs_;
};

RepoBinding read_binding(const PgResultPtr& res, int row) {
  RepoBinding b;
  b.guild_id = res.col_uint64(row, 0);
  b.repo_full_name = res.col_text(row, 1);
  b.auth_mode = auth_mode_from_string(res.col_text(row, 2));
  if (!res.is_null(row, 3)) {
    b.installation_id = res.col_int64(row, 3);
  }
  b.verified_by_discord_user = res.col_uint64(row, 4);
  b.created_at = res.col_int64(row, 5);
  b.updated_at = res.col_int64(row, 6);
  return b;
}

ChannelRoute read_route(const PgResultPtr& res, int row) {
  ChannelRoute r;
  r.guild_id = res.col_uint64(row, 0);
  r.repo_full_name = res.col_text(row, 1);
  r.entity_type = entity_type_from_string(res.col_text(row, 2));
  r.forum_channel_id = res.col_uint64(row, 3);
  r.enabled = res.col_int(row, 4) != 0;
  return r;
}

SyncedThread read_thread(const PgResultPtr& res, int row) {
  SyncedThread t;
  t.thread_id = res.col_uint64(row, 0);
  t.guild_id = res.col_uint64(row, 1);
  t.forum_channel_id = res.col_uint64(row, 2);
  t.repo_full_name = res.col_text(row, 3);
  t.number = res.col_int(row, 4);
  t.entity_type = entity_type_from_string(res.col_text(row, 5));
  t.state = issue_state_from_string(res.col_text(row, 6));
  t.title = res.col_text(row, 7);
  t.applied_tags_json = res.col_text(row, 8);
  t.creator_discord_id = res.col_uint64(row, 9);
  t.last_discord_message_id = res.col_uint64(row, 10);
  t.head_sha = res.col_text(row, 11);
  return t;
}

SyncedMessage read_message(const PgResultPtr& res, int row) {
  SyncedMessage m;
  m.discord_message_id = res.col_uint64(row, 0);
  m.thread_id = res.col_uint64(row, 1);
  if (!res.is_null(row, 2)) {
    m.github_comment_id = res.col_int64(row, 2);
  }
  if (!res.is_null(row, 3)) {
    m.webhook_id = res.col_uint64(row, 3);
  }
  m.is_starter = res.col_int(row, 4) != 0;
  m.content_hash = res.col_text(row, 5);
  m.author_discord_id = res.col_uint64(row, 6);
  m.posted_via_user_oauth = res.col_int(row, 7) != 0;
  m.author_username = res.col_text(row, 8);
  m.author_avatar_url = res.col_text(row, 9);
  return m;
}

OutboxJob read_outbox_job(const PgResultPtr& res, int row) {
  OutboxJob job;
  job.id = res.col_int64(row, 0);
  job.ordering_key = res.col_text(row, 1);
  job.platform = target_platform_from_string(res.col_text(row, 2));
  job.action = outbox_action_from_string(res.col_text(row, 3));
  job.payload_json = res.col_text(row, 4);
  job.attempts = res.col_int(row, 5);
  job.next_run_at = res.col_int64(row, 6);
  job.last_error = res.col_text(row, 7);
  job.created_at = res.col_int64(row, 8);
  job.guild_id = res.col_uint64(row, 9);
  job.repo_full_name = res.col_text(row, 10);
  return job;
}

}  // namespace

struct PostgresSyncDatabase::Impl {
  PGconn* conn = nullptr;
  bool schema_initialized = false;
};

PostgresConnectionConfig parse_postgres_uri(const std::string& uri) {
  std::string_view sv(uri);
  std::string scheme;
  if (starts_with_icase(sv, "postgres://")) {
    scheme = "postgres://";
    sv.remove_prefix(11);
  } else if (starts_with_icase(sv, "postgresql://")) {
    scheme = "postgresql://";
    sv.remove_prefix(13);
  } else {
    throw_pg_error("Invalid PostgreSQL URI scheme (expected postgres:// or postgresql://)");
  }

  if (const auto frag = sv.find('#'); frag != std::string_view::npos) {
    sv = sv.substr(0, frag);
  }

  std::string_view query;
  if (const auto qpos = sv.find('?'); qpos != std::string_view::npos) {
    query = sv.substr(qpos + 1);
    sv = sv.substr(0, qpos);
  }

  const auto slash = sv.find('/');
  if (slash == std::string_view::npos) {
    throw_pg_error("PostgreSQL URI must include a database name (postgresql://.../database)");
  }
  const std::string_view authority = sv.substr(0, slash);
  const std::string_view db_part = sv.substr(slash + 1);
  if (db_part.empty()) {
    throw_pg_error("PostgreSQL URI database name cannot be empty");
  }

  PostgresConnectionConfig cfg;
  cfg.database = url_decode(db_part);

  std::string_view hostport = authority;
  if (const auto at = authority.rfind('@'); at != std::string_view::npos) {
    const std::string_view userinfo = authority.substr(0, at);
    hostport = authority.substr(at + 1);
    if (const auto colon = userinfo.find(':'); colon != std::string_view::npos) {
      cfg.user = url_decode(userinfo.substr(0, colon));
      cfg.password = url_decode(userinfo.substr(colon + 1));
    } else {
      cfg.user = url_decode(userinfo);
    }
  }

  if (hostport.empty()) {
    throw_pg_error("PostgreSQL URI must include a hostname");
  }

  if (hostport.front() == '[') {
    const auto rbracket = hostport.find(']');
    if (rbracket == std::string_view::npos) {
      throw_pg_error("Malformed IPv6 host in PostgreSQL URI");
    }
    cfg.host = std::string(hostport.substr(1, rbracket - 1));
    const std::string_view rest = hostport.substr(rbracket + 1);
    if (!rest.empty()) {
      if (rest.front() != ':' || rest.size() == 1) {
        throw_pg_error("Malformed port in PostgreSQL URI");
      }
      unsigned int p = 0;
      const auto* b = rest.data() + 1;
      const auto* e = rest.data() + rest.size();
      const auto [ptr, ec] = std::from_chars(b, e, p);
      if (ec != std::errc{} || ptr != e || p == 0 || p > 65535) {
        throw_pg_error("Invalid PostgreSQL port in URI");
      }
      cfg.port = static_cast<uint16_t>(p);
    }
  } else if (const auto colon = hostport.rfind(':'); colon != std::string_view::npos) {
    cfg.host = std::string(hostport.substr(0, colon));
    const std::string_view port_sv = hostport.substr(colon + 1);
    if (port_sv.empty()) {
      throw_pg_error("Empty port in PostgreSQL URI");
    }
    unsigned int p = 0;
    const auto [ptr, ec] = std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), p);
    if (ec != std::errc{} || ptr != port_sv.data() + port_sv.size() || p == 0 || p > 65535) {
      throw_pg_error("Invalid PostgreSQL port in URI");
    }
    cfg.port = static_cast<uint16_t>(p);
  } else {
    cfg.host = std::string(hostport);
  }

  bool has_connect_timeout = false;
  std::size_t pos = 0;
  while (pos < query.size()) {
    const auto amp = query.find('&', pos);
    const std::string_view pair =
        (amp == std::string_view::npos) ? query.substr(pos) : query.substr(pos, amp - pos);
    if (!pair.empty()) {
      const auto eq = pair.find('=');
      const std::string key =
          to_lower_ascii(eq == std::string_view::npos ? pair : pair.substr(0, eq));
      const std::string val = eq == std::string_view::npos ? "" : url_decode(pair.substr(eq + 1));
      if (key == "sslmode" || key == "ssl-mode" || key == "ssl_mode") {
        cfg.ssl_mode = to_lower_ascii(val);
      } else if (key == "connect_timeout" || key == "connect-timeout") {
        has_connect_timeout = true;
        unsigned int secs = 0;
        const auto [ptr, ec] = std::from_chars(val.data(), val.data() + val.size(), secs);
        if (ec == std::errc{} && ptr == val.data() + val.size() && secs > 0) {
          cfg.connect_timeout_sec = secs;
        }
      }
    }
    if (amp == std::string_view::npos) {
      break;
    }
    pos = amp + 1;
  }

  cfg.normalized_uri = scheme + std::string(sv);
  if (!query.empty()) {
    cfg.normalized_uri += "?" + std::string(query);
    if (!has_connect_timeout) {
      cfg.normalized_uri += "&connect_timeout=" + std::to_string(cfg.connect_timeout_sec);
    }
  } else {
    cfg.normalized_uri += "?connect_timeout=" + std::to_string(cfg.connect_timeout_sec);
  }

  return cfg;
}

PostgresSyncDatabase::PostgresSyncDatabase(std::string uri)
    : config_(parse_postgres_uri(uri)), impl_(std::make_unique<Impl>()) {
}

PostgresSyncDatabase::~PostgresSyncDatabase() {
  shutdown();
}

void PostgresSyncDatabase::connect_locked() {
  if (impl_->conn != nullptr) {
    PQfinish(impl_->conn);
    impl_->conn = nullptr;
  }

  PGconn* conn = PQconnectdb(config_.normalized_uri.c_str());
  if (!conn) {
    throw_pg_error("PostgreSQL PQconnectdb returned null");
  }
  if (PQstatus(conn) != CONNECTION_OK) {
    std::string err = PQerrorMessage(conn);
    PQfinish(conn);
    Logger::error("[postgres] Failed to connect to " + config_.host + ":" +
                  std::to_string(config_.port) + "/" + config_.database + ": " + err);
    throw std::runtime_error("Failed to connect to PostgreSQL at " + config_.host + ":" +
                             std::to_string(config_.port) + "/" + config_.database + ": " + err);
  }

  impl_->conn = conn;
  exec_sql("SET TIME ZONE 'UTC'");
  Logger::info("[postgres] Connected to PostgreSQL at " + config_.host + ":" +
               std::to_string(config_.port) + "/" + config_.database);
}

void PostgresSyncDatabase::ensure_connected() {
  if (impl_->conn != nullptr && PQstatus(impl_->conn) == CONNECTION_OK) {
    PgResultPtr ping(PQexec(impl_->conn, ""));
    if (ping.get() && PQresultStatus(ping.get()) == PGRES_EMPTY_QUERY) {
      return;
    }
  }
  if (!impl_->schema_initialized) {
    throw_pg_error("PostgreSQL database is not initialized");
  }
  if (impl_->conn != nullptr) {
    Logger::warn("[postgres] Database connection lost; reconnecting to " + config_.host + ":" +
                 std::to_string(config_.port));
  }
  connect_locked();
}

void PostgresSyncDatabase::exec_sql(const char* sql) {
  PgResultPtr res(PQexec(impl_->conn, sql));
  if (!res.get()) {
    const std::string err = PQerrorMessage(impl_->conn);
    Logger::error("[postgres] exec_sql failed: " + err);
    throw std::runtime_error("PostgreSQL exec_sql failed: " + err);
  }
  const ExecStatusType st = PQresultStatus(res.get());
  if (st != PGRES_COMMAND_OK && st != PGRES_TUPLES_OK && st != PGRES_EMPTY_QUERY) {
    const std::string err = PQresultErrorMessage(res.get());
    Logger::error("[postgres] Query failed: " + err);
    throw std::runtime_error("PostgreSQL query failed: " + err);
  }
}

void PostgresSyncDatabase::initialize() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (impl_->schema_initialized) {
    return;
  }

  connect_locked();

  static constexpr const char* kCreateTables[] = {
      R"sql(
        CREATE TABLE IF NOT EXISTS repo_bindings (
          guild_id NUMERIC(20,0) NOT NULL,
          repo_full_name TEXT NOT NULL,
          auth_mode TEXT NOT NULL,
          installation_id BIGINT NULL,
          verified_by_discord_user NUMERIC(20,0) NOT NULL DEFAULT 0,
          created_at BIGINT NOT NULL,
          updated_at BIGINT NOT NULL,
          PRIMARY KEY (guild_id, repo_full_name)
        );
        CREATE INDEX IF NOT EXISTS idx_repo_bindings_repo ON repo_bindings(repo_full_name);
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS channel_routes (
          guild_id NUMERIC(20,0) NOT NULL,
          repo_full_name TEXT NOT NULL,
          entity_type TEXT NOT NULL,
          forum_channel_id NUMERIC(20,0) NOT NULL,
          enabled INTEGER NOT NULL DEFAULT 1,
          PRIMARY KEY (guild_id, repo_full_name, entity_type)
        );
        CREATE INDEX IF NOT EXISTS idx_routes_repo_type
          ON channel_routes(repo_full_name, entity_type, enabled);
        CREATE INDEX IF NOT EXISTS idx_routes_forum
          ON channel_routes(forum_channel_id);
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS repo_installations (
          repo_full_name TEXT PRIMARY KEY,
          installation_id BIGINT NOT NULL,
          updated_at BIGINT NOT NULL
        );
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS synced_threads (
          thread_id NUMERIC(20,0) PRIMARY KEY,
          guild_id NUMERIC(20,0) NOT NULL,
          forum_channel_id NUMERIC(20,0) NOT NULL,
          repo_full_name TEXT NOT NULL,
          number INTEGER NOT NULL,
          entity_type TEXT NOT NULL,
          state TEXT NOT NULL DEFAULT 'open',
          title TEXT NOT NULL,
          applied_tags_json TEXT NOT NULL,
          creator_discord_id NUMERIC(20,0) NOT NULL DEFAULT 0,
          last_discord_message_id NUMERIC(20,0) NOT NULL DEFAULT 0,
          head_sha TEXT NOT NULL DEFAULT '',
          CONSTRAINT uq_threads_repo_num_forum UNIQUE (repo_full_name, number, forum_channel_id)
        );
        CREATE INDEX IF NOT EXISTS idx_threads_repo_num ON synced_threads(repo_full_name, number);
        CREATE INDEX IF NOT EXISTS idx_threads_guild ON synced_threads(guild_id);
        CREATE INDEX IF NOT EXISTS idx_threads_state ON synced_threads(state);
      )sql",
      R"sql(
        ALTER TABLE synced_threads ADD COLUMN IF NOT EXISTS creator_discord_id NUMERIC(20,0) NOT NULL DEFAULT 0;
        ALTER TABLE synced_threads ADD COLUMN IF NOT EXISTS last_discord_message_id NUMERIC(20,0) NOT NULL DEFAULT 0;
        ALTER TABLE synced_threads ADD COLUMN IF NOT EXISTS head_sha TEXT NOT NULL DEFAULT '';
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS synced_messages (
          discord_message_id NUMERIC(20,0) PRIMARY KEY,
          thread_id NUMERIC(20,0) NOT NULL REFERENCES synced_threads(thread_id) ON DELETE CASCADE,
          github_comment_id BIGINT NULL,
          webhook_id NUMERIC(20,0) NULL,
          is_starter INTEGER NOT NULL DEFAULT 0,
          content_hash TEXT NOT NULL,
          author_discord_id NUMERIC(20,0) NOT NULL DEFAULT 0,
          posted_via_user_oauth INTEGER NOT NULL DEFAULT 0,
          author_username TEXT NOT NULL DEFAULT '',
          author_avatar_url TEXT NOT NULL DEFAULT ''
        );
        CREATE INDEX IF NOT EXISTS idx_messages_thread ON synced_messages(thread_id);
        CREATE INDEX IF NOT EXISTS idx_messages_github ON synced_messages(github_comment_id);
      )sql",
      R"sql(
        ALTER TABLE synced_messages ADD COLUMN IF NOT EXISTS author_discord_id NUMERIC(20,0) NOT NULL DEFAULT 0;
        ALTER TABLE synced_messages ADD COLUMN IF NOT EXISTS posted_via_user_oauth INTEGER NOT NULL DEFAULT 0;
        ALTER TABLE synced_messages ADD COLUMN IF NOT EXISTS author_username TEXT NOT NULL DEFAULT '';
        ALTER TABLE synced_messages ADD COLUMN IF NOT EXISTS author_avatar_url TEXT NOT NULL DEFAULT '';
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS forum_webhooks (
          forum_channel_id NUMERIC(20,0) PRIMARY KEY,
          webhook_id NUMERIC(20,0) NOT NULL,
          webhook_token TEXT NOT NULL
        );
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS tag_mappings (
          forum_channel_id NUMERIC(20,0) NOT NULL,
          github_label TEXT NOT NULL,
          discord_tag_id NUMERIC(20,0) NOT NULL,
          PRIMARY KEY (forum_channel_id, github_label)
        );
        CREATE INDEX IF NOT EXISTS idx_tag_mappings_discord
          ON tag_mappings(forum_channel_id, discord_tag_id);
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS pending_verifications (
          nonce TEXT PRIMARY KEY,
          purpose TEXT NOT NULL DEFAULT 'bind',
          guild_id NUMERIC(20,0) NOT NULL,
          discord_user_id NUMERIC(20,0) NOT NULL,
          repo_full_name TEXT NOT NULL,
          issues_channel_id NUMERIC(20,0) NULL,
          prs_channel_id NUMERIC(20,0) NULL,
          expires_at BIGINT NOT NULL
        );
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS linked_github_users (
          discord_user_id NUMERIC(20,0) PRIMARY KEY,
          github_login TEXT NOT NULL,
          access_token TEXT NOT NULL,
          refresh_token TEXT NOT NULL,
          expires_at BIGINT NOT NULL DEFAULT 0,
          updated_at BIGINT NOT NULL
        );
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS sync_checkpoints (
          repo_full_name TEXT PRIMARY KEY,
          last_github_synced_at BIGINT NOT NULL DEFAULT 0
        );
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS outbox_jobs (
          id BIGSERIAL PRIMARY KEY,
          guild_id NUMERIC(20,0) NOT NULL DEFAULT 0,
          repo_full_name TEXT NOT NULL DEFAULT '',
          ordering_key TEXT NOT NULL,
          platform TEXT NOT NULL,
          action TEXT NOT NULL,
          payload_json TEXT NOT NULL,
          attempts INTEGER NOT NULL DEFAULT 0,
          next_run_at BIGINT NOT NULL DEFAULT 0,
          last_error TEXT NOT NULL DEFAULT '',
          created_at BIGINT NOT NULL
        );
        CREATE INDEX IF NOT EXISTS idx_outbox_ready ON outbox_jobs(next_run_at, id);
        CREATE INDEX IF NOT EXISTS idx_outbox_ordering ON outbox_jobs(ordering_key, id);
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS role_permissions (
          guild_id NUMERIC(20,0) NOT NULL,
          role_id NUMERIC(20,0) NOT NULL,
          repo_full_name TEXT NOT NULL DEFAULT '',
          allow_mask BIGINT NOT NULL DEFAULT 0,
          deny_mask BIGINT NOT NULL DEFAULT 0,
          updated_at BIGINT NOT NULL,
          PRIMARY KEY (guild_id, role_id, repo_full_name)
        );
        CREATE INDEX IF NOT EXISTS idx_role_perms_guild ON role_permissions(guild_id);
      )sql",
  };

  for (const char* ddl : kCreateTables) {
    exec_sql(ddl);
  }

  exec_sql(
      "ALTER TABLE outbox_jobs ADD COLUMN IF NOT EXISTS guild_id NUMERIC(20,0) NOT NULL DEFAULT 0;"
      "ALTER TABLE outbox_jobs ADD COLUMN IF NOT EXISTS repo_full_name TEXT NOT NULL DEFAULT '';"
      "CREATE INDEX IF NOT EXISTS idx_outbox_guild_repo ON outbox_jobs(guild_id, repo_full_name);");

  impl_->schema_initialized = true;
  Logger::info("[postgres] Schema verified");
}

void PostgresSyncDatabase::shutdown() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (impl_ && impl_->conn != nullptr) {
    PQfinish(impl_->conn);
    impl_->conn = nullptr;
  }
  if (impl_) {
    impl_->schema_initialized = false;
  }
}

void PostgresSyncDatabase::insert(const RepoBinding& binding) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  const int64_t now = std::time(nullptr);
  const int64_t created_at = binding.created_at != 0 ? binding.created_at : now;
  const int64_t updated_at = binding.updated_at != 0 ? binding.updated_at : now;

  PgParams p;
  p.add_uint64(binding.guild_id);
  p.add_text(binding.repo_full_name);
  p.add_text(auth_mode_to_string(binding.auth_mode));
  if (binding.installation_id.has_value()) {
    p.add_int64(*binding.installation_id);
  } else {
    p.add_null();
  }
  p.add_uint64(binding.verified_by_discord_user);
  p.add_int64(created_at);
  p.add_int64(updated_at);

  p.exec(impl_->conn, R"sql(
    INSERT INTO repo_bindings
      (guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at)
    VALUES ($1, $2, $3, $4, $5, $6, $7)
    ON CONFLICT (guild_id, repo_full_name) DO UPDATE SET
      auth_mode = EXCLUDED.auth_mode,
      installation_id = EXCLUDED.installation_id,
      verified_by_discord_user = EXCLUDED.verified_by_discord_user,
      updated_at = EXCLUDED.updated_at
  )sql");
}

void PostgresSyncDatabase::insert(const ChannelRoute& route) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(route.guild_id);
  p.add_text(route.repo_full_name);
  p.add_text(entity_type_to_string(route.entity_type));
  p.add_uint64(route.forum_channel_id);
  p.add_int(route.enabled ? 1 : 0);

  p.exec(impl_->conn, R"sql(
    INSERT INTO channel_routes (guild_id, repo_full_name, entity_type, forum_channel_id, enabled)
    VALUES ($1, $2, $3, $4, $5)
    ON CONFLICT (guild_id, repo_full_name, entity_type) DO UPDATE SET
      forum_channel_id = EXCLUDED.forum_channel_id,
      enabled = EXCLUDED.enabled
  )sql");
}

void PostgresSyncDatabase::insert(const SyncedThread& thread) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(thread.thread_id);
  p.add_uint64(thread.guild_id);
  p.add_uint64(thread.forum_channel_id);
  p.add_text(thread.repo_full_name);
  p.add_int(thread.number);
  p.add_text(entity_type_to_string(thread.entity_type));
  p.add_text(issue_state_to_string(thread.state));
  p.add_text(thread.title);
  p.add_text(thread.applied_tags_json);
  p.add_uint64(thread.creator_discord_id);
  p.add_uint64(thread.last_discord_message_id);
  p.add_text(thread.head_sha);

  p.exec(impl_->conn, R"sql(
    INSERT INTO synced_threads
      (thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title,
       applied_tags_json, creator_discord_id, last_discord_message_id, head_sha)
    VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10, $11, $12)
    ON CONFLICT (thread_id) DO UPDATE SET
      state = EXCLUDED.state,
      title = EXCLUDED.title,
      applied_tags_json = EXCLUDED.applied_tags_json,
      creator_discord_id = CASE
        WHEN synced_threads.creator_discord_id = 0 THEN EXCLUDED.creator_discord_id
        ELSE synced_threads.creator_discord_id
      END,
      last_discord_message_id = GREATEST(synced_threads.last_discord_message_id, EXCLUDED.last_discord_message_id),
      head_sha = CASE
        WHEN EXCLUDED.head_sha <> '' THEN EXCLUDED.head_sha
        ELSE synced_threads.head_sha
      END
  )sql");
}

void PostgresSyncDatabase::insert(const SyncedMessage& message) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(message.discord_message_id);
  p.add_uint64(message.thread_id);
  if (message.github_comment_id.has_value()) {
    p.add_int64(*message.github_comment_id);
  } else {
    p.add_null();
  }
  if (message.webhook_id.has_value()) {
    p.add_uint64(*message.webhook_id);
  } else {
    p.add_null();
  }
  p.add_int(message.is_starter ? 1 : 0);
  p.add_text(message.content_hash);
  p.add_uint64(message.author_discord_id);
  p.add_int(message.posted_via_user_oauth ? 1 : 0);
  p.add_text(message.author_username);
  p.add_text(message.author_avatar_url);

  p.exec(impl_->conn, R"sql(
    INSERT INTO synced_messages
      (discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
       author_discord_id, posted_via_user_oauth, author_username, author_avatar_url)
    VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10)
    ON CONFLICT (discord_message_id) DO UPDATE SET
      thread_id = EXCLUDED.thread_id,
      github_comment_id = EXCLUDED.github_comment_id,
      webhook_id = EXCLUDED.webhook_id,
      is_starter = EXCLUDED.is_starter,
      content_hash = EXCLUDED.content_hash,
      author_discord_id = EXCLUDED.author_discord_id,
      posted_via_user_oauth = EXCLUDED.posted_via_user_oauth,
      author_username = EXCLUDED.author_username,
      author_avatar_url = EXCLUDED.author_avatar_url
  )sql");
}

void PostgresSyncDatabase::insert(const ForumWebhook& webhook) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(webhook.forum_channel_id);
  p.add_uint64(webhook.webhook_id);
  p.add_text(webhook.webhook_token);

  p.exec(impl_->conn, R"sql(
    INSERT INTO forum_webhooks (forum_channel_id, webhook_id, webhook_token)
    VALUES ($1, $2, $3)
    ON CONFLICT (forum_channel_id) DO UPDATE SET
      webhook_id = EXCLUDED.webhook_id,
      webhook_token = EXCLUDED.webhook_token
  )sql");
}

int64_t PostgresSyncDatabase::insert(const OutboxJob& job) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(job.guild_id);
  p.add_text(job.repo_full_name);
  p.add_text(job.ordering_key);
  p.add_text(target_platform_to_string(job.platform));
  p.add_text(outbox_action_to_string(job.action));
  p.add_text(job.payload_json);
  p.add_int(job.attempts);
  p.add_int64(job.next_run_at);
  p.add_text(job.last_error);
  p.add_int64(job.created_at);

  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    INSERT INTO outbox_jobs
      (guild_id, repo_full_name, ordering_key, platform, action, payload_json, attempts,
       next_run_at, last_error, created_at)
    VALUES ($1, $2, $3, $4, $5, $6, $7, $8, $9, $10)
    RETURNING id
  )sql");
  if (res.rows() == 0) {
    throw_pg_error("PostgreSQL INSERT INTO outbox_jobs returned no id");
  }
  return res.col_int64(0, 0);
}

void PostgresSyncDatabase::update(const SyncedThread& thread) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(issue_state_to_string(thread.state));
  p.add_text(thread.title);
  p.add_text(thread.applied_tags_json);
  p.add_uint64(thread.last_discord_message_id);
  p.add_text(thread.head_sha);
  p.add_uint64(thread.thread_id);

  p.exec(impl_->conn, R"sql(
    UPDATE synced_threads
    SET state = $1,
        title = $2,
        applied_tags_json = $3,
        last_discord_message_id = GREATEST(last_discord_message_id, $4),
        head_sha = CASE WHEN $5 <> '' THEN $5 ELSE head_sha END
    WHERE thread_id = $6
  )sql");
}

void PostgresSyncDatabase::update(const SyncedMessage& message) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  if (message.github_comment_id.has_value()) {
    p.add_int64(*message.github_comment_id);
  } else {
    p.add_null();
  }
  if (message.webhook_id.has_value()) {
    p.add_uint64(*message.webhook_id);
  } else {
    p.add_null();
  }
  p.add_text(message.content_hash);
  p.add_uint64(message.author_discord_id);
  p.add_int(message.posted_via_user_oauth ? 1 : 0);
  p.add_text(message.author_username);
  p.add_text(message.author_avatar_url);
  p.add_uint64(message.discord_message_id);

  p.exec(impl_->conn, R"sql(
    UPDATE synced_messages
    SET github_comment_id = $1,
        webhook_id = $2,
        content_hash = $3,
        author_discord_id = $4,
        posted_via_user_oauth = $5,
        author_username = $6,
        author_avatar_url = $7
    WHERE discord_message_id = $8
  )sql");
}

void PostgresSyncDatabase::update_job_retry(int64_t job_id, int attempts, int64_t next_run_at,
                                            const std::string& last_error) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int(attempts);
  p.add_int64(next_run_at);
  p.add_text(last_error);
  p.add_int64(job_id);

  p.exec(impl_->conn, R"sql(
    UPDATE outbox_jobs
    SET attempts = $1, next_run_at = $2, last_error = $3
    WHERE id = $4
  )sql");
}

void PostgresSyncDatabase::upsert_repo_installation(const std::string& repo_full_name,
                                                    int64_t installation_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(repo_full_name);
  p.add_int64(installation_id);
  p.add_int64(std::time(nullptr));

  p.exec(impl_->conn, R"sql(
    INSERT INTO repo_installations (repo_full_name, installation_id, updated_at)
    VALUES ($1, $2, $3)
    ON CONFLICT (repo_full_name) DO UPDATE SET
      installation_id = EXCLUDED.installation_id,
      updated_at = EXCLUDED.updated_at
  )sql");
}

void PostgresSyncDatabase::remove_repo_installation(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(repo_full_name);
  p.exec(impl_->conn, "DELETE FROM repo_installations WHERE repo_full_name = $1");
}

std::optional<int64_t> PostgresSyncDatabase::find_installation_id(
    const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(repo_full_name);
  const PgResultPtr res = p.exec(
      impl_->conn, "SELECT installation_id FROM repo_installations WHERE repo_full_name = $1");
  if (res.rows() > 0) {
    return res.col_int64(0, 0);
  }
  return std::nullopt;
}

std::optional<RepoBinding> PostgresSyncDatabase::find_binding(uint64_t guild_id,
                                                              const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  p.add_text(repo_full_name);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at
    FROM repo_bindings
    WHERE guild_id = $1 AND repo_full_name = $2
  )sql");
  if (res.rows() > 0) {
    return read_binding(res, 0);
  }
  return std::nullopt;
}

std::vector<RepoBinding> PostgresSyncDatabase::find_bindings_by_guild(uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at
    FROM repo_bindings
    WHERE guild_id = $1
    ORDER BY repo_full_name ASC
  )sql");
  std::vector<RepoBinding> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_binding(res, i));
  }
  return out;
}

std::vector<RepoBinding> PostgresSyncDatabase::find_bindings_by_repo(
    const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(repo_full_name);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at
    FROM repo_bindings
    WHERE repo_full_name = $1
  )sql");
  std::vector<RepoBinding> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_binding(res, i));
  }
  return out;
}

std::vector<std::string> PostgresSyncDatabase::list_bound_repos() {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT DISTINCT repo_full_name
    FROM channel_routes
    WHERE enabled = 1
    ORDER BY repo_full_name ASC
  )sql");
  std::vector<std::string> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(res.col_text(i, 0));
  }
  return out;
}

std::vector<uint64_t> PostgresSyncDatabase::list_bound_guilds() {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  const PgResultPtr res =
      p.exec(impl_->conn, "SELECT DISTINCT guild_id FROM channel_routes WHERE enabled = 1");
  std::vector<uint64_t> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(res.col_uint64(i, 0));
  }
  return out;
}

std::vector<ChannelRoute> PostgresSyncDatabase::find_active_routes(
    const std::string& repo_full_name, EntityType type) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(repo_full_name);
  p.add_text(entity_type_to_string(type));
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, entity_type, forum_channel_id, enabled
    FROM channel_routes
    WHERE repo_full_name = $1 AND entity_type = $2 AND enabled = 1
  )sql");
  std::vector<ChannelRoute> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_route(res, i));
  }
  return out;
}

std::vector<ChannelRoute> PostgresSyncDatabase::find_routes_by_forum(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(forum_channel_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, entity_type, forum_channel_id, enabled
    FROM channel_routes
    WHERE forum_channel_id = $1 AND enabled = 1
  )sql");
  std::vector<ChannelRoute> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_route(res, i));
  }
  return out;
}

std::vector<ChannelRoute> PostgresSyncDatabase::find_routes_by_guild(uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, entity_type, forum_channel_id, enabled
    FROM channel_routes
    WHERE guild_id = $1
    ORDER BY repo_full_name ASC, entity_type ASC
  )sql");
  std::vector<ChannelRoute> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_route(res, i));
  }
  return out;
}

std::optional<SyncedThread> PostgresSyncDatabase::find_thread_by_id(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(thread_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE thread_id = $1
  )sql");
  if (res.rows() > 0) {
    return read_thread(res, 0);
  }
  return std::nullopt;
}

std::optional<SyncedThread> PostgresSyncDatabase::find_thread_by_issue(
    const std::string& repo_full_name, int number, uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(repo_full_name);
  p.add_int(number);
  p.add_uint64(forum_channel_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE repo_full_name = $1 AND number = $2 AND forum_channel_id = $3
  )sql");
  if (res.rows() > 0) {
    return read_thread(res, 0);
  }
  return std::nullopt;
}

std::vector<SyncedThread> PostgresSyncDatabase::find_threads_by_issue(
    const std::string& repo_full_name, int number) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(repo_full_name);
  p.add_int(number);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE repo_full_name = $1 AND number = $2
  )sql");
  std::vector<SyncedThread> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_thread(res, i));
  }
  return out;
}

std::vector<SyncedThread> PostgresSyncDatabase::find_threads_by_forum(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(forum_channel_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE forum_channel_id = $1
  )sql");
  std::vector<SyncedThread> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_thread(res, i));
  }
  return out;
}

std::vector<SyncedThread> PostgresSyncDatabase::find_threads_by_guild(uint64_t guild_id,
                                                                      size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  p.add_int64(static_cast<int64_t>(limit));
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE guild_id = $1
    ORDER BY number DESC
    LIMIT $2
  )sql");
  std::vector<SyncedThread> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_thread(res, i));
  }
  return out;
}

std::vector<SyncedThread> PostgresSyncDatabase::find_open_threads(size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int64(static_cast<int64_t>(limit));
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE state = 'open'
    ORDER BY thread_id DESC
    LIMIT $1
  )sql");
  std::vector<SyncedThread> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_thread(res, i));
  }
  return out;
}

void PostgresSyncDatabase::update_thread_last_message(uint64_t thread_id, uint64_t message_id) {
  if (thread_id == 0 || message_id == 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(message_id);
  p.add_uint64(thread_id);
  p.exec(impl_->conn, R"sql(
    UPDATE synced_threads
    SET last_discord_message_id = GREATEST(last_discord_message_id, $1)
    WHERE thread_id = $2
  )sql");
}

std::optional<SyncedMessage> PostgresSyncDatabase::find_message_by_discord_id(
    uint64_t discord_msg_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(discord_msg_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE discord_message_id = $1
  )sql");
  if (res.rows() > 0) {
    return read_message(res, 0);
  }
  return std::nullopt;
}

std::optional<SyncedMessage> PostgresSyncDatabase::find_message_by_github_id(
    uint64_t thread_id, int64_t github_comment_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(thread_id);
  p.add_int64(github_comment_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE thread_id = $1 AND github_comment_id = $2
  )sql");
  if (res.rows() > 0) {
    return read_message(res, 0);
  }
  return std::nullopt;
}

std::vector<SyncedMessage> PostgresSyncDatabase::find_messages_by_github_id(
    int64_t github_comment_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int64(github_comment_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE github_comment_id = $1
  )sql");
  std::vector<SyncedMessage> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_message(res, i));
  }
  return out;
}

std::optional<SyncedMessage> PostgresSyncDatabase::find_starter_message(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(thread_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE thread_id = $1 AND is_starter = 1
    LIMIT 1
  )sql");
  if (res.rows() > 0) {
    return read_message(res, 0);
  }
  return std::nullopt;
}

std::optional<ForumWebhook> PostgresSyncDatabase::find_forum_webhook(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(forum_channel_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT forum_channel_id, webhook_id, webhook_token
    FROM forum_webhooks
    WHERE forum_channel_id = $1
  )sql");
  if (res.rows() > 0) {
    return ForumWebhook{res.col_uint64(0, 0), res.col_uint64(0, 1), res.col_text(0, 2)};
  }
  return std::nullopt;
}

void PostgresSyncDatabase::delete_forum_webhook(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(forum_channel_id);
  p.exec(impl_->conn, "DELETE FROM forum_webhooks WHERE forum_channel_id = $1");
}

std::optional<uint64_t> PostgresSyncDatabase::find_discord_tag(uint64_t forum_channel_id,
                                                               const std::string& github_label) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(forum_channel_id);
  p.add_text(github_label);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT discord_tag_id
    FROM tag_mappings
    WHERE forum_channel_id = $1 AND github_label = $2
  )sql");
  if (res.rows() > 0) {
    return res.col_uint64(0, 0);
  }
  return std::nullopt;
}

std::optional<std::string> PostgresSyncDatabase::find_github_label(uint64_t forum_channel_id,
                                                                   uint64_t discord_tag_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(forum_channel_id);
  p.add_uint64(discord_tag_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT github_label
    FROM tag_mappings
    WHERE forum_channel_id = $1 AND discord_tag_id = $2
  )sql");
  if (res.rows() > 0) {
    return res.col_text(0, 0);
  }
  return std::nullopt;
}

void PostgresSyncDatabase::upsert_tag_mapping(uint64_t forum_channel_id,
                                              const std::string& github_label,
                                              uint64_t discord_tag_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(forum_channel_id);
  p.add_text(github_label);
  p.add_uint64(discord_tag_id);

  p.exec(impl_->conn, R"sql(
    INSERT INTO tag_mappings (forum_channel_id, github_label, discord_tag_id)
    VALUES ($1, $2, $3)
    ON CONFLICT (forum_channel_id, github_label) DO UPDATE SET
      discord_tag_id = EXCLUDED.discord_tag_id
  )sql");
}

void PostgresSyncDatabase::save_pending_verification(const PendingVerification& pending) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(pending.nonce);
  p.add_text(pending.purpose);
  p.add_uint64(pending.guild_id);
  p.add_uint64(pending.discord_user_id);
  p.add_text(pending.repo_full_name);
  if (pending.issues_channel_id.has_value()) {
    p.add_uint64(*pending.issues_channel_id);
  } else {
    p.add_null();
  }
  if (pending.prs_channel_id.has_value()) {
    p.add_uint64(*pending.prs_channel_id);
  } else {
    p.add_null();
  }
  p.add_int64(pending.expires_at);

  p.exec(impl_->conn, R"sql(
    INSERT INTO pending_verifications
      (nonce, purpose, guild_id, discord_user_id, repo_full_name, issues_channel_id, prs_channel_id, expires_at)
    VALUES ($1, $2, $3, $4, $5, $6, $7, $8)
    ON CONFLICT (nonce) DO UPDATE SET
      purpose = EXCLUDED.purpose,
      guild_id = EXCLUDED.guild_id,
      discord_user_id = EXCLUDED.discord_user_id,
      repo_full_name = EXCLUDED.repo_full_name,
      issues_channel_id = EXCLUDED.issues_channel_id,
      prs_channel_id = EXCLUDED.prs_channel_id,
      expires_at = EXCLUDED.expires_at
  )sql");
}

std::optional<PendingVerification> PostgresSyncDatabase::consume_pending_verification(
    const std::string& nonce, int64_t now_epoch_sec) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  exec_sql("BEGIN");
  try {
    {
      PgParams purge;
      purge.add_int64(now_epoch_sec);
      purge.exec(impl_->conn, "DELETE FROM pending_verifications WHERE expires_at < $1");
    }

    std::optional<PendingVerification> result;
    {
      PgParams sel;
      sel.add_text(nonce);
      const PgResultPtr res = sel.exec(impl_->conn, R"sql(
        DELETE FROM pending_verifications
        WHERE nonce = $1
        RETURNING nonce, purpose, guild_id, discord_user_id, repo_full_name,
                  issues_channel_id, prs_channel_id, expires_at
      )sql");
      if (res.rows() > 0) {
        PendingVerification pv;
        pv.nonce = res.col_text(0, 0);
        pv.purpose = res.col_text(0, 1);
        pv.guild_id = res.col_uint64(0, 2);
        pv.discord_user_id = res.col_uint64(0, 3);
        pv.repo_full_name = res.col_text(0, 4);
        if (!res.is_null(0, 5)) {
          pv.issues_channel_id = res.col_uint64(0, 5);
        }
        if (!res.is_null(0, 6)) {
          pv.prs_channel_id = res.col_uint64(0, 6);
        }
        pv.expires_at = res.col_int64(0, 7);
        result = std::move(pv);
      }
    }

    exec_sql("COMMIT");
    return result;
  } catch (const std::exception& ex) {
    Logger::error(std::string("[postgres] consume_pending_verification failed; rolling back: ") +
                  ex.what());
    try {
      exec_sql("ROLLBACK");
    } catch (const std::exception& rb_ex) {
      Logger::error(std::string("[postgres] ROLLBACK failed: ") + rb_ex.what());
    }
    throw;
  } catch (...) {
    Logger::error(
        "[postgres] consume_pending_verification failed with unknown error; rolling back");
    try {
      exec_sql("ROLLBACK");
    } catch (const std::exception& rb_ex) {
      Logger::error(std::string("[postgres] ROLLBACK failed: ") + rb_ex.what());
    }
    throw;
  }
}

void PostgresSyncDatabase::upsert_linked_user(const LinkedGitHubUser& user) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  const int64_t updated_at = user.updated_at != 0 ? user.updated_at : std::time(nullptr);

  PgParams p;
  p.add_uint64(user.discord_user_id);
  p.add_text(user.github_login);
  p.add_text(user.access_token);
  p.add_text(user.refresh_token);
  p.add_int64(user.expires_at);
  p.add_int64(updated_at);

  p.exec(impl_->conn, R"sql(
    INSERT INTO linked_github_users
      (discord_user_id, github_login, access_token, refresh_token, expires_at, updated_at)
    VALUES ($1, $2, $3, $4, $5, $6)
    ON CONFLICT (discord_user_id) DO UPDATE SET
      github_login = EXCLUDED.github_login,
      access_token = EXCLUDED.access_token,
      refresh_token = EXCLUDED.refresh_token,
      expires_at = EXCLUDED.expires_at,
      updated_at = EXCLUDED.updated_at
  )sql");
}

std::optional<LinkedGitHubUser> PostgresSyncDatabase::find_linked_user(uint64_t discord_user_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(discord_user_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT discord_user_id, github_login, access_token, refresh_token, expires_at, updated_at
    FROM linked_github_users
    WHERE discord_user_id = $1
  )sql");
  if (res.rows() > 0) {
    LinkedGitHubUser u;
    u.discord_user_id = res.col_uint64(0, 0);
    u.github_login = res.col_text(0, 1);
    u.access_token = res.col_text(0, 2);
    u.refresh_token = res.col_text(0, 3);
    u.expires_at = res.col_int64(0, 4);
    u.updated_at = res.col_int64(0, 5);
    return u;
  }
  return std::nullopt;
}

void PostgresSyncDatabase::delete_linked_user(uint64_t discord_user_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(discord_user_id);
  p.exec(impl_->conn, "DELETE FROM linked_github_users WHERE discord_user_id = $1");
}

int64_t PostgresSyncDatabase::get_repo_sync_checkpoint(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(repo_full_name);
  const PgResultPtr res = p.exec(
      impl_->conn, "SELECT last_github_synced_at FROM sync_checkpoints WHERE repo_full_name = $1");
  if (res.rows() > 0) {
    return res.col_int64(0, 0);
  }
  return 0;
}

void PostgresSyncDatabase::upsert_repo_sync_checkpoint(const std::string& repo_full_name,
                                                       int64_t epoch_sec) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_text(repo_full_name);
  p.add_int64(epoch_sec);
  p.exec(impl_->conn, R"sql(
    INSERT INTO sync_checkpoints (repo_full_name, last_github_synced_at)
    VALUES ($1, $2)
    ON CONFLICT (repo_full_name) DO UPDATE SET
      last_github_synced_at = GREATEST(sync_checkpoints.last_github_synced_at, EXCLUDED.last_github_synced_at)
  )sql");
}

void PostgresSyncDatabase::delete_thread(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(thread_id);
  p.exec(impl_->conn, "DELETE FROM synced_threads WHERE thread_id = $1");
}

void PostgresSyncDatabase::delete_message(uint64_t discord_msg_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(discord_msg_id);
  p.exec(impl_->conn, "DELETE FROM synced_messages WHERE discord_message_id = $1");
}

void PostgresSyncDatabase::delete_route(uint64_t guild_id, const std::string& repo_full_name,
                                        std::optional<EntityType> type) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  p.add_text(repo_full_name);
  if (type.has_value()) {
    p.add_text(entity_type_to_string(*type));
    p.exec(impl_->conn, R"sql(
      DELETE FROM channel_routes
      WHERE guild_id = $1 AND repo_full_name = $2 AND entity_type = $3
    )sql");
  } else {
    p.exec(impl_->conn, R"sql(
      DELETE FROM channel_routes
      WHERE guild_id = $1 AND repo_full_name = $2
    )sql");
  }
}

void PostgresSyncDatabase::delete_binding_if_unused(uint64_t guild_id,
                                                    const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  int64_t remaining = 0;
  {
    PgParams count_p;
    count_p.add_uint64(guild_id);
    count_p.add_text(repo_full_name);
    const PgResultPtr res = count_p.exec(impl_->conn, R"sql(
      SELECT COUNT(*) FROM channel_routes
      WHERE guild_id = $1 AND repo_full_name = $2 AND enabled = 1
    )sql");
    if (res.rows() > 0) {
      remaining = res.col_int64(0, 0);
    }
  }
  if (remaining == 0) {
    PgParams del_p;
    del_p.add_uint64(guild_id);
    del_p.add_text(repo_full_name);
    del_p.exec(impl_->conn,
               "DELETE FROM repo_bindings WHERE guild_id = $1 AND repo_full_name = $2");
  }
}

std::optional<OutboxJob> PostgresSyncDatabase::claim_next_ready_job(int64_t now_epoch_sec,
                                                                    int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int(max_attempts);
  p.add_int64(now_epoch_sec);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT j.id, j.ordering_key, j.platform, j.action, j.payload_json, j.attempts,
           j.next_run_at, j.last_error, j.created_at, j.guild_id, j.repo_full_name
    FROM outbox_jobs j
    WHERE j.id = (
      SELECT MIN(j2.id) FROM outbox_jobs j2
      WHERE j2.ordering_key = j.ordering_key AND j2.attempts < $1
    )
    AND j.attempts < $1
    AND j.next_run_at <= $2
    ORDER BY j.next_run_at ASC, j.id ASC
    LIMIT 1
  )sql");
  if (res.rows() > 0) {
    return read_outbox_job(res, 0);
  }
  return std::nullopt;
}

void PostgresSyncDatabase::complete_job(int64_t job_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int64(job_id);
  p.exec(impl_->conn, "DELETE FROM outbox_jobs WHERE id = $1");
}

size_t PostgresSyncDatabase::pending_job_count(std::optional<uint64_t> guild_id,
                                               const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int(guild_id.has_value() ? 1 : 0);
  p.add_uint64(guild_id.value_or(0));
  p.add_int(repo_full_name.has_value() ? 1 : 0);
  p.add_text(repo_full_name.value_or(""));
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT COUNT(*) FROM outbox_jobs
    WHERE ($1::integer = 0 OR guild_id = $2::numeric)
      AND ($3::integer = 0 OR LOWER(repo_full_name) = LOWER($4::text))
  )sql");
  if (res.rows() > 0) {
    return static_cast<size_t>(res.col_int64(0, 0));
  }
  return 0;
}

size_t PostgresSyncDatabase::failed_job_count(int max_attempts, std::optional<uint64_t> guild_id,
                                              const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int(max_attempts);
  p.add_int(guild_id.has_value() ? 1 : 0);
  p.add_uint64(guild_id.value_or(0));
  p.add_int(repo_full_name.has_value() ? 1 : 0);
  p.add_text(repo_full_name.value_or(""));
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT COUNT(*) FROM outbox_jobs
    WHERE attempts >= $1
      AND ($2::integer = 0 OR guild_id = $3::numeric)
      AND ($4::integer = 0 OR LOWER(repo_full_name) = LOWER($5::text))
  )sql");
  if (res.rows() > 0) {
    return static_cast<size_t>(res.col_int64(0, 0));
  }
  return 0;
}

std::vector<OutboxJob> PostgresSyncDatabase::find_failed_jobs(
    int max_attempts, size_t limit, std::optional<uint64_t> guild_id,
    const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int(max_attempts);
  p.add_int(guild_id.has_value() ? 1 : 0);
  p.add_uint64(guild_id.value_or(0));
  p.add_int(repo_full_name.has_value() ? 1 : 0);
  p.add_text(repo_full_name.value_or(""));
  p.add_int64(static_cast<int64_t>(limit));
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT id, ordering_key, platform, action, payload_json, attempts, next_run_at, last_error,
           created_at, guild_id, repo_full_name
    FROM outbox_jobs
    WHERE attempts >= $1
      AND ($2::integer = 0 OR guild_id = $3::numeric)
      AND ($4::integer = 0 OR LOWER(repo_full_name) = LOWER($5::text))
    ORDER BY id DESC
    LIMIT $6
  )sql");
  std::vector<OutboxJob> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_outbox_job(res, i));
  }
  return out;
}

std::vector<OutboxJob> PostgresSyncDatabase::find_jobs_without_metadata(size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int64(static_cast<int64_t>(limit));
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT id, ordering_key, platform, action, payload_json, attempts, next_run_at, last_error,
           created_at, guild_id, repo_full_name
    FROM outbox_jobs
    WHERE guild_id = 0 OR repo_full_name = ''
    ORDER BY id ASC
    LIMIT $1
  )sql");
  std::vector<OutboxJob> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    out.push_back(read_outbox_job(res, i));
  }
  return out;
}

void PostgresSyncDatabase::update_job_metadata(int64_t job_id, uint64_t guild_id,
                                               const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  p.add_text(repo_full_name);
  p.add_int64(job_id);
  p.exec(impl_->conn, R"sql(
    UPDATE outbox_jobs
    SET guild_id = CASE WHEN $1::numeric != 0 THEN $1::numeric ELSE guild_id END,
        repo_full_name = CASE WHEN $2::text != '' THEN $2::text ELSE repo_full_name END
    WHERE id = $3
  )sql");
}

bool PostgresSyncDatabase::retry_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int64(job_id);
  p.add_uint64(guild_id);
  p.add_int(max_attempts);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    UPDATE outbox_jobs
    SET attempts = 0, next_run_at = 0, last_error = ''
    WHERE id = $1 AND guild_id = $2::numeric AND attempts >= $3
  )sql");
  return res.affected_rows() > 0;
}

size_t PostgresSyncDatabase::retry_failed_jobs(uint64_t guild_id, int max_attempts,
                                               const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  p.add_int(max_attempts);
  p.add_int(repo_full_name.has_value() ? 1 : 0);
  p.add_text(repo_full_name.value_or(""));
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    UPDATE outbox_jobs
    SET attempts = 0, next_run_at = 0, last_error = ''
    WHERE guild_id = $1::numeric
      AND attempts >= $2
      AND ($3::integer = 0 OR LOWER(repo_full_name) = LOWER($4::text))
  )sql");
  return res.affected_rows();
}

bool PostgresSyncDatabase::delete_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_int64(job_id);
  p.add_uint64(guild_id);
  p.add_int(max_attempts);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    DELETE FROM outbox_jobs
    WHERE id = $1 AND guild_id = $2::numeric AND attempts >= $3
  )sql");
  return res.affected_rows() > 0;
}

size_t PostgresSyncDatabase::delete_failed_jobs(uint64_t guild_id, int max_attempts,
                                                const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  p.add_int(max_attempts);
  p.add_int(repo_full_name.has_value() ? 1 : 0);
  p.add_text(repo_full_name.value_or(""));
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    DELETE FROM outbox_jobs
    WHERE guild_id = $1::numeric
      AND attempts >= $2
      AND ($3::integer = 0 OR LOWER(repo_full_name) = LOWER($4::text))
  )sql");
  return res.affected_rows();
}

void PostgresSyncDatabase::upsert_role_permission(const RolePermissionRule& rule) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  const int64_t updated_at = rule.updated_at != 0 ? rule.updated_at : std::time(nullptr);

  PgParams p;
  p.add_uint64(rule.guild_id);
  p.add_uint64(rule.role_id);
  p.add_text(rule.repo_full_name);
  p.add_int64(static_cast<int64_t>(rule.allow_mask));
  p.add_int64(static_cast<int64_t>(rule.deny_mask));
  p.add_int64(updated_at);

  p.exec(impl_->conn, R"sql(
    INSERT INTO role_permissions
      (guild_id, role_id, repo_full_name, allow_mask, deny_mask, updated_at)
    VALUES ($1, $2, $3, $4, $5, $6)
    ON CONFLICT (guild_id, role_id, repo_full_name) DO UPDATE SET
      allow_mask = EXCLUDED.allow_mask,
      deny_mask = EXCLUDED.deny_mask,
      updated_at = EXCLUDED.updated_at
  )sql");
}

void PostgresSyncDatabase::delete_role_permission(uint64_t guild_id, uint64_t role_id,
                                                  const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  p.add_uint64(role_id);
  p.add_text(repo_full_name);
  p.exec(impl_->conn, R"sql(
    DELETE FROM role_permissions
    WHERE guild_id = $1 AND role_id = $2 AND repo_full_name = $3
  )sql");
}

std::vector<RolePermissionRule> PostgresSyncDatabase::find_role_permissions_by_guild(
    uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();

  PgParams p;
  p.add_uint64(guild_id);
  const PgResultPtr res = p.exec(impl_->conn, R"sql(
    SELECT guild_id, role_id, repo_full_name, allow_mask, deny_mask, updated_at
    FROM role_permissions
    WHERE guild_id = $1
    ORDER BY role_id ASC, repo_full_name ASC
  )sql");
  std::vector<RolePermissionRule> out;
  out.reserve(static_cast<std::size_t>(res.rows()));
  for (int i = 0; i < res.rows(); ++i) {
    RolePermissionRule r;
    r.guild_id = res.col_uint64(i, 0);
    r.role_id = res.col_uint64(i, 1);
    r.repo_full_name = res.col_text(i, 2);
    r.allow_mask = static_cast<uint32_t>(res.col_int64(i, 3));
    r.deny_mask = static_cast<uint32_t>(res.col_int64(i, 4));
    r.updated_at = res.col_int64(i, 5);
    out.push_back(std::move(r));
  }
  return out;
}

}  // namespace syncbot
