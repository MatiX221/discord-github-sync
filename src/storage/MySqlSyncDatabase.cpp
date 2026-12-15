#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#endif

#include "storage/MySqlSyncDatabase.hpp"

#include <mysql.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "logging/Logger.hpp"
#include "models/ChannelRoute.hpp"
#include "models/OutboxJob.hpp"
#include "models/RepoBinding.hpp"
#include "models/SyncedTypes.hpp"

namespace syncbot {

namespace {

[[noreturn]] void throw_mysql_error(const std::string& msg) {
  Logger::error("[mysql] " + msg);
  throw std::runtime_error(msg);
}

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool starts_with_icase(std::string_view sv, std::string_view prefix) {
  if (sv.size() < prefix.size()) {
    return false;
  }
  return to_lower_ascii(sv.substr(0, prefix.size())) == to_lower_ascii(prefix);
}

int hex_value(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

std::string url_decode(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (std::size_t i = 0; i < input.size(); ++i) {
    if (input[i] == '%' && i + 2 < input.size()) {
      const int hi = hex_value(input[i + 1]);
      const int lo = hex_value(input[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    out.push_back(input[i]);
  }
  return out;
}

bool is_integer_field(enum_field_types t) {
  return t == MYSQL_TYPE_TINY || t == MYSQL_TYPE_SHORT || t == MYSQL_TYPE_INT24 ||
         t == MYSQL_TYPE_LONG || t == MYSQL_TYPE_LONGLONG;
}

class MySqlRow {
public:
  explicit MySqlRow(std::size_t ncols)
      : is_nulls(ncols, 1),
        is_int_col(ncols, false),
        is_unsigned_col(ncols, false),
        int_vals(ncols, 0),
        uint_vals(ncols, 0),
        str_vals(ncols) {}

  bool col_is_null(std::size_t idx) const { return idx >= is_nulls.size() || is_nulls[idx] != 0; }

  std::string col_text(std::size_t idx) const {
    if (col_is_null(idx)) {
      return "";
    }
    if (is_int_col[idx]) {
      return is_unsigned_col[idx] ? std::to_string(uint_vals[idx]) : std::to_string(int_vals[idx]);
    }
    return str_vals[idx];
  }

  int col_int(std::size_t idx) const { return static_cast<int>(col_int64(idx)); }

  int64_t col_int64(std::size_t idx) const {
    if (col_is_null(idx)) {
      return 0;
    }
    if (is_int_col[idx]) {
      return is_unsigned_col[idx] ? static_cast<int64_t>(uint_vals[idx]) : int_vals[idx];
    }
    int64_t v = 0;
    const auto& s = str_vals[idx];
    std::from_chars(s.data(), s.data() + s.size(), v);
    return v;
  }

  uint64_t col_uint64(std::size_t idx) const {
    if (col_is_null(idx)) {
      return 0;
    }
    if (is_int_col[idx]) {
      return is_unsigned_col[idx] ? uint_vals[idx] : static_cast<uint64_t>(int_vals[idx]);
    }
    uint64_t v = 0;
    const auto& s = str_vals[idx];
    std::from_chars(s.data(), s.data() + s.size(), v);
    return v;
  }

  std::vector<char> is_nulls;
  std::vector<bool> is_int_col;
  std::vector<bool> is_unsigned_col;
  std::vector<long long> int_vals;
  std::vector<unsigned long long> uint_vals;
  std::vector<std::string> str_vals;
};

class MySqlStmt {
public:
  MySqlStmt(MYSQL* conn, const char* sql) : conn_(conn) {
    stmt_ = mysql_stmt_init(conn_);
    if (!stmt_) {
      throw_mysql_error("MySQL mysql_stmt_init failed (out of memory)");
    }
    if (mysql_stmt_prepare(stmt_, sql, static_cast<unsigned long>(std::strlen(sql))) != 0) {
      std::string err = mysql_stmt_error(stmt_);
      mysql_stmt_close(stmt_);
      stmt_ = nullptr;
      Logger::error("[mysql] Statement prepare failed: " + err);
      throw std::runtime_error("MySQL prepare failed: " + err);
    }
  }

  ~MySqlStmt() {
    if (result_meta_) {
      mysql_free_result(result_meta_);
      result_meta_ = nullptr;
    }
    if (stmt_) {
      mysql_stmt_close(stmt_);
      stmt_ = nullptr;
    }
  }

  MySqlStmt(const MySqlStmt&) = delete;
  MySqlStmt& operator=(const MySqlStmt&) = delete;

  void bind_text(std::size_t idx_1_based, const std::string& val) {
    auto& slot = ensure_slot(idx_1_based);
    slot.kind = ParamKind::String;
    slot.str_val = val;
    slot.str_len = static_cast<unsigned long>(slot.str_val.size());
    slot.is_null = 0;
  }

  void bind_int(std::size_t idx_1_based, int val) {
    bind_int64(idx_1_based, static_cast<int64_t>(val));
  }

  void bind_int64(std::size_t idx_1_based, int64_t val) {
    auto& slot = ensure_slot(idx_1_based);
    slot.kind = ParamKind::Signed64;
    slot.signed_val = static_cast<long long>(val);
    slot.is_null = 0;
  }

  void bind_uint64(std::size_t idx_1_based, uint64_t val) {
    auto& slot = ensure_slot(idx_1_based);
    slot.kind = ParamKind::Unsigned64;
    slot.unsigned_val = static_cast<unsigned long long>(val);
    slot.is_null = 0;
  }

  void bind_null(std::size_t idx_1_based) {
    auto& slot = ensure_slot(idx_1_based);
    slot.kind = ParamKind::Null;
    slot.is_null = 1;
  }

  void step_done() { execute(); }

  int64_t step_insert_id() {
    execute();
    return static_cast<int64_t>(mysql_stmt_insert_id(stmt_));
  }

  size_t step_affected_rows() {
    execute();
    return static_cast<size_t>(mysql_stmt_affected_rows(stmt_));
  }

  std::vector<MySqlRow> fetch_all() {
    execute();

    if (mysql_stmt_store_result(stmt_) != 0) {
      throw_mysql_error(std::string("MySQL store_result failed: ") + mysql_stmt_error(stmt_));
    }

    const unsigned int ncols = mysql_stmt_field_count(stmt_);
    if (ncols == 0) {
      return {};
    }

    result_meta_ = mysql_stmt_result_metadata(stmt_);
    if (!result_meta_) {
      throw_mysql_error(std::string("MySQL result_metadata failed: ") + mysql_stmt_error(stmt_));
    }
    MYSQL_FIELD* fields = mysql_fetch_fields(result_meta_);

    std::vector<MYSQL_BIND> out_binds(ncols);
    std::vector<unsigned long> lengths(ncols, 0);
    std::vector<my_bool> nulls(ncols, 0);
    std::vector<my_bool> errors(ncols, 0);
    std::vector<long long> svals(ncols, 0);
    std::vector<unsigned long long> uvals(ncols, 0);
    std::vector<bool> int_cols(ncols, false);
    std::vector<bool> unsigned_cols(ncols, false);

    for (unsigned int i = 0; i < ncols; ++i) {
      std::memset(&out_binds[i], 0, sizeof(MYSQL_BIND));
      out_binds[i].length = &lengths[i];
      out_binds[i].is_null = &nulls[i];
      out_binds[i].error = &errors[i];

      if (is_integer_field(fields[i].type)) {
        int_cols[i] = true;
        const bool is_uns = (fields[i].flags & UNSIGNED_FLAG) != 0;
        unsigned_cols[i] = is_uns;
        out_binds[i].buffer_type = MYSQL_TYPE_LONGLONG;
        out_binds[i].is_unsigned = is_uns ? 1 : 0;
        out_binds[i].buffer =
            is_uns ? static_cast<void*>(&uvals[i]) : static_cast<void*>(&svals[i]);
        out_binds[i].buffer_length = sizeof(long long);
      } else {
        out_binds[i].buffer_type = MYSQL_TYPE_STRING;
        out_binds[i].buffer = nullptr;
        out_binds[i].buffer_length = 0;
      }
    }

    if (mysql_stmt_bind_result(stmt_, out_binds.data()) != 0) {
      throw_mysql_error(std::string("MySQL bind_result failed: ") + mysql_stmt_error(stmt_));
    }

    std::vector<MySqlRow> rows;
    while (true) {
      const int rc = mysql_stmt_fetch(stmt_);
      if (rc == MYSQL_NO_DATA) {
        break;
      }
      if (rc != 0 && rc != MYSQL_DATA_TRUNCATED) {
        throw_mysql_error(std::string("MySQL stmt_fetch failed: ") + mysql_stmt_error(stmt_));
      }

      MySqlRow row(ncols);
      for (unsigned int i = 0; i < ncols; ++i) {
        row.is_nulls[i] = nulls[i] ? 1 : 0;
        row.is_int_col[i] = int_cols[i];
        row.is_unsigned_col[i] = unsigned_cols[i];
        if (nulls[i]) {
          continue;
        }
        if (int_cols[i]) {
          row.int_vals[i] = svals[i];
          row.uint_vals[i] = uvals[i];
        } else if (lengths[i] > 0) {
          row.str_vals[i].resize(lengths[i]);
          MYSQL_BIND col_bind;
          std::memset(&col_bind, 0, sizeof(col_bind));
          unsigned long fetched_len = 0;
          my_bool fetched_null = 0;
          my_bool fetched_err = 0;
          col_bind.buffer_type = MYSQL_TYPE_STRING;
          col_bind.buffer = row.str_vals[i].data();
          col_bind.buffer_length = lengths[i];
          col_bind.length = &fetched_len;
          col_bind.is_null = &fetched_null;
          col_bind.error = &fetched_err;
          if (mysql_stmt_fetch_column(stmt_, &col_bind, i, 0) != 0) {
            throw_mysql_error(std::string("MySQL fetch_column failed: ") + mysql_stmt_error(stmt_));
          }
          if (fetched_len < row.str_vals[i].size()) {
            row.str_vals[i].resize(fetched_len);
          }
        }
      }
      rows.push_back(std::move(row));
    }
    return rows;
  }

  std::optional<MySqlRow> fetch_one() {
    auto rows = fetch_all();
    if (rows.empty()) {
      return std::nullopt;
    }
    return std::move(rows.front());
  }

private:
  enum class ParamKind { Null, Signed64, Unsigned64, String };

  struct ParamSlot {
    ParamKind kind = ParamKind::Null;
    long long signed_val = 0;
    unsigned long long unsigned_val = 0;
    std::string str_val;
    unsigned long str_len = 0;
    my_bool is_null = 1;
  };

  ParamSlot& ensure_slot(std::size_t idx_1_based) {
    if (idx_1_based == 0) {
      Logger::error("[mysql] MySQL bind index must be >= 1");
      throw std::invalid_argument("MySQL bind index must be >= 1");
    }
    while (params_.size() < idx_1_based) {
      params_.emplace_back();
    }
    return params_[idx_1_based - 1];
  }

  void execute() {
    const unsigned long expected = mysql_stmt_param_count(stmt_);
    if (params_.size() != expected) {
      throw_mysql_error("MySQL parameter count mismatch");
    }
    if (expected > 0) {
      std::vector<MYSQL_BIND> binds(expected);
      for (unsigned long i = 0; i < expected; ++i) {
        std::memset(&binds[i], 0, sizeof(MYSQL_BIND));
        ParamSlot& slot = params_[i];
        binds[i].is_null = &slot.is_null;
        switch (slot.kind) {
          case ParamKind::Null:
            binds[i].buffer_type = MYSQL_TYPE_NULL;
            break;
          case ParamKind::Signed64:
            binds[i].buffer_type = MYSQL_TYPE_LONGLONG;
            binds[i].is_unsigned = 0;
            binds[i].buffer = &slot.signed_val;
            binds[i].buffer_length = sizeof(slot.signed_val);
            break;
          case ParamKind::Unsigned64:
            binds[i].buffer_type = MYSQL_TYPE_LONGLONG;
            binds[i].is_unsigned = 1;
            binds[i].buffer = &slot.unsigned_val;
            binds[i].buffer_length = sizeof(slot.unsigned_val);
            break;
          case ParamKind::String:
            binds[i].buffer_type = MYSQL_TYPE_STRING;
            binds[i].buffer = slot.str_val.empty() ? const_cast<char*>("") : slot.str_val.data();
            binds[i].buffer_length = slot.str_len;
            binds[i].length = &slot.str_len;
            break;
        }
      }
      if (mysql_stmt_bind_param(stmt_, binds.data()) != 0) {
        throw_mysql_error(std::string("MySQL bind_param failed: ") + mysql_stmt_error(stmt_));
      }
    }

    if (mysql_stmt_execute(stmt_) != 0) {
      std::string err = mysql_stmt_error(stmt_);
      Logger::error("[mysql] Statement execute failed: " + err);
      throw std::runtime_error("MySQL execute failed: " + err);
    }
  }

  MYSQL* conn_ = nullptr;
  MYSQL_STMT* stmt_ = nullptr;
  MYSQL_RES* result_meta_ = nullptr;
  std::deque<ParamSlot> params_;
};

RepoBinding read_binding(const MySqlRow& row) {
  RepoBinding b;
  b.guild_id = row.col_uint64(0);
  b.repo_full_name = row.col_text(1);
  b.auth_mode = auth_mode_from_string(row.col_text(2));
  if (!row.col_is_null(3)) {
    b.installation_id = row.col_int64(3);
  }
  b.verified_by_discord_user = row.col_uint64(4);
  b.created_at = row.col_int64(5);
  b.updated_at = row.col_int64(6);
  return b;
}

ChannelRoute read_route(const MySqlRow& row) {
  ChannelRoute r;
  r.guild_id = row.col_uint64(0);
  r.repo_full_name = row.col_text(1);
  r.entity_type = entity_type_from_string(row.col_text(2));
  r.forum_channel_id = row.col_uint64(3);
  r.enabled = row.col_int(4) != 0;
  return r;
}

SyncedThread read_thread(const MySqlRow& row) {
  SyncedThread t;
  t.thread_id = row.col_uint64(0);
  t.guild_id = row.col_uint64(1);
  t.forum_channel_id = row.col_uint64(2);
  t.repo_full_name = row.col_text(3);
  t.number = row.col_int(4);
  t.entity_type = entity_type_from_string(row.col_text(5));
  t.state = issue_state_from_string(row.col_text(6));
  t.title = row.col_text(7);
  t.applied_tags_json = row.col_text(8);
  t.creator_discord_id = row.col_uint64(9);
  t.last_discord_message_id = row.col_uint64(10);
  t.head_sha = row.col_text(11);
  return t;
}

SyncedMessage read_message(const MySqlRow& row) {
  SyncedMessage m;
  m.discord_message_id = row.col_uint64(0);
  m.thread_id = row.col_uint64(1);
  if (!row.col_is_null(2)) {
    m.github_comment_id = row.col_int64(2);
  }
  if (!row.col_is_null(3)) {
    m.webhook_id = row.col_uint64(3);
  }
  m.is_starter = row.col_int(4) != 0;
  m.content_hash = row.col_text(5);
  m.author_discord_id = row.col_uint64(6);
  m.posted_via_user_oauth = row.col_int(7) != 0;
  m.author_username = row.col_text(8);
  m.author_avatar_url = row.col_text(9);
  return m;
}

OutboxJob read_outbox_job(const MySqlRow& row) {
  OutboxJob job;
  job.id = row.col_int64(0);
  job.ordering_key = row.col_text(1);
  job.platform = target_platform_from_string(row.col_text(2));
  job.action = outbox_action_from_string(row.col_text(3));
  job.payload_json = row.col_text(4);
  job.attempts = row.col_int(5);
  job.next_run_at = row.col_int64(6);
  job.last_error = row.col_text(7);
  job.created_at = row.col_int64(8);
  job.guild_id = row.col_uint64(9);
  job.repo_full_name = row.col_text(10);
  return job;
}

}  // namespace

struct MySqlSyncDatabase::Impl {
  MYSQL* conn = nullptr;
  bool schema_initialized = false;
};

MySqlConnectionConfig parse_mysql_uri(const std::string& uri) {
  std::string_view sv(uri);
  if (starts_with_icase(sv, "mysql://")) {
    sv.remove_prefix(8);
  } else if (starts_with_icase(sv, "mariadb://")) {
    sv.remove_prefix(10);
  } else {
    throw_mysql_error("Invalid MySQL URI scheme (expected mysql:// or mariadb://)");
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
    throw_mysql_error("MySQL URI must include a database name (mysql://.../database)");
  }
  const std::string_view authority = sv.substr(0, slash);
  const std::string_view db_part = sv.substr(slash + 1);
  if (db_part.empty()) {
    throw_mysql_error("MySQL URI database name cannot be empty");
  }

  MySqlConnectionConfig cfg;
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
    throw_mysql_error("MySQL URI must include a hostname");
  }

  if (hostport.front() == '[') {
    const auto rbracket = hostport.find(']');
    if (rbracket == std::string_view::npos) {
      throw_mysql_error("Malformed IPv6 host in MySQL URI");
    }
    cfg.host = std::string(hostport.substr(1, rbracket - 1));
    const std::string_view rest = hostport.substr(rbracket + 1);
    if (!rest.empty()) {
      if (rest.front() != ':' || rest.size() == 1) {
        throw_mysql_error("Malformed port in MySQL URI");
      }
      unsigned int p = 0;
      const auto* b = rest.data() + 1;
      const auto* e = rest.data() + rest.size();
      const auto [ptr, ec] = std::from_chars(b, e, p);
      if (ec != std::errc{} || ptr != e || p == 0 || p > 65535) {
        throw_mysql_error("Invalid MySQL port in URI");
      }
      cfg.port = static_cast<uint16_t>(p);
    }
  } else if (const auto colon = hostport.rfind(':'); colon != std::string_view::npos) {
    cfg.host = std::string(hostport.substr(0, colon));
    const std::string_view port_sv = hostport.substr(colon + 1);
    if (port_sv.empty()) {
      throw_mysql_error("Empty port in MySQL URI");
    }
    unsigned int p = 0;
    const auto [ptr, ec] = std::from_chars(port_sv.data(), port_sv.data() + port_sv.size(), p);
    if (ec != std::errc{} || ptr != port_sv.data() + port_sv.size() || p == 0 || p > 65535) {
      throw_mysql_error("Invalid MySQL port in URI");
    }
    cfg.port = static_cast<uint16_t>(p);
  } else {
    cfg.host = std::string(hostport);
  }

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
      if (key == "ssl-mode" || key == "ssl_mode" || key == "ssl") {
        cfg.ssl_mode = to_lower_ascii(val);
      } else if (key == "ssl-ca" || key == "ssl_ca" || key == "ca") {
        cfg.ssl_ca = val;
      } else if (key == "connect-timeout" || key == "connect_timeout") {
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

  return cfg;
}

MySqlSyncDatabase::MySqlSyncDatabase(std::string uri)
    : config_(parse_mysql_uri(uri)), impl_(std::make_unique<Impl>()) {
}

MySqlSyncDatabase::~MySqlSyncDatabase() {
  shutdown();
}

void MySqlSyncDatabase::connect_locked() {
  if (impl_->conn != nullptr) {
    mysql_close(impl_->conn);
    impl_->conn = nullptr;
  }

  MYSQL* conn = mysql_init(nullptr);
  if (!conn) {
    throw_mysql_error("MySQL mysql_init failed");
  }

  mysql_options(conn, MYSQL_SET_CHARSET_NAME, "utf8mb4");
  mysql_options(conn, MYSQL_OPT_CONNECT_TIMEOUT, &config_.connect_timeout_sec);
  mysql_options(conn, MYSQL_OPT_READ_TIMEOUT, &config_.connect_timeout_sec);
  mysql_options(conn, MYSQL_OPT_WRITE_TIMEOUT, &config_.connect_timeout_sec);

  if (!config_.ssl_ca.empty()) {
    mysql_options(conn, MYSQL_OPT_SSL_CA, config_.ssl_ca.c_str());
  }

  if (config_.ssl_mode == "disabled" || config_.ssl_mode == "false" || config_.ssl_mode == "0") {
    my_bool off = 0;
    mysql_options(conn, MYSQL_OPT_SSL_ENFORCE, &off);
    mysql_options(conn, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &off);
  } else if (config_.ssl_mode == "required" || config_.ssl_mode == "true" ||
             config_.ssl_mode == "1" || config_.ssl_mode == "verify_ca") {
    my_bool on = 1;
    mysql_options(conn, MYSQL_OPT_SSL_ENFORCE, &on);
  } else if (config_.ssl_mode == "verify_identity" || config_.ssl_mode == "verify-full") {
    my_bool on = 1;
    mysql_options(conn, MYSQL_OPT_SSL_ENFORCE, &on);
    mysql_options(conn, MYSQL_OPT_SSL_VERIFY_SERVER_CERT, &on);
  }

  if (!mysql_real_connect(conn, config_.host.c_str(),
                          config_.user.empty() ? nullptr : config_.user.c_str(),
                          config_.password.empty() ? nullptr : config_.password.c_str(),
                          config_.database.c_str(), config_.port, nullptr, 0)) {
    std::string err = mysql_error(conn);
    mysql_close(conn);
    Logger::error("[mysql] Failed to connect to " + config_.host + ":" +
                  std::to_string(config_.port) + "/" + config_.database + ": " + err);
    throw std::runtime_error("Failed to connect to MySQL at " + config_.host + ":" +
                             std::to_string(config_.port) + "/" + config_.database + ": " + err);
  }

  impl_->conn = conn;
  exec_sql("SET NAMES utf8mb4 COLLATE utf8mb4_unicode_ci");
  exec_sql("SET time_zone = '+00:00'");
  Logger::info("[mysql] Connected to MySQL/MariaDB at " + config_.host + ":" +
               std::to_string(config_.port) + "/" + config_.database);
}

void MySqlSyncDatabase::ensure_connected() {
  if (impl_->conn != nullptr && mysql_ping(impl_->conn) == 0) {
    return;
  }
  if (!impl_->schema_initialized) {
    throw_mysql_error("MySQL database is not initialized");
  }
  if (impl_->conn != nullptr) {
    Logger::warn("[mysql] Database connection lost; reconnecting to " + config_.host + ":" +
                 std::to_string(config_.port));
  }
  connect_locked();
}

void MySqlSyncDatabase::exec_sql(const char* sql) {
  if (mysql_query(impl_->conn, sql) != 0) {
    const std::string err = mysql_error(impl_->conn);
    Logger::error("[mysql] Query failed: " + err);
    throw std::runtime_error("MySQL query failed: " + err);
  }
  // Drain any result sets from multi-statements if ever issued
  while (mysql_next_result(impl_->conn) == 0) {
    if (MYSQL_RES* r = mysql_store_result(impl_->conn)) {
      mysql_free_result(r);
    }
  }
}

void MySqlSyncDatabase::ensure_column_exists(const char* table_name, const char* column_name,
                                             const char* alter_sql) {
  MySqlStmt st(impl_->conn, R"sql(
    SELECT COUNT(*)
    FROM INFORMATION_SCHEMA.COLUMNS
    WHERE TABLE_SCHEMA = DATABASE()
      AND TABLE_NAME = ?
      AND COLUMN_NAME = ?
  )sql");
  st.bind_text(1, table_name);
  st.bind_text(2, column_name);
  if (auto row = st.fetch_one(); row.has_value() && row->col_int64(0) > 0) {
    return;
  }
  exec_sql(alter_sql);
}

void MySqlSyncDatabase::initialize() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (impl_->schema_initialized) {
    return;
  }

  connect_locked();

  static constexpr const char* kCreateTables[] = {
      R"sql(
        CREATE TABLE IF NOT EXISTS repo_bindings (
          guild_id BIGINT UNSIGNED NOT NULL,
          repo_full_name VARCHAR(255) NOT NULL,
          auth_mode VARCHAR(32) NOT NULL,
          installation_id BIGINT NULL,
          verified_by_discord_user BIGINT UNSIGNED NOT NULL DEFAULT 0,
          created_at BIGINT NOT NULL,
          updated_at BIGINT NOT NULL,
          PRIMARY KEY (guild_id, repo_full_name),
          INDEX idx_repo_bindings_repo (repo_full_name)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS channel_routes (
          guild_id BIGINT UNSIGNED NOT NULL,
          repo_full_name VARCHAR(255) NOT NULL,
          entity_type VARCHAR(32) NOT NULL,
          forum_channel_id BIGINT UNSIGNED NOT NULL,
          enabled TINYINT(1) NOT NULL DEFAULT 1,
          PRIMARY KEY (guild_id, repo_full_name, entity_type),
          INDEX idx_routes_repo_type (repo_full_name, entity_type, enabled),
          INDEX idx_routes_forum (forum_channel_id)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS repo_installations (
          repo_full_name VARCHAR(255) PRIMARY KEY,
          installation_id BIGINT NOT NULL,
          updated_at BIGINT NOT NULL
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS synced_threads (
          thread_id BIGINT UNSIGNED PRIMARY KEY,
          guild_id BIGINT UNSIGNED NOT NULL,
          forum_channel_id BIGINT UNSIGNED NOT NULL,
          repo_full_name VARCHAR(255) NOT NULL,
          number INT NOT NULL,
          entity_type VARCHAR(32) NOT NULL,
          state VARCHAR(32) NOT NULL DEFAULT 'open',
          title TEXT NOT NULL,
          applied_tags_json TEXT NOT NULL,
          creator_discord_id BIGINT UNSIGNED NOT NULL DEFAULT 0,
          last_discord_message_id BIGINT UNSIGNED NOT NULL DEFAULT 0,
          head_sha VARCHAR(64) NOT NULL DEFAULT '',
          UNIQUE KEY uq_threads_repo_num_forum (repo_full_name, number, forum_channel_id),
          INDEX idx_threads_repo_num (repo_full_name, number),
          INDEX idx_threads_guild (guild_id),
          INDEX idx_threads_state (state)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS synced_messages (
          discord_message_id BIGINT UNSIGNED PRIMARY KEY,
          thread_id BIGINT UNSIGNED NOT NULL,
          github_comment_id BIGINT NULL,
          webhook_id BIGINT UNSIGNED NULL,
          is_starter TINYINT(1) NOT NULL DEFAULT 0,
          content_hash VARCHAR(128) NOT NULL,
          author_discord_id BIGINT UNSIGNED NOT NULL DEFAULT 0,
          posted_via_user_oauth TINYINT(1) NOT NULL DEFAULT 0,
          author_username VARCHAR(255) NOT NULL DEFAULT '',
          author_avatar_url TEXT NOT NULL,
          INDEX idx_messages_thread (thread_id),
          INDEX idx_messages_github (github_comment_id),
          CONSTRAINT fk_messages_thread FOREIGN KEY (thread_id)
            REFERENCES synced_threads(thread_id) ON DELETE CASCADE
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS forum_webhooks (
          forum_channel_id BIGINT UNSIGNED PRIMARY KEY,
          webhook_id BIGINT UNSIGNED NOT NULL,
          webhook_token TEXT NOT NULL
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS tag_mappings (
          forum_channel_id BIGINT UNSIGNED NOT NULL,
          github_label VARCHAR(255) NOT NULL,
          discord_tag_id BIGINT UNSIGNED NOT NULL,
          PRIMARY KEY (forum_channel_id, github_label),
          INDEX idx_tag_mappings_discord (forum_channel_id, discord_tag_id)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS pending_verifications (
          nonce VARCHAR(128) PRIMARY KEY,
          purpose VARCHAR(32) NOT NULL DEFAULT 'bind',
          guild_id BIGINT UNSIGNED NOT NULL,
          discord_user_id BIGINT UNSIGNED NOT NULL,
          repo_full_name VARCHAR(255) NOT NULL,
          issues_channel_id BIGINT UNSIGNED NULL,
          prs_channel_id BIGINT UNSIGNED NULL,
          expires_at BIGINT NOT NULL
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS linked_github_users (
          discord_user_id BIGINT UNSIGNED PRIMARY KEY,
          github_login VARCHAR(255) NOT NULL,
          access_token TEXT NOT NULL,
          refresh_token TEXT NOT NULL,
          expires_at BIGINT NOT NULL DEFAULT 0,
          updated_at BIGINT NOT NULL
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS sync_checkpoints (
          repo_full_name VARCHAR(255) PRIMARY KEY,
          last_github_synced_at BIGINT NOT NULL DEFAULT 0
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS outbox_jobs (
          id BIGINT NOT NULL AUTO_INCREMENT PRIMARY KEY,
          guild_id BIGINT UNSIGNED NOT NULL DEFAULT 0,
          repo_full_name VARCHAR(255) NOT NULL DEFAULT '',
          ordering_key VARCHAR(255) NOT NULL,
          platform VARCHAR(32) NOT NULL,
          action VARCHAR(64) NOT NULL,
          payload_json LONGTEXT NOT NULL,
          attempts INT NOT NULL DEFAULT 0,
          next_run_at BIGINT NOT NULL DEFAULT 0,
          last_error TEXT NOT NULL,
          created_at BIGINT NOT NULL,
          INDEX idx_outbox_ready (next_run_at, id),
          INDEX idx_outbox_ordering (ordering_key, id),
          INDEX idx_outbox_guild_repo (guild_id, repo_full_name)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
      R"sql(
        CREATE TABLE IF NOT EXISTS role_permissions (
          guild_id BIGINT UNSIGNED NOT NULL,
          role_id BIGINT UNSIGNED NOT NULL,
          repo_full_name VARCHAR(255) NOT NULL DEFAULT '',
          allow_mask INT UNSIGNED NOT NULL DEFAULT 0,
          deny_mask INT UNSIGNED NOT NULL DEFAULT 0,
          updated_at BIGINT NOT NULL,
          PRIMARY KEY (guild_id, role_id, repo_full_name),
          INDEX idx_role_perms_guild (guild_id)
        ) ENGINE=InnoDB DEFAULT CHARSET=utf8mb4 COLLATE=utf8mb4_unicode_ci
      )sql",
  };

  for (const char* ddl : kCreateTables) {
    exec_sql(ddl);
  }

  ensure_column_exists("synced_threads", "creator_discord_id",
                       "ALTER TABLE synced_threads ADD COLUMN creator_discord_id BIGINT UNSIGNED "
                       "NOT NULL DEFAULT 0");
  ensure_column_exists("synced_threads", "last_discord_message_id",
                       "ALTER TABLE synced_threads ADD COLUMN last_discord_message_id BIGINT "
                       "UNSIGNED NOT NULL DEFAULT 0");
  ensure_column_exists(
      "synced_threads", "head_sha",
      "ALTER TABLE synced_threads ADD COLUMN head_sha VARCHAR(64) NOT NULL DEFAULT ''");
  ensure_column_exists("synced_messages", "author_discord_id",
                       "ALTER TABLE synced_messages ADD COLUMN author_discord_id BIGINT UNSIGNED "
                       "NOT NULL DEFAULT 0");
  ensure_column_exists(
      "synced_messages", "posted_via_user_oauth",
      "ALTER TABLE synced_messages ADD COLUMN posted_via_user_oauth TINYINT(1) NOT NULL DEFAULT 0");
  ensure_column_exists(
      "synced_messages", "author_username",
      "ALTER TABLE synced_messages ADD COLUMN author_username VARCHAR(255) NOT NULL DEFAULT ''");
  ensure_column_exists("synced_messages", "author_avatar_url",
                       "ALTER TABLE synced_messages ADD COLUMN author_avatar_url TEXT NOT NULL");
  ensure_column_exists(
      "outbox_jobs", "guild_id",
      "ALTER TABLE outbox_jobs ADD COLUMN guild_id BIGINT UNSIGNED NOT NULL DEFAULT 0");
  ensure_column_exists(
      "outbox_jobs", "repo_full_name",
      "ALTER TABLE outbox_jobs ADD COLUMN repo_full_name VARCHAR(255) NOT NULL DEFAULT ''");

  impl_->schema_initialized = true;
}

void MySqlSyncDatabase::shutdown() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (impl_ && impl_->conn != nullptr) {
    mysql_close(impl_->conn);
    impl_->conn = nullptr;
  }
  if (impl_) {
    impl_->schema_initialized = false;
  }
}

void MySqlSyncDatabase::insert(const RepoBinding& binding) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  const int64_t now = std::time(nullptr);
  const int64_t created_at = binding.created_at != 0 ? binding.created_at : now;
  const int64_t updated_at = binding.updated_at != 0 ? binding.updated_at : now;

  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO repo_bindings
      (guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at)
    VALUES (?, ?, ?, ?, ?, ?, ?)
    ON DUPLICATE KEY UPDATE
      auth_mode = ?,
      installation_id = ?,
      verified_by_discord_user = ?,
      updated_at = ?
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
  st.bind_int64(6, created_at);
  st.bind_int64(7, updated_at);
  st.bind_text(8, auth_mode_to_string(binding.auth_mode));
  if (binding.installation_id.has_value()) {
    st.bind_int64(9, *binding.installation_id);
  } else {
    st.bind_null(9);
  }
  st.bind_uint64(10, binding.verified_by_discord_user);
  st.bind_int64(11, updated_at);
  st.step_done();
}

void MySqlSyncDatabase::insert(const ChannelRoute& route) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO channel_routes (guild_id, repo_full_name, entity_type, forum_channel_id, enabled)
    VALUES (?, ?, ?, ?, ?)
    ON DUPLICATE KEY UPDATE
      forum_channel_id = ?,
      enabled = ?
  )sql");
  st.bind_uint64(1, route.guild_id);
  st.bind_text(2, route.repo_full_name);
  st.bind_text(3, entity_type_to_string(route.entity_type));
  st.bind_uint64(4, route.forum_channel_id);
  st.bind_int(5, route.enabled ? 1 : 0);
  st.bind_uint64(6, route.forum_channel_id);
  st.bind_int(7, route.enabled ? 1 : 0);
  st.step_done();
}

void MySqlSyncDatabase::insert(const SyncedThread& thread) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO synced_threads
      (thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state, title,
       applied_tags_json, creator_discord_id, last_discord_message_id, head_sha)
    VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    ON DUPLICATE KEY UPDATE
      state = ?,
      title = ?,
      applied_tags_json = ?,
      creator_discord_id = CASE WHEN creator_discord_id = 0 THEN ? ELSE creator_discord_id END,
      last_discord_message_id = GREATEST(last_discord_message_id, ?),
      head_sha = CASE WHEN ? != '' THEN ? ELSE head_sha END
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
  st.bind_text(13, issue_state_to_string(thread.state));
  st.bind_text(14, thread.title);
  st.bind_text(15, thread.applied_tags_json);
  st.bind_uint64(16, thread.creator_discord_id);
  st.bind_uint64(17, thread.last_discord_message_id);
  st.bind_text(18, thread.head_sha);
  st.bind_text(19, thread.head_sha);
  st.step_done();
}

void MySqlSyncDatabase::insert(const SyncedMessage& message) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO synced_messages
      (discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
       author_discord_id, posted_via_user_oauth, author_username, author_avatar_url)
    VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
    ON DUPLICATE KEY UPDATE
      thread_id = ?,
      github_comment_id = ?,
      webhook_id = ?,
      is_starter = ?,
      content_hash = ?,
      author_discord_id = ?,
      posted_via_user_oauth = ?,
      author_username = ?,
      author_avatar_url = ?
  )sql");
  auto bind_msg = [&](std::size_t base) {
    st.bind_uint64(base + 0, message.thread_id);
    if (message.github_comment_id.has_value()) {
      st.bind_int64(base + 1, *message.github_comment_id);
    } else {
      st.bind_null(base + 1);
    }
    if (message.webhook_id.has_value()) {
      st.bind_uint64(base + 2, *message.webhook_id);
    } else {
      st.bind_null(base + 2);
    }
    st.bind_int(base + 3, message.is_starter ? 1 : 0);
    st.bind_text(base + 4, message.content_hash);
    st.bind_uint64(base + 5, message.author_discord_id);
    st.bind_int(base + 6, message.posted_via_user_oauth ? 1 : 0);
    st.bind_text(base + 7, message.author_username);
    st.bind_text(base + 8, message.author_avatar_url);
  };

  st.bind_uint64(1, message.discord_message_id);
  bind_msg(2);
  bind_msg(11);
  st.step_done();
}

void MySqlSyncDatabase::insert(const ForumWebhook& webhook) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO forum_webhooks (forum_channel_id, webhook_id, webhook_token)
    VALUES (?, ?, ?)
    ON DUPLICATE KEY UPDATE
      webhook_id = ?,
      webhook_token = ?
  )sql");
  st.bind_uint64(1, webhook.forum_channel_id);
  st.bind_uint64(2, webhook.webhook_id);
  st.bind_text(3, webhook.webhook_token);
  st.bind_uint64(4, webhook.webhook_id);
  st.bind_text(5, webhook.webhook_token);
  st.step_done();
}

int64_t MySqlSyncDatabase::insert(const OutboxJob& job) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO outbox_jobs
      (guild_id, repo_full_name, ordering_key, platform, action, payload_json, attempts,
       next_run_at, last_error, created_at)
    VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)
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
  st.bind_int64(10, job.created_at);
  return st.step_insert_id();
}

void MySqlSyncDatabase::update(const SyncedThread& thread) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    UPDATE synced_threads
    SET state = ?,
        title = ?,
        applied_tags_json = ?,
        last_discord_message_id = GREATEST(last_discord_message_id, ?),
        head_sha = CASE WHEN ? != '' THEN ? ELSE head_sha END
    WHERE thread_id = ?
  )sql");
  st.bind_text(1, issue_state_to_string(thread.state));
  st.bind_text(2, thread.title);
  st.bind_text(3, thread.applied_tags_json);
  st.bind_uint64(4, thread.last_discord_message_id);
  st.bind_text(5, thread.head_sha);
  st.bind_text(6, thread.head_sha);
  st.bind_uint64(7, thread.thread_id);
  st.step_done();
}

void MySqlSyncDatabase::update(const SyncedMessage& message) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    UPDATE synced_messages
    SET github_comment_id = ?,
        webhook_id = ?,
        content_hash = ?,
        author_discord_id = ?,
        posted_via_user_oauth = ?,
        author_username = ?,
        author_avatar_url = ?
    WHERE discord_message_id = ?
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

void MySqlSyncDatabase::update_job_retry(int64_t job_id, int attempts, int64_t next_run_at,
                                         const std::string& last_error) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    UPDATE outbox_jobs
    SET attempts = ?, next_run_at = ?, last_error = ?
    WHERE id = ?
  )sql");
  st.bind_int(1, attempts);
  st.bind_int64(2, next_run_at);
  st.bind_text(3, last_error);
  st.bind_int64(4, job_id);
  st.step_done();
}

void MySqlSyncDatabase::upsert_repo_installation(const std::string& repo_full_name,
                                                 int64_t installation_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  const int64_t now = std::time(nullptr);
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO repo_installations (repo_full_name, installation_id, updated_at)
    VALUES (?, ?, ?)
    ON DUPLICATE KEY UPDATE
      installation_id = ?,
      updated_at = ?
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_int64(2, installation_id);
  st.bind_int64(3, now);
  st.bind_int64(4, installation_id);
  st.bind_int64(5, now);
  st.step_done();
}

void MySqlSyncDatabase::remove_repo_installation(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, "DELETE FROM repo_installations WHERE repo_full_name = ?");
  st.bind_text(1, repo_full_name);
  st.step_done();
}

std::optional<int64_t> MySqlSyncDatabase::find_installation_id(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn,
               "SELECT installation_id FROM repo_installations WHERE repo_full_name = ?");
  st.bind_text(1, repo_full_name);
  if (auto row = st.fetch_one(); row.has_value()) {
    return row->col_int64(0);
  }
  return std::nullopt;
}

std::optional<RepoBinding> MySqlSyncDatabase::find_binding(uint64_t guild_id,
                                                           const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at
    FROM repo_bindings
    WHERE guild_id = ? AND repo_full_name = ?
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_text(2, repo_full_name);
  if (auto row = st.fetch_one(); row.has_value()) {
    return read_binding(*row);
  }
  return std::nullopt;
}

std::vector<RepoBinding> MySqlSyncDatabase::find_bindings_by_guild(uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at
    FROM repo_bindings
    WHERE guild_id = ?
    ORDER BY repo_full_name ASC
  )sql");
  st.bind_uint64(1, guild_id);
  std::vector<RepoBinding> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_binding(row));
  }
  return result;
}

std::vector<RepoBinding> MySqlSyncDatabase::find_bindings_by_repo(
    const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, auth_mode, installation_id, verified_by_discord_user, created_at, updated_at
    FROM repo_bindings
    WHERE repo_full_name = ?
  )sql");
  st.bind_text(1, repo_full_name);
  std::vector<RepoBinding> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_binding(row));
  }
  return result;
}

std::vector<std::string> MySqlSyncDatabase::list_bound_repos() {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT DISTINCT repo_full_name
    FROM channel_routes
    WHERE enabled = 1
    ORDER BY repo_full_name ASC
  )sql");
  std::vector<std::string> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(row.col_text(0));
  }
  return result;
}

std::vector<uint64_t> MySqlSyncDatabase::list_bound_guilds() {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, "SELECT DISTINCT guild_id FROM channel_routes WHERE enabled = 1");
  std::vector<uint64_t> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(row.col_uint64(0));
  }
  return result;
}

std::vector<ChannelRoute> MySqlSyncDatabase::find_active_routes(const std::string& repo_full_name,
                                                                EntityType type) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, entity_type, forum_channel_id, enabled
    FROM channel_routes
    WHERE repo_full_name = ? AND entity_type = ? AND enabled = 1
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_text(2, entity_type_to_string(type));
  std::vector<ChannelRoute> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_route(row));
  }
  return result;
}

std::vector<ChannelRoute> MySqlSyncDatabase::find_routes_by_forum(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, entity_type, forum_channel_id, enabled
    FROM channel_routes
    WHERE forum_channel_id = ? AND enabled = 1
  )sql");
  st.bind_uint64(1, forum_channel_id);
  std::vector<ChannelRoute> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_route(row));
  }
  return result;
}

std::vector<ChannelRoute> MySqlSyncDatabase::find_routes_by_guild(uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT guild_id, repo_full_name, entity_type, forum_channel_id, enabled
    FROM channel_routes
    WHERE guild_id = ?
    ORDER BY repo_full_name ASC, entity_type ASC
  )sql");
  st.bind_uint64(1, guild_id);
  std::vector<ChannelRoute> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_route(row));
  }
  return result;
}

std::optional<SyncedThread> MySqlSyncDatabase::find_thread_by_id(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE thread_id = ?
  )sql");
  st.bind_uint64(1, thread_id);
  if (auto row = st.fetch_one(); row.has_value()) {
    return read_thread(*row);
  }
  return std::nullopt;
}

std::optional<SyncedThread> MySqlSyncDatabase::find_thread_by_issue(
    const std::string& repo_full_name, int number, uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE repo_full_name = ? AND number = ? AND forum_channel_id = ?
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_int(2, number);
  st.bind_uint64(3, forum_channel_id);
  if (auto row = st.fetch_one(); row.has_value()) {
    return read_thread(*row);
  }
  return std::nullopt;
}

std::vector<SyncedThread> MySqlSyncDatabase::find_threads_by_issue(
    const std::string& repo_full_name, int number) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE repo_full_name = ? AND number = ?
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_int(2, number);
  std::vector<SyncedThread> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_thread(row));
  }
  return result;
}

std::vector<SyncedThread> MySqlSyncDatabase::find_threads_by_forum(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE forum_channel_id = ?
  )sql");
  st.bind_uint64(1, forum_channel_id);
  std::vector<SyncedThread> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_thread(row));
  }
  return result;
}

std::vector<SyncedThread> MySqlSyncDatabase::find_threads_by_guild(uint64_t guild_id,
                                                                   size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE guild_id = ?
    ORDER BY number DESC
    LIMIT ?
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_int64(2, static_cast<int64_t>(limit));
  std::vector<SyncedThread> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_thread(row));
  }
  return result;
}

std::vector<SyncedThread> MySqlSyncDatabase::find_open_threads(size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT thread_id, guild_id, forum_channel_id, repo_full_name, number, entity_type, state,
           title, applied_tags_json, creator_discord_id, last_discord_message_id, head_sha
    FROM synced_threads
    WHERE state = 'open'
    ORDER BY thread_id DESC
    LIMIT ?
  )sql");
  st.bind_int64(1, static_cast<int64_t>(limit));
  std::vector<SyncedThread> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_thread(row));
  }
  return result;
}

void MySqlSyncDatabase::update_thread_last_message(uint64_t thread_id, uint64_t message_id) {
  if (thread_id == 0 || message_id == 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    UPDATE synced_threads
    SET last_discord_message_id = GREATEST(last_discord_message_id, ?)
    WHERE thread_id = ?
  )sql");
  st.bind_uint64(1, message_id);
  st.bind_uint64(2, thread_id);
  st.step_done();
}

std::optional<SyncedMessage> MySqlSyncDatabase::find_message_by_discord_id(
    uint64_t discord_msg_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE discord_message_id = ?
  )sql");
  st.bind_uint64(1, discord_msg_id);
  if (auto row = st.fetch_one(); row.has_value()) {
    return read_message(*row);
  }
  return std::nullopt;
}

std::optional<SyncedMessage> MySqlSyncDatabase::find_message_by_github_id(
    uint64_t thread_id, int64_t github_comment_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE thread_id = ? AND github_comment_id = ?
  )sql");
  st.bind_uint64(1, thread_id);
  st.bind_int64(2, github_comment_id);
  if (auto row = st.fetch_one(); row.has_value()) {
    return read_message(*row);
  }
  return std::nullopt;
}

std::vector<SyncedMessage> MySqlSyncDatabase::find_messages_by_github_id(
    int64_t github_comment_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE github_comment_id = ?
  )sql");
  st.bind_int64(1, github_comment_id);
  std::vector<SyncedMessage> result;
  for (const auto& row : st.fetch_all()) {
    result.push_back(read_message(row));
  }
  return result;
}

std::optional<SyncedMessage> MySqlSyncDatabase::find_starter_message(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT discord_message_id, thread_id, github_comment_id, webhook_id, is_starter, content_hash,
           author_discord_id, posted_via_user_oauth, author_username, author_avatar_url
    FROM synced_messages
    WHERE thread_id = ? AND is_starter = 1
    LIMIT 1
  )sql");
  st.bind_uint64(1, thread_id);
  if (auto row = st.fetch_one(); row.has_value()) {
    return read_message(*row);
  }
  return std::nullopt;
}

std::optional<ForumWebhook> MySqlSyncDatabase::find_forum_webhook(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT forum_channel_id, webhook_id, webhook_token
    FROM forum_webhooks
    WHERE forum_channel_id = ?
  )sql");
  st.bind_uint64(1, forum_channel_id);
  if (auto row = st.fetch_one(); row.has_value()) {
    return ForumWebhook{row->col_uint64(0), row->col_uint64(1), row->col_text(2)};
  }
  return std::nullopt;
}

void MySqlSyncDatabase::delete_forum_webhook(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, "DELETE FROM forum_webhooks WHERE forum_channel_id = ?");
  st.bind_uint64(1, forum_channel_id);
  st.step_done();
}

std::optional<uint64_t> MySqlSyncDatabase::find_discord_tag(uint64_t forum_channel_id,
                                                            const std::string& github_label) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT discord_tag_id
    FROM tag_mappings
    WHERE forum_channel_id = ? AND github_label = ?
  )sql");
  st.bind_uint64(1, forum_channel_id);
  st.bind_text(2, github_label);
  if (auto row = st.fetch_one(); row.has_value()) {
    return row->col_uint64(0);
  }
  return std::nullopt;
}

std::optional<std::string> MySqlSyncDatabase::find_github_label(uint64_t forum_channel_id,
                                                                uint64_t discord_tag_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT github_label
    FROM tag_mappings
    WHERE forum_channel_id = ? AND discord_tag_id = ?
  )sql");
  st.bind_uint64(1, forum_channel_id);
  st.bind_uint64(2, discord_tag_id);
  if (auto row = st.fetch_one(); row.has_value()) {
    return row->col_text(0);
  }
  return std::nullopt;
}

void MySqlSyncDatabase::upsert_tag_mapping(uint64_t forum_channel_id,
                                           const std::string& github_label,
                                           uint64_t discord_tag_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO tag_mappings (forum_channel_id, github_label, discord_tag_id)
    VALUES (?, ?, ?)
    ON DUPLICATE KEY UPDATE
      discord_tag_id = ?
  )sql");
  st.bind_uint64(1, forum_channel_id);
  st.bind_text(2, github_label);
  st.bind_uint64(3, discord_tag_id);
  st.bind_uint64(4, discord_tag_id);
  st.step_done();
}

void MySqlSyncDatabase::save_pending_verification(const PendingVerification& pending) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO pending_verifications
      (nonce, purpose, guild_id, discord_user_id, repo_full_name, issues_channel_id, prs_channel_id, expires_at)
    VALUES (?, ?, ?, ?, ?, ?, ?, ?)
    ON DUPLICATE KEY UPDATE
      purpose = ?,
      guild_id = ?,
      discord_user_id = ?,
      repo_full_name = ?,
      issues_channel_id = ?,
      prs_channel_id = ?,
      expires_at = ?
  )sql");
  auto bind_pv = [&](std::size_t base) {
    st.bind_text(base + 0, pending.purpose);
    st.bind_uint64(base + 1, pending.guild_id);
    st.bind_uint64(base + 2, pending.discord_user_id);
    st.bind_text(base + 3, pending.repo_full_name);
    if (pending.issues_channel_id.has_value()) {
      st.bind_uint64(base + 4, *pending.issues_channel_id);
    } else {
      st.bind_null(base + 4);
    }
    if (pending.prs_channel_id.has_value()) {
      st.bind_uint64(base + 5, *pending.prs_channel_id);
    } else {
      st.bind_null(base + 5);
    }
    st.bind_int64(base + 6, pending.expires_at);
  };
  st.bind_text(1, pending.nonce);
  bind_pv(2);
  bind_pv(9);
  st.step_done();
}

std::optional<PendingVerification> MySqlSyncDatabase::consume_pending_verification(
    const std::string& nonce, int64_t now_epoch_sec) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  exec_sql("START TRANSACTION");
  try {
    {
      MySqlStmt purge(impl_->conn, "DELETE FROM pending_verifications WHERE expires_at < ?");
      purge.bind_int64(1, now_epoch_sec);
      purge.step_done();
    }

    std::optional<PendingVerification> result;
    {
      MySqlStmt st(impl_->conn, R"sql(
        SELECT nonce, purpose, guild_id, discord_user_id, repo_full_name,
               issues_channel_id, prs_channel_id, expires_at
        FROM pending_verifications
        WHERE nonce = ?
        FOR UPDATE
      )sql");
      st.bind_text(1, nonce);
      if (auto row = st.fetch_one(); row.has_value()) {
        PendingVerification pv;
        pv.nonce = row->col_text(0);
        pv.purpose = row->col_text(1);
        pv.guild_id = row->col_uint64(2);
        pv.discord_user_id = row->col_uint64(3);
        pv.repo_full_name = row->col_text(4);
        if (!row->col_is_null(5)) {
          pv.issues_channel_id = row->col_uint64(5);
        }
        if (!row->col_is_null(6)) {
          pv.prs_channel_id = row->col_uint64(6);
        }
        pv.expires_at = row->col_int64(7);
        result = std::move(pv);
      }
    }

    if (result.has_value()) {
      MySqlStmt del(impl_->conn, "DELETE FROM pending_verifications WHERE nonce = ?");
      del.bind_text(1, nonce);
      del.step_done();
    }

    exec_sql("COMMIT");
    return result;
  } catch (const std::exception& ex) {
    Logger::error(std::string("[mysql] consume_pending_verification failed; rolling back: ") +
                  ex.what());
    try {
      exec_sql("ROLLBACK");
    } catch (const std::exception& rb_ex) {
      Logger::error(std::string("[mysql] ROLLBACK failed: ") + rb_ex.what());
    }
    throw;
  } catch (...) {
    Logger::error("[mysql] consume_pending_verification failed with unknown error; rolling back");
    try {
      exec_sql("ROLLBACK");
    } catch (const std::exception& rb_ex) {
      Logger::error(std::string("[mysql] ROLLBACK failed: ") + rb_ex.what());
    }
    throw;
  }
}

void MySqlSyncDatabase::upsert_linked_user(const LinkedGitHubUser& user) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  const int64_t updated_at = user.updated_at != 0 ? user.updated_at : std::time(nullptr);
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO linked_github_users
      (discord_user_id, github_login, access_token, refresh_token, expires_at, updated_at)
    VALUES (?, ?, ?, ?, ?, ?)
    ON DUPLICATE KEY UPDATE
      github_login = ?,
      access_token = ?,
      refresh_token = ?,
      expires_at = ?,
      updated_at = ?
  )sql");
  st.bind_uint64(1, user.discord_user_id);
  st.bind_text(2, user.github_login);
  st.bind_text(3, user.access_token);
  st.bind_text(4, user.refresh_token);
  st.bind_int64(5, user.expires_at);
  st.bind_int64(6, updated_at);
  st.bind_text(7, user.github_login);
  st.bind_text(8, user.access_token);
  st.bind_text(9, user.refresh_token);
  st.bind_int64(10, user.expires_at);
  st.bind_int64(11, updated_at);
  st.step_done();
}

std::optional<LinkedGitHubUser> MySqlSyncDatabase::find_linked_user(uint64_t discord_user_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT discord_user_id, github_login, access_token, refresh_token, expires_at, updated_at
    FROM linked_github_users
    WHERE discord_user_id = ?
  )sql");
  st.bind_uint64(1, discord_user_id);
  if (auto row = st.fetch_one(); row.has_value()) {
    LinkedGitHubUser u;
    u.discord_user_id = row->col_uint64(0);
    u.github_login = row->col_text(1);
    u.access_token = row->col_text(2);
    u.refresh_token = row->col_text(3);
    u.expires_at = row->col_int64(4);
    u.updated_at = row->col_int64(5);
    return u;
  }
  return std::nullopt;
}

void MySqlSyncDatabase::delete_linked_user(uint64_t discord_user_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, "DELETE FROM linked_github_users WHERE discord_user_id = ?");
  st.bind_uint64(1, discord_user_id);
  st.step_done();
}

int64_t MySqlSyncDatabase::get_repo_sync_checkpoint(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn,
               "SELECT last_github_synced_at FROM sync_checkpoints WHERE repo_full_name = ?");
  st.bind_text(1, repo_full_name);
  if (auto row = st.fetch_one(); row.has_value()) {
    return row->col_int64(0);
  }
  return 0;
}

void MySqlSyncDatabase::upsert_repo_sync_checkpoint(const std::string& repo_full_name,
                                                    int64_t epoch_sec) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO sync_checkpoints (repo_full_name, last_github_synced_at)
    VALUES (?, ?)
    ON DUPLICATE KEY UPDATE
      last_github_synced_at = GREATEST(last_github_synced_at, ?)
  )sql");
  st.bind_text(1, repo_full_name);
  st.bind_int64(2, epoch_sec);
  st.bind_int64(3, epoch_sec);
  st.step_done();
}

void MySqlSyncDatabase::delete_thread(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, "DELETE FROM synced_threads WHERE thread_id = ?");
  st.bind_uint64(1, thread_id);
  st.step_done();
}

void MySqlSyncDatabase::delete_message(uint64_t discord_msg_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, "DELETE FROM synced_messages WHERE discord_message_id = ?");
  st.bind_uint64(1, discord_msg_id);
  st.step_done();
}

void MySqlSyncDatabase::delete_route(uint64_t guild_id, const std::string& repo_full_name,
                                     std::optional<EntityType> type) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  if (type.has_value()) {
    MySqlStmt st(impl_->conn, R"sql(
      DELETE FROM channel_routes
      WHERE guild_id = ? AND repo_full_name = ? AND entity_type = ?
    )sql");
    st.bind_uint64(1, guild_id);
    st.bind_text(2, repo_full_name);
    st.bind_text(3, entity_type_to_string(*type));
    st.step_done();
  } else {
    MySqlStmt st(impl_->conn, R"sql(
      DELETE FROM channel_routes
      WHERE guild_id = ? AND repo_full_name = ?
    )sql");
    st.bind_uint64(1, guild_id);
    st.bind_text(2, repo_full_name);
    st.step_done();
  }
}

void MySqlSyncDatabase::delete_binding_if_unused(uint64_t guild_id,
                                                 const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  int64_t remaining = 0;
  {
    MySqlStmt count_st(impl_->conn, R"sql(
      SELECT COUNT(*) FROM channel_routes WHERE guild_id = ? AND repo_full_name = ? AND enabled = 1
    )sql");
    count_st.bind_uint64(1, guild_id);
    count_st.bind_text(2, repo_full_name);
    if (auto row = count_st.fetch_one(); row.has_value()) {
      remaining = row->col_int64(0);
    }
  }
  if (remaining == 0) {
    MySqlStmt del(impl_->conn,
                  "DELETE FROM repo_bindings WHERE guild_id = ? AND repo_full_name = ?");
    del.bind_uint64(1, guild_id);
    del.bind_text(2, repo_full_name);
    del.step_done();
  }
}

std::optional<OutboxJob> MySqlSyncDatabase::claim_next_ready_job(int64_t now_epoch_sec,
                                                                 int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT j.id, j.ordering_key, j.platform, j.action, j.payload_json, j.attempts,
           j.next_run_at, j.last_error, j.created_at, j.guild_id, j.repo_full_name
    FROM outbox_jobs j
    WHERE j.id = (
      SELECT MIN(j2.id) FROM outbox_jobs j2
      WHERE j2.ordering_key = j.ordering_key AND j2.attempts < ?
    )
    AND j.attempts < ?
    AND j.next_run_at <= ?
    ORDER BY j.next_run_at ASC, j.id ASC
    LIMIT 1
  )sql");
  st.bind_int(1, max_attempts);
  st.bind_int(2, max_attempts);
  st.bind_int64(3, now_epoch_sec);
  if (auto row = st.fetch_one(); row.has_value()) {
    return read_outbox_job(*row);
  }
  return std::nullopt;
}

void MySqlSyncDatabase::complete_job(int64_t job_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, "DELETE FROM outbox_jobs WHERE id = ?");
  st.bind_int64(1, job_id);
  st.step_done();
}

size_t MySqlSyncDatabase::pending_job_count(std::optional<uint64_t> guild_id,
                                            const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT COUNT(*) FROM outbox_jobs
    WHERE (? = 0 OR guild_id = ?)
      AND (? = 0 OR LOWER(repo_full_name) = LOWER(?))
  )sql");
  st.bind_int(1, guild_id.has_value() ? 1 : 0);
  st.bind_uint64(2, guild_id.value_or(0));
  st.bind_int(3, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(4, repo_full_name.value_or(""));
  if (auto row = st.fetch_one(); row.has_value()) {
    return static_cast<size_t>(row->col_int64(0));
  }
  return 0;
}

size_t MySqlSyncDatabase::failed_job_count(int max_attempts, std::optional<uint64_t> guild_id,
                                           const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT COUNT(*) FROM outbox_jobs
    WHERE attempts >= ?
      AND (? = 0 OR guild_id = ?)
      AND (? = 0 OR LOWER(repo_full_name) = LOWER(?))
  )sql");
  st.bind_int(1, max_attempts);
  st.bind_int(2, guild_id.has_value() ? 1 : 0);
  st.bind_uint64(3, guild_id.value_or(0));
  st.bind_int(4, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(5, repo_full_name.value_or(""));
  if (auto row = st.fetch_one(); row.has_value()) {
    return static_cast<size_t>(row->col_int64(0));
  }
  return 0;
}

std::vector<OutboxJob> MySqlSyncDatabase::find_failed_jobs(
    int max_attempts, size_t limit, std::optional<uint64_t> guild_id,
    const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT id, ordering_key, platform, action, payload_json, attempts, next_run_at, last_error,
           created_at, guild_id, repo_full_name
    FROM outbox_jobs
    WHERE attempts >= ?
      AND (? = 0 OR guild_id = ?)
      AND (? = 0 OR LOWER(repo_full_name) = LOWER(?))
    ORDER BY id DESC
    LIMIT ?
  )sql");
  st.bind_int(1, max_attempts);
  st.bind_int(2, guild_id.has_value() ? 1 : 0);
  st.bind_uint64(3, guild_id.value_or(0));
  st.bind_int(4, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(5, repo_full_name.value_or(""));
  st.bind_int64(6, static_cast<int64_t>(limit));
  std::vector<OutboxJob> out;
  for (const auto& row : st.fetch_all()) {
    out.push_back(read_outbox_job(row));
  }
  return out;
}

std::vector<OutboxJob> MySqlSyncDatabase::find_jobs_without_metadata(size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT id, ordering_key, platform, action, payload_json, attempts, next_run_at, last_error,
           created_at, guild_id, repo_full_name
    FROM outbox_jobs
    WHERE guild_id = 0 OR repo_full_name = ''
    ORDER BY id ASC
    LIMIT ?
  )sql");
  st.bind_int64(1, static_cast<int64_t>(limit));
  std::vector<OutboxJob> out;
  for (const auto& row : st.fetch_all()) {
    out.push_back(read_outbox_job(row));
  }
  return out;
}

void MySqlSyncDatabase::update_job_metadata(int64_t job_id, uint64_t guild_id,
                                            const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    UPDATE outbox_jobs
    SET guild_id = CASE WHEN ? != 0 THEN ? ELSE guild_id END,
        repo_full_name = CASE WHEN ? != '' THEN ? ELSE repo_full_name END
    WHERE id = ?
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_uint64(2, guild_id);
  st.bind_text(3, repo_full_name);
  st.bind_text(4, repo_full_name);
  st.bind_int64(5, job_id);
  st.step_done();
}

bool MySqlSyncDatabase::retry_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    UPDATE outbox_jobs
    SET attempts = 0, next_run_at = 0, last_error = ''
    WHERE id = ? AND guild_id = ? AND attempts >= ?
  )sql");
  st.bind_int64(1, job_id);
  st.bind_uint64(2, guild_id);
  st.bind_int(3, max_attempts);
  return st.step_affected_rows() > 0;
}

size_t MySqlSyncDatabase::retry_failed_jobs(uint64_t guild_id, int max_attempts,
                                            const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    UPDATE outbox_jobs
    SET attempts = 0, next_run_at = 0, last_error = ''
    WHERE guild_id = ?
      AND attempts >= ?
      AND (? = 0 OR LOWER(repo_full_name) = LOWER(?))
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_int(2, max_attempts);
  st.bind_int(3, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(4, repo_full_name.value_or(""));
  return st.step_affected_rows();
}

bool MySqlSyncDatabase::delete_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    DELETE FROM outbox_jobs
    WHERE id = ? AND guild_id = ? AND attempts >= ?
  )sql");
  st.bind_int64(1, job_id);
  st.bind_uint64(2, guild_id);
  st.bind_int(3, max_attempts);
  return st.step_affected_rows() > 0;
}

size_t MySqlSyncDatabase::delete_failed_jobs(uint64_t guild_id, int max_attempts,
                                             const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    DELETE FROM outbox_jobs
    WHERE guild_id = ?
      AND attempts >= ?
      AND (? = 0 OR LOWER(repo_full_name) = LOWER(?))
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_int(2, max_attempts);
  st.bind_int(3, repo_full_name.has_value() ? 1 : 0);
  st.bind_text(4, repo_full_name.value_or(""));
  return st.step_affected_rows();
}

void MySqlSyncDatabase::upsert_role_permission(const RolePermissionRule& rule) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  const int64_t updated_at = rule.updated_at != 0 ? rule.updated_at : std::time(nullptr);
  MySqlStmt st(impl_->conn, R"sql(
    INSERT INTO role_permissions
      (guild_id, role_id, repo_full_name, allow_mask, deny_mask, updated_at)
    VALUES (?, ?, ?, ?, ?, ?)
    ON DUPLICATE KEY UPDATE
      allow_mask = ?,
      deny_mask = ?,
      updated_at = ?
  )sql");
  st.bind_uint64(1, rule.guild_id);
  st.bind_uint64(2, rule.role_id);
  st.bind_text(3, rule.repo_full_name);
  st.bind_int64(4, static_cast<int64_t>(rule.allow_mask));
  st.bind_int64(5, static_cast<int64_t>(rule.deny_mask));
  st.bind_int64(6, updated_at);
  st.bind_int64(7, static_cast<int64_t>(rule.allow_mask));
  st.bind_int64(8, static_cast<int64_t>(rule.deny_mask));
  st.bind_int64(9, updated_at);
  st.step_done();
}

void MySqlSyncDatabase::delete_role_permission(uint64_t guild_id, uint64_t role_id,
                                               const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    DELETE FROM role_permissions
    WHERE guild_id = ? AND role_id = ? AND repo_full_name = ?
  )sql");
  st.bind_uint64(1, guild_id);
  st.bind_uint64(2, role_id);
  st.bind_text(3, repo_full_name);
  st.step_done();
}

std::vector<RolePermissionRule> MySqlSyncDatabase::find_role_permissions_by_guild(
    uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_connected();
  MySqlStmt st(impl_->conn, R"sql(
    SELECT guild_id, role_id, repo_full_name, allow_mask, deny_mask, updated_at
    FROM role_permissions
    WHERE guild_id = ?
    ORDER BY role_id ASC, repo_full_name ASC
  )sql");
  st.bind_uint64(1, guild_id);
  std::vector<RolePermissionRule> result;
  for (const auto& row : st.fetch_all()) {
    RolePermissionRule r;
    r.guild_id = row.col_uint64(0);
    r.role_id = row.col_uint64(1);
    r.repo_full_name = row.col_text(2);
    r.allow_mask = static_cast<uint32_t>(row.col_int64(3));
    r.deny_mask = static_cast<uint32_t>(row.col_int64(4));
    r.updated_at = row.col_int64(5);
    result.push_back(std::move(r));
  }
  return result;
}

}  // namespace syncbot
