#include "storage/MongoSyncDatabase.hpp"

#include <bson/bson.h>
#include <mongoc/mongoc.h>

#include <algorithm>
#include <cctype>
#include <ctime>
#include <limits>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "logging/Logger.hpp"
#include "models/EnumCodec.hpp"

namespace syncbot {
namespace {

[[noreturn]] void throw_mongo_error(const std::string& msg) {
  Logger::error("[mongo] " + msg);
  throw std::runtime_error(msg);
}

void ensure_mongoc_initialized() {
  static std::once_flag flag;
  std::call_once(flag, []() { mongoc_init(); });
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

using UriPtr = std::unique_ptr<mongoc_uri_t, decltype(&mongoc_uri_destroy)>;
using ClientPtr = std::unique_ptr<mongoc_client_t, decltype(&mongoc_client_destroy)>;
using CollectionPtr = std::unique_ptr<mongoc_collection_t, decltype(&mongoc_collection_destroy)>;
using CursorPtr = std::unique_ptr<mongoc_cursor_t, decltype(&mongoc_cursor_destroy)>;

class BsonPtr {
public:
  BsonPtr() noexcept = default;
  BsonPtr(bson_t* ptr, void (*)(bson_t*)) noexcept : ptr_(ptr) {}
  explicit BsonPtr(bson_t* ptr) noexcept : ptr_(ptr) {}
  ~BsonPtr() { reset(); }

  BsonPtr(const BsonPtr&) = delete;
  BsonPtr& operator=(const BsonPtr&) = delete;
  BsonPtr(BsonPtr&& other) noexcept : ptr_(other.ptr_) { other.ptr_ = nullptr; }
  BsonPtr& operator=(BsonPtr&& other) noexcept {
    if (this != &other) {
      reset();
      ptr_ = other.ptr_;
      other.ptr_ = nullptr;
    }
    return *this;
  }

  bson_t* get() const noexcept { return ptr_; }
  explicit operator bool() const noexcept { return ptr_ != nullptr; }

  void reset(bson_t* ptr = nullptr) noexcept {
    if (ptr_) {
      bson_destroy(ptr_);
    }
    ptr_ = ptr;
  }

private:
  bson_t* ptr_ = nullptr;
};

using FindAndModifyOptsPtr =
    std::unique_ptr<mongoc_find_and_modify_opts_t, decltype(&mongoc_find_and_modify_opts_destroy)>;

int64_t to_i64(uint64_t v) {
  return static_cast<int64_t>(v);
}

struct ScopedBson {
  bson_t doc;
  ScopedBson() { bson_init(&doc); }
  ~ScopedBson() { bson_destroy(&doc); }
  ScopedBson(const ScopedBson&) = delete;
  ScopedBson& operator=(const ScopedBson&) = delete;
};

bool find_field(const bson_t* doc, const char* key, bson_iter_t* out_iter) {
  return doc != nullptr && bson_iter_init_find(out_iter, doc, key);
}

std::string get_str(const bson_t* doc, const char* key, const char* def = "") {
  bson_iter_t it;
  if (!find_field(doc, key, &it) || !BSON_ITER_HOLDS_UTF8(&it)) {
    return def;
  }
  uint32_t len = 0;
  const char* s = bson_iter_utf8(&it, &len);
  return s ? std::string(s, len) : std::string(def);
}

int64_t get_i64(const bson_t* doc, const char* key, int64_t def = 0) {
  bson_iter_t it;
  if (!find_field(doc, key, &it)) {
    return def;
  }
  if (BSON_ITER_HOLDS_INT64(&it)) {
    return bson_iter_int64(&it);
  }
  if (BSON_ITER_HOLDS_INT32(&it)) {
    return static_cast<int64_t>(bson_iter_int32(&it));
  }
  return def;
}

uint64_t get_u64(const bson_t* doc, const char* key, uint64_t def = 0) {
  bson_iter_t it;
  if (!find_field(doc, key, &it)) {
    return def;
  }
  if (BSON_ITER_HOLDS_INT64(&it)) {
    return static_cast<uint64_t>(bson_iter_int64(&it));
  }
  if (BSON_ITER_HOLDS_INT32(&it)) {
    return static_cast<uint64_t>(bson_iter_int32(&it));
  }
  return def;
}

int get_int(const bson_t* doc, const char* key, int def = 0) {
  return static_cast<int>(get_i64(doc, key, def));
}

bool get_bool(const bson_t* doc, const char* key, bool def = false) {
  bson_iter_t it;
  if (!find_field(doc, key, &it)) {
    return def;
  }
  if (BSON_ITER_HOLDS_BOOL(&it)) {
    return bson_iter_bool(&it);
  }
  if (BSON_ITER_HOLDS_INT32(&it) || BSON_ITER_HOLDS_INT64(&it)) {
    return get_i64(doc, key, def ? 1 : 0) != 0;
  }
  return def;
}

std::optional<int64_t> get_opt_i64(const bson_t* doc, const char* key) {
  bson_iter_t it;
  if (!find_field(doc, key, &it) || BSON_ITER_HOLDS_NULL(&it)) {
    return std::nullopt;
  }
  return get_i64(doc, key);
}

std::optional<uint64_t> get_opt_u64(const bson_t* doc, const char* key) {
  bson_iter_t it;
  if (!find_field(doc, key, &it) || BSON_ITER_HOLDS_NULL(&it)) {
    return std::nullopt;
  }
  return get_u64(doc, key);
}

void append_std_str(bson_t* doc, const char* key, const std::string& val) {
  bson_append_utf8(doc, key, -1, val.c_str(), static_cast<int>(val.size()));
}

RepoBinding doc_to_binding(const bson_t* doc) {
  RepoBinding b;
  b.guild_id = get_u64(doc, "guild_id");
  b.repo_full_name = get_str(doc, "repo_full_name");
  b.auth_mode = auth_mode_from_string(get_str(doc, "auth_mode"));
  b.installation_id = get_opt_i64(doc, "installation_id");
  b.verified_by_discord_user = get_u64(doc, "verified_by_discord_user");
  b.created_at = get_i64(doc, "created_at");
  b.updated_at = get_i64(doc, "updated_at");
  return b;
}

ChannelRoute doc_to_route(const bson_t* doc) {
  ChannelRoute r;
  r.guild_id = get_u64(doc, "guild_id");
  r.repo_full_name = get_str(doc, "repo_full_name");
  r.entity_type = entity_type_from_string(get_str(doc, "entity_type"));
  r.forum_channel_id = get_u64(doc, "forum_channel_id");
  r.enabled = get_bool(doc, "enabled", true);
  return r;
}

SyncedThread doc_to_thread(const bson_t* doc) {
  SyncedThread t;
  t.thread_id = get_u64(doc, "thread_id");
  t.guild_id = get_u64(doc, "guild_id");
  t.forum_channel_id = get_u64(doc, "forum_channel_id");
  t.repo_full_name = get_str(doc, "repo_full_name");
  t.number = get_int(doc, "number");
  t.entity_type = entity_type_from_string(get_str(doc, "entity_type"));
  t.state = issue_state_from_string(get_str(doc, "state", "open"));
  t.title = get_str(doc, "title");
  t.applied_tags_json = get_str(doc, "applied_tags_json", "[]");
  t.creator_discord_id = get_u64(doc, "creator_discord_id");
  t.last_discord_message_id = get_u64(doc, "last_discord_message_id");
  t.head_sha = get_str(doc, "head_sha");
  return t;
}

SyncedMessage doc_to_message(const bson_t* doc) {
  SyncedMessage m;
  m.discord_message_id = get_u64(doc, "discord_message_id");
  m.thread_id = get_u64(doc, "thread_id");
  m.github_comment_id = get_opt_i64(doc, "github_comment_id");
  m.webhook_id = get_opt_u64(doc, "webhook_id");
  m.is_starter = get_bool(doc, "is_starter");
  m.content_hash = get_str(doc, "content_hash");
  m.author_discord_id = get_u64(doc, "author_discord_id");
  m.posted_via_user_oauth = get_bool(doc, "posted_via_user_oauth");
  m.author_username = get_str(doc, "author_username");
  m.author_avatar_url = get_str(doc, "author_avatar_url");
  return m;
}

OutboxJob doc_to_outbox_job(const bson_t* doc) {
  OutboxJob job;
  job.id = get_i64(doc, "id");
  job.guild_id = get_u64(doc, "guild_id");
  job.repo_full_name = get_str(doc, "repo_full_name");
  job.ordering_key = get_str(doc, "ordering_key");
  job.platform = target_platform_from_string(get_str(doc, "platform"));
  job.action = outbox_action_from_string(get_str(doc, "action"));
  job.payload_json = get_str(doc, "payload_json");
  job.attempts = get_int(doc, "attempts");
  job.next_run_at = get_i64(doc, "next_run_at");
  job.last_error = get_str(doc, "last_error");
  job.created_at = get_i64(doc, "created_at");
  return job;
}

std::string escape_mongo_regex(std::string_view input) {
  std::string out = "^";
  out.reserve(input.size() + 8);
  for (char c : input) {
    switch (c) {
      case '.':
      case '^':
      case '$':
      case '*':
      case '+':
      case '?':
      case '(':
      case ')':
      case '[':
      case ']':
      case '{':
      case '}':
      case '|':
      case '\\':
        out.push_back('\\');
        break;
      default:
        break;
    }
    out.push_back(c);
  }
  out.push_back('$');
  return out;
}

BsonPtr build_outbox_filter(std::optional<int> min_attempts, std::optional<uint64_t> guild_id,
                            const std::optional<std::string>& repo_full_name) {
  BsonPtr filter(bson_new(), &bson_destroy);
  if (min_attempts.has_value()) {
    bson_t sub;
    bson_append_document_begin(filter.get(), "attempts", -1, &sub);
    bson_append_int32(&sub, "$gte", -1, *min_attempts);
    bson_append_document_end(filter.get(), &sub);
  }
  if (guild_id.has_value()) {
    bson_append_int64(filter.get(), "guild_id", -1, to_i64(*guild_id));
  }
  if (repo_full_name.has_value()) {
    const std::string pattern = escape_mongo_regex(*repo_full_name);
    bson_append_regex(filter.get(), "repo_full_name", -1, pattern.c_str(), "i");
  }
  return filter;
}

}  // namespace

struct MongoSyncDatabase::Impl {
  ClientPtr client{nullptr, &mongoc_client_destroy};
  bool initialized = false;

  CollectionPtr collection(const char* name, const std::string& db_name) {
    return CollectionPtr(mongoc_client_get_collection(client.get(), db_name.c_str(), name),
                         &mongoc_collection_destroy);
  }
};

MongoConnectionConfig parse_mongo_uri(const std::string& uri) {
  ensure_mongoc_initialized();

  if (!starts_with_icase(uri, "mongodb://") && !starts_with_icase(uri, "mongodb+srv://")) {
    throw_mongo_error("Invalid MongoDB URI scheme (expected mongodb:// or mongodb+srv://)");
  }

  bson_error_t err{};
  UriPtr parsed(mongoc_uri_new_with_error(uri.c_str(), &err), &mongoc_uri_destroy);
  if (!parsed) {
    throw_mongo_error(std::string("Invalid MongoDB URI: ") + err.message);
  }

  MongoConnectionConfig cfg;
  cfg.uri = uri;
  const char* db = mongoc_uri_get_database(parsed.get());
  cfg.database = (db && *db) ? std::string(db) : std::string("syncbot");
  return cfg;
}

MongoSyncDatabase::MongoSyncDatabase(std::string uri)
    : config_(parse_mongo_uri(uri)), impl_(std::make_unique<Impl>()) {
}

MongoSyncDatabase::~MongoSyncDatabase() {
  shutdown();
}

void MongoSyncDatabase::ensure_ready() {
  if (!impl_ || !impl_->initialized || !impl_->client) {
    throw_mongo_error("MongoDB database is not initialized");
  }
}

void MongoSyncDatabase::create_indexes_locked() {
  struct IndexSpec {
    const char* collection;
    const char* name;
    bool unique;
    std::vector<std::pair<const char*, int>> keys;
  };

  const std::vector<IndexSpec> specs = {
      {"repo_bindings", "uq_guild_repo", true, {{"guild_id", 1}, {"repo_full_name", 1}}},
      {"repo_bindings", "idx_repo", false, {{"repo_full_name", 1}}},
      {"channel_routes",
       "uq_guild_repo_type",
       true,
       {{"guild_id", 1}, {"repo_full_name", 1}, {"entity_type", 1}}},
      {"channel_routes",
       "idx_routes_repo_type",
       false,
       {{"repo_full_name", 1}, {"entity_type", 1}, {"enabled", 1}}},
      {"channel_routes", "idx_routes_forum", false, {{"forum_channel_id", 1}}},
      {"repo_installations", "uq_install_repo", true, {{"repo_full_name", 1}}},
      {"synced_threads", "uq_thread_id", true, {{"thread_id", 1}}},
      {"synced_threads",
       "uq_thread_repo_num_forum",
       true,
       {{"repo_full_name", 1}, {"number", 1}, {"forum_channel_id", 1}}},
      {"synced_threads", "idx_threads_guild_num", false, {{"guild_id", 1}, {"number", -1}}},
      {"synced_threads", "idx_threads_state_id", false, {{"state", 1}, {"thread_id", -1}}},
      {"synced_messages", "uq_discord_message_id", true, {{"discord_message_id", 1}}},
      {"synced_messages", "idx_messages_thread", false, {{"thread_id", 1}}},
      {"synced_messages", "idx_messages_github", false, {{"github_comment_id", 1}}},
      {"forum_webhooks", "uq_forum_webhook", true, {{"forum_channel_id", 1}}},
      {"tag_mappings", "uq_forum_label", true, {{"forum_channel_id", 1}, {"github_label", 1}}},
      {"tag_mappings", "idx_forum_tag", false, {{"forum_channel_id", 1}, {"discord_tag_id", 1}}},
      {"pending_verifications", "uq_pending_nonce", true, {{"nonce", 1}}},
      {"linked_github_users", "uq_linked_discord", true, {{"discord_user_id", 1}}},
      {"sync_checkpoints", "uq_checkpoint_repo", true, {{"repo_full_name", 1}}},
      {"outbox_jobs", "uq_outbox_id", true, {{"id", 1}}},
      {"outbox_jobs", "idx_outbox_order", false, {{"ordering_key", 1}, {"id", 1}}},
      {"outbox_jobs", "idx_outbox_ready", false, {{"next_run_at", 1}, {"id", 1}}},
      {"outbox_jobs", "idx_outbox_guild_repo", false, {{"guild_id", 1}, {"repo_full_name", 1}}},
      {"role_permissions",
       "uq_guild_role_repo",
       true,
       {{"guild_id", 1}, {"role_id", 1}, {"repo_full_name", 1}}},
  };

  for (const auto& spec : specs) {
    BsonPtr key_doc(bson_new(), &bson_destroy);
    for (const auto& [field, dir] : spec.keys) {
      bson_append_int32(key_doc.get(), field, -1, dir);
    }

    BsonPtr idx_entry(bson_new(), &bson_destroy);
    bson_append_document(idx_entry.get(), "key", -1, key_doc.get());
    bson_append_utf8(idx_entry.get(), "name", -1, spec.name, -1);
    if (spec.unique) {
      bson_append_bool(idx_entry.get(), "unique", -1, true);
    }

    BsonPtr idx_array(bson_new(), &bson_destroy);
    bson_append_document(idx_array.get(), "0", -1, idx_entry.get());

    BsonPtr cmd(bson_new(), &bson_destroy);
    bson_append_utf8(cmd.get(), "createIndexes", -1, spec.collection, -1);
    bson_append_array(cmd.get(), "indexes", -1, idx_array.get());

    ScopedBson reply;
    bson_error_t err{};
    if (!mongoc_client_command_simple(impl_->client.get(), config_.database.c_str(), cmd.get(),
                                      nullptr, &reply.doc, &err)) {
      throw_mongo_error(std::string("MongoDB createIndexes failed on ") + spec.collection + " (" +
                        spec.name + "): " + err.message);
    }
  }
}

void MongoSyncDatabase::initialize() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (impl_->initialized) {
    return;
  }

  ensure_mongoc_initialized();
  bson_error_t err{};
  UriPtr parsed(mongoc_uri_new_with_error(config_.uri.c_str(), &err), &mongoc_uri_destroy);
  if (!parsed) {
    throw_mongo_error(std::string("Invalid MongoDB URI: ") + err.message);
  }
  if (!mongoc_uri_has_option(parsed.get(), MONGOC_URI_SERVERSELECTIONTIMEOUTMS)) {
    mongoc_uri_set_option_as_int32(parsed.get(), MONGOC_URI_SERVERSELECTIONTIMEOUTMS, 5000);
  }
  if (!mongoc_uri_has_option(parsed.get(), MONGOC_URI_CONNECTTIMEOUTMS)) {
    mongoc_uri_set_option_as_int32(parsed.get(), MONGOC_URI_CONNECTTIMEOUTMS, 5000);
  }

  ClientPtr client(mongoc_client_new_from_uri_with_error(parsed.get(), &err),
                   &mongoc_client_destroy);
  if (!client) {
    throw_mongo_error(std::string("Failed to create MongoDB client: ") + err.message);
  }

  BsonPtr ping(BCON_NEW("ping", BCON_INT32(1)), &bson_destroy);
  ScopedBson reply;
  if (!mongoc_client_command_simple(client.get(), "admin", ping.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("Failed to connect to MongoDB: ") + err.message);
  }

  impl_->client = std::move(client);
  create_indexes_locked();
  impl_->initialized = true;
  Logger::info("[mongo] Connected to MongoDB (database=" + config_.database + ")");
}

void MongoSyncDatabase::shutdown() {
  std::lock_guard<std::mutex> lock(mtx_);
  if (impl_) {
    if (impl_->client) {
      Logger::debug("[mongo] Closing MongoDB client");
    }
    impl_->client.reset();
    impl_->initialized = false;
  }
}

int64_t MongoSyncDatabase::next_outbox_id_locked() {
  auto coll = impl_->collection("counters", config_.database);
  BsonPtr query(BCON_NEW("_id", BCON_UTF8("outbox_jobs")), &bson_destroy);
  BsonPtr update(BCON_NEW("$inc", "{", "seq", BCON_INT64(1), "}"), &bson_destroy);

  FindAndModifyOptsPtr opts(mongoc_find_and_modify_opts_new(),
                            &mongoc_find_and_modify_opts_destroy);
  mongoc_find_and_modify_opts_set_update(opts.get(), update.get());
  mongoc_find_and_modify_opts_set_flags(
      opts.get(), static_cast<mongoc_find_and_modify_flags_t>(MONGOC_FIND_AND_MODIFY_UPSERT |
                                                              MONGOC_FIND_AND_MODIFY_RETURN_NEW));

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_find_and_modify_with_opts(coll.get(), query.get(), opts.get(), &reply.doc,
                                                   &err)) {
    throw_mongo_error(std::string("MongoDB sequence generation failed: ") + err.message);
  }

  bson_iter_t it;
  bson_iter_t seq_it;
  if (!bson_iter_init_find(&it, &reply.doc, "value") || !BSON_ITER_HOLDS_DOCUMENT(&it) ||
      !bson_iter_recurse(&it, &seq_it) || !bson_iter_find(&seq_it, "seq")) {
    throw_mongo_error("MongoDB sequence generation returned unexpected counter payload");
  }
  return bson_iter_as_int64(&seq_it);
}

void MongoSyncDatabase::insert(const RepoBinding& binding) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  const int64_t now = std::time(nullptr);
  const int64_t created_at = binding.created_at != 0 ? binding.created_at : now;
  const int64_t updated_at = binding.updated_at != 0 ? binding.updated_at : now;

  auto coll = impl_->collection("repo_bindings", config_.database);
  BsonPtr filter(BCON_NEW("guild_id", BCON_INT64(to_i64(binding.guild_id)), "repo_full_name",
                          BCON_UTF8(binding.repo_full_name.c_str())),
                 &bson_destroy);

  BsonPtr set_doc(bson_new(), &bson_destroy);
  append_std_str(set_doc.get(), "auth_mode", auth_mode_to_string(binding.auth_mode));
  if (binding.installation_id.has_value()) {
    bson_append_int64(set_doc.get(), "installation_id", -1, *binding.installation_id);
  } else {
    bson_append_null(set_doc.get(), "installation_id", -1);
  }
  bson_append_int64(set_doc.get(), "verified_by_discord_user", -1,
                    to_i64(binding.verified_by_discord_user));
  bson_append_int64(set_doc.get(), "updated_at", -1, updated_at);

  BsonPtr ins_doc(
      BCON_NEW("guild_id", BCON_INT64(to_i64(binding.guild_id)), "repo_full_name",
               BCON_UTF8(binding.repo_full_name.c_str()), "created_at", BCON_INT64(created_at)),
      &bson_destroy);
  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());
  bson_append_document(update.get(), "$setOnInsert", -1, ins_doc.get());

  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert repo_bindings failed: ") + err.message);
  }
}

void MongoSyncDatabase::insert(const ChannelRoute& route) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("channel_routes", config_.database);

  const std::string etype = entity_type_to_string(route.entity_type);
  BsonPtr filter(
      BCON_NEW("guild_id", BCON_INT64(to_i64(route.guild_id)), "repo_full_name",
               BCON_UTF8(route.repo_full_name.c_str()), "entity_type", BCON_UTF8(etype.c_str())),
      &bson_destroy);
  BsonPtr update(
      BCON_NEW("$set", "{", "forum_channel_id", BCON_INT64(to_i64(route.forum_channel_id)),
               "enabled", BCON_BOOL(route.enabled), "}", "$setOnInsert", "{", "guild_id",
               BCON_INT64(to_i64(route.guild_id)), "repo_full_name",
               BCON_UTF8(route.repo_full_name.c_str()), "entity_type", BCON_UTF8(etype.c_str()),
               "}"),
      &bson_destroy);
  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert channel_routes failed: ") + err.message);
  }
}

void MongoSyncDatabase::insert(const SyncedThread& thread) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_threads", config_.database);

  uint64_t creator_to_store = thread.creator_discord_id;
  {
    BsonPtr existing_filter(BCON_NEW("thread_id", BCON_INT64(to_i64(thread.thread_id))),
                            &bson_destroy);
    CursorPtr cur(
        mongoc_collection_find_with_opts(coll.get(), existing_filter.get(), nullptr, nullptr),
        &mongoc_cursor_destroy);
    const bson_t* doc = nullptr;
    if (mongoc_cursor_next(cur.get(), &doc)) {
      const uint64_t existing_creator = get_u64(doc, "creator_discord_id");
      if (existing_creator != 0) {
        creator_to_store = existing_creator;
      }
    }
  }

  BsonPtr filter(BCON_NEW("thread_id", BCON_INT64(to_i64(thread.thread_id))), &bson_destroy);

  BsonPtr set_doc(bson_new(), &bson_destroy);
  append_std_str(set_doc.get(), "state", issue_state_to_string(thread.state));
  append_std_str(set_doc.get(), "title", thread.title);
  append_std_str(set_doc.get(), "applied_tags_json", thread.applied_tags_json);
  bson_append_int64(set_doc.get(), "creator_discord_id", -1, to_i64(creator_to_store));
  if (!thread.head_sha.empty()) {
    append_std_str(set_doc.get(), "head_sha", thread.head_sha);
  }

  BsonPtr max_doc(
      BCON_NEW("last_discord_message_id", BCON_INT64(to_i64(thread.last_discord_message_id))),
      &bson_destroy);

  BsonPtr ins_doc(bson_new(), &bson_destroy);
  bson_append_int64(ins_doc.get(), "thread_id", -1, to_i64(thread.thread_id));
  bson_append_int64(ins_doc.get(), "guild_id", -1, to_i64(thread.guild_id));
  bson_append_int64(ins_doc.get(), "forum_channel_id", -1, to_i64(thread.forum_channel_id));
  append_std_str(ins_doc.get(), "repo_full_name", thread.repo_full_name);
  bson_append_int32(ins_doc.get(), "number", -1, thread.number);
  append_std_str(ins_doc.get(), "entity_type", entity_type_to_string(thread.entity_type));
  if (thread.head_sha.empty()) {
    bson_append_utf8(ins_doc.get(), "head_sha", -1, "", 0);
  }

  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());
  bson_append_document(update.get(), "$max", -1, max_doc.get());
  bson_append_document(update.get(), "$setOnInsert", -1, ins_doc.get());

  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert synced_threads failed: ") + err.message);
  }
}

void MongoSyncDatabase::insert(const SyncedMessage& message) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_messages", config_.database);

  BsonPtr filter(BCON_NEW("discord_message_id", BCON_INT64(to_i64(message.discord_message_id))),
                 &bson_destroy);

  BsonPtr set_doc(bson_new(), &bson_destroy);
  bson_append_int64(set_doc.get(), "thread_id", -1, to_i64(message.thread_id));
  if (message.github_comment_id.has_value()) {
    bson_append_int64(set_doc.get(), "github_comment_id", -1, *message.github_comment_id);
  } else {
    bson_append_null(set_doc.get(), "github_comment_id", -1);
  }
  if (message.webhook_id.has_value()) {
    bson_append_int64(set_doc.get(), "webhook_id", -1, to_i64(*message.webhook_id));
  } else {
    bson_append_null(set_doc.get(), "webhook_id", -1);
  }
  bson_append_bool(set_doc.get(), "is_starter", -1, message.is_starter);
  append_std_str(set_doc.get(), "content_hash", message.content_hash);
  bson_append_int64(set_doc.get(), "author_discord_id", -1, to_i64(message.author_discord_id));
  bson_append_bool(set_doc.get(), "posted_via_user_oauth", -1, message.posted_via_user_oauth);
  append_std_str(set_doc.get(), "author_username", message.author_username);
  append_std_str(set_doc.get(), "author_avatar_url", message.author_avatar_url);

  BsonPtr ins_doc(BCON_NEW("discord_message_id", BCON_INT64(to_i64(message.discord_message_id))),
                  &bson_destroy);
  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());
  bson_append_document(update.get(), "$setOnInsert", -1, ins_doc.get());

  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert synced_messages failed: ") + err.message);
  }
}

void MongoSyncDatabase::insert(const ForumWebhook& webhook) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("forum_webhooks", config_.database);

  BsonPtr filter(BCON_NEW("forum_channel_id", BCON_INT64(to_i64(webhook.forum_channel_id))),
                 &bson_destroy);
  BsonPtr set_doc(bson_new(), &bson_destroy);
  bson_append_int64(set_doc.get(), "webhook_id", -1, to_i64(webhook.webhook_id));
  append_std_str(set_doc.get(), "webhook_token", webhook.webhook_token);

  BsonPtr ins_doc(BCON_NEW("forum_channel_id", BCON_INT64(to_i64(webhook.forum_channel_id))),
                  &bson_destroy);
  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());
  bson_append_document(update.get(), "$setOnInsert", -1, ins_doc.get());

  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert forum_webhooks failed: ") + err.message);
  }
}

int64_t MongoSyncDatabase::insert(const OutboxJob& job) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  const int64_t new_id = next_outbox_id_locked();

  auto coll = impl_->collection("outbox_jobs", config_.database);
  BsonPtr doc(bson_new(), &bson_destroy);
  bson_append_int64(doc.get(), "id", -1, new_id);
  bson_append_int64(doc.get(), "guild_id", -1, to_i64(job.guild_id));
  append_std_str(doc.get(), "repo_full_name", job.repo_full_name);
  append_std_str(doc.get(), "ordering_key", job.ordering_key);
  append_std_str(doc.get(), "platform", target_platform_to_string(job.platform));
  append_std_str(doc.get(), "action", outbox_action_to_string(job.action));
  append_std_str(doc.get(), "payload_json", job.payload_json);
  bson_append_int32(doc.get(), "attempts", -1, job.attempts);
  bson_append_int64(doc.get(), "next_run_at", -1, job.next_run_at);
  append_std_str(doc.get(), "last_error", job.last_error);
  bson_append_int64(doc.get(), "created_at", -1, job.created_at);

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_insert_one(coll.get(), doc.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB insert outbox_jobs failed: ") + err.message);
  }
  return new_id;
}

void MongoSyncDatabase::update(const SyncedThread& thread) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_threads", config_.database);

  BsonPtr filter(BCON_NEW("thread_id", BCON_INT64(to_i64(thread.thread_id))), &bson_destroy);
  BsonPtr set_doc(bson_new(), &bson_destroy);
  append_std_str(set_doc.get(), "state", issue_state_to_string(thread.state));
  append_std_str(set_doc.get(), "title", thread.title);
  append_std_str(set_doc.get(), "applied_tags_json", thread.applied_tags_json);
  if (!thread.head_sha.empty()) {
    append_std_str(set_doc.get(), "head_sha", thread.head_sha);
  }

  BsonPtr max_doc(
      BCON_NEW("last_discord_message_id", BCON_INT64(to_i64(thread.last_discord_message_id))),
      &bson_destroy);

  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());
  bson_append_document(update.get(), "$max", -1, max_doc.get());

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), nullptr, &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB update synced_threads failed: ") + err.message);
  }
}

void MongoSyncDatabase::update(const SyncedMessage& message) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_messages", config_.database);

  BsonPtr filter(BCON_NEW("discord_message_id", BCON_INT64(to_i64(message.discord_message_id))),
                 &bson_destroy);
  BsonPtr set_doc(bson_new(), &bson_destroy);
  if (message.github_comment_id.has_value()) {
    bson_append_int64(set_doc.get(), "github_comment_id", -1, *message.github_comment_id);
  } else {
    bson_append_null(set_doc.get(), "github_comment_id", -1);
  }
  if (message.webhook_id.has_value()) {
    bson_append_int64(set_doc.get(), "webhook_id", -1, to_i64(*message.webhook_id));
  } else {
    bson_append_null(set_doc.get(), "webhook_id", -1);
  }
  append_std_str(set_doc.get(), "content_hash", message.content_hash);
  bson_append_int64(set_doc.get(), "author_discord_id", -1, to_i64(message.author_discord_id));
  bson_append_bool(set_doc.get(), "posted_via_user_oauth", -1, message.posted_via_user_oauth);
  append_std_str(set_doc.get(), "author_username", message.author_username);
  append_std_str(set_doc.get(), "author_avatar_url", message.author_avatar_url);

  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), nullptr, &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB update synced_messages failed: ") + err.message);
  }
}

void MongoSyncDatabase::update_job_retry(int64_t job_id, int attempts, int64_t next_run_at,
                                         const std::string& last_error) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter(BCON_NEW("id", BCON_INT64(job_id)), &bson_destroy);
  BsonPtr set_doc(bson_new(), &bson_destroy);
  bson_append_int32(set_doc.get(), "attempts", -1, attempts);
  bson_append_int64(set_doc.get(), "next_run_at", -1, next_run_at);
  append_std_str(set_doc.get(), "last_error", last_error);

  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), nullptr, &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB update outbox_jobs failed: ") + err.message);
  }
}

void MongoSyncDatabase::upsert_repo_installation(const std::string& repo_full_name,
                                                 int64_t installation_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("repo_installations", config_.database);

  BsonPtr filter(BCON_NEW("repo_full_name", BCON_UTF8(repo_full_name.c_str())), &bson_destroy);
  BsonPtr update(BCON_NEW("$set", "{", "installation_id", BCON_INT64(installation_id), "updated_at",
                          BCON_INT64(std::time(nullptr)), "}", "$setOnInsert", "{",
                          "repo_full_name", BCON_UTF8(repo_full_name.c_str()), "}"),
                 &bson_destroy);
  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert repo_installations failed: ") + err.message);
  }
}

void MongoSyncDatabase::remove_repo_installation(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("repo_installations", config_.database);

  BsonPtr filter(BCON_NEW("repo_full_name", BCON_UTF8(repo_full_name.c_str())), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_many(coll.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB delete repo_installations failed: ") + err.message);
  }
}

std::optional<int64_t> MongoSyncDatabase::find_installation_id(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("repo_installations", config_.database);

  BsonPtr filter(BCON_NEW("repo_full_name", BCON_UTF8(repo_full_name.c_str())), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return get_i64(doc, "installation_id");
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find repo_installations failed: ") + err.message);
  }
  return std::nullopt;
}

std::optional<RepoBinding> MongoSyncDatabase::find_binding(uint64_t guild_id,
                                                           const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("repo_bindings", config_.database);

  BsonPtr filter(BCON_NEW("guild_id", BCON_INT64(to_i64(guild_id)), "repo_full_name",
                          BCON_UTF8(repo_full_name.c_str())),
                 &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return doc_to_binding(doc);
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find repo_bindings failed: ") + err.message);
  }
  return std::nullopt;
}

std::vector<RepoBinding> MongoSyncDatabase::find_bindings_by_guild(uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("repo_bindings", config_.database);

  BsonPtr filter(BCON_NEW("guild_id", BCON_INT64(to_i64(guild_id))), &bson_destroy);
  BsonPtr opts(BCON_NEW("sort", "{", "repo_full_name", BCON_INT32(1), "}"), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  std::vector<RepoBinding> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_binding(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find bindings_by_guild failed: ") + err.message);
  }
  return out;
}

std::vector<RepoBinding> MongoSyncDatabase::find_bindings_by_repo(
    const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("repo_bindings", config_.database);

  BsonPtr filter(BCON_NEW("repo_full_name", BCON_UTF8(repo_full_name.c_str())), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  std::vector<RepoBinding> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_binding(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find bindings_by_repo failed: ") + err.message);
  }
  return out;
}

std::vector<std::string> MongoSyncDatabase::list_bound_repos() {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("channel_routes", config_.database);

  BsonPtr filter(BCON_NEW("enabled", BCON_BOOL(true)), &bson_destroy);
  BsonPtr opts(BCON_NEW("projection", "{", "repo_full_name", BCON_INT32(1), "}"), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  std::set<std::string> unique_repos;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    unique_repos.insert(get_str(doc, "repo_full_name"));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB list_bound_repos failed: ") + err.message);
  }
  return std::vector<std::string>(unique_repos.begin(), unique_repos.end());
}

std::vector<uint64_t> MongoSyncDatabase::list_bound_guilds() {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("channel_routes", config_.database);

  BsonPtr filter(BCON_NEW("enabled", BCON_BOOL(true)), &bson_destroy);
  BsonPtr opts(BCON_NEW("projection", "{", "guild_id", BCON_INT32(1), "}"), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  std::set<uint64_t> unique_guilds;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    unique_guilds.insert(get_u64(doc, "guild_id"));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB list_bound_guilds failed: ") + err.message);
  }
  return std::vector<uint64_t>(unique_guilds.begin(), unique_guilds.end());
}

std::vector<ChannelRoute> MongoSyncDatabase::find_active_routes(const std::string& repo_full_name,
                                                                EntityType type) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("channel_routes", config_.database);

  const std::string etype = entity_type_to_string(type);
  BsonPtr filter(BCON_NEW("repo_full_name", BCON_UTF8(repo_full_name.c_str()), "entity_type",
                          BCON_UTF8(etype.c_str()), "enabled", BCON_BOOL(true)),
                 &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  std::vector<ChannelRoute> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_route(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_active_routes failed: ") + err.message);
  }
  return out;
}

std::vector<ChannelRoute> MongoSyncDatabase::find_routes_by_forum(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("channel_routes", config_.database);

  BsonPtr filter(BCON_NEW("forum_channel_id", BCON_INT64(to_i64(forum_channel_id)), "enabled",
                          BCON_BOOL(true)),
                 &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  std::vector<ChannelRoute> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_route(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_routes_by_forum failed: ") + err.message);
  }
  return out;
}

std::vector<ChannelRoute> MongoSyncDatabase::find_routes_by_guild(uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("channel_routes", config_.database);

  BsonPtr filter(BCON_NEW("guild_id", BCON_INT64(to_i64(guild_id))), &bson_destroy);
  BsonPtr opts(
      BCON_NEW("sort", "{", "repo_full_name", BCON_INT32(1), "entity_type", BCON_INT32(1), "}"),
      &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  std::vector<ChannelRoute> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_route(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_routes_by_guild failed: ") + err.message);
  }
  return out;
}

std::optional<SyncedThread> MongoSyncDatabase::find_thread_by_id(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_threads", config_.database);

  BsonPtr filter(BCON_NEW("thread_id", BCON_INT64(to_i64(thread_id))), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return doc_to_thread(doc);
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_thread_by_id failed: ") + err.message);
  }
  return std::nullopt;
}

std::optional<SyncedThread> MongoSyncDatabase::find_thread_by_issue(
    const std::string& repo_full_name, int number, uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_threads", config_.database);

  BsonPtr filter(
      BCON_NEW("repo_full_name", BCON_UTF8(repo_full_name.c_str()), "number", BCON_INT32(number),
               "forum_channel_id", BCON_INT64(to_i64(forum_channel_id))),
      &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return doc_to_thread(doc);
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_thread_by_issue failed: ") + err.message);
  }
  return std::nullopt;
}

std::vector<SyncedThread> MongoSyncDatabase::find_threads_by_issue(
    const std::string& repo_full_name, int number) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_threads", config_.database);

  BsonPtr filter(
      BCON_NEW("repo_full_name", BCON_UTF8(repo_full_name.c_str()), "number", BCON_INT32(number)),
      &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  std::vector<SyncedThread> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_thread(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_threads_by_issue failed: ") + err.message);
  }
  return out;
}

std::vector<SyncedThread> MongoSyncDatabase::find_threads_by_forum(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_threads", config_.database);

  BsonPtr filter(BCON_NEW("forum_channel_id", BCON_INT64(to_i64(forum_channel_id))), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  std::vector<SyncedThread> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_thread(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_threads_by_forum failed: ") + err.message);
  }
  return out;
}

std::vector<SyncedThread> MongoSyncDatabase::find_threads_by_guild(uint64_t guild_id,
                                                                   size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_threads", config_.database);

  BsonPtr filter(BCON_NEW("guild_id", BCON_INT64(to_i64(guild_id))), &bson_destroy);
  BsonPtr opts(BCON_NEW("sort", "{", "number", BCON_INT32(-1), "}", "limit",
                        BCON_INT64(static_cast<int64_t>(limit))),
               &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  std::vector<SyncedThread> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_thread(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_threads_by_guild failed: ") + err.message);
  }
  return out;
}

std::vector<SyncedThread> MongoSyncDatabase::find_open_threads(size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_threads", config_.database);

  BsonPtr filter(BCON_NEW("state", BCON_UTF8("open")), &bson_destroy);
  BsonPtr opts(BCON_NEW("sort", "{", "thread_id", BCON_INT32(-1), "}", "limit",
                        BCON_INT64(static_cast<int64_t>(limit))),
               &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  std::vector<SyncedThread> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_thread(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_open_threads failed: ") + err.message);
  }
  return out;
}

void MongoSyncDatabase::update_thread_last_message(uint64_t thread_id, uint64_t message_id) {
  if (thread_id == 0 || message_id == 0) {
    return;
  }
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_threads", config_.database);

  BsonPtr filter(BCON_NEW("thread_id", BCON_INT64(to_i64(thread_id))), &bson_destroy);
  BsonPtr update(
      BCON_NEW("$max", "{", "last_discord_message_id", BCON_INT64(to_i64(message_id)), "}"),
      &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), nullptr, &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB update_thread_last_message failed: ") + err.message);
  }
}

std::optional<SyncedMessage> MongoSyncDatabase::find_message_by_discord_id(
    uint64_t discord_msg_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_messages", config_.database);

  BsonPtr filter(BCON_NEW("discord_message_id", BCON_INT64(to_i64(discord_msg_id))), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return doc_to_message(doc);
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_message_by_discord_id failed: ") + err.message);
  }
  return std::nullopt;
}

std::optional<SyncedMessage> MongoSyncDatabase::find_message_by_github_id(
    uint64_t thread_id, int64_t github_comment_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_messages", config_.database);

  BsonPtr filter(BCON_NEW("thread_id", BCON_INT64(to_i64(thread_id)), "github_comment_id",
                          BCON_INT64(github_comment_id)),
                 &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return doc_to_message(doc);
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_message_by_github_id failed: ") + err.message);
  }
  return std::nullopt;
}

std::vector<SyncedMessage> MongoSyncDatabase::find_messages_by_github_id(
    int64_t github_comment_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_messages", config_.database);

  BsonPtr filter(BCON_NEW("github_comment_id", BCON_INT64(github_comment_id)), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  std::vector<SyncedMessage> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_message(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_messages_by_github_id failed: ") + err.message);
  }
  return out;
}

std::optional<SyncedMessage> MongoSyncDatabase::find_starter_message(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_messages", config_.database);

  BsonPtr filter(
      BCON_NEW("thread_id", BCON_INT64(to_i64(thread_id)), "is_starter", BCON_BOOL(true)),
      &bson_destroy);
  BsonPtr opts(BCON_NEW("limit", BCON_INT64(1)), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return doc_to_message(doc);
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_starter_message failed: ") + err.message);
  }
  return std::nullopt;
}

std::optional<ForumWebhook> MongoSyncDatabase::find_forum_webhook(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("forum_webhooks", config_.database);

  BsonPtr filter(BCON_NEW("forum_channel_id", BCON_INT64(to_i64(forum_channel_id))), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return ForumWebhook{get_u64(doc, "forum_channel_id"), get_u64(doc, "webhook_id"),
                        get_str(doc, "webhook_token")};
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_forum_webhook failed: ") + err.message);
  }
  return std::nullopt;
}

void MongoSyncDatabase::delete_forum_webhook(uint64_t forum_channel_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("forum_webhooks", config_.database);

  BsonPtr filter(BCON_NEW("forum_channel_id", BCON_INT64(to_i64(forum_channel_id))), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_many(coll.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB delete_forum_webhook failed: ") + err.message);
  }
}

std::optional<uint64_t> MongoSyncDatabase::find_discord_tag(uint64_t forum_channel_id,
                                                            const std::string& github_label) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("tag_mappings", config_.database);

  BsonPtr filter(BCON_NEW("forum_channel_id", BCON_INT64(to_i64(forum_channel_id)), "github_label",
                          BCON_UTF8(github_label.c_str())),
                 &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return get_u64(doc, "discord_tag_id");
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_discord_tag failed: ") + err.message);
  }
  return std::nullopt;
}

std::optional<std::string> MongoSyncDatabase::find_github_label(uint64_t forum_channel_id,
                                                                uint64_t discord_tag_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("tag_mappings", config_.database);

  BsonPtr filter(BCON_NEW("forum_channel_id", BCON_INT64(to_i64(forum_channel_id)),
                          "discord_tag_id", BCON_INT64(to_i64(discord_tag_id))),
                 &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return get_str(doc, "github_label");
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_github_label failed: ") + err.message);
  }
  return std::nullopt;
}

void MongoSyncDatabase::upsert_tag_mapping(uint64_t forum_channel_id,
                                           const std::string& github_label,
                                           uint64_t discord_tag_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("tag_mappings", config_.database);

  BsonPtr filter(BCON_NEW("forum_channel_id", BCON_INT64(to_i64(forum_channel_id)), "github_label",
                          BCON_UTF8(github_label.c_str())),
                 &bson_destroy);
  BsonPtr update(
      BCON_NEW("$set", "{", "discord_tag_id", BCON_INT64(to_i64(discord_tag_id)), "}",
               "$setOnInsert", "{", "forum_channel_id", BCON_INT64(to_i64(forum_channel_id)),
               "github_label", BCON_UTF8(github_label.c_str()), "}"),
      &bson_destroy);
  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert_tag_mapping failed: ") + err.message);
  }
}

void MongoSyncDatabase::save_pending_verification(const PendingVerification& pending) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("pending_verifications", config_.database);

  BsonPtr filter(BCON_NEW("nonce", BCON_UTF8(pending.nonce.c_str())), &bson_destroy);
  BsonPtr set_doc(bson_new(), &bson_destroy);
  append_std_str(set_doc.get(), "purpose", pending.purpose);
  bson_append_int64(set_doc.get(), "guild_id", -1, to_i64(pending.guild_id));
  bson_append_int64(set_doc.get(), "discord_user_id", -1, to_i64(pending.discord_user_id));
  append_std_str(set_doc.get(), "repo_full_name", pending.repo_full_name);
  if (pending.issues_channel_id.has_value()) {
    bson_append_int64(set_doc.get(), "issues_channel_id", -1, to_i64(*pending.issues_channel_id));
  } else {
    bson_append_null(set_doc.get(), "issues_channel_id", -1);
  }
  if (pending.prs_channel_id.has_value()) {
    bson_append_int64(set_doc.get(), "prs_channel_id", -1, to_i64(*pending.prs_channel_id));
  } else {
    bson_append_null(set_doc.get(), "prs_channel_id", -1);
  }
  bson_append_int64(set_doc.get(), "expires_at", -1, pending.expires_at);

  BsonPtr ins_doc(BCON_NEW("nonce", BCON_UTF8(pending.nonce.c_str())), &bson_destroy);
  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());
  bson_append_document(update.get(), "$setOnInsert", -1, ins_doc.get());

  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB save_pending_verification failed: ") + err.message);
  }
}

std::optional<PendingVerification> MongoSyncDatabase::consume_pending_verification(
    const std::string& nonce, int64_t now_epoch_sec) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("pending_verifications", config_.database);

  {
    BsonPtr purge_filter(BCON_NEW("expires_at", "{", "$lt", BCON_INT64(now_epoch_sec), "}"),
                         &bson_destroy);
    ScopedBson purge_reply;
    bson_error_t err{};
    if (!mongoc_collection_delete_many(coll.get(), purge_filter.get(), nullptr, &purge_reply.doc,
                                       &err)) {
      throw_mongo_error(std::string("MongoDB purge pending_verifications failed: ") + err.message);
    }
  }

  BsonPtr query(BCON_NEW("nonce", BCON_UTF8(nonce.c_str())), &bson_destroy);
  FindAndModifyOptsPtr opts(mongoc_find_and_modify_opts_new(),
                            &mongoc_find_and_modify_opts_destroy);
  mongoc_find_and_modify_opts_set_flags(opts.get(), MONGOC_FIND_AND_MODIFY_REMOVE);

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_find_and_modify_with_opts(coll.get(), query.get(), opts.get(), &reply.doc,
                                                   &err)) {
    throw_mongo_error(std::string("MongoDB consume_pending_verification failed: ") + err.message);
  }

  bson_iter_t it;
  if (!bson_iter_init_find(&it, &reply.doc, "value") || !BSON_ITER_HOLDS_DOCUMENT(&it)) {
    return std::nullopt;
  }

  uint32_t doc_len = 0;
  const uint8_t* doc_data = nullptr;
  bson_iter_document(&it, &doc_len, &doc_data);
  bson_t doc;
  if (!bson_init_static(&doc, doc_data, doc_len)) {
    return std::nullopt;
  }

  PendingVerification pv;
  pv.nonce = get_str(&doc, "nonce");
  pv.purpose = get_str(&doc, "purpose", "bind");
  pv.guild_id = get_u64(&doc, "guild_id");
  pv.discord_user_id = get_u64(&doc, "discord_user_id");
  pv.repo_full_name = get_str(&doc, "repo_full_name");
  pv.issues_channel_id = get_opt_u64(&doc, "issues_channel_id");
  pv.prs_channel_id = get_opt_u64(&doc, "prs_channel_id");
  pv.expires_at = get_i64(&doc, "expires_at");
  return pv;
}

void MongoSyncDatabase::upsert_linked_user(const LinkedGitHubUser& user) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("linked_github_users", config_.database);
  const int64_t updated_at = user.updated_at != 0 ? user.updated_at : std::time(nullptr);

  BsonPtr filter(BCON_NEW("discord_user_id", BCON_INT64(to_i64(user.discord_user_id))),
                 &bson_destroy);
  BsonPtr set_doc(bson_new(), &bson_destroy);
  append_std_str(set_doc.get(), "github_login", user.github_login);
  append_std_str(set_doc.get(), "access_token", user.access_token);
  append_std_str(set_doc.get(), "refresh_token", user.refresh_token);
  bson_append_int64(set_doc.get(), "expires_at", -1, user.expires_at);
  bson_append_int64(set_doc.get(), "updated_at", -1, updated_at);

  BsonPtr ins_doc(BCON_NEW("discord_user_id", BCON_INT64(to_i64(user.discord_user_id))),
                  &bson_destroy);
  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());
  bson_append_document(update.get(), "$setOnInsert", -1, ins_doc.get());

  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert_linked_user failed: ") + err.message);
  }
}

std::optional<LinkedGitHubUser> MongoSyncDatabase::find_linked_user(uint64_t discord_user_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("linked_github_users", config_.database);

  BsonPtr filter(BCON_NEW("discord_user_id", BCON_INT64(to_i64(discord_user_id))), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    LinkedGitHubUser u;
    u.discord_user_id = get_u64(doc, "discord_user_id");
    u.github_login = get_str(doc, "github_login");
    u.access_token = get_str(doc, "access_token");
    u.refresh_token = get_str(doc, "refresh_token");
    u.expires_at = get_i64(doc, "expires_at");
    u.updated_at = get_i64(doc, "updated_at");
    return u;
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_linked_user failed: ") + err.message);
  }
  return std::nullopt;
}

void MongoSyncDatabase::delete_linked_user(uint64_t discord_user_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("linked_github_users", config_.database);

  BsonPtr filter(BCON_NEW("discord_user_id", BCON_INT64(to_i64(discord_user_id))), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_many(coll.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB delete_linked_user failed: ") + err.message);
  }
}

int64_t MongoSyncDatabase::get_repo_sync_checkpoint(const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("sync_checkpoints", config_.database);

  BsonPtr filter(BCON_NEW("repo_full_name", BCON_UTF8(repo_full_name.c_str())), &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), nullptr, nullptr),
                &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return get_i64(doc, "last_github_synced_at");
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB get_repo_sync_checkpoint failed: ") + err.message);
  }
  return 0;
}

void MongoSyncDatabase::upsert_repo_sync_checkpoint(const std::string& repo_full_name,
                                                    int64_t epoch_sec) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("sync_checkpoints", config_.database);

  BsonPtr filter(BCON_NEW("repo_full_name", BCON_UTF8(repo_full_name.c_str())), &bson_destroy);
  BsonPtr update(
      BCON_NEW("$max", "{", "last_github_synced_at", BCON_INT64(epoch_sec), "}", "$setOnInsert",
               "{", "repo_full_name", BCON_UTF8(repo_full_name.c_str()), "}"),
      &bson_destroy);
  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert_repo_sync_checkpoint failed: ") + err.message);
  }
}

void MongoSyncDatabase::delete_thread(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();

  {
    auto msgs = impl_->collection("synced_messages", config_.database);
    BsonPtr filter(BCON_NEW("thread_id", BCON_INT64(to_i64(thread_id))), &bson_destroy);
    ScopedBson reply;
    bson_error_t err{};
    if (!mongoc_collection_delete_many(msgs.get(), filter.get(), nullptr, &reply.doc, &err)) {
      throw_mongo_error(std::string("MongoDB delete thread messages failed: ") + err.message);
    }
  }

  auto threads = impl_->collection("synced_threads", config_.database);
  BsonPtr filter(BCON_NEW("thread_id", BCON_INT64(to_i64(thread_id))), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_many(threads.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB delete_thread failed: ") + err.message);
  }
}

void MongoSyncDatabase::delete_message(uint64_t discord_msg_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("synced_messages", config_.database);

  BsonPtr filter(BCON_NEW("discord_message_id", BCON_INT64(to_i64(discord_msg_id))), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_many(coll.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB delete_message failed: ") + err.message);
  }
}

void MongoSyncDatabase::delete_route(uint64_t guild_id, const std::string& repo_full_name,
                                     std::optional<EntityType> type) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("channel_routes", config_.database);

  BsonPtr filter(bson_new(), &bson_destroy);
  bson_append_int64(filter.get(), "guild_id", -1, to_i64(guild_id));
  append_std_str(filter.get(), "repo_full_name", repo_full_name);
  if (type.has_value()) {
    append_std_str(filter.get(), "entity_type", entity_type_to_string(*type));
  }

  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_many(coll.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB delete_route failed: ") + err.message);
  }
}

void MongoSyncDatabase::delete_binding_if_unused(uint64_t guild_id,
                                                 const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto routes = impl_->collection("channel_routes", config_.database);

  BsonPtr count_filter(BCON_NEW("guild_id", BCON_INT64(to_i64(guild_id)), "repo_full_name",
                                BCON_UTF8(repo_full_name.c_str()), "enabled", BCON_BOOL(true)),
                       &bson_destroy);
  bson_error_t err{};
  const int64_t remaining = mongoc_collection_count_documents(routes.get(), count_filter.get(),
                                                              nullptr, nullptr, nullptr, &err);
  if (remaining < 0) {
    throw_mongo_error(std::string("MongoDB count active routes failed: ") + err.message);
  }
  if (remaining == 0) {
    auto bindings = impl_->collection("repo_bindings", config_.database);
    BsonPtr del_filter(BCON_NEW("guild_id", BCON_INT64(to_i64(guild_id)), "repo_full_name",
                                BCON_UTF8(repo_full_name.c_str())),
                       &bson_destroy);
    ScopedBson reply;
    if (!mongoc_collection_delete_many(bindings.get(), del_filter.get(), nullptr, &reply.doc,
                                       &err)) {
      throw_mongo_error(std::string("MongoDB delete unused binding failed: ") + err.message);
    }
  }
}

std::optional<OutboxJob> MongoSyncDatabase::claim_next_ready_job(int64_t now_epoch_sec,
                                                                 int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr pipeline(
      BCON_NEW("pipeline", "[", "{", "$match", "{", "attempts", "{", "$lt",
               BCON_INT32(max_attempts), "}", "}", "}", "{", "$sort", "{", "id", BCON_INT32(1), "}",
               "}", "{", "$group", "{", "_id", BCON_UTF8("$ordering_key"), "head", "{", "$first",
               BCON_UTF8("$$ROOT"), "}", "}", "}", "{", "$replaceRoot", "{", "newRoot",
               BCON_UTF8("$head"), "}", "}", "{", "$match", "{", "next_run_at", "{", "$lte",
               BCON_INT64(now_epoch_sec), "}", "}", "}", "{", "$sort", "{", "next_run_at",
               BCON_INT32(1), "id", BCON_INT32(1), "}", "}", "{", "$limit", BCON_INT32(1), "}",
               "]"),
      &bson_destroy);

  CursorPtr cur(
      mongoc_collection_aggregate(coll.get(), MONGOC_QUERY_NONE, pipeline.get(), nullptr, nullptr),
      &mongoc_cursor_destroy);
  const bson_t* doc = nullptr;
  if (mongoc_cursor_next(cur.get(), &doc)) {
    return doc_to_outbox_job(doc);
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB claim_next_ready_job failed: ") + err.message);
  }
  return std::nullopt;
}

void MongoSyncDatabase::complete_job(int64_t job_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter(BCON_NEW("id", BCON_INT64(job_id)), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_many(coll.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB complete_job failed: ") + err.message);
  }
}

size_t MongoSyncDatabase::pending_job_count(std::optional<uint64_t> guild_id,
                                            const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter = build_outbox_filter(std::nullopt, guild_id, repo_full_name);
  bson_error_t err{};
  const int64_t n =
      mongoc_collection_count_documents(coll.get(), filter.get(), nullptr, nullptr, nullptr, &err);
  if (n < 0) {
    throw_mongo_error(std::string("MongoDB pending_job_count failed: ") + err.message);
  }
  return static_cast<size_t>(n);
}

size_t MongoSyncDatabase::failed_job_count(int max_attempts, std::optional<uint64_t> guild_id,
                                           const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter = build_outbox_filter(max_attempts, guild_id, repo_full_name);
  bson_error_t err{};
  const int64_t n =
      mongoc_collection_count_documents(coll.get(), filter.get(), nullptr, nullptr, nullptr, &err);
  if (n < 0) {
    throw_mongo_error(std::string("MongoDB failed_job_count failed: ") + err.message);
  }
  return static_cast<size_t>(n);
}

std::vector<OutboxJob> MongoSyncDatabase::find_failed_jobs(
    int max_attempts, size_t limit, std::optional<uint64_t> guild_id,
    const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter = build_outbox_filter(max_attempts, guild_id, repo_full_name);
  BsonPtr opts(BCON_NEW("sort", "{", "id", BCON_INT32(-1), "}", "limit",
                        BCON_INT64(static_cast<int64_t>(limit))),
               &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  std::vector<OutboxJob> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_outbox_job(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_failed_jobs failed: ") + err.message);
  }
  return out;
}

std::vector<OutboxJob> MongoSyncDatabase::find_jobs_without_metadata(size_t limit) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter(
      BCON_NEW("$or", "[", "{", "guild_id", BCON_INT64(0), "}", "{", "guild_id", "{", "$exists",
               BCON_BOOL(false), "}", "}", "{", "repo_full_name", BCON_UTF8(""), "}", "{",
               "repo_full_name", "{", "$exists", BCON_BOOL(false), "}", "}", "]"),
      &bson_destroy);
  BsonPtr opts(BCON_NEW("sort", "{", "id", BCON_INT32(1), "}", "limit",
                        BCON_INT64(static_cast<int64_t>(limit))),
               &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  std::vector<OutboxJob> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    out.push_back(doc_to_outbox_job(doc));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_jobs_without_metadata failed: ") + err.message);
  }
  return out;
}

void MongoSyncDatabase::update_job_metadata(int64_t job_id, uint64_t guild_id,
                                            const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter(BCON_NEW("id", BCON_INT64(job_id)), &bson_destroy);
  BsonPtr set_doc(bson_new(), &bson_destroy);
  if (guild_id != 0) {
    bson_append_int64(set_doc.get(), "guild_id", -1, to_i64(guild_id));
  }
  if (!repo_full_name.empty()) {
    append_std_str(set_doc.get(), "repo_full_name", repo_full_name);
  }
  if (bson_empty(set_doc.get())) {
    return;
  }

  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), nullptr, &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB update_job_metadata failed: ") + err.message);
  }
}

bool MongoSyncDatabase::retry_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter(BCON_NEW("id", BCON_INT64(job_id), "guild_id", BCON_INT64(to_i64(guild_id)),
                          "attempts", "{", "$gte", BCON_INT32(max_attempts), "}"),
                 &bson_destroy);
  BsonPtr update(BCON_NEW("$set", "{", "attempts", BCON_INT32(0), "next_run_at", BCON_INT64(0),
                          "last_error", BCON_UTF8(""), "}"),
                 &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), nullptr, &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB retry_failed_job failed: ") + err.message);
  }
  return get_i64(&reply.doc, "modifiedCount") > 0;
}

size_t MongoSyncDatabase::retry_failed_jobs(uint64_t guild_id, int max_attempts,
                                            const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter = build_outbox_filter(max_attempts, guild_id, repo_full_name);
  BsonPtr update(BCON_NEW("$set", "{", "attempts", BCON_INT32(0), "next_run_at", BCON_INT64(0),
                          "last_error", BCON_UTF8(""), "}"),
                 &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_many(coll.get(), filter.get(), update.get(), nullptr, &reply.doc,
                                     &err)) {
    throw_mongo_error(std::string("MongoDB retry_failed_jobs failed: ") + err.message);
  }
  return static_cast<size_t>(std::max<int64_t>(0, get_i64(&reply.doc, "modifiedCount")));
}

bool MongoSyncDatabase::delete_failed_job(int64_t job_id, uint64_t guild_id, int max_attempts) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter(BCON_NEW("id", BCON_INT64(job_id), "guild_id", BCON_INT64(to_i64(guild_id)),
                          "attempts", "{", "$gte", BCON_INT32(max_attempts), "}"),
                 &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_one(coll.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB delete_failed_job failed: ") + err.message);
  }
  return get_i64(&reply.doc, "deletedCount") > 0;
}

size_t MongoSyncDatabase::delete_failed_jobs(uint64_t guild_id, int max_attempts,
                                             const std::optional<std::string>& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("outbox_jobs", config_.database);

  BsonPtr filter = build_outbox_filter(max_attempts, guild_id, repo_full_name);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_many(coll.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB delete_failed_jobs failed: ") + err.message);
  }
  return static_cast<size_t>(std::max<int64_t>(0, get_i64(&reply.doc, "deletedCount")));
}

void MongoSyncDatabase::upsert_role_permission(const RolePermissionRule& rule) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("role_permissions", config_.database);
  const int64_t updated_at = rule.updated_at != 0 ? rule.updated_at : std::time(nullptr);

  BsonPtr filter(BCON_NEW("guild_id", BCON_INT64(to_i64(rule.guild_id)), "role_id",
                          BCON_INT64(to_i64(rule.role_id)), "repo_full_name",
                          BCON_UTF8(rule.repo_full_name.c_str())),
                 &bson_destroy);

  BsonPtr set_doc(bson_new(), &bson_destroy);
  bson_append_int64(set_doc.get(), "allow_mask", -1, static_cast<int64_t>(rule.allow_mask));
  bson_append_int64(set_doc.get(), "deny_mask", -1, static_cast<int64_t>(rule.deny_mask));
  bson_append_int64(set_doc.get(), "updated_at", -1, updated_at);

  BsonPtr ins_doc(BCON_NEW("guild_id", BCON_INT64(to_i64(rule.guild_id)), "role_id",
                           BCON_INT64(to_i64(rule.role_id)), "repo_full_name",
                           BCON_UTF8(rule.repo_full_name.c_str())),
                  &bson_destroy);
  BsonPtr update(bson_new(), &bson_destroy);
  bson_append_document(update.get(), "$set", -1, set_doc.get());
  bson_append_document(update.get(), "$setOnInsert", -1, ins_doc.get());

  BsonPtr opts(BCON_NEW("upsert", BCON_BOOL(true)), &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_update_one(coll.get(), filter.get(), update.get(), opts.get(), &reply.doc,
                                    &err)) {
    throw_mongo_error(std::string("MongoDB upsert_role_permission failed: ") + err.message);
  }
}

void MongoSyncDatabase::delete_role_permission(uint64_t guild_id, uint64_t role_id,
                                               const std::string& repo_full_name) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("role_permissions", config_.database);

  BsonPtr filter(
      BCON_NEW("guild_id", BCON_INT64(to_i64(guild_id)), "role_id", BCON_INT64(to_i64(role_id)),
               "repo_full_name", BCON_UTF8(repo_full_name.c_str())),
      &bson_destroy);
  ScopedBson reply;
  bson_error_t err{};
  if (!mongoc_collection_delete_many(coll.get(), filter.get(), nullptr, &reply.doc, &err)) {
    throw_mongo_error(std::string("MongoDB delete_role_permission failed: ") + err.message);
  }
}

std::vector<RolePermissionRule> MongoSyncDatabase::find_role_permissions_by_guild(
    uint64_t guild_id) {
  std::lock_guard<std::mutex> lock(mtx_);
  ensure_ready();
  auto coll = impl_->collection("role_permissions", config_.database);

  BsonPtr filter(BCON_NEW("guild_id", BCON_INT64(to_i64(guild_id))), &bson_destroy);
  BsonPtr opts(
      BCON_NEW("sort", "{", "role_id", BCON_INT32(1), "repo_full_name", BCON_INT32(1), "}"),
      &bson_destroy);
  CursorPtr cur(mongoc_collection_find_with_opts(coll.get(), filter.get(), opts.get(), nullptr),
                &mongoc_cursor_destroy);
  std::vector<RolePermissionRule> out;
  const bson_t* doc = nullptr;
  while (mongoc_cursor_next(cur.get(), &doc)) {
    RolePermissionRule r;
    r.guild_id = get_u64(doc, "guild_id");
    r.role_id = get_u64(doc, "role_id");
    r.repo_full_name = get_str(doc, "repo_full_name");
    r.allow_mask = static_cast<uint32_t>(get_i64(doc, "allow_mask"));
    r.deny_mask = static_cast<uint32_t>(get_i64(doc, "deny_mask"));
    r.updated_at = get_i64(doc, "updated_at");
    out.push_back(std::move(r));
  }
  bson_error_t err{};
  if (mongoc_cursor_error(cur.get(), &err)) {
    throw_mongo_error(std::string("MongoDB find_role_permissions_by_guild failed: ") + err.message);
  }
  return out;
}

}  // namespace syncbot
