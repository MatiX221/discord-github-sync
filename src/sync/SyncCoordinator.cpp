#include "sync/SyncCoordinator.hpp"

#include <dpp/dpp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <ctime>
#include <dpp/nlohmann/json.hpp>
#include <iostream>
#include <mutex>
#include <optional>
#include <regex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include "adapters/DiscordAdapter.hpp"
#include "adapters/GitHubClient.hpp"
#include "auth/GitHubAppAuthProvider.hpp"
#include "auth/HybridAuthProvider.hpp"
#include "config/AppConfig.hpp"
#include "logging/Logger.hpp"
#include "models/ChannelRoute.hpp"
#include "models/OutboxJob.hpp"
#include "models/RepoBinding.hpp"
#include "models/SyncedTypes.hpp"
#include "storage/ISyncDatabase.hpp"
#include "sync/MarkdownTranslator.hpp"
#include "sync/OutboxWorker.hpp"
#include "sync/TagSyncMapper.hpp"

namespace syncbot {

namespace {

using json = nlohmann::json;

constexpr int64_t kVerificationTtlSeconds = 600;

int64_t current_epoch_seconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string format_iso8601_utc(int64_t epoch_sec) {
  std::time_t t = static_cast<std::time_t>(epoch_sec);
  std::tm utc_tm{};
#ifdef _WIN32
  gmtime_s(&utc_tm, &t);
#else
  gmtime_r(&t, &utc_tm);
#endif
  char buf[32]{};
  if (std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm) == 0) {
    return "1970-01-01T00:00:00Z";
  }
  return std::string(buf);
}

int64_t discord_snowflake_epoch_sec(uint64_t snowflake) {
  return static_cast<int64_t>((snowflake >> 22) / 1000ULL + 1420070400ULL);
}

std::string generate_random_nonce_hex(std::size_t num_bytes = 24) {
  std::vector<unsigned char> buf(num_bytes);
  if (RAND_bytes(buf.data(), static_cast<int>(buf.size())) != 1) {
    throw std::runtime_error("RAND_bytes failed generating OAuth state nonce");
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(buf.size() * 2);
  for (unsigned char b : buf) {
    out.push_back(kHex[(b >> 4) & 0x0F]);
    out.push_back(kHex[b & 0x0F]);
  }
  return out;
}

std::string url_encode(std::string_view value) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(value.size());
  for (unsigned char c : value) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out.push_back(static_cast<char>(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0x0F]);
      out.push_back(kHex[c & 0x0F]);
    }
  }
  return out;
}

bool is_valid_repo_slug(std::string_view repo) {
  const auto slash = repo.find('/');
  if (slash == std::string_view::npos || slash == 0 || slash + 1 >= repo.size()) {
    return false;
  }
  if (repo.find('/', slash + 1) != std::string_view::npos) {
    return false;
  }
  for (char c : repo) {
    if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.' ||
          c == '/')) {
      return false;
    }
  }
  return true;
}

std::optional<std::string> get_opt_string(const dpp::slashcommand_t& event,
                                          const std::string& name) {
  const auto val = event.get_parameter(name);
  if (const auto* s = std::get_if<std::string>(&val)) {
    if (!s->empty()) {
      return *s;
    }
  }
  return std::nullopt;
}

std::optional<uint64_t> get_opt_snowflake(const dpp::slashcommand_t& event,
                                          const std::string& name) {
  const auto val = event.get_parameter(name);
  if (const auto* id = std::get_if<dpp::snowflake>(&val)) {
    if (*id != 0) {
      return static_cast<uint64_t>(*id);
    }
  }
  return std::nullopt;
}

std::optional<int64_t> get_opt_int64(const dpp::slashcommand_t& event, const std::string& name) {
  const auto val = event.get_parameter(name);
  if (const auto* v = std::get_if<int64_t>(&val)) {
    return *v;
  }
  return std::nullopt;
}

const dpp::command_data_option* find_sub_opt(const std::vector<dpp::command_data_option>& opts,
                                             std::string_view name) {
  for (const auto& o : opts) {
    if (o.name == name) {
      return &o;
    }
  }
  return nullptr;
}

std::optional<std::string> get_sub_opt_string(const std::vector<dpp::command_data_option>& opts,
                                              std::string_view name) {
  if (const auto* o = find_sub_opt(opts, name)) {
    if (const auto* s = std::get_if<std::string>(&o->value)) {
      if (!s->empty()) {
        return *s;
      }
    }
  }
  return std::nullopt;
}

std::optional<uint64_t> get_sub_opt_snowflake(const std::vector<dpp::command_data_option>& opts,
                                              std::string_view name) {
  if (const auto* o = find_sub_opt(opts, name)) {
    if (const auto* id = std::get_if<dpp::snowflake>(&o->value)) {
      if (*id != 0) {
        return static_cast<uint64_t>(*id);
      }
    }
  }
  return std::nullopt;
}

std::optional<bool> get_sub_opt_bool(const std::vector<dpp::command_data_option>& opts,
                                     std::string_view name) {
  if (const auto* o = find_sub_opt(opts, name)) {
    if (const auto* b = std::get_if<bool>(&o->value)) {
      return *b;
    }
  }
  return std::nullopt;
}

std::optional<int64_t> get_sub_opt_int64(const std::vector<dpp::command_data_option>& opts,
                                         std::string_view name) {
  if (const auto* o = find_sub_opt(opts, name)) {
    if (const auto* n = std::get_if<int64_t>(&o->value)) {
      return *n;
    }
  }
  return std::nullopt;
}

std::string format_role_display(uint64_t guild_id, uint64_t role_id) {
  if (role_id == guild_id) {
    return "`@everyone`";
  }
  return "<@&" + std::to_string(role_id) + ">";
}

std::string format_mask_list(uint32_t mask) {
  std::ostringstream oss;
  bool first = true;
  for (const auto& desc : all_bot_perms()) {
    if ((mask & perm_bit(desc.perm)) != 0) {
      if (!first) oss << ", ";
      oss << "`" << desc.key << "`";
      first = false;
    }
  }
  return first ? std::string("none") : oss.str();
}

std::vector<uint64_t> extract_member_role_ids(const dpp::guild_member& m) {
  std::vector<uint64_t> roles;
  roles.reserve(m.get_roles().size());
  for (const auto& sf : m.get_roles()) {
    if (sf != 0) {
      roles.push_back(static_cast<uint64_t>(sf));
    }
  }
  return roles;
}

std::string utf8_truncate_with_ellipsis(std::string s, std::size_t max_bytes) {
  if (s.size() <= max_bytes) {
    return s;
  }
  if (max_bytes <= 3) {
    return s.substr(0, max_bytes);
  }
  std::size_t cut = max_bytes - 3;
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
    --cut;
  }
  s.resize(cut);
  s += "...";
  return s;
}

std::string strip_issue_prefix(const std::string& thread_title, int number,
                               const std::string& repo_full_name = {}) {
  return SyncCoordinator::strip_thread_title_prefixes(thread_title, number, repo_full_name);
}

std::string discord_to_github_key(uint64_t thread_id) {
  return "dc2gh:" + std::to_string(thread_id);
}

std::string discord_to_discord_key(uint64_t thread_id) {
  return "dc2dc:" + std::to_string(thread_id);
}

std::string github_ordering_key(const std::string& repo, int number, uint64_t forum_channel_id) {
  return "gh:" + repo + "#" + std::to_string(number) + ":" + std::to_string(forum_channel_id);
}

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string trim_ascii(std::string_view sv) {
  std::size_t start = 0;
  while (start < sv.size() && std::isspace(static_cast<unsigned char>(sv[start]))) {
    ++start;
  }
  std::size_t end = sv.size();
  while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1]))) {
    --end;
  }
  return std::string(sv.substr(start, end - start));
}

bool is_workflow_status_label(std::string_view label) {
  const std::string lower = to_lower_ascii(trim_ascii(label));
  return lower == "todo" || lower == "in progress" || lower == "in review" || lower == "duplicate";
}

bool is_discord_lifecycle_tag(std::string_view label) {
  const std::string lower = to_lower_ascii(trim_ascii(label));
  return lower == "closed" || lower == "merged";
}

std::string format_github_actor_link(const std::string& actor, const std::string& actor_url) {
  if (actor.empty()) {
    return "";
  }
  const std::string url = actor_url.empty() ? ("https://github.com/" + actor) : actor_url;
  return "[" + actor + "](<" + url + ">)";
}

constexpr std::size_t kWebhookJumpLinkReserveBytes = 120;
constexpr std::string_view kOverflowAnchorSuffix = ":ovf";

bool is_overflow_anchor_hash(std::string_view h) {
  return h.size() >= kOverflowAnchorSuffix.size() &&
         h.substr(h.size() - kOverflowAnchorSuffix.size()) == kOverflowAnchorSuffix;
}

std::string make_chunk_content_hash(const DiscordComponentMessage& chunk, bool is_anchor) {
  std::string h = MarkdownTranslator::content_hash(chunk.canonical_fingerprint_input());
  if (is_anchor) {
    h.append(kOverflowAnchorSuffix);
  }
  return h;
}

// Negative sentinel key stored in synced_messages.github_comment_id so starter chunk 0
// and any starter overflow chunks share one sortable group across all 4 DB backends
// without requiring schema changes.
int64_t starter_group_key(uint64_t thread_id) {
  const uint64_t masked = thread_id & 0x7FFFFFFFFFFFFFFFULL;
  return (masked == 0) ? -1 : -static_cast<int64_t>(masked);
}

json serialize_component_blocks(const std::vector<DiscordComponentBlock>& blocks) {
  json arr = json::array();
  for (const auto& b : blocks) {
    if (b.is_media_gallery) {
      arr.push_back(json{{"type", "gallery"}, {"urls", b.image_urls}});
    } else {
      arr.push_back(json{{"type", "text"}, {"text", b.text}});
    }
  }
  return arr;
}

std::vector<DiscordComponentBlock> deserialize_component_blocks(const json& arr) {
  std::vector<DiscordComponentBlock> blocks;
  if (!arr.is_array()) {
    return blocks;
  }
  for (const auto& item : arr) {
    if (!item.is_object()) {
      continue;
    }
    const std::string type = item.value("type", "");
    if (type == "gallery") {
      DiscordComponentBlock b;
      b.is_media_gallery = true;
      if (item.contains("urls") && item["urls"].is_array()) {
        for (const auto& u : item["urls"]) {
          if (u.is_string()) {
            b.image_urls.push_back(u.get<std::string>());
          }
        }
      }
      if (!b.image_urls.empty()) {
        blocks.push_back(std::move(b));
      }
    } else if (type == "text") {
      const std::string text = item.value("text", "");
      if (!text.empty()) {
        blocks.push_back(DiscordComponentBlock{false, text, {}});
      }
    }
  }
  return blocks;
}

std::vector<DiscordComponentBlock> text_to_component_blocks(const std::string& text) {
  return {DiscordComponentBlock{false, text.empty() ? "*Empty message.*" : text, {}}};
}

void prepend_jump_link(std::vector<DiscordComponentBlock>& blocks, uint64_t guild_id,
                       uint64_t thread_id, uint64_t prev_msg_id, std::size_t prev_part_number) {
  const std::string link = "↳ Continued from [part " + std::to_string(prev_part_number) +
                           "](https://discord.com/channels/" + std::to_string(guild_id) + "/" +
                           std::to_string(thread_id) + "/" + std::to_string(prev_msg_id) + ")";
  if (!blocks.empty() && !blocks.front().is_media_gallery) {
    blocks.front().text = link + "\n" + blocks.front().text;
  } else {
    blocks.insert(blocks.begin(), DiscordComponentBlock{false, link, {}});
  }
}

void prepend_author_prefix(std::vector<DiscordComponentBlock>& blocks, const std::string& author) {
  const std::string prefix = "**" + author + "** on GitHub:";
  if (!blocks.empty() && !blocks.front().is_media_gallery) {
    blocks.front().text = prefix + "\n" + blocks.front().text;
  } else {
    blocks.insert(blocks.begin(), DiscordComponentBlock{false, prefix, {}});
  }
}

void append_dup_thread_suffix(std::vector<DiscordComponentMessage>& chunks,
                              const std::string& dup_thread_suffix) {
  if (dup_thread_suffix.empty() || chunks.empty()) {
    return;
  }
  auto& last = chunks.back();
  const std::string clean_suffix = (!dup_thread_suffix.empty() && dup_thread_suffix.front() == '\n')
                                       ? dup_thread_suffix.substr(1)
                                       : dup_thread_suffix;
  if (!last.blocks.empty() && !last.blocks.back().is_media_gallery &&
      last.total_text_chars() + dup_thread_suffix.size() <=
          MarkdownTranslator::kDefaultComponentsV2CharLimit) {
    last.blocks.back().text += dup_thread_suffix;
  } else if (last.blocks.size() < MarkdownTranslator::kDefaultComponentsV2MaxComponents &&
             last.total_text_chars() + clean_suffix.size() <=
                 MarkdownTranslator::kDefaultComponentsV2CharLimit) {
    last.blocks.push_back(DiscordComponentBlock{false, clean_suffix, {}});
  } else {
    chunks.push_back(DiscordComponentMessage{{DiscordComponentBlock{false, clean_suffix, {}}}});
  }
}

std::optional<uint64_t> parse_thread_id_token(std::string_view raw) {
  std::string s = trim_ascii(raw);
  if (s.size() >= 4 && s.rfind("<#", 0) == 0 && s.back() == '>') {
    s = s.substr(2, s.size() - 3);
  }
  if (s.empty()) {
    return std::nullopt;
  }
  for (char c : s) {
    if (!std::isdigit(static_cast<unsigned char>(c))) {
      return std::nullopt;
    }
  }
  try {
    uint64_t id = std::stoull(s);
    // Discord snowflakes are > 1e14; small positive integers are issue numbers.
    if (id >= 100000000000000ULL) {
      return id;
    }
  } catch (const std::exception& ex) {
    Logger::debug(
        std::string("[perms] Resolved permission lookup threw (using guild cache fallback): ") +
        ex.what());
  } catch (...) {
    Logger::debug(
        "[perms] Resolved permission lookup threw unknown error (using guild cache fallback)");
  }
  return std::nullopt;
}

std::optional<int> parse_issue_number_token(std::string_view raw) {
  std::string s = trim_ascii(raw);
  if (!s.empty() && s.front() == '#') {
    s.erase(s.begin());
  }
  if (s.empty() || s.size() > 9) {
    return std::nullopt;
  }
  for (char c : s) {
    if (!std::isdigit(static_cast<unsigned char>(c))) {
      return std::nullopt;
    }
  }
  try {
    int num = std::stoi(s);
    return num > 0 ? std::optional<int>(num) : std::nullopt;
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<int> extract_duplicate_reference(const std::string& text) {
  static const std::regex kDupRegex(R"(\bduplicate\s+of\s+#(\d+)\b)", std::regex_constants::icase);
  std::smatch match;
  if (std::regex_search(text, match, kDupRegex) && match.size() >= 2) {
    try {
      int num = std::stoi(match[1].str());
      return num > 0 ? std::optional<int>(num) : std::nullopt;
    } catch (...) {
    }
  }
  return std::nullopt;
}

std::string sanitize_img_url(std::string_view url) {
  std::string out;
  out.reserve(url.size());
  for (char c : url) {
    if (c == '"' || c == '\'' || c == '<' || c == '>' ||
        std::isspace(static_cast<unsigned char>(c))) {
      continue;
    }
    out.push_back(c);
  }
  return out;
}

std::string format_discord_fallback_body(const std::string& translated, const std::string& username,
                                         const std::string& avatar_url, bool is_issue) {
  const std::string safe_avatar = sanitize_img_url(avatar_url);
  std::string badge;
  if (!safe_avatar.empty()) {
    badge = "<img src=\"" + safe_avatar + "\" width=\"20\" height=\"20\" align=\"absmiddle\" /> ";
  }
  if (is_issue) {
    std::string body = translated;
    if (!body.empty()) {
      body += "\n\n";
    }
    body += "---\n*Opened via Discord by " + badge + "**" + username + "***";
    return body;
  }
  return badge + "**" + username + "** on Discord:\n\n" + translated;
}

bool should_fallback_user_oauth(int http_status) noexcept {
  return http_status == 401 || http_status == 403 || http_status == 404 || http_status == 422;
}

class InflightCounterGuard {
public:
  InflightCounterGuard(std::mutex& mtx, std::condition_variable& cv,
                       std::unordered_map<std::string, int>& map, std::string key)
      : mtx_(mtx), cv_(cv), map_(map), key_(std::move(key)) {
    std::lock_guard<std::mutex> lock(mtx_);
    ++map_[key_];
  }

  ~InflightCounterGuard() { release(); }

  InflightCounterGuard(const InflightCounterGuard&) = delete;
  InflightCounterGuard& operator=(const InflightCounterGuard&) = delete;

  void release() {
    if (!active_) return;
    active_ = false;
    {
      std::lock_guard<std::mutex> lock(mtx_);
      auto it = map_.find(key_);
      if (it != map_.end() && --(it->second) <= 0) {
        map_.erase(it);
      }
    }
    cv_.notify_all();
  }

private:
  std::mutex& mtx_;
  std::condition_variable& cv_;
  std::unordered_map<std::string, int>& map_;
  std::string key_;
  bool active_ = true;
};

JobExecutionResult map_github_failure(const GitHubHttpResult& res, HybridAuthProvider& auth,
                                      std::optional<int64_t> installation_id) {
  if (res.status == 401 && installation_id.has_value() && auth.app_provider() != nullptr) {
    auth.app_provider()->invalidate_installation_token(*installation_id);
    return JobExecutionResult::retry("GitHub 401 token refreshed", 1);
  }
  if (res.is_retryable()) {
    return JobExecutionResult::retry(res.error_message, res.retry_after_seconds);
  }
  return JobExecutionResult::permanent_error(res.error_message + ": " + res.body);
}

}  // namespace

SyncCoordinator::SyncCoordinator(const AppConfig& config, ISyncDatabase& db,
                                 HybridAuthProvider& auth_provider, GitHubClient& github_client,
                                 DiscordAdapter& discord_adapter, TagSyncMapper& tag_mapper,
                                 OutboxWorker& outbox_worker)
    : config_(config),
      db_(db),
      auth_provider_(auth_provider),
      github_client_(github_client),
      discord_adapter_(discord_adapter),
      tag_mapper_(tag_mapper),
      outbox_worker_(outbox_worker) {
  outbox_worker_.set_metadata_resolver(
      [this](const OutboxJob& job, uint64_t& guild_id, std::string& repo_full_name) {
        resolve_outbox_job_metadata(job, guild_id, repo_full_name);
      });
}

SyncCoordinator::~SyncCoordinator() {
  stop_recovery();
}

void SyncCoordinator::start_recovery() {
  std::lock_guard<std::mutex> lock(recovery_mtx_);
  if (recovery_thread_.joinable()) {
    return;
  }
  recovery_stop_ = false;
  recovery_thread_ = std::thread(&SyncCoordinator::recovery_loop, this);
}

void SyncCoordinator::stop_recovery() {
  std::thread to_join;
  {
    std::lock_guard<std::mutex> lock(recovery_mtx_);
    recovery_stop_ = true;
    recovery_cv_.notify_all();
    to_join = std::move(recovery_thread_);
  }
  if (to_join.joinable()) {
    to_join.join();
  }
}

void SyncCoordinator::trigger_recovery() {
  std::lock_guard<std::mutex> lock(recovery_mtx_);
  recovery_requested_ = true;
  recovery_cv_.notify_all();
}

void SyncCoordinator::wire_discord_events() {
  backfill_outbox_job_metadata();

  auto run_guarded = [](const char* name, auto&& fn) {
    try {
      fn();
    } catch (const std::exception& ex) {
      Logger::error(std::string("[discord] Unhandled exception in ") + name + ": " + ex.what());
    } catch (...) {
      Logger::error(std::string("[discord] Unknown unhandled exception in ") + name);
    }
  };

  DiscordEventCallbacks cb;
  cb.on_ready = [this, run_guarded](const dpp::ready_t& ev) {
    run_guarded("on_ready", [&]() { on_ready(ev); });
  };
  cb.on_slash_command = [this](const dpp::slashcommand_t& ev) {
    try {
      on_slash_command(ev);
    } catch (const std::exception& ex) {
      Logger::error("[discord] Unhandled exception in on_slash_command (cmd=" +
                    ev.command.get_command_name() + "): " + ex.what());
      try {
        ev.reply(dpp::message("An internal error occurred while running this command; please try "
                              "again.")
                     .set_flags(dpp::m_ephemeral));
      } catch (...) {
      }
    } catch (...) {
      Logger::error("[discord] Unknown unhandled exception in on_slash_command");
    }
  };
  cb.on_autocomplete = [this, run_guarded](const dpp::autocomplete_t& ev) {
    run_guarded("on_autocomplete", [&]() { on_autocomplete(ev); });
  };
  cb.on_thread_create = [this, run_guarded](const DiscordThreadEvent& ev) {
    run_guarded("on_thread_create", [&]() { on_discord_thread_create(ev); });
  };
  cb.on_thread_update = [this, run_guarded](const DiscordThreadEvent& ev) {
    run_guarded("on_thread_update", [&]() { on_discord_thread_update(ev); });
  };
  cb.on_thread_delete = [this, run_guarded](const DiscordThreadDeleteEvent& ev) {
    run_guarded("on_thread_delete", [&]() { on_discord_thread_delete(ev); });
  };
  cb.on_message_create = [this, run_guarded](const DiscordMessageEvent& ev) {
    run_guarded("on_message_create", [&]() { on_discord_message_create(ev); });
  };
  cb.on_message_update = [this, run_guarded](const DiscordMessageEvent& ev) {
    run_guarded("on_message_update", [&]() { on_discord_message_update(ev); });
  };
  cb.on_message_delete = [this, run_guarded](const DiscordMessageDeleteEvent& ev) {
    run_guarded("on_message_delete", [&]() { on_discord_message_delete(ev); });
  };
  discord_adapter_.attach_callbacks(std::move(cb));
}

void SyncCoordinator::on_ready(const dpp::ready_t& /*event*/) {
  ready_seen_.store(true);
  trigger_recovery();

  if (!dpp::run_once<struct syncbot_register_slash_commands>()) {
    return;
  }

  const dpp::snowflake app_id = discord_adapter_.cluster().me.id;

  dpp::slashcommand bind_cmd("bind", "Bind a GitHub repository to Discord Forum channel(s)",
                             app_id);
  bind_cmd
      .add_option(
          dpp::command_option(dpp::co_string, "repo", "Repository in owner/repo format", true))
      .add_option(
          dpp::command_option(dpp::co_channel, "issues_channel", "Forum channel for Issues", false)
              .add_channel_type(dpp::CHANNEL_FORUM))
      .add_option(dpp::command_option(dpp::co_channel, "prs_channel",
                                      "Forum channel for Pull Requests", false)
                      .add_channel_type(dpp::CHANNEL_FORUM));
  if (auth_provider_.supports_mode(AuthMode::GitHubApp) &&
      auth_provider_.supports_mode(AuthMode::Pat)) {
    bind_cmd.add_option(
        dpp::command_option(dpp::co_string, "auth", "Authentication mode", false)
            .add_choice(
                dpp::command_option_choice("GitHub App (OAuth verified)", std::string("app")))
            .add_choice(dpp::command_option_choice("PAT (host token)", std::string("pat"))));
  }

  dpp::slashcommand unbind_cmd("unbind", "Unbind a GitHub repository or Forum channel route",
                               app_id);
  unbind_cmd
      .add_option(dpp::command_option(
                      dpp::co_string, "repo",
                      "Repository in owner/repo format (auto-selected if unambiguous)", false)
                      .set_auto_complete(true))
      .add_option(
          dpp::command_option(dpp::co_channel, "channel",
                              "Forum channel to unbind from (optional if repo is specified)", false)
              .add_channel_type(dpp::CHANNEL_FORUM))
      .add_option(
          dpp::command_option(dpp::co_string, "target", "Which route to remove", false)
              .add_choice(dpp::command_option_choice("All (Issues & PRs)", std::string("all")))
              .add_choice(dpp::command_option_choice("Issues only", std::string("issues")))
              .add_choice(dpp::command_option_choice("Pull Requests only", std::string("prs"))))
      .add_option(
          dpp::command_option(dpp::co_string, "cleanup",
                              "What to do with existing Discord threads (default: keep)", false)
              .add_choice(dpp::command_option_choice("Keep open (pause sync; re-syncs if rebound)",
                                                     std::string("keep")))
              .add_choice(dpp::command_option_choice(
                  "Archive & lock threads (reopens open items if rebound)", std::string("archive")))
              .add_choice(dpp::command_option_choice(
                  "Delete Discord threads & mapping (fresh /import if rebound)",
                  std::string("delete"))));

  dpp::slashcommand create_cmd(
      "create", "Create a new GitHub Issue and open its synced Discord Forum thread", app_id);
  create_cmd.add_option(dpp::command_option(dpp::co_string, "title", "Issue title", true))
      .add_option(dpp::command_option(dpp::co_string, "body", "Optional issue description", false))
      .add_option(
          dpp::command_option(dpp::co_string, "status", "Optional initial status", false)
              .add_choice(dpp::command_option_choice("todo", std::string("todo")))
              .add_choice(dpp::command_option_choice("in progress", std::string("in progress")))
              .add_choice(dpp::command_option_choice("in review", std::string("in review"))))
      .add_option(dpp::command_option(dpp::co_string, "repo",
                                      "Repository (auto-selected if only 1 bound)", false)
                      .set_auto_complete(true));

  dpp::slashcommand mark_cmd("mark", "Mark an issue/thread status or duplicate", app_id);
  mark_cmd
      .add_option(
          dpp::command_option(dpp::co_string, "status", "Workflow status to set", true)
              .add_choice(dpp::command_option_choice("todo", std::string("todo")))
              .add_choice(dpp::command_option_choice("in progress", std::string("in progress")))
              .add_choice(dpp::command_option_choice("in review", std::string("in review")))
              .add_choice(dpp::command_option_choice("duplicate", std::string("duplicate"))))
      .add_option(dpp::command_option(dpp::co_string, "target",
                                      "Issue # or #thread (defaults to current thread)", false)
                      .set_auto_complete(true))
      .add_option(dpp::command_option(dpp::co_string, "duplicate_of",
                                      "Original issue # or #thread when marking as duplicate",
                                      false)
                      .set_auto_complete(true))
      .add_option(dpp::command_option(dpp::co_string, "repo",
                                      "Repository (auto-selected if only 1 bound)", false)
                      .set_auto_complete(true));

  dpp::slashcommand close_cmd("close", "Close the linked GitHub Issue/PR and archive this thread",
                              app_id);
  close_cmd.add_option(
      dpp::command_option(dpp::co_string, "reason", "Close reason (Issues only)", false)
          .add_choice(dpp::command_option_choice("Completed", std::string("completed")))
          .add_choice(dpp::command_option_choice("Not planned", std::string("not_planned")))
          .add_choice(dpp::command_option_choice("Duplicate", std::string("duplicate"))));

  dpp::slashcommand reopen_cmd(
      "reopen", "Reopen the linked GitHub Issue/PR and unarchive this thread", app_id);

  dpp::slashcommand status_cmd("status", "Show bound repositories, routes, and sync queue health",
                               app_id);
  status_cmd.add_option(
      dpp::command_option(dpp::co_string, "repo",
                          "Optional repository in owner/repo format bound in this server", false)
          .set_auto_complete(true));

  dpp::slashcommand outbox_cmd("outbox", "Inspect, retry, or clear halted outbox jobs", app_id);
  {
    dpp::command_option list_sub(dpp::co_sub_command, "list",
                                 "List halted outbox jobs for this server");
    list_sub.add_option(dpp::command_option(dpp::co_string, "repo",
                                            "Optional repository filter (owner/repo)", false)
                            .set_auto_complete(true));
    outbox_cmd.add_option(list_sub);
  }
  {
    dpp::command_option retry_sub(dpp::co_sub_command, "retry",
                                  "Re-queue halted outbox job(s) for immediate retry");
    retry_sub
        .add_option(dpp::command_option(dpp::co_integer, "job_id",
                                        "Halted job ID from /status or /outbox list", false)
                        .set_min_value(int64_t{1})
                        .set_auto_complete(true))
        .add_option(dpp::command_option(dpp::co_boolean, "all",
                                        "Retry all halted jobs in this server (or matching repo)",
                                        false))
        .add_option(dpp::command_option(dpp::co_string, "repo",
                                        "Optional repository filter (owner/repo) when retrying all",
                                        false)
                        .set_auto_complete(true));
    outbox_cmd.add_option(retry_sub);
  }
  {
    dpp::command_option clear_sub(dpp::co_sub_command, "clear",
                                  "Remove halted outbox job(s) and unblock queued updates");
    clear_sub
        .add_option(dpp::command_option(dpp::co_integer, "job_id",
                                        "Halted job ID from /status or /outbox list", false)
                        .set_min_value(int64_t{1})
                        .set_auto_complete(true))
        .add_option(dpp::command_option(dpp::co_boolean, "all",
                                        "Remove all halted jobs in this server (or matching repo)",
                                        false))
        .add_option(dpp::command_option(dpp::co_string, "repo",
                                        "Optional repository filter (owner/repo) when clearing all",
                                        false)
                        .set_auto_complete(true));
    outbox_cmd.add_option(clear_sub);
  }

  dpp::slashcommand import_cmd("import", "Import existing GitHub Issues/PRs into bound Forum(s)",
                               app_id);
  import_cmd
      .add_option(dpp::command_option(
                      dpp::co_string, "repo",
                      "Repository in owner/repo format (auto-selected if only 1 bound)", false)
                      .set_auto_complete(true))
      .add_option(dpp::command_option(dpp::co_string, "state", "Issue state filter", false)
                      .add_choice(dpp::command_option_choice("Open", std::string("open")))
                      .add_choice(dpp::command_option_choice("Closed", std::string("closed")))
                      .add_choice(dpp::command_option_choice("All", std::string("all"))))
      .add_option(
          dpp::command_option(dpp::co_integer, "limit", "Max items to import (1-100)", false)
              .set_min_value(int64_t{1})
              .set_max_value(int64_t{100}));

  dpp::slashcommand link_cmd("link", "Link your GitHub account for native GitHub attribution",
                             app_id);
  link_cmd.add_option(
      dpp::command_option(dpp::co_string, "action", "Link action (defaults to connect)", false)
          .add_choice(dpp::command_option_choice("Connect / Relink GitHub", std::string("connect")))
          .add_choice(dpp::command_option_choice("Status", std::string("status")))
          .add_choice(dpp::command_option_choice("Unlink", std::string("unlink"))));

  dpp::slashcommand ranks_cmd(
      "ranks", "Configure role/rank permissions for bot commands and syncing", app_id);
  ranks_cmd.set_default_permissions(dpp::p_manage_guild);

  {
    dpp::command_option list_sub(
        dpp::co_sub_command, "list",
        "List assigned role rules or inspect all permissions for one role");
    list_sub
        .add_option(dpp::command_option(
            dpp::co_role, "role", "Inspect all permissions (ON/OFF) for a specific role", false))
        .add_option(dpp::command_option(dpp::co_string, "repo",
                                        "Optional repository override scope (owner/repo)", false)
                        .set_auto_complete(true));
    ranks_cmd.add_option(list_sub);
  }
  {
    dpp::command_option preset_sub(dpp::co_sub_command, "set-preset",
                                   "Assign a named rank preset to a Discord role");
    preset_sub
        .add_option(dpp::command_option(dpp::co_role, "role",
                                        "Discord role to configure (can be @everyone)", true))
        .add_option(
            dpp::command_option(dpp::co_string, "preset", "Rank preset to assign", true)
                .add_choice(dpp::command_option_choice(
                    "Maintainer (full bot management + triage + create + comments)",
                    std::string("maintainer")))
                .add_choice(dpp::command_option_choice(
                    "Triage (triage any thread + create + comments)", std::string("triage")))
                .add_choice(dpp::command_option_choice(
                    "Creator (create issues + triage own + comments)", std::string("creator")))
                .add_choice(dpp::command_option_choice(
                    "Restricted (denies all bot actions & syncing)", std::string("restricted"))))
        .add_option(dpp::command_option(
                        dpp::co_string, "repo",
                        "Optional repository scope (owner/repo); omit for server-wide", false)
                        .set_auto_complete(true));
    ranks_cmd.add_option(preset_sub);
  }
  {
    dpp::command_option perm_opt(dpp::co_string, "permission", "Permission flag to allow or deny",
                                 true);
    for (const auto& desc : all_bot_perms()) {
      perm_opt.add_choice(dpp::command_option_choice(desc.label, std::string(desc.key)));
    }
    dpp::command_option toggle_sub(dpp::co_sub_command, "toggle",
                                   "Allow or deny a single bot permission on a Discord role");
    toggle_sub
        .add_option(dpp::command_option(dpp::co_role, "role",
                                        "Discord role to configure (can be @everyone)", true))
        .add_option(perm_opt)
        .add_option(dpp::command_option(dpp::co_boolean, "allowed",
                                        "True to allow, False to explicitly deny", true))
        .add_option(dpp::command_option(
                        dpp::co_string, "repo",
                        "Optional repository scope (owner/repo); omit for server-wide", false)
                        .set_auto_complete(true));
    ranks_cmd.add_option(toggle_sub);
  }
  {
    dpp::command_option clear_sub(dpp::co_sub_command, "clear",
                                  "Remove configured permission rule for a Discord role");
    clear_sub.add_option(dpp::command_option(dpp::co_role, "role", "Discord role to reset", true))
        .add_option(dpp::command_option(
                        dpp::co_string, "repo",
                        "Optional repository override to clear (omit for server-wide rule)", false)
                        .set_auto_complete(true));
    ranks_cmd.add_option(clear_sub);
  }

  dpp::slashcommand help_cmd("help", "Show bot commands and setup instructions", app_id);
  help_cmd.add_option(
      dpp::command_option(dpp::co_string, "command", "Specific command to inspect", false)
          .add_choice(dpp::command_option_choice("bind", std::string("bind")))
          .add_choice(dpp::command_option_choice("unbind", std::string("unbind")))
          .add_choice(dpp::command_option_choice("link", std::string("link")))
          .add_choice(dpp::command_option_choice("create", std::string("create")))
          .add_choice(dpp::command_option_choice("mark", std::string("mark")))
          .add_choice(dpp::command_option_choice("close", std::string("close")))
          .add_choice(dpp::command_option_choice("reopen", std::string("reopen")))
          .add_choice(dpp::command_option_choice("status", std::string("status")))
          .add_choice(dpp::command_option_choice("outbox", std::string("outbox")))
          .add_choice(dpp::command_option_choice("import", std::string("import")))
          .add_choice(dpp::command_option_choice("ranks", std::string("ranks"))));

  discord_adapter_.register_global_commands({bind_cmd, unbind_cmd, link_cmd, create_cmd, mark_cmd,
                                             close_cmd, reopen_cmd, status_cmd, outbox_cmd,
                                             import_cmd, ranks_cmd, help_cmd});
}

void SyncCoordinator::on_slash_command(const dpp::slashcommand_t& event) {
  const std::string cmd = event.command.get_command_name();
  Logger::debug("[slash] /" + cmd + " user=" +
                std::to_string(static_cast<uint64_t>(event.command.get_issuing_user().id)) +
                " guild=" + std::to_string(static_cast<uint64_t>(event.command.guild_id)));
  if (cmd == "bind") {
    handle_bind_command(event);
  } else if (cmd == "unbind") {
    handle_unbind_command(event);
  } else if (cmd == "link") {
    handle_link_command(event);
  } else if (cmd == "create") {
    handle_create_command(event);
  } else if (cmd == "mark") {
    handle_mark_command(event);
  } else if (cmd == "close") {
    handle_close_or_reopen_command(event, true);
  } else if (cmd == "reopen") {
    handle_close_or_reopen_command(event, false);
  } else if (cmd == "status") {
    handle_status_command(event);
  } else if (cmd == "outbox") {
    handle_outbox_command(event);
  } else if (cmd == "import") {
    handle_import_command(event);
  } else if (cmd == "ranks") {
    handle_ranks_command(event);
  } else if (cmd == "help") {
    handle_help_command(event);
  }
}

void SyncCoordinator::on_autocomplete(const dpp::autocomplete_t& event) {
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  std::string focused_name;
  std::string query;
  auto find_focused = [&](const auto& self, const std::vector<dpp::command_option>& opts) -> bool {
    for (const auto& opt : opts) {
      if (opt.focused) {
        focused_name = opt.name;
        if (const auto* s = std::get_if<std::string>(&opt.value)) {
          query = to_lower_ascii(*s);
        } else if (const auto* n = std::get_if<int64_t>(&opt.value)) {
          query = std::to_string(*n);
        }
        return true;
      }
      if (!opt.options.empty() && self(self, opt.options)) {
        return true;
      }
    }
    return false;
  };
  find_focused(find_focused, event.options);

  std::vector<dpp::command_option_choice> choices;
  if (focused_name == "repo") {
    for (const auto& b : db_.find_bindings_by_guild(guild_id)) {
      if (query.empty() || to_lower_ascii(b.repo_full_name).find(query) != std::string::npos) {
        choices.emplace_back(b.repo_full_name, b.repo_full_name);
        if (choices.size() >= 25) break;
      }
    }
  } else if (focused_name == "job_id") {
    for (const auto& j : db_.find_failed_jobs(config_.outbox_max_retries, 25, guild_id)) {
      std::string label = "#" + std::to_string(j.id);
      if (!j.repo_full_name.empty()) {
        label += " [" + j.repo_full_name + "]";
      }
      label += " " + outbox_action_to_string(j.action);
      if (!j.last_error.empty()) {
        label += ": " + j.last_error;
      }
      if (label.size() > 100) {
        label = utf8_truncate_with_ellipsis(std::move(label), 100);
      }
      if (query.empty() || std::to_string(j.id).find(query) != std::string::npos ||
          to_lower_ascii(label).find(query) != std::string::npos) {
        choices.emplace_back(label, j.id);
        if (choices.size() >= 25) break;
      }
    }
  } else if (focused_name == "target" || focused_name == "duplicate_of") {
    for (const auto& th : db_.find_threads_by_guild(guild_id, 50)) {
      std::string label = (th.state == IssueState::Closed ? "[closed] #" : "#") +
                          std::to_string(th.number) + " " +
                          strip_issue_prefix(th.title, th.number, th.repo_full_name);
      if (label.size() > 100) {
        label = utf8_truncate_with_ellipsis(std::move(label), 100);
      }
      if (query.empty() || to_lower_ascii(label).find(query) != std::string::npos ||
          std::to_string(th.number).find(query) != std::string::npos) {
        choices.emplace_back(label, std::to_string(th.thread_id));
        if (choices.size() >= 25) break;
      }
    }
  }

  discord_adapter_.reply_autocomplete(event, choices);
}

std::optional<std::string> SyncCoordinator::resolve_guild_repo(
    const dpp::slashcommand_t& event, const std::optional<std::string>& repo_opt,
    std::string* error_out) {
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  if (repo_opt.has_value()) {
    const std::string trimmed = trim_ascii(*repo_opt);
    if (!is_valid_repo_slug(trimmed)) {
      if (error_out) *error_out = "Please provide a valid `owner/repo` repository.";
      return std::nullopt;
    }
    const std::string lower_target = to_lower_ascii(trimmed);
    for (const auto& b : db_.find_bindings_by_guild(guild_id)) {
      if (to_lower_ascii(b.repo_full_name) == lower_target) {
        return b.repo_full_name;
      }
    }
    if (error_out) *error_out = "Repository `" + trimmed + "` is not bound in this server.";
    return std::nullopt;
  }

  const auto bindings = db_.find_bindings_by_guild(guild_id);
  if (bindings.empty()) {
    if (error_out) {
      *error_out = "No repository is bound in this server yet. Run `/bind` first.";
    }
    return std::nullopt;
  }
  if (bindings.size() == 1) {
    return bindings.front().repo_full_name;
  }

  if (error_out) {
    std::ostringstream oss;
    oss << "Multiple repositories are bound in this server. Specify `repo:` (";
    for (std::size_t i = 0; i < bindings.size(); ++i) {
      if (i > 0) oss << ", ";
      oss << "`" << bindings[i].repo_full_name << "`";
    }
    oss << ").";
    *error_out = oss.str();
  }
  return std::nullopt;
}

bool SyncCoordinator::is_route_active(uint64_t guild_id, const std::string& repo_full_name,
                                      EntityType type, uint64_t forum_channel_id) const {
  for (const auto& r : db_.find_active_routes(repo_full_name, type)) {
    if (r.enabled && r.guild_id == guild_id && r.forum_channel_id == forum_channel_id) {
      return true;
    }
  }
  return false;
}

bool SyncCoordinator::is_thread_route_active(const SyncedThread& th) const {
  return is_route_active(th.guild_id, th.repo_full_name, th.entity_type, th.forum_channel_id);
}

void SyncCoordinator::reconcile_forum_thread_titles(uint64_t forum_channel_id) {
  if (forum_channel_id == 0) {
    return;
  }
  for (auto th : db_.find_threads_by_forum(forum_channel_id)) {
    if (!is_thread_route_active(th)) {
      continue;
    }
    const std::string raw_title = strip_issue_prefix(th.title, th.number, th.repo_full_name);
    const std::string expected_title =
        format_thread_title(th.guild_id, th.repo_full_name, th.entity_type, th.number, raw_title);
    if (expected_title == th.title) {
      continue;
    }
    th.title = expected_title;
    db_.update(th);

    json payload = {
        {"thread_id", th.thread_id},
        {"guild_id", th.guild_id},
        {"name", expected_title},
    };
    outbox_worker_.enqueue(discord_to_discord_key(th.thread_id), TargetPlatform::Discord,
                           OutboxAction::UpdateDiscordThread, payload.dump());
  }
}

std::vector<ChannelRoute> SyncCoordinator::save_bound_routes(uint64_t guild_id,
                                                             const std::string& repo_full_name,
                                                             std::optional<uint64_t> issues_ch,
                                                             std::optional<uint64_t> prs_ch) {
  std::vector<ChannelRoute> saved;
  std::unordered_set<uint64_t> touched_forums;
  if (issues_ch.has_value()) {
    ChannelRoute r{guild_id, repo_full_name, EntityType::Issue, *issues_ch, true};
    db_.insert(r);
    saved.push_back(r);
    touched_forums.insert(*issues_ch);
  }
  if (prs_ch.has_value()) {
    ChannelRoute r{guild_id, repo_full_name, EntityType::PullRequest, *prs_ch, true};
    db_.insert(r);
    saved.push_back(r);
    touched_forums.insert(*prs_ch);
  }
  db_.upsert_repo_sync_checkpoint(repo_full_name, current_epoch_seconds());

  for (uint64_t fid : touched_forums) {
    reconcile_forum_thread_titles(fid);
  }

  std::vector<ChannelRoute> rebound_with_threads;
  std::vector<ReconcileRouteRequest> to_queue;
  for (const auto& r : saved) {
    bool has_existing = false;
    for (const auto& th : db_.find_threads_by_forum(r.forum_channel_id)) {
      if (th.guild_id == guild_id && th.repo_full_name == repo_full_name &&
          th.entity_type == r.entity_type) {
        has_existing = true;
        break;
      }
    }
    if (has_existing) {
      rebound_with_threads.push_back(r);
      to_queue.push_back(
          ReconcileRouteRequest{guild_id, repo_full_name, r.entity_type, r.forum_channel_id});
    }
  }

  if (!to_queue.empty()) {
    {
      std::lock_guard<std::mutex> lock(recovery_mtx_);
      for (auto& req : to_queue) {
        pending_reconciles_.push_back(std::move(req));
      }
    }
    trigger_recovery();
  }

  return rebound_with_threads;
}

std::optional<SyncedThread> SyncCoordinator::resolve_thread_target(
    uint64_t guild_id, const std::optional<std::string>& target_opt,
    const std::optional<std::string>& repo_opt, std::optional<uint64_t> fallback_channel_id,
    std::string* error_out) {
  if (!target_opt.has_value()) {
    if (fallback_channel_id.has_value()) {
      if (auto th = db_.find_thread_by_id(*fallback_channel_id)) {
        return th;
      }
    }
    if (error_out) {
      *error_out =
          "Specify `target` (issue `#` or `#thread`) or run this command inside a synced thread.";
    }
    return std::nullopt;
  }

  if (auto thread_id = parse_thread_id_token(*target_opt)) {
    auto th = db_.find_thread_by_id(*thread_id);
    if (!th.has_value() || th->guild_id != guild_id) {
      if (error_out)
        *error_out = "That Discord thread is not linked to a GitHub issue in this server.";
      return std::nullopt;
    }
    return th;
  }

  if (auto issue_num = parse_issue_number_token(*target_opt)) {
    std::string target_repo;
    if (repo_opt.has_value()) {
      if (!is_valid_repo_slug(*repo_opt)) {
        if (error_out) *error_out = "Invalid `repo` format (`owner/repo`).";
        return std::nullopt;
      }
      target_repo = *repo_opt;
    } else {
      const auto bindings = db_.find_bindings_by_guild(guild_id);
      if (bindings.empty()) {
        if (error_out) *error_out = "No repository is bound in this server.";
        return std::nullopt;
      }
      if (bindings.size() == 1) {
        target_repo = bindings.front().repo_full_name;
      } else {
        std::vector<SyncedThread> matches;
        for (const auto& b : bindings) {
          for (auto& th : db_.find_threads_by_issue(b.repo_full_name, *issue_num)) {
            if (th.guild_id == guild_id) {
              matches.push_back(std::move(th));
            }
          }
        }
        if (matches.size() == 1) {
          return matches.front();
        }
        if (matches.size() > 1) {
          if (error_out) {
            *error_out = "Multiple repositories have #" + std::to_string(*issue_num) +
                         ". Specify `repo:` or select the `#thread`.";
          }
          return std::nullopt;
        }
        if (error_out) {
          *error_out = "No synced thread found for #" + std::to_string(*issue_num) + ".";
        }
        return std::nullopt;
      }
    }

    for (const auto& th : db_.find_threads_by_issue(target_repo, *issue_num)) {
      if (th.guild_id == guild_id) {
        return th;
      }
    }
    if (error_out) {
      *error_out =
          "No synced thread found for `" + target_repo + "` #" + std::to_string(*issue_num) + ".";
    }
    return std::nullopt;
  }

  if (error_out) {
    *error_out =
        "Invalid target `" + *target_opt + "`. Pass an issue number (`12` or `#12`) or `#thread`.";
  }
  return std::nullopt;
}

void SyncCoordinator::handle_bind_command(const dpp::slashcommand_t& event) {
  const auto repo_opt = get_opt_string(event, "repo");
  const std::string perm_repo =
      (repo_opt.has_value() && is_valid_repo_slug(*repo_opt)) ? *repo_opt : std::string{};
  if (!member_has_bot_perm(event, BotPerm::ManageBindings, perm_repo)) {
    event.reply(dpp::message("You don't have the `manage_bindings` permission to run `/bind`.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const auto issues_ch = get_opt_snowflake(event, "issues_channel");
  const auto prs_ch = get_opt_snowflake(event, "prs_channel");
  const auto auth_opt = get_opt_string(event, "auth");

  if (!repo_opt.has_value() || !is_valid_repo_slug(*repo_opt)) {
    event.reply(dpp::message("Please provide a valid repository in `owner/repo` format.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }
  if (!issues_ch.has_value() && !prs_ch.has_value()) {
    event.reply(
        dpp::message("Specify at least one Forum channel (`issues_channel` or `prs_channel`).")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  AuthMode selected_mode = AuthMode::Pat;
  if (auth_opt.has_value()) {
    try {
      selected_mode = auth_mode_from_string(*auth_opt);
    } catch (const std::exception& ex) {
      Logger::debug("[bind] Invalid auth mode '" + *auth_opt + "': " + ex.what());
      event.reply(
          dpp::message("Invalid `auth` mode; choose `app` or `pat`.").set_flags(dpp::m_ephemeral));
      return;
    }
  } else if (auth_provider_.supports_mode(AuthMode::GitHubApp) &&
             (db_.find_installation_id(*repo_opt).has_value() ||
              !auth_provider_.supports_mode(AuthMode::Pat))) {
    selected_mode = AuthMode::GitHubApp;
  }

  if (!auth_provider_.supports_mode(selected_mode)) {
    event.reply(dpp::message("The selected authentication mode (`" +
                             auth_mode_to_string(selected_mode) +
                             "`) is not configured on this bot instance.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  const uint64_t user_id = static_cast<uint64_t>(event.command.get_issuing_user().id);
  const std::string repo = *repo_opt;

  if (selected_mode == AuthMode::GitHubApp) {
    auto installation_id = db_.find_installation_id(repo);
    bool deferred = false;
    if (!installation_id.has_value() && auth_provider_.app_provider() != nullptr) {
      event.thinking(true);
      deferred = true;
      try {
        installation_id = github_client_.fetch_repo_installation_id(
            repo, auth_provider_.app_provider()->create_app_jwt());
        if (installation_id.has_value()) {
          db_.upsert_repo_installation(repo, *installation_id);
        }
      } catch (const std::exception& ex) {
        Logger::warn("[bind] Failed looking up GitHub App installation for " + repo + ": " +
                     ex.what());
      } catch (...) {
        Logger::warn("[bind] Unknown error looking up GitHub App installation for " + repo);
      }
    }
    if (!installation_id.has_value()) {
      const std::string err_msg = "The GitHub App is not installed on `" + repo +
                                  "` yet. Install the GitHub App on that repository first, then "
                                  "run `/bind` again.";
      if (deferred) {
        event.edit_original_response(dpp::message(err_msg));
      } else {
        event.reply(dpp::message(err_msg).set_flags(dpp::m_ephemeral));
      }
      return;
    }

    PendingVerification pv;
    pv.nonce = generate_random_nonce_hex();
    pv.guild_id = guild_id;
    pv.discord_user_id = user_id;
    pv.repo_full_name = repo;
    pv.issues_channel_id = issues_ch;
    pv.prs_channel_id = prs_ch;
    pv.expires_at = current_epoch_seconds() + kVerificationTtlSeconds;
    db_.save_pending_verification(pv);
    Logger::debug("[link] Issued GitHub OAuth link URL for Discord user " +
                  std::to_string(user_id));

    const std::string redirect_uri = config_.public_base_url + "/oauth/callback";
    const std::string auth_url = "https://github.com/login/oauth/authorize?client_id=" +
                                 url_encode(config_.github_client_id) +
                                 "&redirect_uri=" + url_encode(redirect_uri) +
                                 "&state=" + url_encode(pv.nonce);

    const std::string prompt = "Verify you have write/admin access to `" + repo +
                               "` to complete binding:\n[Authorize with GitHub](" + auth_url +
                               ")\n*This private link expires in 10 minutes.*";
    if (deferred) {
      event.edit_original_response(dpp::message(prompt));
    } else {
      event.reply(dpp::message(prompt).set_flags(dpp::m_ephemeral));
    }
    return;
  }

  event.thinking(true);
  const auto check = github_client_.verify_repo(repo, AuthMode::Pat, std::nullopt);
  if (!check.ok || !check.has_write_access) {
    event.edit_original_response(
        dpp::message("Failed to verify write access to `" + repo + "` via PAT" +
                     (check.error_message.empty() ? "." : ": " + check.error_message)));
    return;
  }

  RepoBinding binding;
  binding.guild_id = guild_id;
  binding.repo_full_name = repo;
  binding.auth_mode = AuthMode::Pat;
  binding.verified_by_discord_user = user_id;
  db_.insert(binding);

  const auto rebound = save_bound_routes(guild_id, repo, issues_ch, prs_ch);
  Logger::info("[bind] Bound " + repo + " (auth=pat, guild=" + std::to_string(guild_id) +
               ", rebound_routes=" + std::to_string(rebound.size()) + ")");

  std::string msg = "Bound `" + repo + "` (PAT mode):";
  if (issues_ch.has_value()) {
    msg += "\n• Issues → <#" + std::to_string(*issues_ch) + ">";
  }
  if (prs_ch.has_value()) {
    msg += "\n• Pull Requests → <#" + std::to_string(*prs_ch) + ">";
  }
  if (!rebound.empty()) {
    msg +=
        "\n• Detected existing synced threads; reconciling missed GitHub updates and reopening "
        "open threads.";
  }
  msg += "\n*(Ensure your PAT has `Issues` and `Pull requests` Read and write permissions.)*";
  event.edit_original_response(dpp::message(msg));
}

std::pair<bool, std::string> SyncCoordinator::handle_oauth_callback(const std::string& code,
                                                                    const std::string& state) {
  const int64_t now = current_epoch_seconds();
  auto pv = db_.consume_pending_verification(state, now);
  if (!pv.has_value() || pv->expires_at < now) {
    return {false,
            "This verification link is invalid or has expired. Run the command again in Discord."};
  }

  const std::string redirect_uri = config_.public_base_url + "/oauth/callback";
  auto oauth_tok = github_client_.exchange_oauth_code_full(
      config_.github_client_id, config_.github_client_secret, code, redirect_uri);
  if (!oauth_tok.has_value()) {
    return {false, "Failed to exchange GitHub OAuth code."};
  }

  if (pv->purpose == "link") {
    auto login = github_client_.fetch_authenticated_login(oauth_tok->access_token);
    if (!login.has_value() || login->empty()) {
      return {false, "Could not fetch your GitHub profile login."};
    }

    LinkedGitHubUser linked;
    linked.discord_user_id = pv->discord_user_id;
    linked.github_login = *login;
    linked.access_token = oauth_tok->access_token;
    linked.refresh_token = oauth_tok->refresh_token;
    linked.expires_at = (oauth_tok->expires_in > 0) ? (now + oauth_tok->expires_in) : 0;
    linked.updated_at = now;
    db_.upsert_linked_user(linked);
    Logger::info("[link] Linked Discord user " + std::to_string(pv->discord_user_id) +
                 " to GitHub @" + *login);

    return {true, "Linked your Discord account to GitHub user @" + *login +
                      ". Your issues and comments will now post under your GitHub profile."};
  }

  if (!github_client_.user_has_repo_write_access(oauth_tok->access_token, pv->repo_full_name)) {
    return {false, "Your GitHub account does not have write/maintain/admin access to " +
                       pv->repo_full_name + "."};
  }

  const auto installation_id = db_.find_installation_id(pv->repo_full_name);
  if (!installation_id.has_value()) {
    return {false, "GitHub App installation for " + pv->repo_full_name + " is no longer active."};
  }

  RepoBinding binding;
  binding.guild_id = pv->guild_id;
  binding.repo_full_name = pv->repo_full_name;
  binding.auth_mode = AuthMode::GitHubApp;
  binding.installation_id = installation_id;
  binding.verified_by_discord_user = pv->discord_user_id;
  db_.insert(binding);

  const auto rebound = save_bound_routes(pv->guild_id, pv->repo_full_name, pv->issues_channel_id,
                                         pv->prs_channel_id);
  Logger::info("[bind] Verified and bound " + pv->repo_full_name +
               " (auth=app, guild=" + std::to_string(pv->guild_id) +
               ", rebound_routes=" + std::to_string(rebound.size()) + ")");

  std::string done_msg = "Verified and bound " + pv->repo_full_name + " to your Discord server.";
  if (!rebound.empty()) {
    done_msg += " Existing threads are syncing missed updates from GitHub.";
  }
  return {true, done_msg};
}

void SyncCoordinator::handle_link_command(const dpp::slashcommand_t& event) {
  const uint64_t user_id = static_cast<uint64_t>(event.command.get_issuing_user().id);
  const std::string action = get_opt_string(event, "action").value_or("connect");

  if (action == "status") {
    if (auto linked = db_.find_linked_user(user_id)) {
      event.reply(dpp::message("Your Discord account is linked to GitHub user **`@" +
                               linked->github_login + "`**.")
                      .set_flags(dpp::m_ephemeral));
    } else {
      event.reply(
          dpp::message("Your Discord account is not linked to GitHub. Run `/link` to connect it.")
              .set_flags(dpp::m_ephemeral));
    }
    return;
  }

  if (action == "unlink") {
    db_.delete_linked_user(user_id);
    Logger::info("[link] Unlinked GitHub OAuth account for Discord user " +
                 std::to_string(user_id));
    event.reply(dpp::message("Unlinked your GitHub account. Future messages will post via the bot "
                             "with your Discord name & avatar.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  if (!config_.has_github_app()) {
    event.reply(
        dpp::message("GitHub OAuth linking requires GitHub App OAuth credentials "
                     "(`GITHUB_CLIENT_ID`, `GITHUB_CLIENT_SECRET`, `PUBLIC_BASE_URL`) on this bot "
                     "instance. Without linking, messages post with your Discord avatar and name.")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  PendingVerification pv;
  pv.nonce = generate_random_nonce_hex();
  pv.purpose = "link";
  pv.guild_id = static_cast<uint64_t>(event.command.guild_id);
  pv.discord_user_id = user_id;
  pv.repo_full_name = "";
  pv.expires_at = current_epoch_seconds() + kVerificationTtlSeconds;
  db_.save_pending_verification(pv);
  Logger::debug("[link] Issued GitHub OAuth link URL for Discord user " + std::to_string(user_id));

  const std::string redirect_uri = config_.public_base_url + "/oauth/callback";
  const std::string auth_url =
      "https://github.com/login/oauth/authorize?client_id=" + url_encode(config_.github_client_id) +
      "&redirect_uri=" + url_encode(redirect_uri) + "&state=" + url_encode(pv.nonce);

  event.reply(dpp::message("Connect your GitHub account so synced issues & comments appear under "
                           "your real GitHub profile:\n[Link GitHub Account](" +
                           auth_url +
                           ")\n*This private link expires in 10 minutes. Run `/link action:Unlink` "
                           "anytime to disconnect.*")
                  .set_flags(dpp::m_ephemeral));
}

void SyncCoordinator::handle_unbind_command(const dpp::slashcommand_t& event) {
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  const auto repo_opt = get_opt_string(event, "repo");
  const auto channel_opt = get_opt_snowflake(event, "channel");
  const std::string target = to_lower_ascii(get_opt_string(event, "target").value_or("all"));
  const std::string cleanup = to_lower_ascii(get_opt_string(event, "cleanup").value_or("keep"));

  std::optional<EntityType> type_filter;
  if (target == "issues") {
    type_filter = EntityType::Issue;
  } else if (target == "prs") {
    type_filter = EntityType::PullRequest;
  } else if (target != "all") {
    event.reply(dpp::message("Invalid `target` `" + target + "`; choose `all`, `issues`, or `prs`.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  if (cleanup != "keep" && cleanup != "archive" && cleanup != "delete") {
    event.reply(
        dpp::message("Invalid `cleanup` `" + cleanup + "`; choose `keep`, `archive`, or `delete`.")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  std::vector<ChannelRoute> active_routes;
  for (const auto& r : db_.find_routes_by_guild(guild_id)) {
    if (r.enabled) {
      active_routes.push_back(r);
    }
  }

  std::string resolved_repo;
  std::vector<ChannelRoute> matched_routes;

  if (channel_opt.has_value() && !repo_opt.has_value()) {
    std::vector<ChannelRoute> chan_all;
    std::vector<std::string> all_chan_repos;
    std::vector<std::string> filtered_chan_repos;
    for (const auto& r : active_routes) {
      if (r.forum_channel_id != *channel_opt) {
        continue;
      }
      chan_all.push_back(r);
      if (std::find(all_chan_repos.begin(), all_chan_repos.end(), r.repo_full_name) ==
          all_chan_repos.end()) {
        all_chan_repos.push_back(r.repo_full_name);
      }
      if (!type_filter.has_value() || r.entity_type == *type_filter) {
        matched_routes.push_back(r);
        if (std::find(filtered_chan_repos.begin(), filtered_chan_repos.end(), r.repo_full_name) ==
            filtered_chan_repos.end()) {
          filtered_chan_repos.push_back(r.repo_full_name);
        }
      }
    }

    if (chan_all.empty()) {
      event.reply(dpp::message("No active repository routes are bound to <#" +
                               std::to_string(*channel_opt) + ">.")
                      .set_flags(dpp::m_ephemeral));
      return;
    }

    if (filtered_chan_repos.size() > 1 || (all_chan_repos.size() > 1 && target == "all")) {
      std::ostringstream oss;
      oss << "Multiple repositories are bound to <#" << *channel_opt << "> (";
      const auto& repos_to_show =
          (filtered_chan_repos.size() > 1) ? filtered_chan_repos : all_chan_repos;
      for (std::size_t i = 0; i < repos_to_show.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << "`" << repos_to_show[i] << "`";
      }
      oss << "). Specify `repo:` explicitly (e.g. `/unbind repo:" << repos_to_show.front()
          << " channel:<#" << *channel_opt << ">`) so you don't unbind the wrong repository.";
      event.reply(dpp::message(oss.str()).set_flags(dpp::m_ephemeral));
      return;
    }

    if (matched_routes.empty()) {
      event.reply(dpp::message("No matching `" + target + "` route is bound to <#" +
                               std::to_string(*channel_opt) + ">.")
                      .set_flags(dpp::m_ephemeral));
      return;
    }
    resolved_repo = matched_routes.front().repo_full_name;
  } else {
    std::string err;
    const auto repo_res = resolve_guild_repo(event, repo_opt, &err);
    if (!repo_res.has_value()) {
      if (!repo_opt.has_value() && err.rfind("Multiple repositories", 0) == 0) {
        err += "\nYou can also specify `channel:` if that Forum channel only has one repo bound.";
      }
      event.reply(dpp::message(err).set_flags(dpp::m_ephemeral));
      return;
    }
    resolved_repo = *repo_res;

    for (const auto& r : active_routes) {
      if (r.repo_full_name != resolved_repo) {
        continue;
      }
      if (channel_opt.has_value() && r.forum_channel_id != *channel_opt) {
        continue;
      }
      if (type_filter.has_value() && r.entity_type != *type_filter) {
        continue;
      }
      matched_routes.push_back(r);
    }

    if (matched_routes.empty()) {
      std::string msg = "No active `" + target + "` route for `" + resolved_repo + "`";
      if (channel_opt.has_value()) {
        msg += " in <#" + std::to_string(*channel_opt) + ">";
      }
      msg += ".";
      event.reply(dpp::message(msg).set_flags(dpp::m_ephemeral));
      return;
    }
  }

  std::unordered_set<uint64_t> affected_forums;
  std::vector<SyncedThread> affected_threads;
  std::unordered_set<uint64_t> seen_thread_ids;

  if (!member_has_bot_perm(event, BotPerm::ManageBindings, resolved_repo)) {
    event.reply(
        dpp::message("You don't have the `manage_bindings` permission for `" + resolved_repo + "`.")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  for (const auto& route : matched_routes) {
    affected_forums.insert(route.forum_channel_id);
    for (const auto& th : db_.find_threads_by_forum(route.forum_channel_id)) {
      if (th.guild_id == guild_id && th.repo_full_name == resolved_repo &&
          th.entity_type == route.entity_type && seen_thread_ids.insert(th.thread_id).second) {
        affected_threads.push_back(th);
      }
    }
    db_.delete_route(guild_id, resolved_repo, route.entity_type);
  }
  db_.delete_binding_if_unused(guild_id, resolved_repo);

  const std::string actor = event.command.get_issuing_user().username;
  for (const auto& th : affected_threads) {
    if (cleanup == "archive") {
      if (th.state == IssueState::Open) {
        json notice = {
            {"guild_id", th.guild_id},
            {"repo", resolved_repo},
            {"thread_id", th.thread_id},
            {"forum_channel_id", th.forum_channel_id},
            {"components_v2", serialize_component_blocks(text_to_component_blocks(
                                  "Sync for `" + resolved_repo + "` was unbound by **" + actor +
                                  "**; archiving and locking this thread."))},
        };
        outbox_worker_.enqueue(discord_to_discord_key(th.thread_id), TargetPlatform::Discord,
                               OutboxAction::PostDiscordMessage, notice.dump());
      }
      json dc_archive = {
          {"thread_id", th.thread_id}, {"guild_id", th.guild_id}, {"repo", resolved_repo},
          {"archived", true},          {"locked", true},
      };
      outbox_worker_.enqueue(discord_to_discord_key(th.thread_id), TargetPlatform::Discord,
                             OutboxAction::UpdateDiscordThread, dc_archive.dump());
    } else if (cleanup == "delete") {
      db_.delete_thread(th.thread_id);
      json dc_del = {
          {"thread_id", th.thread_id},
          {"guild_id", th.guild_id},
          {"repo", resolved_repo},
      };
      outbox_worker_.enqueue(discord_to_discord_key(th.thread_id), TargetPlatform::Discord,
                             OutboxAction::DeleteDiscordThread, dc_del.dump());
    }
  }

  for (uint64_t fid : affected_forums) {
    reconcile_forum_thread_titles(fid);
  }
  Logger::info("[unbind] Unbound " + resolved_repo + " (guild=" + std::to_string(guild_id) +
               ", routes=" + std::to_string(matched_routes.size()) + ", cleanup=" + cleanup +
               ", affected_threads=" + std::to_string(affected_threads.size()) + ")");

  std::ostringstream reply;
  reply << "Unbound `" << resolved_repo << "` (" << matched_routes.size()
        << (matched_routes.size() == 1 ? " route" : " routes") << ", cleanup: `" << cleanup
        << "`, affected threads: `" << affected_threads.size() << "`).";
  if (cleanup == "keep") {
    reply << "\nThreads stay open with syncing paused. Re-binding later will resume them and sync "
             "missed updates from GitHub.";
  } else if (cleanup == "archive") {
    reply << "\nThreads are being archived and locked. Re-binding later will sync with GitHub and "
             "reopen items that are still open.";
  } else {
    reply << "\nThreads and local sync mappings are removed. Re-binding later starts fresh via "
             "`/import`.";
  }
  event.reply(dpp::message(reply.str()).set_flags(dpp::m_ephemeral));
}

void SyncCoordinator::handle_create_command(const dpp::slashcommand_t& event) {
  std::string err;
  const auto repo_opt = resolve_guild_repo(event, get_opt_string(event, "repo"), &err);
  if (!repo_opt.has_value()) {
    event.reply(dpp::message(err).set_flags(dpp::m_ephemeral));
    return;
  }
  const std::string repo = *repo_opt;
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);

  if (!member_has_bot_perm(event, BotPerm::CreateIssues, repo)) {
    event.reply(dpp::message("You don't have the `create_issues` permission for `" + repo + "`.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const auto title_opt = get_opt_string(event, "title");
  if (!title_opt.has_value()) {
    event.reply(dpp::message("Provide an issue `title`.").set_flags(dpp::m_ephemeral));
    return;
  }
  const std::string title = *title_opt;
  const std::string raw_body = get_opt_string(event, "body").value_or("");
  const std::optional<std::string> init_status = get_opt_string(event, "status");

  std::optional<ChannelRoute> issue_route;
  for (const auto& r : db_.find_active_routes(repo, EntityType::Issue)) {
    if (r.guild_id == guild_id) {
      issue_route = r;
      break;
    }
  }
  if (!issue_route.has_value()) {
    event.reply(dpp::message("No Discord Forum is configured for Issues on `" + repo + "`.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  event.thinking(true);

  const dpp::user& author = event.command.get_issuing_user();
  const uint64_t user_id = static_cast<uint64_t>(author.id);

  DiscordToGitHubContext md_ctx;
  md_ctx.resolve_username = [this](uint64_t id) { return discord_adapter_.resolve_username(id); };
  md_ctx.resolve_channel_name = [this](uint64_t id) {
    return discord_adapter_.resolve_channel_name(id);
  };
  md_ctx.resolve_role_name = [this](uint64_t id) { return discord_adapter_.resolve_role_name(id); };

  const std::string translated_body = MarkdownTranslator::discord_to_github(raw_body, md_ctx);
  const std::string avatar_url = author.get_avatar_url();
  const std::string fallback_body =
      format_discord_fallback_body(translated_body, author.username, avatar_url, true);

  std::vector<std::string> labels;
  if (init_status.has_value()) {
    labels.push_back(*init_status);
  }

  InflightCounterGuard guard{pending_mtx_, inflight_cv_, inflight_repo_creates_, repo};

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  GitHubIssueCreateResult gh_res;
  bool posted_via_oauth = false;
  std::string actual_gh_body = fallback_body;

  try {
    if (auto user_tok = resolve_linked_user_token(user_id)) {
      const std::string oauth_body =
          translated_body.empty() ? "*No description provided.*" : translated_body;
      gh_res =
          github_client_.create_issue(repo, title, oauth_body, labels, mode, inst_id, *user_tok);
      if (!gh_res.http.is_success() && gh_res.http.status == 401) {
        if (auto refreshed = resolve_linked_user_token(user_id, true)) {
          gh_res = github_client_.create_issue(repo, title, oauth_body, labels, mode, inst_id,
                                               *refreshed);
        }
      }
      if (gh_res.http.is_success() && gh_res.issue_number > 0) {
        posted_via_oauth = true;
        actual_gh_body = oauth_body;
      }
    }

    if (!posted_via_oauth &&
        (gh_res.http.status == 0 || should_fallback_user_oauth(gh_res.http.status))) {
      gh_res = github_client_.create_issue(repo, title, fallback_body, labels, mode, inst_id);
      actual_gh_body = fallback_body;
    }
  } catch (const std::exception& ex) {
    Logger::error("[create] Exception creating issue in " + repo + ": " + ex.what());
    event.edit_original_response(dpp::message(std::string("Failed to create issue: ") + ex.what()));
    return;
  }

  if (!gh_res.http.is_success() || gh_res.issue_number <= 0) {
    Logger::warn("[create] GitHub issue creation failed in " + repo + ": " +
                 gh_res.http.error_message);
    event.edit_original_response(
        dpp::message("GitHub issue creation failed: " + gh_res.http.error_message +
                     (gh_res.http.body.empty() ? "" : " — " + gh_res.http.body)));
    return;
  }

  const std::string thread_title =
      format_thread_title(guild_id, repo, EntityType::Issue, gh_res.issue_number, title);
  const std::string starter_text =
      "**" + author.username + "** opened via `/create`" +
      (gh_res.html_url.empty() ? "" : " ([View on GitHub](" + gh_res.html_url + "))") + ":\n\n" +
      (raw_body.empty() ? "*No description provided.*" : raw_body);
  ComponentsV2PackOptions starter_opts;
  starter_opts.empty_placeholder = "*No description provided.*";
  const auto starter_chunks = MarkdownTranslator::split_github_to_discord_components(
      starter_text, GitHubToDiscordContext{repo}, starter_opts);

  const auto forum_tags = discord_adapter_.get_forum_tags(issue_route->forum_channel_id);
  const auto tag_ids = tag_mapper_.github_labels_to_discord_tags(
      issue_route->forum_channel_id, labels, forum_tags,
      [this](uint64_t fid, const std::string& lbl) {
        return discord_adapter_.create_forum_tag(fid, lbl);
      });

  auto dc_res = discord_adapter_.create_forum_thread(issue_route->forum_channel_id, thread_title,
                                                     starter_chunks.front().blocks, tag_ids);
  if (!dc_res.ok || dc_res.thread_id == 0) {
    guard.release();
    Logger::error("[create] Created " + repo + "#" + std::to_string(gh_res.issue_number) +
                  " on GitHub, but Discord thread creation failed: " + dc_res.error_message);
    event.edit_original_response(
        dpp::message("Created GitHub issue #" + std::to_string(gh_res.issue_number) +
                     ", but creating the Discord thread failed: " + dc_res.error_message));
    return;
  }

  SyncedThread th;
  th.thread_id = dc_res.thread_id;
  th.guild_id = guild_id;
  th.forum_channel_id = issue_route->forum_channel_id;
  th.repo_full_name = repo;
  th.number = gh_res.issue_number;
  th.entity_type = EntityType::Issue;
  th.state = IssueState::Open;
  th.title = thread_title;
  th.applied_tags_json = TagSyncMapper::serialize_tags_json(tag_ids);
  th.creator_discord_id = user_id;
  th.last_discord_message_id =
      (dc_res.starter_message_id != 0) ? dc_res.starter_message_id : dc_res.thread_id;
  db_.insert(th);

  const int64_t group_key = starter_group_key(dc_res.thread_id);
  if (dc_res.starter_message_id != 0) {
    SyncedMessage starter;
    starter.discord_message_id = dc_res.starter_message_id;
    starter.thread_id = dc_res.thread_id;
    starter.github_comment_id = group_key;
    starter.is_starter = true;
    starter.content_hash =
        MarkdownTranslator::content_hash(starter_chunks.front().canonical_fingerprint_input());
    starter.author_discord_id = user_id;
    starter.posted_via_user_oauth = posted_via_oauth;
    starter.author_username = author.username;
    starter.author_avatar_url = avatar_url;
    db_.insert(starter);
  }
  for (std::size_t i = 1; i < starter_chunks.size(); ++i) {
    auto follow_res =
        discord_adapter_.post_components_message(dc_res.thread_id, starter_chunks[i].blocks);
    if (follow_res.ok && follow_res.message_id != 0) {
      db_.update_thread_last_message(dc_res.thread_id, follow_res.message_id);
      SyncedMessage overflow_msg;
      overflow_msg.discord_message_id = follow_res.message_id;
      overflow_msg.thread_id = dc_res.thread_id;
      overflow_msg.github_comment_id = group_key;
      overflow_msg.is_starter = false;
      overflow_msg.content_hash =
          MarkdownTranslator::content_hash(starter_chunks[i].canonical_fingerprint_input());
      db_.insert(overflow_msg);
    }
  }

  guard.release();

  std::string link =
      gh_res.html_url.empty()
          ? ("#" + std::to_string(gh_res.issue_number))
          : ("[#" + std::to_string(gh_res.issue_number) + "](" + gh_res.html_url + ")");
  Logger::info("[create] Created " + repo + "#" + std::to_string(gh_res.issue_number) +
               " and thread " + std::to_string(dc_res.thread_id) + " (user=" +
               std::to_string(user_id) + ", oauth=" + (posted_via_oauth ? "yes" : "no") + ")");
  event.edit_original_response(dpp::message("Created issue " + link + " and thread <#" +
                                            std::to_string(dc_res.thread_id) + ">."));
}

void SyncCoordinator::handle_mark_command(const dpp::slashcommand_t& event) {
  const auto status_opt = get_opt_string(event, "status");
  if (!status_opt.has_value()) {
    event.reply(dpp::message("Provide a `status` to mark.").set_flags(dpp::m_ephemeral));
    return;
  }
  const std::string status = *status_opt;
  if (!is_workflow_status_label(status)) {
    event.reply(dpp::message("Invalid status `" + status + "`.").set_flags(dpp::m_ephemeral));
    return;
  }

  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  const auto target_opt = get_opt_string(event, "target");
  const auto repo_opt = get_opt_string(event, "repo");
  const uint64_t channel_id = static_cast<uint64_t>(event.command.channel_id);

  std::string err;
  auto th_opt = resolve_thread_target(guild_id, target_opt, repo_opt, channel_id, &err);
  if (!th_opt.has_value()) {
    event.reply(dpp::message(err).set_flags(dpp::m_ephemeral));
    return;
  }
  SyncedThread th = *th_opt;
  if (!is_thread_route_active(th)) {
    event.reply(
        dpp::message("Syncing for `" + th.repo_full_name +
                     "` in this channel is currently unbound. Ask an admin to run `/bind` first.")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  if (!has_thread_control_permission(event, th)) {
    event.reply(
        dpp::message("You don't have permission to use `/mark` here (requires thread/issue creator "
                     "with `triage_own`, a role with `triage_any`, or Server Admin).")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  std::optional<int> dup_number;
  std::optional<uint64_t> dup_thread_id;
  if (status == "duplicate") {
    if (const auto dup_of_opt = get_opt_string(event, "duplicate_of")) {
      std::string dup_err;
      if (auto dup_th = resolve_thread_target(guild_id, dup_of_opt, th.repo_full_name, std::nullopt,
                                              &dup_err)) {
        dup_number = dup_th->number;
        dup_thread_id = dup_th->thread_id;
      } else if (auto num = parse_issue_number_token(*dup_of_opt)) {
        dup_number = *num;
      } else {
        event.reply(
            dpp::message("Invalid `duplicate_of` target: " + dup_err).set_flags(dpp::m_ephemeral));
        return;
      }
      if (dup_number.has_value() && *dup_number == th.number &&
          (!dup_thread_id.has_value() || *dup_thread_id == th.thread_id)) {
        event.reply(
            dpp::message("An issue cannot be a duplicate of itself.").set_flags(dpp::m_ephemeral));
        return;
      }
    }
  }

  event.thinking(true);

  const auto [mode, inst_id] = resolve_repo_auth(th.guild_id, th.repo_full_name);
  const auto forum_tags = discord_adapter_.get_forum_tags(th.forum_channel_id);

  // Preserve non-status labels from GitHub when available, falling back to current Discord tags.
  std::vector<std::string> base_labels;
  if (auto gh_labels =
          github_client_.get_issue_labels(th.repo_full_name, th.number, mode, inst_id)) {
    base_labels = std::move(*gh_labels);
  } else {
    const auto prev_tags = TagSyncMapper::parse_tags_json(th.applied_tags_json);
    base_labels =
        tag_mapper_.discord_tags_to_github_labels(th.forum_channel_id, prev_tags, forum_tags);
  }

  std::vector<std::string> new_labels;
  new_labels.reserve(base_labels.size() + 1);
  for (const auto& lbl : base_labels) {
    if (!is_workflow_status_label(lbl) && !is_discord_lifecycle_tag(lbl)) {
      new_labels.push_back(lbl);
    }
  }
  new_labels.push_back(status);

  const bool marking_duplicate = (status == "duplicate");
  std::vector<std::string> discord_labels;
  discord_labels.reserve(new_labels.size() + 1);
  if (marking_duplicate) {
    discord_labels.push_back("closed");
  }
  discord_labels.insert(discord_labels.end(), new_labels.begin(), new_labels.end());

  const auto new_tags = tag_mapper_.github_labels_to_discord_tags(
      th.forum_channel_id, discord_labels, forum_tags,
      [this](uint64_t fid, const std::string& lbl) {
        return discord_adapter_.create_forum_tag(fid, lbl);
      });

  th.applied_tags_json = TagSyncMapper::serialize_tags_json(new_tags);
  if (marking_duplicate) {
    th.state = IssueState::Closed;
  }
  db_.update(th);

  json label_payload = {
      {"guild_id", th.guild_id},
      {"repo", th.repo_full_name},
      {"number", th.number},
      {"labels", new_labels},
  };
  outbox_worker_.enqueue(discord_to_github_key(th.thread_id), TargetPlatform::GitHub,
                         OutboxAction::SyncLabels, label_payload.dump());

  const std::string actor = event.command.get_issuing_user().username;
  if (marking_duplicate) {
    if (dup_number.has_value()) {
      const std::string gh_comment = "Duplicate of #" + std::to_string(*dup_number);
      json comment_payload = {
          {"thread_id", th.thread_id},
          {"discord_message_id", uint64_t{0}},
          {"body", gh_comment},
          {"content_hash", MarkdownTranslator::content_hash(gh_comment)},
      };
      outbox_worker_.enqueue(discord_to_github_key(th.thread_id), TargetPlatform::GitHub,
                             OutboxAction::CreateComment, comment_payload.dump());
    }

    json close_gh_payload = {
        {"guild_id", th.guild_id},
        {"repo", th.repo_full_name},
        {"number", th.number},
        {"state", "closed"},
        {"state_reason", "duplicate"},
        {"actor_discord_id", static_cast<uint64_t>(event.command.get_issuing_user().id)},
    };
    outbox_worker_.enqueue(discord_to_github_key(th.thread_id), TargetPlatform::GitHub,
                           OutboxAction::SetIssueState, close_gh_payload.dump());

    std::string notice = "**" + actor + "** marked this as **duplicate**";
    if (dup_thread_id.has_value() && dup_number.has_value()) {
      notice +=
          " of <#" + std::to_string(*dup_thread_id) + "> (#" + std::to_string(*dup_number) + ")";
    } else if (dup_number.has_value()) {
      notice += " of #" + std::to_string(*dup_number);
    }
    notice += ".";

    json msg_payload = {
        {"thread_id", th.thread_id},
        {"forum_channel_id", th.forum_channel_id},
        {"components_v2", serialize_component_blocks(text_to_component_blocks(notice))},
    };
    outbox_worker_.enqueue(discord_to_discord_key(th.thread_id), TargetPlatform::Discord,
                           OutboxAction::PostDiscordMessage, msg_payload.dump());

    json dc_payload = {
        {"thread_id", th.thread_id}, {"guild_id", th.guild_id},
        {"archived", true},          {"locked", true},
        {"applied_tags", new_tags},
    };
    outbox_worker_.enqueue(discord_to_discord_key(th.thread_id), TargetPlatform::Discord,
                           OutboxAction::UpdateDiscordThread, dc_payload.dump());
  } else {
    json dc_payload = {
        {"thread_id", th.thread_id},
        {"guild_id", th.guild_id},
        {"applied_tags", new_tags},
    };
    outbox_worker_.enqueue(discord_to_discord_key(th.thread_id), TargetPlatform::Discord,
                           OutboxAction::UpdateDiscordThread, dc_payload.dump());
  }

  std::string ack = "Marked #" + std::to_string(th.number) + " (<#" + std::to_string(th.thread_id) +
                    ">) as `" + status + "`";
  if (marking_duplicate) {
    if (dup_thread_id.has_value()) {
      ack += " (duplicate of <#" + std::to_string(*dup_thread_id) + ">)";
    } else if (dup_number.has_value()) {
      ack += " (duplicate of #" + std::to_string(*dup_number) + ")";
    }
    ack += " and closed.";
  } else {
    ack += ".";
  }
  Logger::info("[mark] Marked " + th.repo_full_name + "#" + std::to_string(th.number) +
               " (thread=" + std::to_string(th.thread_id) + ") as '" + status + "'" +
               (dup_number.has_value() ? (" duplicate_of=#" + std::to_string(*dup_number)) : "") +
               " by @" + actor);
  event.edit_original_response(dpp::message(ack));
}

void SyncCoordinator::handle_close_or_reopen_command(const dpp::slashcommand_t& event,
                                                     bool closing) {
  const uint64_t thread_id = static_cast<uint64_t>(event.command.channel_id);
  auto thread_opt = db_.find_thread_by_id(thread_id);
  if (!thread_opt.has_value()) {
    event.reply(dpp::message("This command can only be used inside a synced issue/PR thread.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }
  if (!is_thread_route_active(*thread_opt)) {
    event.reply(
        dpp::message("Syncing for `" + thread_opt->repo_full_name +
                     "` in this channel is currently unbound. Ask an admin to run `/bind` first.")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  if (!has_thread_control_permission(event, *thread_opt)) {
    event.reply(
        dpp::message("You don't have permission to use this command (requires thread/issue creator "
                     "with `triage_own`, a role with `triage_any`, or Server Admin).")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  const IssueState target_state = closing ? IssueState::Closed : IssueState::Open;
  if (thread_opt->state == target_state) {
    event.reply(
        dpp::message("This item is already **" + issue_state_to_string(target_state) + "**.")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  const std::optional<std::string> reason =
      (closing && thread_opt->entity_type == EntityType::Issue) ? get_opt_string(event, "reason")
                                                                : std::nullopt;

  event.thinking(false);

  const auto prev_tags = TagSyncMapper::parse_tags_json(thread_opt->applied_tags_json);
  const auto new_tags =
      compute_lifecycle_tags(thread_opt->forum_channel_id, prev_tags, false,
                             closing ? std::optional<std::string>("closed") : std::nullopt);
  std::optional<std::vector<uint64_t>> updated_tags;
  if (!TagSyncMapper::tag_sets_equal(new_tags, prev_tags)) {
    thread_opt->applied_tags_json = TagSyncMapper::serialize_tags_json(new_tags);
    updated_tags = new_tags;
  }

  thread_opt->state = target_state;
  db_.update(*thread_opt);

  json gh_payload = {
      {"guild_id", thread_opt->guild_id},
      {"repo", thread_opt->repo_full_name},
      {"number", thread_opt->number},
      {"state", issue_state_to_string(target_state)},
      {"actor_discord_id", static_cast<uint64_t>(event.command.get_issuing_user().id)},
  };
  if (reason.has_value()) {
    gh_payload["state_reason"] = *reason;
  }
  outbox_worker_.enqueue(discord_to_github_key(thread_id), TargetPlatform::GitHub,
                         OutboxAction::SetIssueState, gh_payload.dump());

  if (!closing) {
    clear_unarchive_sync_suppression(thread_id);
  }
  json dc_payload = {
      {"thread_id", thread_id},
      {"guild_id", thread_opt->guild_id},
      {"archived", closing},
      {"locked", closing},
  };
  if (updated_tags.has_value()) {
    dc_payload["applied_tags"] = *updated_tags;
  }
  outbox_worker_.enqueue(discord_to_discord_key(thread_id), TargetPlatform::Discord,
                         OutboxAction::UpdateDiscordThread, dc_payload.dump());

  const std::string kind =
      (thread_opt->entity_type == EntityType::PullRequest) ? "Pull Request" : "Issue";
  std::string reply_text = kind + " #" + std::to_string(thread_opt->number) + " marked **" +
                           issue_state_to_string(target_state) + "**";
  if (reason.has_value()) {
    reply_text += " (`" + *reason + "`)";
  }
  reply_text += closing ? " and thread archived." : " and thread reopened.";
  Logger::info("[command] Queued " + std::string(closing ? "/close" : "/reopen") + " for " +
               thread_opt->repo_full_name + "#" + std::to_string(thread_opt->number) +
               " (thread=" + std::to_string(thread_id) + ")");
  event.edit_original_response(dpp::message(reply_text));
}

void SyncCoordinator::handle_status_command(const dpp::slashcommand_t& event) {
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  if (guild_id == 0) {
    event.reply(dpp::message("`/status` can only be used inside a Discord server.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const auto raw_repo_opt = get_opt_string(event, "repo");
  std::optional<std::string> scoped_repo;
  if (raw_repo_opt.has_value()) {
    std::string err;
    scoped_repo = resolve_guild_repo(event, raw_repo_opt, &err);
    if (!scoped_repo.has_value()) {
      if (!member_has_bot_perm(event, BotPerm::ViewStatus)) {
        event.reply(dpp::message("You don't have the `view_status` permission in this server.")
                        .set_flags(dpp::m_ephemeral));
        return;
      }
      event.reply(dpp::message(err).set_flags(dpp::m_ephemeral));
      return;
    }
    if (!member_has_bot_perm(event, BotPerm::ViewStatus, *scoped_repo)) {
      event.reply(
          dpp::message("You don't have the `view_status` permission for `" + *scoped_repo + "`.")
              .set_flags(dpp::m_ephemeral));
      return;
    }
  } else if (!member_has_bot_perm(event, BotPerm::ViewStatus)) {
    event.reply(dpp::message("You don't have the `view_status` permission in this server.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const auto all_bindings = db_.find_bindings_by_guild(guild_id);
  std::vector<RepoBinding> bindings;
  for (const auto& b : all_bindings) {
    if (!scoped_repo.has_value() ||
        to_lower_ascii(b.repo_full_name) == to_lower_ascii(*scoped_repo)) {
      bindings.push_back(b);
    }
  }
  const auto routes = db_.find_routes_by_guild(guild_id);
  const std::size_t total_jobs = db_.pending_job_count(guild_id, scoped_repo);
  const std::size_t failed_jobs =
      db_.failed_job_count(config_.outbox_max_retries, guild_id, scoped_repo);
  const std::size_t active_pending = (total_jobs > failed_jobs) ? (total_jobs - failed_jobs) : 0;

  std::ostringstream oss;
  if (scoped_repo.has_value()) {
    oss << "**GitHub Sync Status (`" << *scoped_repo << "`)**\n";
  } else {
    oss << "**GitHub Sync Status**\n";
  }
  oss << "• Outbox queue: `" << active_pending << "` pending, `" << failed_jobs << "` halted\n";

  if (failed_jobs > 0) {
    const auto failed = db_.find_failed_jobs(config_.outbox_max_retries, 5, guild_id, scoped_repo);
    if (!failed.empty()) {
      oss << "\n**Recent Halted Errors:**\n";
      for (const auto& j : failed) {
        std::string err = utf8_truncate_with_ellipsis(j.last_error, 140);
        oss << "• `#" << j.id << "`";
        if (!scoped_repo.has_value() && !j.repo_full_name.empty()) {
          oss << " (`" << j.repo_full_name << "`)";
        }
        oss << " `" << outbox_action_to_string(j.action) << "`: " << err << "\n";
      }
      oss << "*(Use `/outbox list`, `/outbox retry`, or `/outbox clear` to inspect or resolve "
             "halted jobs.)*\n";
    }
  }

  if (bindings.empty()) {
    oss << "• No repositories bound in this server yet. Use `/bind` to link one.";
  } else {
    oss << "\n**Bound " << (scoped_repo.has_value() ? "Repository" : "Repositories") << ":**\n";
    for (const auto& b : bindings) {
      oss << "• `" << b.repo_full_name << "` (`" << auth_mode_to_string(b.auth_mode) << "`";
      if (b.installation_id.has_value()) {
        oss << ", installation `" << *b.installation_id << "`";
      }
      oss << ")\n";
      for (const auto& r : routes) {
        if (r.repo_full_name == b.repo_full_name && r.enabled) {
          oss << "  - " << (r.entity_type == EntityType::Issue ? "Issues" : "PRs") << " → <#"
              << r.forum_channel_id << ">\n";
        }
      }
    }
  }

  event.reply(dpp::message(oss.str()).set_flags(dpp::m_ephemeral));
}

void SyncCoordinator::handle_outbox_command(const dpp::slashcommand_t& event) {
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  if (guild_id == 0) {
    event.reply(dpp::message("`/outbox` can only be used inside a Discord server.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const auto& ci = event.command.get_command_interaction();
  if (ci.options.empty() || ci.options[0].type != dpp::co_sub_command) {
    event.reply(dpp::message("Choose a `/outbox` subcommand: `list`, `retry`, or `clear`.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }
  const std::string& sub = ci.options[0].name;
  const auto& sub_opts = ci.options[0].options;

  std::optional<std::string> scoped_repo;
  if (const auto raw_repo = get_sub_opt_string(sub_opts, "repo")) {
    std::string err;
    scoped_repo = resolve_guild_repo(event, raw_repo, &err);
    if (!scoped_repo.has_value()) {
      const BotPerm needed = (sub == "list") ? BotPerm::ViewStatus : BotPerm::ManageBindings;
      if (!member_has_bot_perm(event, needed)) {
        event.reply(dpp::message("You don't have permission to run `/outbox " + sub + "` here.")
                        .set_flags(dpp::m_ephemeral));
        return;
      }
      event.reply(dpp::message(err).set_flags(dpp::m_ephemeral));
      return;
    }
  }

  const std::string perm_repo = scoped_repo.value_or(std::string{});
  if (sub == "list") {
    if (!member_has_bot_perm(event, BotPerm::ViewStatus, perm_repo)) {
      event.reply(dpp::message("You don't have the `view_status` permission here.")
                      .set_flags(dpp::m_ephemeral));
      return;
    }

    const std::size_t total_halted =
        db_.failed_job_count(config_.outbox_max_retries, guild_id, scoped_repo);
    if (total_halted == 0) {
      event.reply(dpp::message(scoped_repo.has_value()
                                   ? "No halted outbox jobs for `" + *scoped_repo + "`."
                                   : "No halted outbox jobs in this server.")
                      .set_flags(dpp::m_ephemeral));
      return;
    }

    const auto failed = db_.find_failed_jobs(config_.outbox_max_retries, 15, guild_id, scoped_repo);
    std::ostringstream oss;
    oss << "**Halted Outbox Jobs";
    if (scoped_repo.has_value()) {
      oss << " (`" << *scoped_repo << "`)";
    }
    oss << "** (`" << total_halted << "` total)\n";

    std::size_t shown = 0;
    for (const auto& j : failed) {
      std::ostringstream line;
      line << "• `#" << j.id << "`";
      if (!scoped_repo.has_value() && !j.repo_full_name.empty()) {
        line << " (`" << j.repo_full_name << "`)";
      }
      line << " `" << outbox_action_to_string(j.action) << "` (" << j.attempts
           << " attempts): " << utf8_truncate_with_ellipsis(j.last_error, 140) << "\n";
      if (oss.str().size() + line.str().size() > 1800) {
        break;
      }
      oss << line.str();
      ++shown;
    }
    if (total_halted > shown) {
      oss << "*...and " << (total_halted - shown) << " more halted job(s).*\n";
    }
    oss << "Use `/outbox retry job_id:<id>` or `/outbox clear job_id:<id>` (or `all:true`).";
    event.reply(dpp::message(oss.str()).set_flags(dpp::m_ephemeral));
    return;
  }

  if (sub != "retry" && sub != "clear") {
    event.reply(
        dpp::message("Unknown `/outbox` subcommand `" + sub + "`.").set_flags(dpp::m_ephemeral));
    return;
  }

  const auto job_id_opt = get_sub_opt_int64(sub_opts, "job_id");
  const bool all_flag = get_sub_opt_bool(sub_opts, "all").value_or(false);
  if (job_id_opt.has_value() && all_flag) {
    event.reply(dpp::message("Specify either `job_id` or `all:true`, not both.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }
  if (!job_id_opt.has_value() && !all_flag) {
    event.reply(dpp::message("Specify a `job_id` from `/outbox list` or set `all:true`.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  if (job_id_opt.has_value()) {
    std::optional<OutboxJob> target_job;
    for (const auto& j :
         db_.find_failed_jobs(config_.outbox_max_retries, 200, guild_id, scoped_repo)) {
      if (j.id == *job_id_opt) {
        target_job = j;
        break;
      }
    }
    const std::string check_repo = (target_job.has_value() && !target_job->repo_full_name.empty())
                                       ? target_job->repo_full_name
                                       : perm_repo;
    if (!member_has_bot_perm(event, BotPerm::ManageBindings, check_repo)) {
      event.reply(dpp::message("You don't have the `manage_bindings` permission here.")
                      .set_flags(dpp::m_ephemeral));
      return;
    }
    if (!target_job.has_value()) {
      event.reply(dpp::message("No halted outbox job `#" + std::to_string(*job_id_opt) +
                               "` found in this server.")
                      .set_flags(dpp::m_ephemeral));
      return;
    }

    if (sub == "retry") {
      if (db_.retry_failed_job(*job_id_opt, guild_id, config_.outbox_max_retries)) {
        outbox_worker_.notify();
        Logger::info("[outbox] Admin re-queued halted job #" + std::to_string(*job_id_opt) +
                     " (guild=" + std::to_string(guild_id) + ")");
        event.reply(dpp::message("Re-queued halted job `#" + std::to_string(*job_id_opt) +
                                 "` for immediate retry.")
                        .set_flags(dpp::m_ephemeral));
      } else {
        event.reply(dpp::message("Job `#" + std::to_string(*job_id_opt) +
                                 "` is no longer halted in this server.")
                        .set_flags(dpp::m_ephemeral));
      }
    } else {
      if (db_.delete_failed_job(*job_id_opt, guild_id, config_.outbox_max_retries)) {
        outbox_worker_.notify();
        Logger::info("[outbox] Admin cleared halted job #" + std::to_string(*job_id_opt) +
                     " (guild=" + std::to_string(guild_id) + ")");
        event.reply(dpp::message("Cleared halted job `#" + std::to_string(*job_id_opt) +
                                 "` from the outbox queue.")
                        .set_flags(dpp::m_ephemeral));
      } else {
        event.reply(dpp::message("Job `#" + std::to_string(*job_id_opt) +
                                 "` is no longer halted in this server.")
                        .set_flags(dpp::m_ephemeral));
      }
    }
    return;
  }

  if (!member_has_bot_perm(event, BotPerm::ManageBindings, perm_repo)) {
    event.reply(dpp::message("You don't have the `manage_bindings` permission here.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  if (sub == "retry") {
    const std::size_t count =
        db_.retry_failed_jobs(guild_id, config_.outbox_max_retries, scoped_repo);
    if (count > 0) {
      outbox_worker_.notify();
      Logger::info("[outbox] Admin re-queued " + std::to_string(count) +
                   " halted job(s) (guild=" + std::to_string(guild_id) +
                   (scoped_repo.has_value() ? ", repo=" + *scoped_repo : "") + ")");
    }
    event.reply(dpp::message(count > 0 ? "Re-queued `" + std::to_string(count) +
                                             "` halted job(s) for immediate retry."
                                       : "No matching halted outbox jobs found to retry.")
                    .set_flags(dpp::m_ephemeral));
  } else {
    const std::size_t count =
        db_.delete_failed_jobs(guild_id, config_.outbox_max_retries, scoped_repo);
    if (count > 0) {
      outbox_worker_.notify();
      Logger::info("[outbox] Admin cleared " + std::to_string(count) +
                   " halted job(s) (guild=" + std::to_string(guild_id) +
                   (scoped_repo.has_value() ? ", repo=" + *scoped_repo : "") + ")");
    }
    event.reply(dpp::message(count > 0 ? "Cleared `" + std::to_string(count) +
                                             "` halted job(s) from the outbox queue."
                                       : "No matching halted outbox jobs found to clear.")
                    .set_flags(dpp::m_ephemeral));
  }
}

void SyncCoordinator::handle_import_command(const dpp::slashcommand_t& event) {
  std::string err;
  const auto repo_opt = resolve_guild_repo(event, get_opt_string(event, "repo"), &err);
  if (!repo_opt.has_value()) {
    event.reply(dpp::message(err).set_flags(dpp::m_ephemeral));
    return;
  }

  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  const std::string repo = *repo_opt;

  if (!member_has_bot_perm(event, BotPerm::Import, repo)) {
    event.reply(dpp::message("You don't have the `import` permission for `" + repo + "`.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const std::string state = get_opt_string(event, "state").value_or("open");
  const int limit = static_cast<int>(get_opt_int64(event, "limit").value_or(25));

  event.thinking(true);

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  std::vector<GitHubIssueSummary> items;
  try {
    items = github_client_.list_issues(repo, state, limit, mode, inst_id);
  } catch (const std::exception& ex) {
    Logger::error("[import] Failed listing issues for " + repo + ": " + ex.what());
    event.edit_original_response(dpp::message(std::string("Import failed: ") + ex.what()));
    return;
  }

  int queued_threads = 0;
  int queued_comments = 0;
  int skipped_threads = 0;
  for (const auto& item : items) {
    const auto routes = db_.find_active_routes(repo, item.entity_type);
    if (routes.empty()) {
      continue;
    }

    bool any_guild_route = false;
    for (const auto& route : routes) {
      if (route.guild_id == guild_id) {
        any_guild_route = true;
        break;
      }
    }
    if (!any_guild_route) {
      continue;
    }

    std::optional<bool> item_merged;
    if (item.state == IssueState::Closed && item.entity_type == EntityType::PullRequest) {
      if (item.merged) {
        item_merged = true;
      } else if (auto pr_info =
                     github_client_.get_pull_request_merge_info(repo, item.number, mode, inst_id)) {
        item_merged = pr_info->merged;
      }
    }

    const auto comments = github_client_.list_issue_comments(repo, item.number, mode, inst_id);

    for (const auto& route : routes) {
      if (route.guild_id != guild_id) {
        continue;
      }
      auto existing_th = db_.find_thread_by_issue(repo, item.number, route.forum_channel_id);
      const bool thread_existed = existing_th.has_value();

      if (!thread_existed) {
        IssueOpenedEvent ev;
        ev.repo_full_name = repo;
        ev.number = item.number;
        ev.entity_type = item.entity_type;
        ev.title = item.title;
        ev.body = item.body;
        ev.author = item.author;
        ev.author_avatar_url = item.author_avatar_url;
        ev.html_url = item.html_url;
        if (item.state == IssueState::Closed) {
          ev.labels.push_back(
              (item.entity_type == EntityType::PullRequest && item_merged.value_or(false))
                  ? "merged"
                  : "closed");
        }
        for (const auto& lbl : item.labels) {
          if (!is_discord_lifecycle_tag(lbl)) {
            ev.labels.push_back(lbl);
          }
        }
        enqueue_github_to_discord_issue(ev, route);
        ++queued_threads;
      } else {
        ++skipped_threads;
      }

      int added_for_thread = 0;
      for (const auto& c : comments) {
        if (thread_existed &&
            db_.find_message_by_github_id(existing_th->thread_id, c.comment_id).has_value()) {
          continue;
        }
        CommentCreatedEvent cev;
        cev.repo_full_name = repo;
        cev.number = item.number;
        cev.entity_type = item.entity_type;
        cev.comment_id = c.comment_id;
        cev.body = c.body;
        cev.author = c.author;
        cev.author_avatar_url = c.author_avatar_url;
        cev.html_url = c.html_url;
        if (enqueue_github_comment_to_route(cev, route)) {
          ++queued_comments;
          ++added_for_thread;
        }
      }

      if (item.state == IssueState::Closed && (!thread_existed || added_for_thread > 0)) {
        json close_payload = {
            {"repo", repo},
            {"number", item.number},
            {"forum_channel_id", route.forum_channel_id},
            {"archived", true},
            {"locked", true},
            {"sync_state", "closed"},
        };
        outbox_worker_.enqueue(github_ordering_key(repo, item.number, route.forum_channel_id),
                               TargetPlatform::Discord, OutboxAction::UpdateDiscordThread,
                               close_payload.dump());
      }
    }
  }

  Logger::info("[import] Queued backfill for " + repo + " (guild=" + std::to_string(guild_id) +
               ", threads=" + std::to_string(queued_threads) +
               ", comments=" + std::to_string(queued_comments) +
               ", skipped=" + std::to_string(skipped_threads) + ")");
  event.edit_original_response(
      dpp::message("Imported `" + repo + "`: queued `" + std::to_string(queued_threads) +
                   "` threads and `" + std::to_string(queued_comments) + "` comments (skipped `" +
                   std::to_string(skipped_threads) + "` existing threads)."));
}

bool SyncCoordinator::is_slash_guild_admin(const dpp::slashcommand_t& event) const {
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  if (guild_id == 0) {
    return false;
  }
  const dpp::snowflake user_sf = event.command.get_issuing_user().id;
  try {
    const dpp::permission resolved = event.command.get_resolved_permission(user_sf);
    if (resolved.can(dpp::p_administrator) || resolved.can(dpp::p_manage_guild)) {
      return true;
    }
  } catch (const std::exception& ex) {
    Logger::debug(
        std::string("[perms] Resolved permission lookup threw (using guild cache fallback): ") +
        ex.what());
  } catch (...) {
    Logger::debug(
        "[perms] Resolved permission lookup threw unknown error (using guild cache fallback)");
  }
  if (auto* g = dpp::find_guild(event.command.guild_id)) {
    if (g->owner_id == user_sf) {
      return true;
    }
    if (event.command.member.user_id != 0) {
      const dpp::permission perms = g->base_permissions(event.command.member);
      if (perms.can(dpp::p_administrator) || perms.can(dpp::p_manage_guild)) {
        return true;
      }
    }
  }
  return false;
}

bool SyncCoordinator::member_has_bot_perm(const dpp::slashcommand_t& event, BotPerm perm,
                                          const std::string& repo_full_name) const {
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  if (guild_id == 0) {
    return false;
  }
  if (is_slash_guild_admin(event)) {
    return true;
  }
  const auto rules = db_.find_role_permissions_by_guild(guild_id);
  if (rules.empty()) {
    return has_bot_perm(kDefaultEveryonePermsMask, perm);
  }
  const uint64_t user_id = static_cast<uint64_t>(event.command.get_issuing_user().id);
  const bool has_member = event.command.member.user_id != 0;
  std::vector<uint64_t> role_ids;
  if (has_member) {
    role_ids = extract_member_role_ids(event.command.member);
  } else {
    const auto ctx = discord_adapter_.get_member_context(guild_id, user_id, false, {});
    if (ctx.is_guild_admin) {
      return true;
    }
    role_ids = ctx.role_ids;
  }
  const uint32_t mask =
      resolve_effective_permissions(guild_id, role_ids, false, repo_full_name, rules);
  return has_bot_perm(mask, perm);
}

bool SyncCoordinator::member_has_bot_perm_message(uint64_t guild_id, uint64_t user_id,
                                                  bool has_hinted_roles,
                                                  const std::vector<uint64_t>& hinted_roles,
                                                  BotPerm perm,
                                                  const std::string& repo_full_name) const {
  if (guild_id == 0 || user_id == 0) {
    return false;
  }
  const auto rules = db_.find_role_permissions_by_guild(guild_id);
  if (rules.empty()) {
    if (has_bot_perm(kDefaultEveryonePermsMask, perm)) {
      return true;
    }
  }
  const auto ctx =
      discord_adapter_.get_member_context(guild_id, user_id, has_hinted_roles, hinted_roles);
  const uint32_t mask = resolve_effective_permissions(guild_id, ctx.role_ids, ctx.is_guild_admin,
                                                      repo_full_name, rules);
  return has_bot_perm(mask, perm);
}

bool SyncCoordinator::has_thread_control_permission(const dpp::slashcommand_t& event,
                                                    const SyncedThread& th) const {
  if (is_slash_guild_admin(event)) {
    return true;
  }
  const dpp::snowflake user_sf = event.command.get_issuing_user().id;
  const uint64_t user_id = static_cast<uint64_t>(user_sf);

  bool is_creator = false;
  if (th.creator_discord_id != 0 && user_id == th.creator_discord_id) {
    is_creator = true;
  } else if (auto* ch = dpp::find_channel(dpp::snowflake(th.thread_id))) {
    if (ch->owner_id != 0 && static_cast<uint64_t>(ch->owner_id) == user_id) {
      is_creator = true;
    }
  }

  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  if (guild_id == 0) {
    return false;
  }
  const auto rules = db_.find_role_permissions_by_guild(guild_id);
  if (rules.empty()) {
    const uint32_t mask = kDefaultEveryonePermsMask;
    return has_bot_perm(mask, BotPerm::TriageAny) ||
           (is_creator && has_bot_perm(mask, BotPerm::TriageOwn));
  }

  const bool has_member = event.command.member.user_id != 0;
  std::vector<uint64_t> role_ids;
  if (has_member) {
    role_ids = extract_member_role_ids(event.command.member);
  } else {
    const auto ctx = discord_adapter_.get_member_context(guild_id, user_id, false, {});
    if (ctx.is_guild_admin) {
      return true;
    }
    role_ids = ctx.role_ids;
  }
  const uint32_t mask =
      resolve_effective_permissions(guild_id, role_ids, false, th.repo_full_name, rules);
  return has_bot_perm(mask, BotPerm::TriageAny) ||
         (is_creator && has_bot_perm(mask, BotPerm::TriageOwn));
}

void SyncCoordinator::handle_ranks_command(const dpp::slashcommand_t& event) {
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  if (guild_id == 0) {
    event.reply(dpp::message("`/ranks` can only be used inside a Discord server.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }
  if (!is_slash_guild_admin(event)) {
    event.reply(
        dpp::message("Only server administrators (`Administrator` or `Manage Server`) can manage "
                     "bot ranks.")
            .set_flags(dpp::m_ephemeral));
    return;
  }

  const auto& ci = event.command.get_command_interaction();
  if (ci.options.empty() || ci.options[0].type != dpp::co_sub_command) {
    event.reply(
        dpp::message("Choose a `/ranks` subcommand: `list`, `set-preset`, `toggle`, or `clear`.")
            .set_flags(dpp::m_ephemeral));
    return;
  }
  const std::string& sub = ci.options[0].name;
  const auto& sub_opts = ci.options[0].options;

  std::string repo_scope;
  if (const auto repo_opt = get_sub_opt_string(sub_opts, "repo")) {
    const std::string trimmed_repo = trim_ascii(*repo_opt);
    if (!trimmed_repo.empty()) {
      if (!is_valid_repo_slug(trimmed_repo)) {
        event.reply(dpp::message("Invalid `repo` `" + trimmed_repo + "`; use `owner/repo` format.")
                        .set_flags(dpp::m_ephemeral));
        return;
      }
      repo_scope = trimmed_repo;
      const std::string lower_repo = to_lower_ascii(trimmed_repo);
      for (const auto& b : db_.find_bindings_by_guild(guild_id)) {
        if (to_lower_ascii(b.repo_full_name) == lower_repo) {
          repo_scope = b.repo_full_name;
          break;
        }
      }
    }
  }

  auto rules = db_.find_role_permissions_by_guild(guild_id);
  const std::string scope_label =
      repo_scope.empty() ? std::string("server-wide") : ("`" + repo_scope + "`");

  if (sub == "list") {
    const auto role_opt = get_sub_opt_snowflake(sub_opts, "role");
    std::ostringstream oss;
    if (role_opt.has_value()) {
      const uint64_t role_id = *role_opt;
      const auto flags = inspect_single_role_permissions(guild_id, role_id, repo_scope, rules);
      oss << "**Rank Permissions for " << format_role_display(guild_id, role_id) << "** ("
          << scope_label << ")\n";
      for (const auto& st : flags) {
        const std::string key = bot_perm_to_string(st.perm);
        std::string label = key;
        for (const auto& desc : all_bot_perms()) {
          if (desc.perm == st.perm) {
            label = desc.label;
            break;
          }
        }
        const char* src_str = st.source == PermSource::Repo
                                  ? "repo"
                                  : (st.source == PermSource::Server ? "server" : "default");
        oss << "• `" << key << "` (" << label << "): " << (st.allowed ? "✅ **ON**" : "❌ **OFF**")
            << " *[" << src_str << "]*\n";
      }
      if (role_id != guild_id) {
        oss << "\n*Note: Members also inherit `@everyone` rules unless explicitly allowed or "
               "denied on their role. Server Admins always have all permissions.*";
      } else {
        oss << "\n*Note: `@everyone` forms the baseline for non-admin members; other roles can "
               "grant or deny overrides on top.*";
      }
      event.reply(dpp::message(oss.str()).set_flags(dpp::m_ephemeral));
      return;
    }

    std::sort(rules.begin(), rules.end(),
              [guild_id](const RolePermissionRule& a, const RolePermissionRule& b) {
                const bool a_srv = a.repo_full_name.empty();
                const bool b_srv = b.repo_full_name.empty();
                if (a_srv != b_srv) return a_srv;
                if (a.repo_full_name != b.repo_full_name) {
                  return to_lower_ascii(a.repo_full_name) < to_lower_ascii(b.repo_full_name);
                }
                const bool a_ev = a.role_id == guild_id;
                const bool b_ev = b.role_id == guild_id;
                if (a_ev != b_ev) return a_ev;
                return a.role_id < b.role_id;
              });

    const std::string lower_filter = to_lower_ascii(repo_scope);
    std::vector<RolePermissionRule> visible;
    for (const auto& r : rules) {
      if (repo_scope.empty() || r.repo_full_name.empty() ||
          to_lower_ascii(r.repo_full_name) == lower_filter) {
        visible.push_back(r);
      }
    }

    oss << "**Discord Rank Permissions**"
        << (repo_scope.empty() ? "" : (" (`" + repo_scope + "` & server base)")) << "\n";
    if (visible.empty()) {
      oss << "• No custom role rules configured yet.\n"
          << "• Default `@everyone`: `triage_own`, `create_issues`, `sync_comments` (**ON**); "
             "`manage_bindings`, `import`, `view_status`, `triage_any` (**OFF** unless Server "
             "Admin).\n";
    } else {
      for (const auto& r : visible) {
        const std::string r_scope =
            r.repo_full_name.empty() ? "[Server]" : ("[`" + r.repo_full_name + "`]");
        const std::string preset = detect_role_preset_name(r.allow_mask, r.deny_mask);
        oss << "• " << r_scope << " " << format_role_display(guild_id, r.role_id);
        if (!preset.empty() && preset != "custom") {
          oss << " — preset: `" << preset << "`";
        }
        oss << " | Allow: " << format_mask_list(r.allow_mask);
        if (r.deny_mask != 0) {
          oss << " | Deny: " << format_mask_list(r.deny_mask);
        }
        oss << "\n";
      }
    }
    oss << "\n*Server Owners / `Administrator` / `Manage Server` always retain full access. "
           "Run `/ranks list role:@Role` to inspect all 7 ON/OFF flags for a specific role.*";
    event.reply(dpp::message(oss.str()).set_flags(dpp::m_ephemeral));
    return;
  }

  const auto role_opt = get_sub_opt_snowflake(sub_opts, "role");
  if (!role_opt.has_value()) {
    event.reply(dpp::message("Specify a target `role`.").set_flags(dpp::m_ephemeral));
    return;
  }
  const uint64_t role_id = *role_opt;
  const std::string role_disp = format_role_display(guild_id, role_id);

  if (sub == "set-preset") {
    const auto preset_opt = get_sub_opt_string(sub_opts, "preset");
    if (!preset_opt.has_value()) {
      event.reply(dpp::message("Specify a `preset` name.").set_flags(dpp::m_ephemeral));
      return;
    }
    const auto masks = role_preset_masks(*preset_opt);
    if (!masks.has_value()) {
      event.reply(dpp::message("Unknown preset `" + *preset_opt +
                               "`. Choose `maintainer`, `triage`, `creator`, or `restricted`.")
                      .set_flags(dpp::m_ephemeral));
      return;
    }
    RolePermissionRule rule;
    rule.guild_id = guild_id;
    rule.role_id = role_id;
    rule.repo_full_name = repo_scope;
    rule.allow_mask = masks->first;
    rule.deny_mask = masks->second;
    rule.updated_at = current_epoch_seconds();
    db_.upsert_role_permission(rule);
    Logger::info("[ranks] Applied preset '" + to_lower_ascii(*preset_opt) + "' to role " +
                 std::to_string(role_id) + " (" + scope_label +
                 ", guild=" + std::to_string(guild_id) + ")");

    std::ostringstream oss;
    oss << "Applied preset `" << to_lower_ascii(*preset_opt) << "` to " << role_disp << " ("
        << scope_label << ").\n• Allowed: " << format_mask_list(rule.allow_mask)
        << "\n• Denied: " << format_mask_list(rule.deny_mask);
    event.reply(dpp::message(oss.str()).set_flags(dpp::m_ephemeral));
    return;
  }

  if (sub == "toggle") {
    const auto perm_opt = get_sub_opt_string(sub_opts, "permission");
    const auto allowed_opt = get_sub_opt_bool(sub_opts, "allowed");
    if (!perm_opt.has_value() || !allowed_opt.has_value()) {
      event.reply(
          dpp::message("Specify both `permission` and `allowed`.").set_flags(dpp::m_ephemeral));
      return;
    }
    const auto perm = bot_perm_from_string(*perm_opt);
    if (!perm.has_value()) {
      event.reply(
          dpp::message("Unknown permission `" + *perm_opt + "`.").set_flags(dpp::m_ephemeral));
      return;
    }
    const std::string lower_repo = to_lower_ascii(repo_scope);
    RolePermissionRule rule;
    rule.guild_id = guild_id;
    rule.role_id = role_id;
    rule.repo_full_name = repo_scope;
    for (const auto& existing : rules) {
      if (existing.role_id == role_id && to_lower_ascii(existing.repo_full_name) == lower_repo) {
        rule = existing;
        rule.repo_full_name = repo_scope;
        break;
      }
    }
    const uint32_t bit = perm_bit(*perm);
    if (*allowed_opt) {
      rule.allow_mask |= bit;
      rule.deny_mask &= ~bit;
    } else {
      rule.deny_mask |= bit;
      rule.allow_mask &= ~bit;
    }
    rule.updated_at = current_epoch_seconds();
    db_.upsert_role_permission(rule);
    Logger::info("[ranks] Toggled '" + bot_perm_to_string(*perm) +
                 "'=" + (*allowed_opt ? "ON" : "OFF") + " on role " + std::to_string(role_id) +
                 " (" + scope_label + ", guild=" + std::to_string(guild_id) + ")");

    event.reply(dpp::message("Set `" + bot_perm_to_string(*perm) + "` to **" +
                             (*allowed_opt ? "ON (allowed)" : "OFF (denied)") + "** for " +
                             role_disp + " (" + scope_label + ").")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  if (sub == "clear") {
    const std::string lower_repo = to_lower_ascii(repo_scope);
    std::string stored_repo = repo_scope;
    bool existed = false;
    for (const auto& existing : rules) {
      if (existing.role_id == role_id && to_lower_ascii(existing.repo_full_name) == lower_repo) {
        stored_repo = existing.repo_full_name;
        existed = true;
        break;
      }
    }
    db_.delete_role_permission(guild_id, role_id, stored_repo);
    if (existed) {
      Logger::info("[ranks] Cleared rule for role " + std::to_string(role_id) + " (" + scope_label +
                   ", guild=" + std::to_string(guild_id) + ")");
      event.reply(dpp::message("Cleared configured permission rule for " + role_disp + " (" +
                               scope_label + ").")
                      .set_flags(dpp::m_ephemeral));
    } else {
      event.reply(dpp::message("No configured permission rule existed for " + role_disp + " (" +
                               scope_label + ").")
                      .set_flags(dpp::m_ephemeral));
    }
    return;
  }

  event.reply(
      dpp::message("Unknown `/ranks` subcommand `" + sub + "`.").set_flags(dpp::m_ephemeral));
}

void SyncCoordinator::handle_help_command(const dpp::slashcommand_t& event) {
  const auto cmd_filter = get_opt_string(event, "command");
  const bool both_auth = auth_provider_.supports_mode(AuthMode::GitHubApp) &&
                         auth_provider_.supports_mode(AuthMode::Pat);
  std::string msg;

  if (!cmd_filter.has_value()) {
    msg =
        std::string(
            "**GitHub ↔ Discord Sync Bot Help**\n\n"
            "**Configuration & Sync Commands** *(governed by `/ranks`, Server Admin by default)*\n"
            "• `/bind repo:<owner/repo> [issues_channel] [prs_channel]") +
        (both_auth ? " [auth]" : "") +
        "` — Link a repo to Forum "
        "channel(s) for Issues, PRs, or both.\n"
        "• `/unbind [repo] [channel] [target] [cleanup]` — Remove Issue, PR, or all routes (`keep` "
        "pauses sync, `archive` archives/locks threads, `delete` deletes Discord threads).\n"
        "• `/import [repo] [state] [limit]` — Backfill existing Issues/PRs.\n"
        "• `/status [repo]` — View bound repos, routes, and this server's outbox queue health.\n"
        "• `/outbox <list|retry|clear>` — Inspect, retry, or clear halted outbox jobs for this "
        "server.\n"
        "• `/ranks <list|set-preset|toggle|clear>` — Assign rank presets or per-flag permissions "
        "to Discord roles, server-wide or per-repo *(Manage Server required)*.\n\n"
        "**Issue & Thread Commands**\n"
        "• `/link [action]` — Connect your GitHub account so messages post under your real profile "
        "(or falls back to Discord name & avatar).\n"
        "• `/create title [body] [status] [repo]` — Open a new GitHub Issue and synced Forum "
        "thread.\n"
        "• `/mark status [target] [duplicate_of] [repo]` — Set `todo` / `in progress` / `in "
        "review` / `duplicate` (creator with `triage_own`, `triage_any`, or Admin).\n"
        "• `/close [reason]` — Close the linked Issue/PR and archive the thread (creator with "
        "`triage_own`, `triage_any`, or Admin).\n"
        "• `/reopen` — Reopen the linked Issue/PR and unarchive the thread (creator with "
        "`triage_own`, `triage_any`, or Admin).\n"
        "• `/help [command]` — Show this guide.\n\n"
        "**How Sync Works**\n"
        "• New GitHub Issues/PRs create Forum threads; replies sync both ways (with GitHub author "
        "name & avatar via channel webhook when `Manage Webhooks` is granted).\n"
        "• Creating a post in an Issues-enabled Forum creates a GitHub Issue; edits, deletions, "
        "closures, duplicates, and Forum tags ↔ GitHub labels stay mirrored.";
  } else if (*cmd_filter == "bind") {
    msg = std::string(
              "**/bind** `repo:<owner/repo>` `[issues_channel:#forum]` `[prs_channel:#forum]`") +
          (both_auth ? " `[auth:app|pat]`" : "") +
          "\nLinks a repository to separate Forum channels (one for Issues, one for PRs) or the "
          "same "
          "Forum channel for both. In GitHub App mode, you'll get a private OAuth link to verify "
          "write access. Requires `manage_bindings` (or Server Admin).";
  } else if (*cmd_filter == "unbind") {
    msg =
        "**/unbind** `[repo:<owner/repo>]` `[channel:#forum]` `[target:all|issues|prs]` "
        "`[cleanup:keep|archive|delete]`\n"
        "Removes routing for a repository and/or Forum channel (refuses if ambiguous). "
        "`keep` pauses sync and preserves threads, `archive` locks/archives them, and "
        "`delete` removes the Discord threads and local sync mappings. Requires `manage_bindings`.";
  } else if (*cmd_filter == "link") {
    msg =
        "**/link** `[action:connect|status|unlink]`\nLinks your Discord user to your GitHub "
        "account via OAuth so your synced issues and comments post as your real GitHub user "
        "(unlinked users post with their Discord avatar & name).";
  } else if (*cmd_filter == "create") {
    msg =
        "**/create** `title:<text>` `[body:<text>]` `[status:todo|in progress|in review]` "
        "`[repo:<owner/repo>]`\n"
        "Creates a new GitHub Issue and opens its synced Discord Forum thread. Requires "
        "`create_issues`.";
  } else if (*cmd_filter == "mark") {
    msg =
        "**/mark** `status:<todo|in progress|in review|duplicate>` `[target:#num or #thread]` "
        "`[duplicate_of:#num or #thread]` `[repo]`\n"
        "Updates workflow labels/Forum tags on both sides (requires creator with `triage_own`, "
        "role with `triage_any`, or Server Admin). Marking `duplicate` closes the issue & archives "
        "the thread.";
  } else if (*cmd_filter == "close") {
    msg =
        "**/close** `[reason:completed|not_planned|duplicate]`\nCloses the linked Issue/PR on "
        "GitHub and "
        "archives/locks the Discord thread (requires creator with `triage_own`, `triage_any`, or "
        "Server Admin).";
  } else if (*cmd_filter == "reopen") {
    msg =
        "**/reopen**\nReopens the linked Issue/PR on GitHub and unarchives/unlocks this thread "
        "(requires creator with `triage_own`, `triage_any`, or Server Admin).";
  } else if (*cmd_filter == "status") {
    msg =
        "**/status** `[repo:<owner/repo>]`\nDisplays bound repositories, active Forum routes, and "
        "outbox queue health for this server (or a single bound repo). Requires `view_status`.";
  } else if (*cmd_filter == "outbox") {
    msg =
        "**/outbox** `<list|retry|clear>`\n"
        "• `/outbox list [repo]` — List halted outbox jobs for this server *(requires "
        "`view_status`)*.\n"
        "• `/outbox retry [job_id] [all:true] [repo]` — Re-queue halted job(s) for immediate "
        "retry *(requires `manage_bindings`)*.\n"
        "• `/outbox clear [job_id] [all:true] [repo]` — Delete halted job(s) and unblock pending "
        "updates *(requires `manage_bindings`)*.";
  } else if (*cmd_filter == "import") {
    msg =
        "**/import** `[repo:<owner/repo>]` `[state:open|closed|all]` `[limit:1-100]`\nQueues "
        "existing GitHub Issues/PRs into the outbox worker. Requires `import`.";
  } else if (*cmd_filter == "ranks") {
    msg =
        "**/ranks** `<list|set-preset|toggle|clear>` *(Server Admin / `Manage Server` required)*\n"
        "• `/ranks list [role] [repo]` — List configured role rules, or inspect all 7 ON/OFF flags "
        "for one role.\n"
        "• `/ranks set-preset role:<@Role> preset:<maintainer|triage|creator|restricted> [repo]` — "
        "Apply a rank preset.\n"
        "• `/ranks toggle role:<@Role> permission:<flag> allowed:<true|false> [repo]` — Allow/deny "
        "one flag.\n"
        "• `/ranks clear role:<@Role> [repo]` — Remove the rule for that role.";
  }

  event.reply(dpp::message(msg).set_flags(dpp::m_ephemeral));
}

void SyncCoordinator::on_discord_thread_create(const DiscordThreadEvent& event) {
  const auto routes = db_.find_routes_by_forum(event.forum_channel_id);
  if (routes.empty()) {
    return;
  }

  if (db_.find_thread_by_id(event.thread_id).has_value()) {
    return;
  }

  std::vector<std::string> issue_repos;
  std::vector<std::string> pr_repos;
  auto push_unique_repo = [](std::vector<std::string>& out, const std::string& repo) {
    if (!repo.empty() && std::find(out.begin(), out.end(), repo) == out.end()) {
      out.push_back(repo);
    }
  };

  for (const auto& r : routes) {
    if (!r.enabled) continue;
    if (r.entity_type == EntityType::Issue) {
      push_unique_repo(issue_repos, r.repo_full_name);
    } else if (r.entity_type == EntityType::PullRequest) {
      push_unique_repo(pr_repos, r.repo_full_name);
    }
  }

  auto enqueue_reject_and_archive = [&](const std::string& msg) {
    Logger::info("[discord] Rejecting manual forum post in channel " +
                 std::to_string(event.forum_channel_id) +
                 " (thread=" + std::to_string(event.thread_id) + "): " + msg);
    json notice = {
        {"thread_id", event.thread_id},
        {"forum_channel_id", event.forum_channel_id},
        {"components_v2", serialize_component_blocks(text_to_component_blocks(msg))},
    };
    outbox_worker_.enqueue(discord_to_discord_key(event.thread_id), TargetPlatform::Discord,
                           OutboxAction::PostDiscordMessage, notice.dump());
    json archive = {
        {"thread_id", event.thread_id},
        {"guild_id", event.guild_id},
        {"archived", true},
        {"locked", true},
    };
    outbox_worker_.enqueue(discord_to_discord_key(event.thread_id), TargetPlatform::Discord,
                           OutboxAction::UpdateDiscordThread, archive.dump());
  };

  if (issue_repos.empty() && !pr_repos.empty()) {
    std::ostringstream repos_list;
    for (std::size_t i = 0; i < pr_repos.size(); ++i) {
      if (i > 0) repos_list << ", ";
      repos_list << "`" << pr_repos[i] << "`";
    }
    enqueue_reject_and_archive("Pull Requests must be opened directly on GitHub (" +
                               repos_list.str() + "). Archiving this thread.");
    return;
  }

  if (issue_repos.empty()) {
    return;
  }

  std::string target_repo;
  std::string issue_title = event.name;

  if (issue_repos.size() == 1) {
    target_repo = issue_repos.front();
    const auto match = resolve_manual_post_repo_target(event.name, issue_repos);
    if (match.status == ManualPostRepoMatch::Status::Matched && !match.clean_title.empty()) {
      issue_title = match.clean_title;
    }
  } else {
    const auto match = resolve_manual_post_repo_target(event.name, issue_repos);
    if (match.status == ManualPostRepoMatch::Status::Matched) {
      target_repo = match.repo_full_name;
      issue_title = match.clean_title;
      if (trim_ascii(issue_title).empty()) {
        enqueue_reject_and_archive("Please provide an issue title after `[" + match.matched_token +
                                   "]`, or use `/create`. Archiving this thread.");
        return;
      }
    } else if (match.status == ManualPostRepoMatch::Status::AmbiguousPrefix) {
      std::ostringstream msg;
      msg << "Prefix `[" << match.matched_token << "]` matches multiple bound repositories (";
      for (std::size_t i = 0; i < match.matching_repos.size(); ++i) {
        if (i > 0) msg << ", ";
        msg << "`" << match.matching_repos[i] << "`";
      }
      msg << "). Use full `[owner/repo]` at the start of the post title, or use `/create`. "
             "Archiving this thread.";
      enqueue_reject_and_archive(msg.str());
      return;
    } else {
      std::ostringstream msg;
      msg << "Multiple repositories are bound to this Forum channel (";
      for (std::size_t i = 0; i < issue_repos.size(); ++i) {
        if (i > 0) msg << ", ";
        msg << "`" << issue_repos[i] << "`";
      }
      msg << "). Prefix your post title with `[repo]` or `[owner/repo]` (e.g. `["
          << issue_repos.front() << "] Fix issue`), or use `/create`. Archiving this thread.";
      enqueue_reject_and_archive(msg.str());
      return;
    }
  }

  if (event.owner_id != 0 && !member_has_bot_perm_message(event.guild_id, event.owner_id, false, {},
                                                          BotPerm::CreateIssues, target_repo)) {
    Logger::info("[perms] Rejected manual Forum post by user " + std::to_string(event.owner_id) +
                 " for " + target_repo + " (missing create_issues)");
    enqueue_reject_and_archive(
        "You don't have the `create_issues` permission to open issues for `" + target_repo +
        "` from Discord. Archiving this thread.");
    return;
  }

  std::lock_guard<std::mutex> lock(pending_mtx_);
  pending_thread_creates_[event.thread_id] =
      PendingThreadCreate{event.guild_id, event.forum_channel_id, event.owner_id, target_repo,
                          issue_title,    event.applied_tags};
  creating_threads_.insert(event.thread_id);
  Logger::debug("[discord] Registered pending manual thread create (thread=" +
                std::to_string(event.thread_id) + ", repo=" + target_repo + ")");
}

void SyncCoordinator::on_discord_thread_delete(const DiscordThreadDeleteEvent& event) {
  if (auto existing = db_.find_thread_by_id(event.thread_id)) {
    Logger::info("[discord] Synced thread deleted on Discord (thread=" +
                 std::to_string(event.thread_id) + ", repo=" + existing->repo_full_name + "#" +
                 std::to_string(existing->number) + "); cleaning local mapping");
    db_.delete_thread(event.thread_id);
  }
}

DiscordToGitHubContext SyncCoordinator::build_discord_md_context(
    const DiscordMessageEvent& event) const {
  DiscordToGitHubContext md_ctx;
  md_ctx.resolve_username = [this](uint64_t id) { return discord_adapter_.resolve_username(id); };
  md_ctx.resolve_channel_name = [this](uint64_t id) {
    return discord_adapter_.resolve_channel_name(id);
  };
  md_ctx.resolve_role_name = [this](uint64_t id) { return discord_adapter_.resolve_role_name(id); };
  md_ctx.attachments = event.attachments;
  return md_ctx;
}

std::string SyncCoordinator::translate_discord_message_with_reply(
    const DiscordMessageEvent& event) {
  std::string translated =
      MarkdownTranslator::discord_to_github(event.content, build_discord_md_context(event));
  if (translated.empty()) {
    return "";
  }

  if (event.reply_to_message_id.has_value()) {
    const uint64_t ref_channel_id = event.reply_to_channel_id.value_or(event.channel_id);
    if (auto ref_msg = discord_adapter_.get_message(ref_channel_id, *event.reply_to_message_id)) {
      std::string ref_author = ref_msg->author_username;
      std::string ref_raw = ref_msg->content;
      if (ref_msg->is_bot && !ref_msg->webhook_id.has_value()) {
        constexpr std::string_view kMarker = "** on GitHub:\n";
        if (ref_raw.rfind("**", 0) == 0) {
          const auto marker_pos = ref_raw.find(kMarker, 2);
          if (marker_pos != std::string::npos && marker_pos < 80) {
            ref_author = ref_raw.substr(2, marker_pos - 2);
            ref_raw.erase(0, marker_pos + kMarker.size());
          }
        }
      }
      const std::string ref_translated =
          MarkdownTranslator::discord_to_github(ref_raw, build_discord_md_context(*ref_msg));
      const std::string quote = MarkdownTranslator::format_reply_quote(ref_author, ref_translated);
      if (!quote.empty()) {
        translated = quote + "\n\n" + translated;
      }
    }
  }

  return translated;
}

void SyncCoordinator::on_discord_message_create(const DiscordMessageEvent& event) {
  if (event.is_bot || event.webhook_id.has_value()) {
    return;
  }

  if (event.message_id == event.channel_id) {
    std::optional<PendingThreadCreate> pending;
    {
      std::lock_guard<std::mutex> lock(pending_mtx_);
      auto it = pending_thread_creates_.find(event.channel_id);
      if (it != pending_thread_creates_.end()) {
        pending = std::move(it->second);
        pending_thread_creates_.erase(it);
      }
    }
    if (!pending.has_value()) {
      return;
    }

    const std::string translated =
        MarkdownTranslator::discord_to_github(event.content, build_discord_md_context(event));
    const std::string fallback_body = format_discord_fallback_body(
        translated, event.author_username, event.author_avatar_url, true);
    const auto forum_tags = discord_adapter_.get_forum_tags(pending->forum_channel_id);
    const auto labels = tag_mapper_.discord_tags_to_github_labels(
        pending->forum_channel_id, pending->applied_tags, forum_tags);

    const uint64_t creator_id =
        pending->creator_discord_id != 0 ? pending->creator_discord_id : event.author_id;

    json payload = {
        {"guild_id", pending->guild_id},
        {"forum_channel_id", pending->forum_channel_id},
        {"thread_id", event.channel_id},
        {"starter_message_id", event.message_id},
        {"creator_discord_id", creator_id},
        {"author_discord_id", event.author_id},
        {"author_username", event.author_username},
        {"author_avatar_url", event.author_avatar_url},
        {"repo", pending->repo_full_name},
        {"title", pending->title},
        {"translated_body", translated},
        {"body", fallback_body},
        {"labels", labels},
        {"applied_tags_json", TagSyncMapper::serialize_tags_json(pending->applied_tags)},
        {"content_hash", MarkdownTranslator::content_hash(fallback_body)},
    };
    outbox_worker_.enqueue(discord_to_github_key(event.channel_id), TargetPlatform::GitHub,
                           OutboxAction::CreateIssue, payload.dump());
    Logger::info("[sync] Queued Discord -> GitHub issue creation for " + pending->repo_full_name +
                 " from thread " + std::to_string(event.channel_id));
    return;
  }

  auto thread_opt = db_.find_thread_by_id(event.channel_id);
  if (thread_opt.has_value() && !is_thread_route_active(*thread_opt)) {
    return;
  }
  bool is_creating = false;
  std::string pending_repo;
  if (!thread_opt.has_value()) {
    std::lock_guard<std::mutex> lock(pending_mtx_);
    is_creating = creating_threads_.count(event.channel_id) > 0;
    if (auto it = pending_thread_creates_.find(event.channel_id);
        it != pending_thread_creates_.end()) {
      pending_repo = it->second.repo_full_name;
    }
  }
  if (!thread_opt.has_value() && !is_creating) {
    return;
  }

  const uint64_t msg_guild_id =
      event.guild_id != 0 ? event.guild_id : (thread_opt ? thread_opt->guild_id : 0);
  const std::string& target_repo =
      thread_opt.has_value() ? thread_opt->repo_full_name : pending_repo;
  if (!member_has_bot_perm_message(msg_guild_id, event.author_id, event.author_has_roles,
                                   event.author_roles, BotPerm::SyncComments, target_repo)) {
    Logger::debug("[perms] Skipped Discord -> GitHub comment sync for user " +
                  std::to_string(event.author_id) + " on " + target_repo +
                  " (sync_comments denied)");
    return;
  }

  const std::string translated = translate_discord_message_with_reply(event);
  if (translated.empty()) {
    return;
  }
  const std::string fallback_comment = format_discord_fallback_body(
      translated, event.author_username, event.author_avatar_url, false);

  if (thread_opt.has_value()) {
    if (thread_opt->state == IssueState::Closed) {
      clear_unarchive_sync_suppression(event.channel_id);
      thread_opt->state = IssueState::Open;
      const auto cur_tags = TagSyncMapper::parse_tags_json(thread_opt->applied_tags_json);
      const auto next_tags =
          compute_lifecycle_tags(thread_opt->forum_channel_id, cur_tags, false, std::nullopt);
      std::optional<std::vector<uint64_t>> tags_to_apply;
      if (!TagSyncMapper::tag_sets_equal(next_tags, cur_tags)) {
        thread_opt->applied_tags_json = TagSyncMapper::serialize_tags_json(next_tags);
        tags_to_apply = next_tags;
      }
      db_.update(*thread_opt);

      json reopen_gh = {
          {"guild_id", thread_opt->guild_id},
          {"repo", thread_opt->repo_full_name},
          {"number", thread_opt->number},
          {"state", issue_state_to_string(IssueState::Open)},
      };
      outbox_worker_.enqueue(discord_to_github_key(event.channel_id), TargetPlatform::GitHub,
                             OutboxAction::SetIssueState, reopen_gh.dump());

      json unlock_dc = {
          {"thread_id", thread_opt->thread_id},
          {"guild_id", thread_opt->guild_id},
          {"archived", false},
          {"locked", false},
      };
      if (tags_to_apply.has_value()) {
        unlock_dc["applied_tags"] = *tags_to_apply;
      }
      outbox_worker_.enqueue(discord_to_discord_key(event.channel_id), TargetPlatform::Discord,
                             OutboxAction::UpdateDiscordThread, unlock_dc.dump());
      Logger::info(
          "[sync] Reopening closed issue & unlocking thread before syncing Discord "
          "message (thread=" +
          std::to_string(event.channel_id) + ", repo=" + thread_opt->repo_full_name + "#" +
          std::to_string(thread_opt->number) + ")");
    }

    SyncedMessage rec;
    rec.discord_message_id = event.message_id;
    rec.thread_id = event.channel_id;
    rec.is_starter = false;
    rec.content_hash = MarkdownTranslator::content_hash(fallback_comment);
    rec.author_discord_id = event.author_id;
    rec.posted_via_user_oauth = false;
    rec.author_username = event.author_username;
    rec.author_avatar_url = event.author_avatar_url;
    db_.insert(rec);
    db_.update_thread_last_message(event.channel_id, event.message_id);
  }

  json payload = {
      {"thread_id", event.channel_id},
      {"discord_message_id", event.message_id},
      {"author_discord_id", event.author_id},
      {"author_username", event.author_username},
      {"author_avatar_url", event.author_avatar_url},
      {"translated_body", translated},
      {"body", fallback_comment},
      {"content_hash", MarkdownTranslator::content_hash(fallback_comment)},
  };
  outbox_worker_.enqueue(discord_to_github_key(event.channel_id), TargetPlatform::GitHub,
                         OutboxAction::CreateComment, payload.dump());
  Logger::debug("[sync] Queued Discord -> GitHub comment (msg=" + std::to_string(event.message_id) +
                ", thread=" + std::to_string(event.channel_id) + ", repo=" + target_repo + ")");
}

void SyncCoordinator::on_discord_message_update(const DiscordMessageEvent& event) {
  if (event.is_bot || event.webhook_id.has_value()) {
    return;
  }
  auto msg_opt = db_.find_message_by_discord_id(event.message_id);
  if (!msg_opt.has_value()) {
    return;
  }
  auto thread_opt = db_.find_thread_by_id(msg_opt->thread_id);
  if (!thread_opt.has_value() || !is_thread_route_active(*thread_opt)) {
    return;
  }
  Logger::debug("[sync] Queuing Discord message edit (msg=" + std::to_string(event.message_id) +
                ", thread=" + std::to_string(thread_opt->thread_id) + ")");

  const std::string translated =
      msg_opt->is_starter
          ? MarkdownTranslator::discord_to_github(event.content, build_discord_md_context(event))
          : translate_discord_message_with_reply(event);
  const std::string avatar =
      !event.author_avatar_url.empty() ? event.author_avatar_url : msg_opt->author_avatar_url;
  const std::string uname =
      !event.author_username.empty() ? event.author_username : msg_opt->author_username;

  std::string gh_text;
  if (msg_opt->posted_via_user_oauth) {
    gh_text = msg_opt->is_starter && translated.empty() ? "*No description provided.*" : translated;
  } else {
    gh_text = format_discord_fallback_body(translated, uname, avatar, msg_opt->is_starter);
  }
  const std::string new_hash = MarkdownTranslator::content_hash(gh_text);
  if (new_hash == msg_opt->content_hash) {
    return;
  }

  msg_opt->content_hash = new_hash;
  if (!avatar.empty()) msg_opt->author_avatar_url = avatar;
  if (!uname.empty()) msg_opt->author_username = uname;
  db_.update(*msg_opt);

  const uint64_t actor_id =
      msg_opt->author_discord_id != 0 ? msg_opt->author_discord_id : event.author_id;

  if (msg_opt->is_starter) {
    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"number", thread_opt->number},
        {"body", gh_text},
    };
    if (msg_opt->posted_via_user_oauth && actor_id != 0) {
      payload["actor_discord_id"] = actor_id;
    }
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::EditIssueOrStarter, payload.dump());
    Logger::debug("[sync] Queued Discord -> GitHub starter body edit for " +
                  thread_opt->repo_full_name + "#" + std::to_string(thread_opt->number));
  } else if (msg_opt->github_comment_id.has_value()) {
    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"comment_id", *msg_opt->github_comment_id},
        {"body", gh_text},
    };
    if (msg_opt->posted_via_user_oauth && actor_id != 0) {
      payload["actor_discord_id"] = actor_id;
    }
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::EditComment, payload.dump());
    Logger::debug("[sync] Queued Discord -> GitHub comment edit (comment=" +
                  std::to_string(*msg_opt->github_comment_id) +
                  ", repo=" + thread_opt->repo_full_name + ")");
  }
}

void SyncCoordinator::on_discord_message_delete(const DiscordMessageDeleteEvent& event) {
  auto msg_opt = db_.find_message_by_discord_id(event.message_id);
  if (!msg_opt.has_value() || msg_opt->is_starter) {
    return;
  }
  auto thread_opt = db_.find_thread_by_id(msg_opt->thread_id);
  if (!thread_opt.has_value() || !is_thread_route_active(*thread_opt)) {
    return;
  }
  db_.delete_message(event.message_id);

  if (msg_opt->github_comment_id.has_value()) {
    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"comment_id", *msg_opt->github_comment_id},
    };
    if (msg_opt->posted_via_user_oauth && msg_opt->author_discord_id != 0) {
      payload["actor_discord_id"] = msg_opt->author_discord_id;
    }
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::DeleteComment, payload.dump());
    Logger::debug("[sync] Queued GitHub comment deletion (comment=" +
                  std::to_string(*msg_opt->github_comment_id) +
                  ", repo=" + thread_opt->repo_full_name + ")");
  }
}

void SyncCoordinator::on_discord_thread_update(const DiscordThreadEvent& event) {
  auto thread_opt = db_.find_thread_by_id(event.thread_id);
  if (!thread_opt.has_value() || !is_thread_route_active(*thread_opt)) {
    return;
  }

  bool dirty = false;
  bool unlock_thread_on_reopen = false;
  std::optional<std::vector<uint64_t>> lifecycle_tags_to_apply;
  IssueState desired_state = event.archived ? IssueState::Closed : IssueState::Open;
  if (desired_state == IssueState::Open && thread_opt->state == IssueState::Closed &&
      is_unarchive_sync_suppressed(event.thread_id)) {
    desired_state = IssueState::Closed;
  }
  if (desired_state != thread_opt->state) {
    thread_opt->state = desired_state;
    dirty = true;
    if (desired_state == IssueState::Open && event.locked) {
      unlock_thread_on_reopen = true;
    }

    const auto cur_tags = TagSyncMapper::parse_tags_json(thread_opt->applied_tags_json);
    const auto next_tags = compute_lifecycle_tags(
        thread_opt->forum_channel_id, event.applied_tags.empty() ? cur_tags : event.applied_tags,
        false,
        desired_state == IssueState::Closed ? std::optional<std::string>("closed") : std::nullopt);
    if (!TagSyncMapper::tag_sets_equal(next_tags, event.applied_tags)) {
      thread_opt->applied_tags_json = TagSyncMapper::serialize_tags_json(next_tags);
      lifecycle_tags_to_apply = next_tags;
    }

    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"number", thread_opt->number},
        {"state", issue_state_to_string(desired_state)},
    };
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::SetIssueState, payload.dump());
    Logger::info("[sync] Queued Discord -> GitHub state change (" +
                 issue_state_to_string(desired_state) + ") for " + thread_opt->repo_full_name +
                 "#" + std::to_string(thread_opt->number));
  }

  if (lifecycle_tags_to_apply.has_value() || unlock_thread_on_reopen) {
    json update_payload = {
        {"thread_id", thread_opt->thread_id},
        {"guild_id", thread_opt->guild_id},
    };
    if (lifecycle_tags_to_apply.has_value()) {
      update_payload["applied_tags"] = *lifecycle_tags_to_apply;
    }
    if (unlock_thread_on_reopen) {
      update_payload["archived"] = false;
      update_payload["locked"] = false;
    }
    outbox_worker_.enqueue(discord_to_discord_key(thread_opt->thread_id), TargetPlatform::Discord,
                           OutboxAction::UpdateDiscordThread, update_payload.dump());
  }

  if (!event.name.empty() && event.name != thread_opt->title) {
    thread_opt->title = event.name;
    dirty = true;

    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"number", thread_opt->number},
        {"title", strip_issue_prefix(event.name, thread_opt->number, thread_opt->repo_full_name)},
    };
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::EditIssueOrStarter, payload.dump());
    Logger::debug("[sync] Queued Discord -> GitHub title rename for " + thread_opt->repo_full_name +
                  "#" + std::to_string(thread_opt->number));
  }

  const auto prev_tags = TagSyncMapper::parse_tags_json(thread_opt->applied_tags_json);
  if (!lifecycle_tags_to_apply.has_value() &&
      !TagSyncMapper::tag_sets_equal(event.applied_tags, prev_tags)) {
    const auto forum_tags = discord_adapter_.get_forum_tags(thread_opt->forum_channel_id);
    auto filter_gh_labels = [&](const std::vector<uint64_t>& tag_ids) {
      std::vector<std::string> out;
      for (const auto& lbl : tag_mapper_.discord_tags_to_github_labels(thread_opt->forum_channel_id,
                                                                       tag_ids, forum_tags)) {
        if (!is_discord_lifecycle_tag(lbl)) {
          out.push_back(lbl);
        }
      }
      return out;
    };
    const auto prev_gh_labels = filter_gh_labels(prev_tags);
    const auto next_gh_labels = filter_gh_labels(event.applied_tags);

    thread_opt->applied_tags_json = TagSyncMapper::serialize_tags_json(event.applied_tags);
    dirty = true;

    auto sorted_prev = prev_gh_labels;
    auto sorted_next = next_gh_labels;
    std::sort(sorted_prev.begin(), sorted_prev.end());
    std::sort(sorted_next.begin(), sorted_next.end());
    if (sorted_prev != sorted_next) {
      json payload = {
          {"guild_id", thread_opt->guild_id},
          {"repo", thread_opt->repo_full_name},
          {"number", thread_opt->number},
          {"labels", next_gh_labels},
      };
      outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                             OutboxAction::SyncLabels, payload.dump());
      Logger::debug("[sync] Queued Discord -> GitHub label sync for " + thread_opt->repo_full_name +
                    "#" + std::to_string(thread_opt->number));
    }
  }

  if (dirty) {
    db_.update(*thread_opt);
  }
}

void SyncCoordinator::handle_sync_event(SyncEvent event) {
  std::visit(
      [this](const auto& ev) {
        using T = std::decay_t<decltype(ev)>;
        if constexpr (!std::is_same_v<T, InstallationEvent>) {
          if (!ev.repo_full_name.empty()) {
            db_.upsert_repo_sync_checkpoint(ev.repo_full_name, current_epoch_seconds());
          }
        }
        if constexpr (std::is_same_v<T, IssueOpenedEvent>) {
          handle_issue_opened(ev);
        } else if constexpr (std::is_same_v<T, IssueEditedEvent>) {
          handle_issue_edited(ev);
        } else if constexpr (std::is_same_v<T, IssueStateChangedEvent>) {
          handle_issue_state_changed(ev);
        } else if constexpr (std::is_same_v<T, IssueLabelsChangedEvent>) {
          handle_issue_labels_changed(ev);
        } else if constexpr (std::is_same_v<T, IssueDeletedEvent>) {
          handle_issue_deleted(ev);
        } else if constexpr (std::is_same_v<T, PullRequestSynchronizedEvent>) {
          handle_pull_request_synchronized(ev);
        } else if constexpr (std::is_same_v<T, CommentCreatedEvent>) {
          handle_comment_created(ev);
        } else if constexpr (std::is_same_v<T, CommentEditedEvent>) {
          handle_comment_edited(ev);
        } else if constexpr (std::is_same_v<T, CommentDeletedEvent>) {
          handle_comment_deleted(ev);
        } else if constexpr (std::is_same_v<T, InstallationEvent>) {
          handle_installation(ev);
        }
      },
      event);
}

std::string SyncCoordinator::format_thread_title_parts(const std::string& repo_full_name,
                                                       EntityType type, int number,
                                                       const std::string& raw_title,
                                                       bool shared_forum, bool multi_repo_forum) {
  std::string prefix;
  if (multi_repo_forum && !repo_full_name.empty()) {
    prefix += "[" + repo_full_name + "] ";
  }
  if (shared_forum) {
    prefix +=
        (type == EntityType::PullRequest ? "[PR #" : "[Issue #") + std::to_string(number) + "] ";
  } else {
    prefix += "[#" + std::to_string(number) + "] ";
  }
  return utf8_truncate_with_ellipsis(prefix + raw_title, 100);
}

std::string SyncCoordinator::strip_thread_title_prefixes(const std::string& thread_title,
                                                         int number,
                                                         const std::string& repo_full_name) {
  std::string_view sv(thread_title);
  const std::string num_str = std::to_string(number);
  const std::string p1 = "[#" + num_str + "] ";
  const std::string p2 = "[Issue #" + num_str + "] ";
  const std::string p3 = "[PR #" + num_str + "] ";

  auto has_issue_prefix = [&](std::string_view s) {
    return s.rfind(p1, 0) == 0 || s.rfind(p2, 0) == 0 || s.rfind(p3, 0) == 0;
  };

  if (!repo_full_name.empty()) {
    const std::string repo_prefix = "[" + repo_full_name + "] ";
    if (sv.rfind(repo_prefix, 0) == 0) {
      sv.remove_prefix(repo_prefix.size());
    }
  }
  if (!sv.empty() && sv.front() == '[') {
    const auto close_pos = sv.find("] ");
    if (close_pos != std::string_view::npos) {
      const std::string_view inner = sv.substr(1, close_pos - 1);
      const std::string_view rest = sv.substr(close_pos + 2);
      if (inner.find('[') == std::string_view::npos && inner.find('/') != std::string_view::npos &&
          has_issue_prefix(rest)) {
        sv = rest;
      }
    }
  }

  if (sv.rfind(p1, 0) == 0) {
    sv.remove_prefix(p1.size());
  } else if (sv.rfind(p2, 0) == 0) {
    sv.remove_prefix(p2.size());
  } else if (sv.rfind(p3, 0) == 0) {
    sv.remove_prefix(p3.size());
  }
  return std::string(sv);
}

SyncCoordinator::ManualPostRepoMatch SyncCoordinator::resolve_manual_post_repo_target(
    const std::string& raw_title, const std::vector<std::string>& candidate_repos) {
  ManualPostRepoMatch res;
  const std::string trimmed = trim_ascii(raw_title);
  if (trimmed.empty() || trimmed.front() != '[') {
    res.clean_title = trimmed;
    return res;
  }

  const auto close_pos = trimmed.find(']');
  if (close_pos == std::string::npos || close_pos <= 1) {
    res.clean_title = trimmed;
    return res;
  }

  const std::string token = trim_ascii(trimmed.substr(1, close_pos - 1));
  if (token.empty()) {
    res.clean_title = trimmed;
    return res;
  }
  const std::string token_lower = to_lower_ascii(token);
  const std::string clean_rest = trim_ascii(trimmed.substr(close_pos + 1));

  std::vector<std::string> full_matches;
  std::vector<std::string> short_matches;
  for (const auto& repo : candidate_repos) {
    if (to_lower_ascii(repo) == token_lower) {
      full_matches.push_back(repo);
      continue;
    }
    const auto slash = repo.find('/');
    const std::string short_name = (slash != std::string::npos) ? repo.substr(slash + 1) : repo;
    if (to_lower_ascii(short_name) == token_lower) {
      short_matches.push_back(repo);
    }
  }

  const auto& chosen = !full_matches.empty() ? full_matches : short_matches;
  if (chosen.size() == 1) {
    res.status = ManualPostRepoMatch::Status::Matched;
    res.repo_full_name = chosen.front();
    res.clean_title = clean_rest;
    res.matched_token = token;
    return res;
  }
  if (chosen.size() > 1) {
    res.status = ManualPostRepoMatch::Status::AmbiguousPrefix;
    res.matched_token = token;
    res.clean_title = clean_rest;
    res.matching_repos = chosen;
    return res;
  }

  res.status = ManualPostRepoMatch::Status::MissingPrefix;
  res.clean_title = trimmed;
  return res;
}

std::string SyncCoordinator::format_thread_title(uint64_t guild_id,
                                                 const std::string& repo_full_name, EntityType type,
                                                 int number, const std::string& raw_title) {
  bool shared_forum = false;
  bool multi_repo_forum = false;
  const auto guild_routes = db_.find_routes_by_guild(guild_id);
  std::optional<uint64_t> issue_forum;
  std::optional<uint64_t> pr_forum;
  for (const auto& r : guild_routes) {
    if (r.repo_full_name == repo_full_name && r.enabled) {
      if (r.entity_type == EntityType::Issue) issue_forum = r.forum_channel_id;
      if (r.entity_type == EntityType::PullRequest) pr_forum = r.forum_channel_id;
    }
  }
  if (issue_forum.has_value() && pr_forum.has_value() && *issue_forum == *pr_forum) {
    shared_forum = true;
  }

  const std::optional<uint64_t> target_forum =
      (type == EntityType::PullRequest) ? pr_forum : issue_forum;
  if (target_forum.has_value()) {
    std::unordered_set<std::string> forum_repos;
    for (const auto& r : guild_routes) {
      if (r.enabled && r.forum_channel_id == *target_forum) {
        forum_repos.insert(r.repo_full_name);
      }
    }
    multi_repo_forum = forum_repos.size() > 1;
  }

  return format_thread_title_parts(repo_full_name, type, number, raw_title, shared_forum,
                                   multi_repo_forum);
}

void SyncCoordinator::enqueue_github_to_discord_issue(const IssueOpenedEvent& ev,
                                                      const ChannelRoute& route) {
  const std::string formatted_title =
      format_thread_title(route.guild_id, ev.repo_full_name, ev.entity_type, ev.number, ev.title);

  const std::string header = "**" + ev.author + "** opened on GitHub" +
                             (ev.html_url.empty() ? "" : " ([View](" + ev.html_url + "))") +
                             ":\n\n";
  const std::string full_body = header + (ev.body.empty() ? "*No description provided.*" : ev.body);
  ComponentsV2PackOptions starter_opts;
  starter_opts.empty_placeholder = "*No description provided.*";
  const auto starter_chunks = MarkdownTranslator::split_github_to_discord_components(
      full_body, GitHubToDiscordContext{ev.repo_full_name}, starter_opts);

  json chunks_json = json::array();
  json hashes_json = json::array();
  for (const auto& chunk : starter_chunks) {
    chunks_json.push_back(serialize_component_blocks(chunk.blocks));
    hashes_json.push_back(MarkdownTranslator::content_hash(chunk.canonical_fingerprint_input()));
  }

  const auto forum_tags = discord_adapter_.get_forum_tags(route.forum_channel_id);
  const auto tag_ids = tag_mapper_.github_labels_to_discord_tags(
      route.forum_channel_id, ev.labels, forum_tags,
      [this](uint64_t fid, const std::string& label) {
        return discord_adapter_.create_forum_tag(fid, label);
      });

  json payload = {
      {"guild_id", route.guild_id},
      {"forum_channel_id", route.forum_channel_id},
      {"repo", ev.repo_full_name},
      {"number", ev.number},
      {"entity_type", entity_type_to_string(ev.entity_type)},
      {"title", formatted_title},
      {"components_v2_chunks", std::move(chunks_json)},
      {"content_hashes", std::move(hashes_json)},
      {"applied_tags", tag_ids},
      {"head_sha", ev.head_sha},
  };
  outbox_worker_.enqueue(github_ordering_key(ev.repo_full_name, ev.number, route.forum_channel_id),
                         TargetPlatform::Discord, OutboxAction::CreateThread, payload.dump());
}

void SyncCoordinator::enqueue_starter_body_edit(const SyncedThread& th,
                                                const std::string& repo_full_name,
                                                std::string_view raw_body,
                                                const std::string& order_key) {
  auto starter_opt = db_.find_starter_message(th.thread_id);
  if (!starter_opt.has_value() || starter_opt->author_discord_id != 0) {
    return;
  }

  const int64_t group_key = starter_group_key(th.thread_id);
  auto group_msgs = db_.find_messages_by_github_id(group_key);
  std::vector<SyncedMessage> starter_msgs;
  for (const auto& m : group_msgs) {
    if (m.thread_id == th.thread_id) {
      starter_msgs.push_back(m);
    }
  }
  if (starter_msgs.empty()) {
    starter_msgs.push_back(*starter_opt);
  }
  std::sort(starter_msgs.begin(), starter_msgs.end(),
            [](const SyncedMessage& a, const SyncedMessage& b) {
              return a.discord_message_id < b.discord_message_id;
            });

  std::vector<std::size_t> existing_anchors;
  for (std::size_t i = 0; i < starter_msgs.size(); ++i) {
    if (is_overflow_anchor_hash(starter_msgs[i].content_hash)) {
      existing_anchors.push_back(i);
    }
  }

  ComponentsV2PackOptions opts;
  opts.empty_placeholder = "*No description provided.*";
  const auto chosen = MarkdownTranslator::reconcile_components_for_edit(
      raw_body, starter_msgs.size(), GitHubToDiscordContext{repo_full_name}, opts, existing_anchors,
      0);

  const std::size_t shared = std::min(starter_msgs.size(), chosen.size());
  for (std::size_t i = 0; i < shared; ++i) {
    const bool keep_anchor = (i > 0) && is_overflow_anchor_hash(starter_msgs[i].content_hash);
    const std::string new_hash = make_chunk_content_hash(chosen[i], keep_anchor);
    if (new_hash == starter_msgs[i].content_hash) {
      continue;
    }
    starter_msgs[i].content_hash = new_hash;
    db_.update(starter_msgs[i]);
    json payload = {
        {"thread_id", th.thread_id},
        {"forum_channel_id", th.forum_channel_id},
        {"discord_message_id", starter_msgs[i].discord_message_id},
        {"components_v2", serialize_component_blocks(chosen[i].blocks)},
    };
    if (starter_msgs[i].webhook_id.has_value()) {
      payload["webhook_id"] = *starter_msgs[i].webhook_id;
    }
    outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::EditDiscordMessage,
                           payload.dump());
  }

  // Delete stale overflow starter messages (never delete chunk 0 itself).
  for (std::size_t i = std::max<std::size_t>(1, chosen.size()); i < starter_msgs.size(); ++i) {
    db_.delete_message(starter_msgs[i].discord_message_id);
    json payload = {
        {"thread_id", th.thread_id},
        {"forum_channel_id", th.forum_channel_id},
        {"discord_message_id", starter_msgs[i].discord_message_id},
    };
    if (starter_msgs[i].webhook_id.has_value()) {
      payload["webhook_id"] = *starter_msgs[i].webhook_id;
    }
    outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::DeleteDiscordMessage,
                           payload.dump());
  }

  // Post newly added starter overflow chunks (ONLY first new chunk gets native reply arrow).
  for (std::size_t i = starter_msgs.size(); i < chosen.size(); ++i) {
    const bool is_new_anchor = (i == starter_msgs.size());
    json payload = {
        {"thread_id", th.thread_id},
        {"forum_channel_id", th.forum_channel_id},
        {"components_v2", serialize_component_blocks(chosen[i].blocks)},
        {"github_comment_id", group_key},
        {"part_index", i},
        {"is_edit_overflow", is_new_anchor},
        {"is_starter_overflow", true},
        {"content_hash", make_chunk_content_hash(chosen[i], is_new_anchor)},
    };
    outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::PostDiscordMessage,
                           payload.dump());
  }
}

void SyncCoordinator::handle_issue_opened(const IssueOpenedEvent& ev) {
  if (ev.installation_id.has_value()) {
    db_.upsert_repo_installation(ev.repo_full_name, *ev.installation_id);
  }
  {
    std::unique_lock<std::mutex> lock(pending_mtx_);
    inflight_cv_.wait_for(lock, std::chrono::seconds(10), [&]() {
      auto it = inflight_repo_creates_.find(ev.repo_full_name);
      return it == inflight_repo_creates_.end() || it->second <= 0;
    });
  }
  const auto routes = db_.find_active_routes(ev.repo_full_name, ev.entity_type);
  if (routes.empty()) {
    Logger::debug("[github] Ignored opened " + entity_type_to_string(ev.entity_type) + " " +
                  ev.repo_full_name + "#" + std::to_string(ev.number) +
                  " (no active routes bound)");
    return;
  }
  int queued = 0;
  for (const auto& route : routes) {
    if (db_.find_thread_by_issue(ev.repo_full_name, ev.number, route.forum_channel_id)
            .has_value()) {
      continue;
    }
    enqueue_github_to_discord_issue(ev, route);
    ++queued;
  }
  Logger::info("[github] Opened " + entity_type_to_string(ev.entity_type) + " " +
               ev.repo_full_name + "#" + std::to_string(ev.number) + " -> queued " +
               std::to_string(queued) + " Discord thread(s)");
}

void SyncCoordinator::handle_issue_edited(const IssueEditedEvent& ev) {
  const auto threads = db_.find_threads_by_issue(ev.repo_full_name, ev.number);
  for (auto th : threads) {
    if (!is_thread_route_active(th)) {
      continue;
    }
    const std::string formatted_title =
        format_thread_title(th.guild_id, ev.repo_full_name, ev.entity_type, ev.number, ev.title);
    if (formatted_title != th.title) {
      th.title = formatted_title;
      db_.update(th);
      json payload = {
          {"thread_id", th.thread_id},
          {"guild_id", th.guild_id},
          {"name", formatted_title},
      };
      outbox_worker_.enqueue(github_ordering_key(ev.repo_full_name, ev.number, th.forum_channel_id),
                             TargetPlatform::Discord, OutboxAction::UpdateDiscordThread,
                             payload.dump());
    }

    enqueue_starter_body_edit(
        th, ev.repo_full_name, ev.body,
        github_ordering_key(ev.repo_full_name, ev.number, th.forum_channel_id));
  }
}

std::vector<uint64_t> SyncCoordinator::compute_lifecycle_tags(
    uint64_t forum_channel_id, const std::vector<uint64_t>& existing_tag_ids, bool strip_workflow,
    const std::optional<std::string>& add_lifecycle_tag,
    const std::vector<std::string>& extra_labels) {
  const auto forum_tags = discord_adapter_.get_forum_tags(forum_channel_id);
  const auto existing_labels =
      tag_mapper_.discord_tags_to_github_labels(forum_channel_id, existing_tag_ids, forum_tags);

  std::vector<std::string> next_labels;
  auto push_unique = [&](const std::string& lbl) {
    if (lbl.empty()) return;
    const std::string lower = to_lower_ascii(lbl);
    for (const auto& existing : next_labels) {
      if (to_lower_ascii(existing) == lower) {
        return;
      }
    }
    next_labels.push_back(lbl);
  };

  if (add_lifecycle_tag.has_value()) {
    push_unique(*add_lifecycle_tag);
  }
  for (const auto& lbl : extra_labels) {
    if (!is_discord_lifecycle_tag(lbl)) {
      push_unique(lbl);
    }
  }
  for (const auto& lbl : existing_labels) {
    if (is_discord_lifecycle_tag(lbl)) {
      continue;
    }
    if (strip_workflow && is_workflow_status_label(lbl)) {
      continue;
    }
    push_unique(lbl);
  }

  return tag_mapper_.github_labels_to_discord_tags(
      forum_channel_id, next_labels, forum_tags, [this](uint64_t fid, const std::string& lbl) {
        return discord_adapter_.create_forum_tag(fid, lbl);
      });
}

void SyncCoordinator::post_github_state_notice(
    const SyncedThread& th, const IssueStateChangedEvent& ev,
    const std::optional<int>& canonical_issue_num, bool is_duplicate, bool merged_pr,
    const std::optional<std::vector<uint64_t>>& updated_tags) {
  const bool closed = (ev.new_state == IssueState::Closed);
  const std::string actor_md = format_github_actor_link(ev.actor, ev.actor_url);
  std::string notice;
  if (merged_pr) {
    const std::string who = actor_md.empty() ? "Someone" : actor_md;
    if (!ev.merge_commit_sha.empty()) {
      const std::string short_sha =
          ev.merge_commit_sha.substr(0, std::min<std::size_t>(7, ev.merge_commit_sha.size()));
      const std::string commit_url =
          "https://github.com/" + ev.repo_full_name + "/commit/" + ev.merge_commit_sha;
      const std::string commit_md = "[`" + short_sha + "`](<" + commit_url + ">)";
      const std::string branch_md =
          !ev.base_branch_label.empty() ? ("`" + ev.base_branch_label + "`") : "`unknown`";
      notice = who + " merged commit " + commit_md + " into " + branch_md;
    } else {
      notice = who + " merged Pull Request #" + std::to_string(ev.number);
      if (!ev.base_branch_label.empty()) {
        notice += " into `" + ev.base_branch_label + "`";
      }
    }
  } else if (is_duplicate) {
    notice = (ev.entity_type == EntityType::PullRequest ? "Pull Request #" : "Issue #") +
             std::to_string(ev.number) + " was closed as a **duplicate**";
    if (canonical_issue_num.has_value()) {
      std::optional<uint64_t> target_thread_id;
      if (auto direct = db_.find_thread_by_issue(ev.repo_full_name, *canonical_issue_num,
                                                 th.forum_channel_id)) {
        target_thread_id = direct->thread_id;
      } else {
        for (const auto& cand :
             db_.find_threads_by_issue(ev.repo_full_name, *canonical_issue_num)) {
          if (cand.guild_id == th.guild_id) {
            target_thread_id = cand.thread_id;
            break;
          }
        }
      }
      if (target_thread_id.has_value()) {
        notice += " of <#" + std::to_string(*target_thread_id) + "> (#" +
                  std::to_string(*canonical_issue_num) + ")";
      } else {
        notice += " of #" + std::to_string(*canonical_issue_num);
      }
    }
    if (!actor_md.empty()) {
      notice += " by " + actor_md;
    }
    notice += " on GitHub.";
  } else {
    notice = (ev.entity_type == EntityType::PullRequest ? "Pull Request #" : "Issue #") +
             std::to_string(ev.number) + " was **" + issue_state_to_string(ev.new_state) + "**";
    if (closed && ev.state_reason.has_value() && !ev.state_reason->empty()) {
      notice += " as `" + *ev.state_reason + "`";
    }
    if (!actor_md.empty()) {
      notice += " by " + actor_md;
    }
    notice += " on GitHub.";
  }

  json msg_payload = {
      {"thread_id", th.thread_id},
      {"forum_channel_id", th.forum_channel_id},
      {"components_v2", serialize_component_blocks(text_to_component_blocks(notice))},
  };
  json thread_payload = {
      {"thread_id", th.thread_id},
      {"guild_id", th.guild_id},
      {"archived", closed},
      {"locked", closed},
  };
  if (updated_tags.has_value()) {
    thread_payload["applied_tags"] = *updated_tags;
  }

  const std::string order_key =
      github_ordering_key(ev.repo_full_name, ev.number, th.forum_channel_id);
  if (closed) {
    outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::PostDiscordMessage,
                           msg_payload.dump());
    outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::UpdateDiscordThread,
                           thread_payload.dump());
  } else {
    clear_unarchive_sync_suppression(th.thread_id);
    outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::UpdateDiscordThread,
                           thread_payload.dump());
    outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::PostDiscordMessage,
                           msg_payload.dump());
  }
}

void SyncCoordinator::handle_issue_state_changed(const IssueStateChangedEvent& ev) {
  std::vector<SyncedThread> threads;
  for (auto& th : db_.find_threads_by_issue(ev.repo_full_name, ev.number)) {
    if (is_thread_route_active(th)) {
      threads.push_back(std::move(th));
    }
  }
  if (threads.empty()) {
    return;
  }

  const bool closed = (ev.new_state == IssueState::Closed);
  const bool merged_pr = (closed && ev.entity_type == EntityType::PullRequest && ev.merged);
  const bool is_duplicate =
      (closed && !merged_pr && ev.state_reason.has_value() && *ev.state_reason == "duplicate");

  std::optional<int> canonical_issue_num;
  if (is_duplicate) {
    const auto [mode, inst_id] = resolve_repo_auth(threads.front().guild_id, ev.repo_full_name);
    canonical_issue_num =
        github_client_.find_duplicate_canonical_issue(ev.repo_full_name, ev.number, mode, inst_id);
  }

  std::optional<std::string> lifecycle_tag;
  if (closed) {
    lifecycle_tag = merged_pr ? "merged" : "closed";
  }

  std::vector<std::string> extra_labels;
  if (is_duplicate) {
    extra_labels.push_back("duplicate");
  }

  for (auto th : threads) {
    if (th.state == ev.new_state) {
      continue;
    }
    th.state = ev.new_state;

    std::optional<std::vector<uint64_t>> updated_tags;
    const auto prev_tags = TagSyncMapper::parse_tags_json(th.applied_tags_json);
    const auto new_tags = compute_lifecycle_tags(
        th.forum_channel_id, prev_tags, is_duplicate || merged_pr, lifecycle_tag, extra_labels);
    if (!TagSyncMapper::tag_sets_equal(new_tags, prev_tags)) {
      th.applied_tags_json = TagSyncMapper::serialize_tags_json(new_tags);
      updated_tags = new_tags;
    }
    db_.update(th);

    Logger::info("[github] State changed for " + ev.repo_full_name + "#" +
                 std::to_string(ev.number) + " -> " +
                 (merged_pr ? "merged"
                            : (is_duplicate ? "duplicate" : issue_state_to_string(ev.new_state))) +
                 " (thread=" + std::to_string(th.thread_id) + ")");
    post_github_state_notice(th, ev, canonical_issue_num, is_duplicate, merged_pr, updated_tags);
  }
}

void SyncCoordinator::handle_issue_labels_changed(const IssueLabelsChangedEvent& ev) {
  const auto threads = db_.find_threads_by_issue(ev.repo_full_name, ev.number);
  for (auto th : threads) {
    if (!is_thread_route_active(th)) {
      continue;
    }
    const auto forum_tags = discord_adapter_.get_forum_tags(th.forum_channel_id);
    const auto existing_tags = TagSyncMapper::parse_tags_json(th.applied_tags_json);

    std::vector<std::string> effective_labels;
    if (th.state == IssueState::Closed) {
      const auto current_names =
          tag_mapper_.discord_tags_to_github_labels(th.forum_channel_id, existing_tags, forum_tags);
      std::string preserved_lifecycle = "closed";
      for (const auto& name : current_names) {
        if (to_lower_ascii(trim_ascii(name)) == "merged") {
          preserved_lifecycle = "merged";
          break;
        }
      }
      effective_labels.push_back(preserved_lifecycle);
    }
    for (const auto& lbl : ev.labels) {
      if (!is_discord_lifecycle_tag(lbl)) {
        effective_labels.push_back(lbl);
      }
    }

    const auto new_tags = tag_mapper_.github_labels_to_discord_tags(
        th.forum_channel_id, effective_labels, forum_tags,
        [this](uint64_t fid, const std::string& label) {
          return discord_adapter_.create_forum_tag(fid, label);
        });

    if (TagSyncMapper::tag_sets_equal(new_tags, existing_tags)) {
      continue;
    }

    th.applied_tags_json = TagSyncMapper::serialize_tags_json(new_tags);
    db_.update(th);

    json payload = {
        {"thread_id", th.thread_id},
        {"guild_id", th.guild_id},
        {"applied_tags", new_tags},
    };
    outbox_worker_.enqueue(github_ordering_key(ev.repo_full_name, ev.number, th.forum_channel_id),
                           TargetPlatform::Discord, OutboxAction::UpdateDiscordThread,
                           payload.dump());
    Logger::debug("[github] Synced label changes for " + ev.repo_full_name + "#" +
                  std::to_string(ev.number) + " to thread " + std::to_string(th.thread_id));
  }
}

void SyncCoordinator::handle_issue_deleted(const IssueDeletedEvent& ev) {
  const auto threads = db_.find_threads_by_issue(ev.repo_full_name, ev.number);
  for (const auto& th : threads) {
    if (!is_thread_route_active(th)) {
      continue;
    }
    Logger::info("[github] Deleted " + entity_type_to_string(ev.entity_type) + " " +
                 ev.repo_full_name + "#" + std::to_string(ev.number) +
                 "; removing Discord thread " + std::to_string(th.thread_id));
    db_.delete_thread(th.thread_id);
    json payload = {
        {"thread_id", th.thread_id},
        {"guild_id", th.guild_id},
        {"repo", th.repo_full_name},
    };
    outbox_worker_.enqueue(github_ordering_key(ev.repo_full_name, ev.number, th.forum_channel_id),
                           TargetPlatform::Discord, OutboxAction::DeleteDiscordThread,
                           payload.dump());
  }
}

void SyncCoordinator::handle_pull_request_synchronized(const PullRequestSynchronizedEvent& ev) {
  if (ev.after_sha.empty()) {
    return;
  }

  auto threads = db_.find_threads_by_issue(ev.repo_full_name, ev.number);
  std::vector<SyncedThread> open_pr_threads;
  for (const auto& th : threads) {
    if (th.entity_type == EntityType::PullRequest && th.state == IssueState::Open &&
        is_thread_route_active(th)) {
      open_pr_threads.push_back(th);
    }
  }
  if (open_pr_threads.empty()) {
    return;
  }

  std::string before_sha = ev.before_sha;
  if (before_sha.empty()) {
    before_sha = open_pr_threads.front().head_sha;
  }
  if (!before_sha.empty() && before_sha == ev.after_sha) {
    return;
  }

  for (auto& th : open_pr_threads) {
    th.head_sha = ev.after_sha;
    db_.update(th);
  }

  auto short_sha = [](std::string_view sha) {
    return std::string(sha.substr(0, std::min<std::size_t>(7, sha.size())));
  };
  auto commit_url = [&](std::string_view sha) {
    return "https://github.com/" + ev.repo_full_name + "/commit/" + std::string(sha);
  };
  auto first_commit_line = [](std::string_view msg) {
    const auto nl = msg.find_first_of("\r\n");
    std::string line(nl == std::string_view::npos ? msg : msg.substr(0, nl));
    line = trim_ascii(line);
    for (char& ch : line) {
      if (ch == '`') ch = '\'';
    }
    if (line.size() > 72) {
      line.resize(69);
      line += "...";
    }
    return line;
  };

  const std::string branch_md =
      !ev.head_label.empty() ? ("`" + ev.head_label + "`") : "the PR branch";

  std::string notice;
  if (before_sha.empty()) {
    const std::string actor_md = format_github_actor_link(ev.actor, ev.actor_url);
    const std::string who = actor_md.empty() ? "Someone" : actor_md;
    notice = who + " pushed commits to " + branch_md + " ([`" + short_sha(ev.after_sha) + "`](<" +
             commit_url(ev.after_sha) + ">))";
  } else {
    const auto [mode, inst_id] =
        resolve_repo_auth(open_pr_threads.front().guild_id, ev.repo_full_name);

    std::string repo_owner;
    if (const auto slash = ev.repo_full_name.find('/'); slash != std::string::npos) {
      repo_owner = ev.repo_full_name.substr(0, slash);
    }
    const bool is_fork = !ev.head_owner.empty() && ev.head_owner != repo_owner;
    const std::string before_ref = is_fork ? (ev.head_owner + ":" + before_sha) : before_sha;
    const std::string after_ref = is_fork ? (ev.head_owner + ":" + ev.after_sha) : ev.after_sha;

    GitHubCompareResult cmp =
        github_client_.compare_commits(ev.repo_full_name, before_ref, after_ref, mode, inst_id);
    if (cmp.not_found && is_fork) {
      cmp = github_client_.compare_commits(ev.repo_full_name, before_sha, ev.after_sha, mode,
                                           inst_id);
    }

    std::string actor = ev.actor;
    std::string actor_url = ev.actor_url;
    if (actor.empty() && cmp.ok && !cmp.commits.empty() && !cmp.commits.back().author.empty()) {
      actor = cmp.commits.back().author;
    }
    const std::string actor_md = format_github_actor_link(actor, actor_url);
    const std::string who = actor_md.empty() ? "Someone" : actor_md;

    if (cmp.ok && cmp.status == "ahead") {
      const int count =
          cmp.total_commits > 0 ? cmp.total_commits : static_cast<int>(cmp.commits.size());
      if (count <= 0) {
        notice = who + " pushed to " + branch_md + " ([`" + short_sha(ev.after_sha) + "`](<" +
                 commit_url(ev.after_sha) + ">))";
      } else {
        notice = who + " pushed " + std::to_string(count) + (count == 1 ? " commit" : " commits") +
                 " to " + branch_md + ":";
        const std::size_t limit = std::min<std::size_t>(cmp.commits.size(), 8);
        for (std::size_t i = 0; i < limit; ++i) {
          const auto& c = cmp.commits[i];
          const std::string c_url = c.html_url.empty() ? commit_url(c.sha) : c.html_url;
          const std::string summary = first_commit_line(c.message);
          std::string line = "\n• [`" + short_sha(c.sha) + "`](<" + c_url + ">)";
          if (!summary.empty()) {
            line += " " + summary;
          }
          if (notice.size() + line.size() > 1800) {
            break;
          }
          notice += line;
        }
        if (count > static_cast<int>(limit)) {
          notice += "\n… and " + std::to_string(count - static_cast<int>(limit)) + " more";
          if (!cmp.html_url.empty()) {
            notice += " ([View diff](<" + cmp.html_url + ">))";
          }
        }
      }
    } else if (cmp.not_found || (cmp.ok && cmp.status != "ahead")) {
      const std::string before_md =
          "[`" + short_sha(before_sha) + "`](<" + commit_url(before_sha) + ">)";
      const std::string after_md =
          "[`" + short_sha(ev.after_sha) + "`](<" + commit_url(ev.after_sha) + ">)";
      notice = who + " **force-pushed** the " + branch_md + " branch from " + before_md + " to " +
               after_md;
      if (cmp.ok && !cmp.html_url.empty()) {
        notice += " ([Compare](<" + cmp.html_url + ">))";
      }
    } else {
      notice = who + " updated " + branch_md + " to [`" + short_sha(ev.after_sha) + "`](<" +
               commit_url(ev.after_sha) + ">) (from `" + short_sha(before_sha) + "`).";
    }
  }

  for (const auto& th : open_pr_threads) {
    json msg_payload = {
        {"thread_id", th.thread_id},
        {"forum_channel_id", th.forum_channel_id},
        {"components_v2", serialize_component_blocks(text_to_component_blocks(notice))},
    };
    outbox_worker_.enqueue(github_ordering_key(ev.repo_full_name, ev.number, th.forum_channel_id),
                           TargetPlatform::Discord, OutboxAction::PostDiscordMessage,
                           msg_payload.dump());
  }
}

bool SyncCoordinator::enqueue_github_comment_to_route(const CommentCreatedEvent& ev,
                                                      const ChannelRoute& route) {
  const auto dup_ref = extract_duplicate_reference(ev.body);
  auto target_thread_opt =
      db_.find_thread_by_issue(ev.repo_full_name, ev.number, route.forum_channel_id);
  if (dup_ref.has_value() && trim_ascii(ev.body) == "Duplicate of #" + std::to_string(*dup_ref)) {
    if (target_thread_opt.has_value() && target_thread_opt->state == IssueState::Closed) {
      // Avoid duplicating the system notice already posted by `/mark duplicate` on Discord.
      return false;
    }
  }

  // If a comment arrives from GitHub on a closed synced thread, unarchive and unlock the
  // Discord thread BEFORE posting the comment so it isn't left open-but-locked or rejected.
  if (target_thread_opt.has_value() && target_thread_opt->state == IssueState::Closed) {
    clear_unarchive_sync_suppression(target_thread_opt->thread_id);
    const auto cur_tags = TagSyncMapper::parse_tags_json(target_thread_opt->applied_tags_json);
    const auto next_tags =
        compute_lifecycle_tags(target_thread_opt->forum_channel_id, cur_tags, false, std::nullopt);
    json unlock_payload = {
        {"thread_id", target_thread_opt->thread_id},
        {"guild_id", target_thread_opt->guild_id},
        {"archived", false},
        {"locked", false},
        {"sync_state", "open"},
    };
    if (!TagSyncMapper::tag_sets_equal(next_tags, cur_tags)) {
      target_thread_opt->applied_tags_json = TagSyncMapper::serialize_tags_json(next_tags);
      db_.update(*target_thread_opt);
      unlock_payload["applied_tags"] = next_tags;
    }
    outbox_worker_.enqueue(
        github_ordering_key(ev.repo_full_name, ev.number, route.forum_channel_id),
        TargetPlatform::Discord, OutboxAction::UpdateDiscordThread, unlock_payload.dump());
    Logger::info("[sync] Queued thread unarchive/unlock before syncing GitHub comment (thread=" +
                 std::to_string(target_thread_opt->thread_id) + ", repo=" + ev.repo_full_name +
                 "#" + std::to_string(ev.number) + ")");
  }

  auto chunks = MarkdownTranslator::split_github_to_discord_components(
      ev.body, GitHubToDiscordContext{ev.repo_full_name});

  std::string dup_thread_suffix;
  if (dup_ref.has_value()) {
    if (auto target_th =
            db_.find_thread_by_issue(ev.repo_full_name, *dup_ref, route.forum_channel_id)) {
      dup_thread_suffix = "\n→ Duplicate thread: <#" + std::to_string(target_th->thread_id) + ">";
    } else {
      for (const auto& cand : db_.find_threads_by_issue(ev.repo_full_name, *dup_ref)) {
        if (cand.guild_id == route.guild_id) {
          dup_thread_suffix = "\n→ Duplicate thread: <#" + std::to_string(cand.thread_id) + ">";
          break;
        }
      }
    }
  }

  append_dup_thread_suffix(chunks, dup_thread_suffix);

  for (std::size_t i = 0; i < chunks.size(); ++i) {
    const auto& chunk = chunks[i];
    json payload = {
        {"repo", ev.repo_full_name},
        {"number", ev.number},
        {"forum_channel_id", route.forum_channel_id},
        {"components_v2", serialize_component_blocks(chunk.blocks)},
        {"author", ev.author},
        {"author_avatar_url", ev.author_avatar_url},
        {"github_comment_id", ev.comment_id},
        {"part_index", i},
        {"is_edit_overflow", false},
        {"content_hash", MarkdownTranslator::content_hash(chunk.canonical_fingerprint_input())},
    };
    outbox_worker_.enqueue(
        github_ordering_key(ev.repo_full_name, ev.number, route.forum_channel_id),
        TargetPlatform::Discord, OutboxAction::PostDiscordMessage, payload.dump());
  }
  return true;
}

void SyncCoordinator::handle_comment_created(const CommentCreatedEvent& ev) {
  const std::string inflight_key = ev.repo_full_name + "#" + std::to_string(ev.number);
  {
    std::unique_lock<std::mutex> lock(pending_mtx_);
    inflight_cv_.wait_for(lock, std::chrono::seconds(10), [&]() {
      auto it = inflight_repo_comments_.find(inflight_key);
      return it == inflight_repo_comments_.end() || it->second <= 0;
    });
  }
  if (!db_.find_messages_by_github_id(ev.comment_id).empty()) {
    Logger::debug("[github] Skipping already-synced comment id=" + std::to_string(ev.comment_id) +
                  " on " + ev.repo_full_name + "#" + std::to_string(ev.number));
    return;
  }

  const auto routes = db_.find_active_routes(ev.repo_full_name, ev.entity_type);
  Logger::debug("[github] Comment created id=" + std::to_string(ev.comment_id) + " on " +
                ev.repo_full_name + "#" + std::to_string(ev.number) + " (" +
                std::to_string(routes.size()) + " active route(s))");
  for (const auto& route : routes) {
    enqueue_github_comment_to_route(ev, route);
  }
}

void SyncCoordinator::handle_comment_edited(const CommentEditedEvent& ev) {
  if (ev.comment_id <= 0) {
    return;
  }
  auto msgs = db_.find_messages_by_github_id(ev.comment_id);
  if (msgs.empty()) {
    return;
  }

  std::unordered_map<uint64_t, std::vector<SyncedMessage>> by_thread;
  for (auto& msg : msgs) {
    if (msg.author_discord_id != 0) {
      continue;
    }
    by_thread[msg.thread_id].push_back(std::move(msg));
  }

  for (auto& [thread_id, thread_msgs] : by_thread) {
    auto th_opt = db_.find_thread_by_id(thread_id);
    if (!th_opt.has_value() || !is_thread_route_active(*th_opt)) {
      continue;
    }
    std::sort(thread_msgs.begin(), thread_msgs.end(),
              [](const SyncedMessage& a, const SyncedMessage& b) {
                return a.discord_message_id < b.discord_message_id;
              });

    std::vector<std::size_t> existing_anchors;
    for (std::size_t i = 1; i < thread_msgs.size(); ++i) {
      if (is_overflow_anchor_hash(thread_msgs[i].content_hash)) {
        existing_anchors.push_back(i);
      }
    }

    const bool uses_webhook = thread_msgs.front().webhook_id.has_value();
    const std::size_t reserve = uses_webhook ? kWebhookJumpLinkReserveBytes : 0;
    const auto chosen = MarkdownTranslator::reconcile_components_for_edit(
        ev.body, thread_msgs.size(), GitHubToDiscordContext{ev.repo_full_name},
        ComponentsV2PackOptions{}, existing_anchors, reserve);
    const std::string order_key =
        github_ordering_key(ev.repo_full_name, ev.number, th_opt->forum_channel_id);

    const std::size_t shared = std::min(thread_msgs.size(), chosen.size());
    for (std::size_t i = 0; i < shared; ++i) {
      const bool keep_anchor = (i > 0) && is_overflow_anchor_hash(thread_msgs[i].content_hash);
      const std::string new_hash = make_chunk_content_hash(chosen[i], keep_anchor);
      if (new_hash == thread_msgs[i].content_hash) {
        continue;
      }
      thread_msgs[i].content_hash = new_hash;
      db_.update(thread_msgs[i]);

      auto blocks = chosen[i].blocks;
      if (thread_msgs[i].webhook_id.has_value()) {
        if (keep_anchor) {
          prepend_jump_link(blocks, th_opt->guild_id, thread_id,
                            thread_msgs[i - 1].discord_message_id, i);
        }
      } else {
        prepend_author_prefix(blocks, ev.author);
      }

      json payload = {
          {"thread_id", thread_id},
          {"forum_channel_id", th_opt->forum_channel_id},
          {"discord_message_id", thread_msgs[i].discord_message_id},
          {"components_v2", serialize_component_blocks(blocks)},
      };
      if (thread_msgs[i].webhook_id.has_value()) {
        payload["webhook_id"] = *thread_msgs[i].webhook_id;
      }
      outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::EditDiscordMessage,
                             payload.dump());
    }

    // Delete stale extra chunks when shrinking cleanly preserves tail headroom.
    for (std::size_t i = chosen.size(); i < thread_msgs.size(); ++i) {
      db_.delete_message(thread_msgs[i].discord_message_id);
      json payload = {
          {"thread_id", thread_id},
          {"forum_channel_id", th_opt->forum_channel_id},
          {"discord_message_id", thread_msgs[i].discord_message_id},
      };
      if (thread_msgs[i].webhook_id.has_value()) {
        payload["webhook_id"] = *thread_msgs[i].webhook_id;
      }
      outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::DeleteDiscordMessage,
                             payload.dump());
    }

    // Post newly added overflow chunks. ONLY the first newly added chunk (i == thread_msgs.size())
    // gets a jump link (webhook) or native reply arrow (bot fallback) to chunk existing_count - 1.
    // Its ":ovf" hash suffix persists so future edits preserve its link/reply until deleted.
    for (std::size_t i = thread_msgs.size(); i < chosen.size(); ++i) {
      const bool is_new_anchor = (i == thread_msgs.size());
      json payload = {
          {"thread_id", thread_id},
          {"forum_channel_id", th_opt->forum_channel_id},
          {"components_v2", serialize_component_blocks(chosen[i].blocks)},
          {"author", ev.author},
          {"author_avatar_url", thread_msgs.front().author_avatar_url},
          {"github_comment_id", ev.comment_id},
          {"part_index", i},
          {"is_edit_overflow", is_new_anchor},
          {"content_hash", make_chunk_content_hash(chosen[i], is_new_anchor)},
      };
      outbox_worker_.enqueue(order_key, TargetPlatform::Discord, OutboxAction::PostDiscordMessage,
                             payload.dump());
    }
  }
}

void SyncCoordinator::handle_comment_deleted(const CommentDeletedEvent& ev) {
  const auto msgs = db_.find_messages_by_github_id(ev.comment_id);
  for (const auto& msg : msgs) {
    auto th_opt = db_.find_thread_by_id(msg.thread_id);
    if (!th_opt.has_value() || !is_thread_route_active(*th_opt)) {
      continue;
    }
    db_.delete_message(msg.discord_message_id);

    json payload = {
        {"thread_id", msg.thread_id},
        {"forum_channel_id", th_opt->forum_channel_id},
        {"discord_message_id", msg.discord_message_id},
    };
    if (msg.webhook_id.has_value()) {
      payload["webhook_id"] = *msg.webhook_id;
    }
    outbox_worker_.enqueue(
        github_ordering_key(ev.repo_full_name, ev.number, th_opt->forum_channel_id),
        TargetPlatform::Discord, OutboxAction::DeleteDiscordMessage, payload.dump());
  }
}

void SyncCoordinator::handle_installation(const InstallationEvent& ev) {
  Logger::info("[github] App installation event (action=" + ev.action +
               ", installation=" + std::to_string(ev.installation_id) + ", +" +
               std::to_string(ev.repositories_added.size()) + "/-" +
               std::to_string(ev.repositories_removed.size()) + " repos)");
  for (const auto& repo : ev.repositories_added) {
    db_.upsert_repo_installation(repo, ev.installation_id);
  }
  for (const auto& repo : ev.repositories_removed) {
    db_.remove_repo_installation(repo);
  }
}

std::pair<std::optional<AuthMode>, std::optional<int64_t>> SyncCoordinator::resolve_repo_auth(
    uint64_t guild_id, const std::string& repo_full_name) {
  if (auto b = db_.find_binding(guild_id, repo_full_name)) {
    std::optional<int64_t> inst = b->installation_id;
    if (!inst.has_value() && b->auth_mode == AuthMode::GitHubApp) {
      inst = db_.find_installation_id(repo_full_name);
    }
    return {b->auth_mode, inst};
  }
  return {std::nullopt, db_.find_installation_id(repo_full_name)};
}

std::optional<std::string> SyncCoordinator::resolve_linked_user_token(uint64_t discord_user_id,
                                                                      bool force_refresh) {
  if (discord_user_id == 0) {
    return std::nullopt;
  }
  auto linked_opt = db_.find_linked_user(discord_user_id);
  if (!linked_opt.has_value() || linked_opt->access_token.empty()) {
    return std::nullopt;
  }

  const int64_t now = current_epoch_seconds();
  const bool needs_refresh =
      force_refresh || (linked_opt->expires_at > 0 && now + 60 >= linked_opt->expires_at);
  if (!needs_refresh) {
    return linked_opt->access_token;
  }

  if (linked_opt->refresh_token.empty() || !config_.has_github_app()) {
    Logger::warn("[oauth] Cannot refresh expired token for Discord user " +
                 std::to_string(discord_user_id) + " (missing refresh token or app credentials)");
    return std::nullopt;
  }

  auto refreshed = github_client_.refresh_oauth_token(
      config_.github_client_id, config_.github_client_secret, linked_opt->refresh_token);
  if (!refreshed.has_value() || refreshed->access_token.empty()) {
    Logger::warn("[oauth] Token refresh failed for Discord user " +
                 std::to_string(discord_user_id) + "; falling back to bot/app auth");
    return std::nullopt;
  }

  linked_opt->access_token = refreshed->access_token;
  linked_opt->refresh_token = refreshed->refresh_token;
  linked_opt->expires_at = (refreshed->expires_in > 0) ? (now + refreshed->expires_in) : 0;
  linked_opt->updated_at = now;
  db_.upsert_linked_user(*linked_opt);
  Logger::debug("[oauth] Refreshed linked GitHub token for Discord user " +
                std::to_string(discord_user_id));
  return linked_opt->access_token;
}

JobExecutionResult SyncCoordinator::execute_outbox_job(const OutboxJob& job) {
  switch (job.action) {
    case OutboxAction::CreateIssue:
      return run_create_issue(job);
    case OutboxAction::CreateComment:
      return run_create_comment(job);
    case OutboxAction::EditIssueOrStarter:
      return run_edit_issue_or_starter(job);
    case OutboxAction::EditComment:
      return run_edit_comment(job);
    case OutboxAction::DeleteComment:
      return run_delete_comment(job);
    case OutboxAction::SetIssueState:
      return run_set_issue_state(job);
    case OutboxAction::SyncLabels:
      return run_sync_labels(job);
    case OutboxAction::CreateThread:
      return run_create_thread(job);
    case OutboxAction::PostDiscordMessage:
      return run_post_discord_message(job);
    case OutboxAction::EditDiscordMessage:
      return run_edit_discord_message(job);
    case OutboxAction::DeleteDiscordMessage:
      return run_delete_discord_message(job);
    case OutboxAction::UpdateDiscordThread:
      return run_update_discord_thread(job);
    case OutboxAction::DeleteDiscordThread:
      return run_delete_discord_thread(job);
  }
  return JobExecutionResult::permanent_error("Unknown OutboxAction");
}

JobExecutionResult SyncCoordinator::run_create_issue(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const uint64_t forum_id = p.value<uint64_t>("forum_channel_id", 0);
  const uint64_t thread_id = p.value<uint64_t>("thread_id", 0);
  const uint64_t starter_id = p.value<uint64_t>("starter_message_id", 0);
  const uint64_t author_id = p.value<uint64_t>("author_discord_id", 0);
  const std::string author_username = p.value("author_username", "");
  const std::string author_avatar_url = p.value("author_avatar_url", "");
  const std::string repo = p.value("repo", "");
  const std::string title = p.value("title", "");
  const std::string fallback_body = p.value("body", "");
  const std::string translated_body = p.value("translated_body", fallback_body);
  const std::vector<std::string> labels = p.value("labels", std::vector<std::string>{});

  InflightCounterGuard guard{pending_mtx_, inflight_cv_, inflight_repo_creates_, repo};
  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);

  GitHubIssueCreateResult res;
  bool posted_via_oauth = false;
  std::string actual_body = fallback_body;

  if (auto user_tok = resolve_linked_user_token(author_id)) {
    const std::string oauth_body =
        translated_body.empty() ? "*No description provided.*" : translated_body;
    res = github_client_.create_issue(repo, title, oauth_body, labels, mode, inst_id, *user_tok);
    if (!res.http.is_success() && res.http.status == 401) {
      if (auto refreshed = resolve_linked_user_token(author_id, true)) {
        res =
            github_client_.create_issue(repo, title, oauth_body, labels, mode, inst_id, *refreshed);
      }
    }
    if (res.http.is_success()) {
      posted_via_oauth = true;
      actual_body = oauth_body;
    }
  }

  if (!posted_via_oauth && (res.http.status == 0 || should_fallback_user_oauth(res.http.status))) {
    res = github_client_.create_issue(repo, title, fallback_body, labels, mode, inst_id);
    actual_body = fallback_body;
  }

  if (!res.http.is_success()) {
    return map_github_failure(res.http, auth_provider_, inst_id);
  }

  const std::string formatted_title =
      format_thread_title(guild_id, repo, EntityType::Issue, res.issue_number, title);

  SyncedThread th;
  th.thread_id = thread_id;
  th.guild_id = guild_id;
  th.forum_channel_id = forum_id;
  th.repo_full_name = repo;
  th.number = res.issue_number;
  th.entity_type = EntityType::Issue;
  th.state = IssueState::Open;
  th.title = formatted_title;
  th.applied_tags_json = p.value("applied_tags_json", "[]");
  th.creator_discord_id = p.value<uint64_t>("creator_discord_id", 0);
  th.last_discord_message_id = (starter_id != 0) ? starter_id : thread_id;
  db_.insert(th);

  SyncedMessage starter;
  starter.discord_message_id = starter_id;
  starter.thread_id = thread_id;
  starter.is_starter = true;
  starter.content_hash = MarkdownTranslator::content_hash(actual_body);
  starter.author_discord_id = author_id;
  starter.posted_via_user_oauth = posted_via_oauth;
  starter.author_username = author_username;
  starter.author_avatar_url = author_avatar_url;
  db_.insert(starter);

  {
    std::lock_guard<std::mutex> lock(pending_mtx_);
    creating_threads_.erase(thread_id);
  }

  if (formatted_title != title) {
    json rename_payload = {
        {"thread_id", thread_id},
        {"guild_id", guild_id},
        {"name", formatted_title},
    };
    outbox_worker_.enqueue(discord_to_discord_key(thread_id), TargetPlatform::Discord,
                           OutboxAction::UpdateDiscordThread, rename_payload.dump());
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_create_comment(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t thread_id = p.value<uint64_t>("thread_id", 0);
  const uint64_t discord_msg_id = p.value<uint64_t>("discord_message_id", 0);
  const uint64_t author_id = p.value<uint64_t>("author_discord_id", 0);
  const std::string author_username = p.value("author_username", "");
  const std::string author_avatar_url = p.value("author_avatar_url", "");
  const std::string fallback_body = p.value("body", "");
  const std::string translated_body = p.value("translated_body", fallback_body);

  auto th_opt = db_.find_thread_by_id(thread_id);
  if (!th_opt.has_value()) {
    return JobExecutionResult::permanent_error("Thread not linked to any GitHub issue");
  }

  InflightCounterGuard guard{pending_mtx_, inflight_cv_, inflight_repo_comments_,
                             th_opt->repo_full_name + "#" + std::to_string(th_opt->number)};
  const auto [mode, inst_id] = resolve_repo_auth(th_opt->guild_id, th_opt->repo_full_name);

  GitHubCommentCreateResult res;
  bool posted_via_oauth = false;
  std::string actual_body = fallback_body;

  if (auto user_tok = resolve_linked_user_token(author_id)) {
    res = github_client_.create_comment(th_opt->repo_full_name, th_opt->number, translated_body,
                                        mode, inst_id, *user_tok);
    if (!res.http.is_success() && res.http.status == 401) {
      if (auto refreshed = resolve_linked_user_token(author_id, true)) {
        res = github_client_.create_comment(th_opt->repo_full_name, th_opt->number, translated_body,
                                            mode, inst_id, *refreshed);
      }
    }
    if (res.http.is_success()) {
      posted_via_oauth = true;
      actual_body = translated_body;
    }
  }

  if (!posted_via_oauth && (res.http.status == 0 || should_fallback_user_oauth(res.http.status))) {
    res = github_client_.create_comment(th_opt->repo_full_name, th_opt->number, fallback_body, mode,
                                        inst_id);
    actual_body = fallback_body;
  }

  if (!res.http.is_success()) {
    return map_github_failure(res.http, auth_provider_, inst_id);
  }

  if (discord_msg_id != 0) {
    SyncedMessage msg;
    msg.discord_message_id = discord_msg_id;
    msg.thread_id = thread_id;
    msg.github_comment_id = res.comment_id;
    msg.is_starter = false;
    msg.content_hash = MarkdownTranslator::content_hash(actual_body);
    msg.author_discord_id = author_id;
    msg.posted_via_user_oauth = posted_via_oauth;
    msg.author_username = author_username;
    msg.author_avatar_url = author_avatar_url;
    db_.insert(msg);
    db_.update_thread_last_message(thread_id, discord_msg_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_edit_issue_or_starter(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const uint64_t actor_id = p.value<uint64_t>("actor_discord_id", 0);
  const std::string repo = p.value("repo", "");
  const int number = p.value("number", 0);
  std::optional<std::string> title;
  std::optional<std::string> body;
  if (p.contains("title") && p["title"].is_string()) title = p["title"].get<std::string>();
  if (p.contains("body") && p["body"].is_string()) body = p["body"].get<std::string>();

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  GitHubHttpResult res;
  if (auto user_tok = resolve_linked_user_token(actor_id)) {
    res = github_client_.edit_issue(repo, number, title, body, mode, inst_id, *user_tok);
    if (!res.is_success() && res.status == 401) {
      if (auto refreshed = resolve_linked_user_token(actor_id, true)) {
        res = github_client_.edit_issue(repo, number, title, body, mode, inst_id, *refreshed);
      }
    }
  }
  if (!res.is_success() && (res.status == 0 || should_fallback_user_oauth(res.status))) {
    res = github_client_.edit_issue(repo, number, title, body, mode, inst_id);
  }
  if (!res.is_success()) {
    return map_github_failure(res, auth_provider_, inst_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_edit_comment(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const uint64_t actor_id = p.value<uint64_t>("actor_discord_id", 0);
  const std::string repo = p.value("repo", "");
  const int64_t comment_id = p.value<int64_t>("comment_id", 0);
  const std::string body = p.value("body", "");

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  GitHubHttpResult res;
  if (auto user_tok = resolve_linked_user_token(actor_id)) {
    res = github_client_.edit_comment(repo, comment_id, body, mode, inst_id, *user_tok);
    if (!res.is_success() && res.status == 401) {
      if (auto refreshed = resolve_linked_user_token(actor_id, true)) {
        res = github_client_.edit_comment(repo, comment_id, body, mode, inst_id, *refreshed);
      }
    }
  }
  if (!res.is_success() && (res.status == 0 || should_fallback_user_oauth(res.status))) {
    res = github_client_.edit_comment(repo, comment_id, body, mode, inst_id);
  }
  if (!res.is_success()) {
    return map_github_failure(res, auth_provider_, inst_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_delete_comment(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const uint64_t actor_id = p.value<uint64_t>("actor_discord_id", 0);
  const std::string repo = p.value("repo", "");
  const int64_t comment_id = p.value<int64_t>("comment_id", 0);

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  GitHubHttpResult res;
  if (auto user_tok = resolve_linked_user_token(actor_id)) {
    res = github_client_.delete_comment(repo, comment_id, mode, inst_id, *user_tok);
    if (!res.is_success() && res.status == 401) {
      if (auto refreshed = resolve_linked_user_token(actor_id, true)) {
        res = github_client_.delete_comment(repo, comment_id, mode, inst_id, *refreshed);
      }
    }
  }
  if (!res.is_success() && res.status != 404 &&
      (res.status == 0 || should_fallback_user_oauth(res.status))) {
    res = github_client_.delete_comment(repo, comment_id, mode, inst_id);
  }
  if (!res.is_success() && res.status != 404) {
    return map_github_failure(res, auth_provider_, inst_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_set_issue_state(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const uint64_t actor_id = p.value<uint64_t>("actor_discord_id", 0);
  const std::string repo = p.value("repo", "");
  const int number = p.value("number", 0);
  const IssueState state = issue_state_from_string(p.value("state", "open"));
  std::optional<std::string> reason;
  if (p.contains("state_reason") && p["state_reason"].is_string()) {
    reason = p["state_reason"].get<std::string>();
  }

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  GitHubHttpResult res;
  if (auto user_tok = resolve_linked_user_token(actor_id)) {
    res = github_client_.set_issue_state(repo, number, state, reason, mode, inst_id, *user_tok);
    if (!res.is_success() && res.status == 401) {
      if (auto refreshed = resolve_linked_user_token(actor_id, true)) {
        res =
            github_client_.set_issue_state(repo, number, state, reason, mode, inst_id, *refreshed);
      }
    }
  }
  if (!res.is_success() && (res.status == 0 || should_fallback_user_oauth(res.status))) {
    res = github_client_.set_issue_state(repo, number, state, reason, mode, inst_id);
  }
  if (!res.is_success()) {
    return map_github_failure(res, auth_provider_, inst_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_sync_labels(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const std::string repo = p.value("repo", "");
  const int number = p.value("number", 0);
  const std::vector<std::string> labels = p.value("labels", std::vector<std::string>{});

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  auto res = github_client_.set_issue_labels(repo, number, labels, mode, inst_id);
  if (!res.is_success()) {
    return map_github_failure(res, auth_provider_, inst_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_create_thread(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const uint64_t forum_id = p.value<uint64_t>("forum_channel_id", 0);
  const std::string repo = p.value("repo", "");
  const int number = p.value("number", 0);
  const EntityType entity_type = entity_type_from_string(p.value("entity_type", "issue"));
  const std::string title = p.value("title", "");
  const std::vector<uint64_t> tags = p.value("applied_tags", std::vector<uint64_t>{});

  if (db_.find_thread_by_issue(repo, number, forum_id).has_value()) {
    return JobExecutionResult::ok();
  }

  std::vector<std::vector<DiscordComponentBlock>> starter_chunks;
  std::vector<std::string> content_hashes;
  if (p.contains("components_v2_chunks") && p["components_v2_chunks"].is_array()) {
    for (const auto& c : p["components_v2_chunks"]) {
      starter_chunks.push_back(deserialize_component_blocks(c));
    }
  }
  if (p.contains("content_hashes") && p["content_hashes"].is_array()) {
    for (const auto& h : p["content_hashes"]) {
      content_hashes.push_back(h.is_string() ? h.get<std::string>() : "");
    }
  }
  if (starter_chunks.empty()) {
    starter_chunks.push_back(text_to_component_blocks("*No description provided.*"));
  }

  auto res = discord_adapter_.create_forum_thread(forum_id, title, starter_chunks.front(), tags);
  if (!res.ok) {
    return res.retryable ? JobExecutionResult::retry(res.error_message, res.retry_after_seconds)
                         : JobExecutionResult::permanent_error(res.error_message);
  }

  SyncedThread th;
  th.thread_id = res.thread_id;
  th.guild_id = guild_id;
  th.forum_channel_id = forum_id;
  th.repo_full_name = repo;
  th.number = number;
  th.entity_type = entity_type;
  th.state = IssueState::Open;
  th.title = title;
  th.applied_tags_json = TagSyncMapper::serialize_tags_json(tags);
  th.last_discord_message_id =
      (res.starter_message_id != 0) ? res.starter_message_id : res.thread_id;
  th.head_sha = p.value("head_sha", "");
  db_.insert(th);

  const int64_t group_key = starter_group_key(res.thread_id);
  if (res.starter_message_id != 0) {
    SyncedMessage starter;
    starter.discord_message_id = res.starter_message_id;
    starter.thread_id = res.thread_id;
    starter.github_comment_id = group_key;
    starter.is_starter = true;
    starter.content_hash = !content_hashes.empty() ? content_hashes[0] : "";
    db_.insert(starter);
  }

  // Post initial starter overflow chunks back-to-back with no reply arrow.
  for (std::size_t i = 1; i < starter_chunks.size(); ++i) {
    auto follow_res = discord_adapter_.post_components_message(res.thread_id, starter_chunks[i]);
    if (follow_res.ok && follow_res.message_id != 0) {
      db_.update_thread_last_message(res.thread_id, follow_res.message_id);
      SyncedMessage overflow_msg;
      overflow_msg.discord_message_id = follow_res.message_id;
      overflow_msg.thread_id = res.thread_id;
      overflow_msg.github_comment_id = group_key;
      overflow_msg.is_starter = false;
      overflow_msg.content_hash = (i < content_hashes.size()) ? content_hashes[i] : "";
      db_.insert(overflow_msg);
    }
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_post_discord_message(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  uint64_t thread_id = p.value<uint64_t>("thread_id", 0);
  uint64_t forum_id = p.value<uint64_t>("forum_channel_id", 0);
  if (thread_id == 0 && p.contains("repo") && p.contains("number")) {
    const std::string repo = p.value("repo", "");
    const int number = p.value("number", 0);
    auto th = db_.find_thread_by_issue(repo, number, forum_id);
    if (!th.has_value()) {
      return JobExecutionResult::permanent_error("Target Discord thread not found for comment");
    }
    thread_id = th->thread_id;
  }

  const auto base_blocks = p.contains("components_v2")
                               ? deserialize_component_blocks(p["components_v2"])
                               : text_to_component_blocks("");
  const std::string author = p.value("author", "");
  const std::string avatar_url = p.value("author_avatar_url", "");
  const bool is_starter_overflow = p.value("is_starter_overflow", false);
  const bool is_edit_overflow = p.value("is_edit_overflow", false);
  const std::size_t part_index = p.value<std::size_t>("part_index", 0);

  uint64_t prev_msg_id = 0;
  uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  if (is_edit_overflow && part_index > 0 && p.contains("github_comment_id")) {
    const int64_t group_id = p["github_comment_id"].get<int64_t>();
    auto group_msgs = db_.find_messages_by_github_id(group_id);
    std::vector<SyncedMessage> thread_msgs;
    for (const auto& m : group_msgs) {
      if (m.thread_id == thread_id) {
        thread_msgs.push_back(m);
      }
    }
    std::sort(thread_msgs.begin(), thread_msgs.end(),
              [](const SyncedMessage& a, const SyncedMessage& b) {
                return a.discord_message_id < b.discord_message_id;
              });
    if (!thread_msgs.empty()) {
      const std::size_t target_idx = std::min(part_index - 1, thread_msgs.size() - 1);
      prev_msg_id = thread_msgs[target_idx].discord_message_id;
    }
    if (guild_id == 0) {
      if (auto th_opt = db_.find_thread_by_id(thread_id)) {
        guild_id = th_opt->guild_id;
      }
    }
  }

  DiscordMessageResult res;
  std::optional<uint64_t> used_webhook_id;

  auto attempt_webhook_post = [&]() {
    if (!is_starter_overflow && !author.empty() && forum_id != 0) {
      if (auto wh = discord_adapter_.get_or_create_forum_webhook(forum_id, db_)) {
        auto wh_blocks = base_blocks;
        if (is_edit_overflow && prev_msg_id != 0 && guild_id != 0) {
          prepend_jump_link(wh_blocks, guild_id, thread_id, prev_msg_id, part_index);
        }
        res = discord_adapter_.execute_webhook_components_in_thread(*wh, thread_id, wh_blocks,
                                                                    author, avatar_url);
        if (res.webhook_missing) {
          db_.delete_forum_webhook(forum_id);
          if (auto recreated = discord_adapter_.get_or_create_forum_webhook(forum_id, db_)) {
            res = discord_adapter_.execute_webhook_components_in_thread(
                *recreated, thread_id, wh_blocks, author, avatar_url);
            if (res.ok) {
              used_webhook_id = recreated->webhook_id;
            }
          }
        } else if (res.ok) {
          used_webhook_id = wh->webhook_id;
        }
      }
    }
  };

  auto attempt_fallback_post = [&]() {
    auto bot_blocks = base_blocks;
    if (!is_starter_overflow && !author.empty()) {
      prepend_author_prefix(bot_blocks, author);
    }
    std::optional<uint64_t> reply_to;
    if (is_edit_overflow && prev_msg_id != 0) {
      reply_to = prev_msg_id;
    }
    res = discord_adapter_.post_components_message(thread_id, bot_blocks, reply_to);
  };

  const bool is_comment = p.contains("github_comment_id") && !is_starter_overflow;
  attempt_webhook_post();
  if (!res.ok && res.thread_archived && thread_id != 0) {
    const auto th_opt = db_.find_thread_by_id(thread_id);
    const uint64_t th_guild_id = th_opt ? th_opt->guild_id : 0;
    if (is_comment) {
      clear_unarchive_sync_suppression(thread_id);
    } else {
      suppress_unarchive_sync(thread_id);
    }
    auto unarch = discord_adapter_.edit_thread(
        thread_id, th_guild_id, std::nullopt, false,
        is_comment ? std::optional<bool>(false) : std::nullopt, std::nullopt);
    if (unarch.ok) {
      attempt_webhook_post();
      if (!res.ok && !res.retryable) {
        attempt_fallback_post();
      }
      if (is_comment && th_opt && th_opt->state == IssueState::Closed) {
        auto updated_th = *th_opt;
        updated_th.state = IssueState::Open;
        db_.update(updated_th);
      } else if (!is_comment && th_opt && th_opt->state == IssueState::Closed) {
        discord_adapter_.edit_thread(thread_id, th_guild_id, std::nullopt, true, std::nullopt,
                                     std::nullopt);
      }
    }
  } else if (!res.ok && !res.retryable) {
    attempt_fallback_post();
    if (!res.ok && res.thread_archived && thread_id != 0) {
      const auto th_opt = db_.find_thread_by_id(thread_id);
      const uint64_t th_guild_id = th_opt ? th_opt->guild_id : 0;
      if (is_comment) {
        clear_unarchive_sync_suppression(thread_id);
      } else {
        suppress_unarchive_sync(thread_id);
      }
      auto unarch = discord_adapter_.edit_thread(
          thread_id, th_guild_id, std::nullopt, false,
          is_comment ? std::optional<bool>(false) : std::nullopt, std::nullopt);
      if (unarch.ok) {
        attempt_fallback_post();
        if (is_comment && th_opt && th_opt->state == IssueState::Closed) {
          auto updated_th = *th_opt;
          updated_th.state = IssueState::Open;
          db_.update(updated_th);
        } else if (!is_comment && th_opt && th_opt->state == IssueState::Closed) {
          discord_adapter_.edit_thread(thread_id, th_guild_id, std::nullopt, true, std::nullopt,
                                       std::nullopt);
        }
      }
    }
  }

  if (!res.ok) {
    return res.retryable ? JobExecutionResult::retry(res.error_message, res.retry_after_seconds)
                         : JobExecutionResult::permanent_error(res.error_message);
  }

  if (res.message_id != 0) {
    db_.update_thread_last_message(thread_id, res.message_id);
  }

  if (p.contains("github_comment_id") && res.message_id != 0) {
    SyncedMessage msg;
    msg.discord_message_id = res.message_id;
    msg.thread_id = thread_id;
    msg.github_comment_id = p["github_comment_id"].get<int64_t>();
    msg.webhook_id = used_webhook_id;
    msg.is_starter = false;
    msg.content_hash = p.value("content_hash", "");
    db_.insert(msg);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_edit_discord_message(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t thread_id = p.value<uint64_t>("thread_id", 0);
  const uint64_t forum_id = p.value<uint64_t>("forum_channel_id", 0);
  const uint64_t message_id = p.value<uint64_t>("discord_message_id", 0);
  const auto blocks = p.contains("components_v2") ? deserialize_component_blocks(p["components_v2"])
                                                  : text_to_component_blocks("");

  auto attempt_edit = [&]() -> DiscordSimpleResult {
    if (p.contains("webhook_id") && forum_id != 0) {
      if (auto wh = db_.find_forum_webhook(forum_id)) {
        return discord_adapter_.edit_webhook_components_in_thread(*wh, thread_id, message_id,
                                                                  blocks);
      }
      DiscordSimpleResult missing;
      missing.error_message = "Forum webhook missing for webhook message edit";
      return missing;
    }
    return discord_adapter_.edit_components_message(thread_id, message_id, blocks);
  };

  DiscordSimpleResult res = attempt_edit();
  if (!res.ok && res.thread_archived && thread_id != 0) {
    const auto th_opt = db_.find_thread_by_id(thread_id);
    const uint64_t guild_id = th_opt ? th_opt->guild_id : 0;
    suppress_unarchive_sync(thread_id);
    auto unarch = discord_adapter_.edit_thread(thread_id, guild_id, std::nullopt, false,
                                               std::nullopt, std::nullopt);
    if (unarch.ok) {
      res = attempt_edit();
      if (th_opt && th_opt->state == IssueState::Closed) {
        discord_adapter_.edit_thread(thread_id, guild_id, std::nullopt, true, std::nullopt,
                                     std::nullopt);
      }
    }
  }

  if (!res.ok) {
    return res.retryable ? JobExecutionResult::retry(res.error_message, res.retry_after_seconds)
                         : JobExecutionResult::permanent_error(res.error_message);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_delete_discord_message(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t thread_id = p.value<uint64_t>("thread_id", 0);
  const uint64_t forum_id = p.value<uint64_t>("forum_channel_id", 0);
  const uint64_t message_id = p.value<uint64_t>("discord_message_id", 0);

  auto attempt_delete = [&]() -> DiscordSimpleResult {
    if (p.contains("webhook_id") && forum_id != 0) {
      if (auto wh = db_.find_forum_webhook(forum_id)) {
        return discord_adapter_.delete_webhook_message_in_thread(*wh, thread_id, message_id);
      }
    }
    return discord_adapter_.delete_message(thread_id, message_id);
  };

  DiscordSimpleResult res = attempt_delete();
  if (!res.ok && res.thread_archived && thread_id != 0) {
    const auto th_opt = db_.find_thread_by_id(thread_id);
    const uint64_t guild_id = th_opt ? th_opt->guild_id : 0;
    suppress_unarchive_sync(thread_id);
    auto unarch = discord_adapter_.edit_thread(thread_id, guild_id, std::nullopt, false,
                                               std::nullopt, std::nullopt);
    if (unarch.ok) {
      res = attempt_delete();
      if (th_opt && th_opt->state == IssueState::Closed) {
        discord_adapter_.edit_thread(thread_id, guild_id, std::nullopt, true, std::nullopt,
                                     std::nullopt);
      }
    }
  }

  if (!res.ok) {
    return res.retryable ? JobExecutionResult::retry(res.error_message, res.retry_after_seconds)
                         : JobExecutionResult::permanent_error(res.error_message);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_update_discord_thread(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  uint64_t thread_id = p.value<uint64_t>("thread_id", 0);
  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  if (thread_id == 0 && p.contains("repo") && p.contains("number") &&
      p.contains("forum_channel_id")) {
    auto th = db_.find_thread_by_issue(p.value("repo", ""), p.value("number", 0),
                                       p.value<uint64_t>("forum_channel_id", 0));
    if (!th.has_value()) {
      return JobExecutionResult::permanent_error("Thread not found for update");
    }
    thread_id = th->thread_id;
  }

  std::optional<std::string> name;
  std::optional<bool> archived;
  std::optional<bool> locked;
  std::optional<std::vector<uint64_t>> tags;
  if (p.contains("name") && p["name"].is_string()) name = p["name"].get<std::string>();
  if (p.contains("archived") && p["archived"].is_boolean()) archived = p["archived"].get<bool>();
  if (p.contains("locked") && p["locked"].is_boolean()) locked = p["locked"].get<bool>();
  if (p.contains("applied_tags") && p["applied_tags"].is_array()) {
    tags = p["applied_tags"].get<std::vector<uint64_t>>();
  }

  if (thread_id != 0 && (!archived.has_value() || *archived)) {
    if (auto th_opt = db_.find_thread_by_id(thread_id);
        th_opt.has_value() && th_opt->state == IssueState::Closed) {
      suppress_unarchive_sync(thread_id);
    }
  } else if (thread_id != 0 && archived.has_value() && !*archived) {
    clear_unarchive_sync_suppression(thread_id);
  }

  auto res = discord_adapter_.edit_thread(thread_id, guild_id, name, archived, locked, tags);
  if (!res.ok) {
    return res.retryable ? JobExecutionResult::retry(res.error_message, res.retry_after_seconds)
                         : JobExecutionResult::permanent_error(res.error_message);
  }
  if (p.contains("sync_state") && p["sync_state"].is_string() && thread_id != 0) {
    if (auto th = db_.find_thread_by_id(thread_id)) {
      th->state = issue_state_from_string(p["sync_state"].get<std::string>());
      db_.update(*th);
    }
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_delete_discord_thread(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t thread_id = p.value<uint64_t>("thread_id", 0);
  if (thread_id == 0) {
    return JobExecutionResult::permanent_error("Missing thread_id");
  }
  auto res = discord_adapter_.delete_thread(thread_id);
  if (!res.ok) {
    return res.retryable ? JobExecutionResult::retry(res.error_message, res.retry_after_seconds)
                         : JobExecutionResult::permanent_error(res.error_message);
  }
  return JobExecutionResult::ok();
}

void SyncCoordinator::recovery_loop() {
  while (true) {
    bool run_now = false;
    {
      std::unique_lock<std::mutex> lock(recovery_mtx_);
      recovery_cv_.wait_for(lock, std::chrono::minutes(5),
                            [&]() { return recovery_stop_ || recovery_requested_; });
      if (recovery_stop_) {
        break;
      }
      if (ready_seen_.load()) {
        run_now = true;
      }
      recovery_requested_ = false;
    }

    if (!run_now) {
      continue;
    }

    // Wait briefly after on_ready so Discord caches populate and slash-command sync finishes.
    {
      std::unique_lock<std::mutex> lock(recovery_mtx_);
      recovery_cv_.wait_for(lock, std::chrono::seconds(2), [&]() { return recovery_stop_; });
      if (recovery_stop_) {
        break;
      }
    }

    try {
      process_pending_reconciles();
    } catch (const std::exception& ex) {
      Logger::error(std::string("[reconcile] Route re-sync failed: ") + ex.what());
    }

    if (recovery_stop_) {
      break;
    }

    try {
      recover_github_deltas();
    } catch (const std::exception& ex) {
      Logger::error(std::string("[recovery] GitHub delta catch-up failed: ") + ex.what());
    }

    if (recovery_stop_) {
      break;
    }

    try {
      recover_discord_deltas();
    } catch (const std::exception& ex) {
      Logger::error(std::string("[recovery] Discord delta catch-up failed: ") + ex.what());
    }
  }
}

void SyncCoordinator::recover_github_deltas() {
  if (recently_queued_gh_issues_.size() > 5000) {
    recently_queued_gh_issues_.clear();
  }
  if (recently_queued_gh_comments_.size() > 5000) {
    recently_queued_gh_comments_.clear();
  }

  const auto repos = db_.list_bound_repos();
  for (const auto& repo : repos) {
    if (recovery_stop_) {
      return;
    }

    auto issue_routes = db_.find_active_routes(repo, EntityType::Issue);
    auto pr_routes = db_.find_active_routes(repo, EntityType::PullRequest);
    if (issue_routes.empty() && pr_routes.empty()) {
      continue;
    }

    const uint64_t sample_guild_id =
        !issue_routes.empty() ? issue_routes.front().guild_id : pr_routes.front().guild_id;
    const auto [mode, inst_id] = resolve_repo_auth(sample_guild_id, repo);

    const int64_t scan_started_at = current_epoch_seconds();
    const int64_t checkpoint = db_.get_repo_sync_checkpoint(repo);
    if (checkpoint <= 0) {
      // Seed baseline timestamp instead of importing pre-existing historical issues.
      db_.upsert_repo_sync_checkpoint(repo, scan_started_at);
      continue;
    }

    const int64_t since_epoch = std::max<int64_t>(0, checkpoint - 60);
    const std::string since_iso = format_iso8601_utc(since_epoch);

    auto issues_opt = github_client_.list_issues_since(repo, since_iso, mode, inst_id);
    if (recovery_stop_) {
      return;
    }
    auto comments_opt = github_client_.list_repo_comments_since(repo, since_iso, mode, inst_id);
    if (!issues_opt.has_value() || !comments_opt.has_value()) {
      Logger::warn("[recovery] Skipping checkpoint advance for " + repo +
                   " due to GitHub API failure");
      continue;
    }

    std::unordered_map<int, EntityType> issue_types;
    std::size_t queued_issues = 0;
    std::size_t queued_comments = 0;

    for (const auto& item : *issues_opt) {
      if (recovery_stop_) {
        return;
      }
      issue_types[item.number] = item.entity_type;
      const auto& routes = (item.entity_type == EntityType::PullRequest) ? pr_routes : issue_routes;
      if (routes.empty()) {
        continue;
      }

      std::optional<GitHubPullRequestMergeInfo> pr_merge_info;
      auto ensure_pr_merge_info = [&]() {
        if (!pr_merge_info.has_value() && item.entity_type == EntityType::PullRequest &&
            item.state == IssueState::Closed) {
          pr_merge_info =
              github_client_.get_pull_request_merge_info(repo, item.number, mode, inst_id);
        }
      };

      bool any_existing = false;
      for (const auto& route : routes) {
        const std::string qkey =
            repo + "#" + std::to_string(item.number) + "@" + std::to_string(route.forum_channel_id);
        if (db_.find_thread_by_issue(repo, item.number, route.forum_channel_id).has_value()) {
          any_existing = true;
          recently_queued_gh_issues_.erase(qkey);
          continue;
        }
        if (recently_queued_gh_issues_.find(qkey) != recently_queued_gh_issues_.end()) {
          continue;
        }
        recently_queued_gh_issues_.insert(qkey);
        ++queued_issues;

        std::vector<std::string> open_labels;
        if (item.state == IssueState::Closed) {
          ensure_pr_merge_info();
          const bool is_merged =
              item.entity_type == EntityType::PullRequest &&
              (item.merged || (pr_merge_info.has_value() && pr_merge_info->merged));
          open_labels.push_back(is_merged ? "merged" : "closed");
        }
        for (const auto& lbl : item.labels) {
          if (!is_discord_lifecycle_tag(lbl)) {
            open_labels.push_back(lbl);
          }
        }

        IssueOpenedEvent ev{repo,
                            item.number,
                            item.entity_type,
                            item.title,
                            item.body,
                            item.author,
                            item.author_avatar_url,
                            item.html_url,
                            std::move(open_labels),
                            inst_id,
                            std::string{}};
        enqueue_github_to_discord_issue(ev, route);

        if (item.state == IssueState::Closed) {
          json close_payload = {
              {"repo", repo},
              {"number", item.number},
              {"forum_channel_id", route.forum_channel_id},
              {"guild_id", route.guild_id},
              {"archived", true},
              {"locked", true},
              {"sync_state", "closed"},
          };
          outbox_worker_.enqueue(github_ordering_key(repo, item.number, route.forum_channel_id),
                                 TargetPlatform::Discord, OutboxAction::UpdateDiscordThread,
                                 close_payload.dump());
        }
      }

      if (any_existing) {
        handle_issue_edited(IssueEditedEvent{repo, item.number, item.entity_type, item.title,
                                             item.body, item.author, item.labels});
        handle_issue_labels_changed(
            IssueLabelsChangedEvent{repo, item.number, item.entity_type, item.labels});

        IssueStateChangedEvent sev;
        sev.repo_full_name = repo;
        sev.number = item.number;
        sev.entity_type = item.entity_type;
        sev.new_state = item.state;
        sev.state_reason = item.state_reason;
        sev.actor = item.author;
        if (item.state == IssueState::Closed && item.entity_type == EntityType::PullRequest) {
          ensure_pr_merge_info();
          if (pr_merge_info.has_value()) {
            sev.merged = pr_merge_info->merged;
            if (!pr_merge_info->merged_by.empty()) {
              sev.actor = pr_merge_info->merged_by;
              sev.actor_url = pr_merge_info->merged_by_url;
            }
            sev.merge_commit_sha = pr_merge_info->merge_commit_sha;
            sev.base_branch_label = pr_merge_info->base_branch_label;
          } else {
            sev.merged = item.merged;
          }
        }
        handle_issue_state_changed(sev);

        if (item.entity_type == EntityType::PullRequest && item.state == IssueState::Open) {
          if (auto pr_info =
                  github_client_.get_pull_request_merge_info(repo, item.number, mode, inst_id);
              pr_info.has_value() && !pr_info->head_sha.empty()) {
            const auto existing_threads = db_.find_threads_by_issue(repo, item.number);
            std::string known_before;
            bool seeded_empty = false;
            for (auto th : existing_threads) {
              if (th.entity_type != EntityType::PullRequest || th.state != IssueState::Open) {
                continue;
              }
              if (th.head_sha.empty()) {
                th.head_sha = pr_info->head_sha;
                db_.update(th);
                seeded_empty = true;
              } else if (known_before.empty()) {
                known_before = th.head_sha;
              }
            }
            if (!seeded_empty && !known_before.empty() && known_before != pr_info->head_sha) {
              PullRequestSynchronizedEvent syn;
              syn.repo_full_name = repo;
              syn.number = item.number;
              syn.before_sha = known_before;
              syn.after_sha = pr_info->head_sha;
              syn.head_label = pr_info->head_label;
              syn.head_owner = pr_info->head_owner;
              handle_pull_request_synchronized(syn);
            }
          }
        }
      }
    }

    for (const auto& c : *comments_opt) {
      if (recovery_stop_) {
        return;
      }
      if (c.comment_id <= 0 || c.number <= 0) {
        continue;
      }

      EntityType etype = EntityType::Issue;
      if (auto it = issue_types.find(c.number); it != issue_types.end()) {
        etype = it->second;
      } else {
        auto existing_threads = db_.find_threads_by_issue(repo, c.number);
        if (!existing_threads.empty()) {
          etype = existing_threads.front().entity_type;
        }
      }

      auto existing_msgs = db_.find_messages_by_github_id(c.comment_id);
      if (!existing_msgs.empty()) {
        handle_comment_edited(CommentEditedEvent{repo, c.number, c.comment_id, c.body, c.author});
        continue;
      }

      const auto& routes = (etype == EntityType::PullRequest) ? pr_routes : issue_routes;
      for (const auto& route : routes) {
        const std::string ckey =
            std::to_string(c.comment_id) + "@" + std::to_string(route.forum_channel_id);
        if (recently_queued_gh_comments_.find(ckey) != recently_queued_gh_comments_.end()) {
          continue;
        }
        CommentCreatedEvent cev{
            repo, c.number, etype, c.comment_id, c.body, c.author, c.author_avatar_url, c.html_url};
        if (enqueue_github_comment_to_route(cev, route)) {
          recently_queued_gh_comments_.insert(ckey);
          ++queued_comments;
        }
      }
    }

    db_.upsert_repo_sync_checkpoint(repo, scan_started_at);
    if (queued_issues > 0 || queued_comments > 0) {
      Logger::info("[recovery] GitHub catch-up for " + repo + ": queued " +
                   std::to_string(queued_issues) + " missing issue/PR thread(s), " +
                   std::to_string(queued_comments) + " missed comment(s)");
    }
  }
}

void SyncCoordinator::recover_missed_thread_messages(const SyncedThread& th,
                                                     uint64_t after_message_id) {
  uint64_t cursor = (after_message_id != 0) ? after_message_id : th.thread_id;
  uint64_t max_seen_id = cursor;
  std::size_t recovered = 0;

  for (int page = 0; page < 10; ++page) {
    if (recovery_stop_) {
      return;
    }
    auto msgs_opt = discord_adapter_.get_messages_after(th.thread_id, cursor, 100);
    if (!msgs_opt.has_value() || msgs_opt->empty()) {
      break;
    }

    for (auto m : *msgs_opt) {
      if (m.guild_id == 0) m.guild_id = th.guild_id;
      if (m.parent_id == 0) m.parent_id = th.forum_channel_id;
      if (m.message_id > max_seen_id) {
        max_seen_id = m.message_id;
      }
      if (m.is_bot || m.webhook_id.has_value() || m.message_id == th.thread_id) {
        continue;
      }
      if (db_.find_message_by_discord_id(m.message_id).has_value()) {
        continue;
      }
      if (m.content.empty() && m.attachments.empty()) {
        continue;
      }
      on_discord_message_create(m);
      ++recovered;
    }

    cursor = msgs_opt->back().message_id;
    if (msgs_opt->size() < 100) {
      break;
    }
  }

  if (max_seen_id > th.last_discord_message_id) {
    db_.update_thread_last_message(th.thread_id, max_seen_id);
  }
  if (recovered > 0) {
    Logger::info("[recovery] Discord catch-up for thread " + std::to_string(th.thread_id) + " (" +
                 th.repo_full_name + "#" + std::to_string(th.number) + "): queued " +
                 std::to_string(recovered) + " missed message(s)");
  }
}

void SyncCoordinator::process_pending_reconciles() {
  std::vector<ReconcileRouteRequest> batch;
  {
    std::lock_guard<std::mutex> lock(recovery_mtx_);
    if (pending_reconciles_.empty()) {
      return;
    }
    batch.swap(pending_reconciles_);
  }

  for (const auto& req : batch) {
    if (recovery_stop_) {
      return;
    }
    try {
      reconcile_route_from_github(req);
    } catch (const std::exception& ex) {
      Logger::error("[reconcile] Failed reconciling " + req.repo_full_name + " in forum " +
                    std::to_string(req.forum_channel_id) + ": " + ex.what());
    }
  }
}

void SyncCoordinator::reconcile_route_from_github(const ReconcileRouteRequest& req) {
  if (!is_route_active(req.guild_id, req.repo_full_name, req.entity_type, req.forum_channel_id)) {
    return;
  }

  std::vector<SyncedThread> threads;
  for (auto& th : db_.find_threads_by_forum(req.forum_channel_id)) {
    if (th.guild_id == req.guild_id && th.repo_full_name == req.repo_full_name &&
        th.entity_type == req.entity_type) {
      threads.push_back(std::move(th));
    }
  }
  if (threads.empty()) {
    return;
  }

  Logger::info("[reconcile] Syncing " + std::to_string(threads.size()) +
               " existing thread(s) for " + req.repo_full_name + " in forum " +
               std::to_string(req.forum_channel_id));

  const auto [mode, inst_id] = resolve_repo_auth(req.guild_id, req.repo_full_name);
  const auto forum_tags = discord_adapter_.get_forum_tags(req.forum_channel_id);
  const ChannelRoute route{req.guild_id, req.repo_full_name, req.entity_type, req.forum_channel_id,
                           true};

  for (auto& th : threads) {
    if (recovery_stop_ ||
        !is_route_active(req.guild_id, req.repo_full_name, req.entity_type, req.forum_channel_id)) {
      return;
    }
    if (th.thread_id == 0) {
      continue;
    }

    auto tf = discord_adapter_.get_thread(th.thread_id);
    if (tf.not_found) {
      db_.delete_thread(th.thread_id);
      continue;
    }
    if (!tf.ok) {
      continue;
    }

    // Advance last_discord_message_id past any Discord chatter posted while unbound so
    // recover_discord_deltas() will not push unbound-era messages retroactively to GitHub.
    uint64_t scan_after =
        (th.last_discord_message_id != 0) ? th.last_discord_message_id : th.thread_id;
    uint64_t newest_dc_msg = scan_after;
    for (int page = 0; page < 5; ++page) {
      auto dc_msgs = discord_adapter_.get_messages_after(th.thread_id, scan_after, 100);
      if (!dc_msgs.has_value() || dc_msgs->empty()) {
        break;
      }
      for (const auto& m : *dc_msgs) {
        if (m.message_id > newest_dc_msg) {
          newest_dc_msg = m.message_id;
        }
      }
      scan_after = dc_msgs->back().message_id;
      if (dc_msgs->size() < 100) {
        break;
      }
    }
    if (newest_dc_msg > th.last_discord_message_id) {
      th.last_discord_message_id = newest_dc_msg;
      db_.update_thread_last_message(th.thread_id, newest_dc_msg);
    }

    bool gh_not_found = false;
    auto gh_item =
        github_client_.get_issue(req.repo_full_name, th.number, mode, inst_id, &gh_not_found);
    if (!gh_item.has_value()) {
      continue;
    }

    const bool closed = (gh_item->state == IssueState::Closed);
    std::optional<GitHubPullRequestMergeInfo> pr_info;
    if (gh_item->entity_type == EntityType::PullRequest) {
      pr_info =
          github_client_.get_pull_request_merge_info(req.repo_full_name, th.number, mode, inst_id);
    }
    const bool merged_pr = closed && gh_item->entity_type == EntityType::PullRequest &&
                           (gh_item->merged || (pr_info.has_value() && pr_info->merged));
    const bool is_duplicate = closed && !merged_pr && gh_item->state_reason.has_value() &&
                              *gh_item->state_reason == "duplicate";

    const std::string formatted_title = format_thread_title(
        th.guild_id, req.repo_full_name, gh_item->entity_type, th.number, gh_item->title);

    enqueue_starter_body_edit(
        th, req.repo_full_name, gh_item->body,
        github_ordering_key(req.repo_full_name, th.number, th.forum_channel_id));

    const auto comments =
        github_client_.list_issue_comments(req.repo_full_name, th.number, mode, inst_id);
    for (const auto& c : comments) {
      if (db_.find_message_by_github_id(th.thread_id, c.comment_id).has_value()) {
        continue;
      }
      CommentCreatedEvent cev;
      cev.repo_full_name = req.repo_full_name;
      cev.number = th.number;
      cev.entity_type = gh_item->entity_type;
      cev.comment_id = c.comment_id;
      cev.body = c.body;
      cev.author = c.author;
      cev.author_avatar_url = c.author_avatar_url;
      cev.html_url = c.html_url;
      enqueue_github_comment_to_route(cev, route);
    }

    std::vector<std::string> desired_labels;
    if (closed) {
      desired_labels.push_back(merged_pr ? "merged" : "closed");
      if (is_duplicate) {
        desired_labels.push_back("duplicate");
      }
    }
    for (const auto& lbl : gh_item->labels) {
      if (!is_discord_lifecycle_tag(lbl)) {
        desired_labels.push_back(lbl);
      }
    }

    const auto prev_tags = TagSyncMapper::parse_tags_json(th.applied_tags_json);
    const auto new_tags = tag_mapper_.github_labels_to_discord_tags(
        th.forum_channel_id, desired_labels, forum_tags,
        [this](uint64_t fid, const std::string& label) {
          return discord_adapter_.create_forum_tag(fid, label);
        });

    const IssueState prev_state = th.state;
    const bool need_name = (formatted_title != th.title);
    const bool need_tags = !TagSyncMapper::tag_sets_equal(new_tags, prev_tags);
    const bool need_archive_sync = (closed != tf.thread.archived);

    if (need_name) {
      th.title = formatted_title;
    }
    th.state = gh_item->state;
    if (need_tags) {
      th.applied_tags_json = TagSyncMapper::serialize_tags_json(new_tags);
    }
    if (!closed && pr_info.has_value() && !pr_info->head_sha.empty()) {
      th.head_sha = pr_info->head_sha;
    }
    db_.update(th);

    if (need_name && prev_state != gh_item->state) {
      json rename_payload = {
          {"thread_id", th.thread_id},
          {"guild_id", th.guild_id},
          {"name", formatted_title},
      };
      outbox_worker_.enqueue(
          github_ordering_key(req.repo_full_name, th.number, th.forum_channel_id),
          TargetPlatform::Discord, OutboxAction::UpdateDiscordThread, rename_payload.dump());
    }

    if (prev_state != gh_item->state) {
      std::optional<int> canonical_num;
      if (is_duplicate) {
        canonical_num = github_client_.find_duplicate_canonical_issue(req.repo_full_name, th.number,
                                                                      mode, inst_id);
      }
      IssueStateChangedEvent sev;
      sev.repo_full_name = req.repo_full_name;
      sev.number = th.number;
      sev.entity_type = gh_item->entity_type;
      sev.new_state = gh_item->state;
      sev.state_reason = gh_item->state_reason;
      sev.actor = gh_item->author;
      sev.merged = merged_pr;
      if (pr_info.has_value()) {
        if (!pr_info->merged_by.empty()) {
          sev.actor = pr_info->merged_by;
          sev.actor_url = pr_info->merged_by_url;
        }
        sev.merge_commit_sha = pr_info->merge_commit_sha;
        sev.base_branch_label = pr_info->base_branch_label;
      }
      post_github_state_notice(
          th, sev, canonical_num, is_duplicate, merged_pr,
          need_tags ? std::optional<std::vector<uint64_t>>(new_tags) : std::nullopt);
    } else if (need_name || need_tags || need_archive_sync) {
      json dc_payload = {
          {"thread_id", th.thread_id},
          {"guild_id", th.guild_id},
          {"archived", closed},
          {"locked", closed},
      };
      if (need_name) {
        dc_payload["name"] = formatted_title;
      }
      if (need_tags) {
        dc_payload["applied_tags"] = new_tags;
      }
      outbox_worker_.enqueue(
          github_ordering_key(req.repo_full_name, th.number, th.forum_channel_id),
          TargetPlatform::Discord, OutboxAction::UpdateDiscordThread, dc_payload.dump());
    }
  }
}

void SyncCoordinator::recover_discord_deltas() {
  const auto open_threads = db_.find_open_threads(200);
  for (const auto& th : open_threads) {
    if (recovery_stop_) {
      return;
    }
    if (th.thread_id == 0 || !is_thread_route_active(th)) {
      continue;
    }

    auto tf = discord_adapter_.get_thread(th.thread_id);
    if (tf.not_found) {
      Logger::info("[recovery] Thread " + std::to_string(th.thread_id) + " (" + th.repo_full_name +
                   "#" + std::to_string(th.number) +
                   ") was deleted on Discord while offline; cleaning up");
      on_discord_thread_delete(
          DiscordThreadDeleteEvent{th.thread_id, th.guild_id, th.forum_channel_id});
      continue;
    }
    if (!tf.ok) {
      continue;
    }

    on_discord_thread_update(tf.thread);
    recover_missed_thread_messages(
        th, th.last_discord_message_id != 0 ? th.last_discord_message_id : th.thread_id);
  }

  const auto guilds = db_.list_bound_guilds();
  for (uint64_t guild_id : guilds) {
    if (recovery_stop_) {
      return;
    }
    auto active_opt = discord_adapter_.get_active_threads(guild_id);
    if (!active_opt.has_value()) {
      continue;
    }

    for (const auto& t : *active_opt) {
      if (recovery_stop_) {
        return;
      }
      if (auto th_opt = db_.find_thread_by_id(t.thread_id)) {
        if (is_thread_route_active(*th_opt) && th_opt->state == IssueState::Closed && !t.archived) {
          on_discord_thread_update(t);
          recover_missed_thread_messages(*th_opt, th_opt->last_discord_message_id != 0
                                                      ? th_opt->last_discord_message_id
                                                      : th_opt->thread_id);
        }
        continue;
      }

      if (t.archived || t.thread_id == 0 || t.forum_channel_id == 0) {
        continue;
      }
      {
        std::lock_guard<std::mutex> lock(pending_mtx_);
        if (creating_threads_.count(t.thread_id) > 0) {
          continue;
        }
      }

      const auto routes = db_.find_routes_by_forum(t.forum_channel_id);
      std::vector<std::string> issue_repos;
      for (const auto& r : routes) {
        if (r.enabled && r.guild_id == guild_id && r.entity_type == EntityType::Issue &&
            std::find(issue_repos.begin(), issue_repos.end(), r.repo_full_name) ==
                issue_repos.end()) {
          issue_repos.push_back(r.repo_full_name);
        }
      }
      if (issue_repos.empty()) {
        continue;
      }

      const int64_t created_epoch = static_cast<int64_t>(discord_snowflake_epoch_sec(t.thread_id));
      std::string matched_repo;
      if (issue_repos.size() == 1) {
        matched_repo = issue_repos.front();
      } else {
        const auto match = resolve_manual_post_repo_target(t.name, issue_repos);
        if (match.status == ManualPostRepoMatch::Status::Matched) {
          matched_repo = match.repo_full_name;
        }
      }

      if (!matched_repo.empty()) {
        auto binding = db_.find_binding(guild_id, matched_repo);
        if (!binding.has_value() || created_epoch < binding->created_at) {
          continue;
        }
      } else {
        bool any_bound_before = false;
        for (const auto& rname : issue_repos) {
          if (auto binding = db_.find_binding(guild_id, rname);
              binding.has_value() && created_epoch >= binding->created_at) {
            any_bound_before = true;
            break;
          }
        }
        if (!any_bound_before) {
          continue;
        }
      }

      auto msgs_opt = discord_adapter_.get_messages_after(t.thread_id, t.thread_id - 1, 100);
      if (!msgs_opt.has_value() || msgs_opt->empty()) {
        continue;
      }
      const auto& first_msg = msgs_opt->front();
      if (first_msg.message_id != t.thread_id || first_msg.is_bot ||
          first_msg.webhook_id.has_value()) {
        continue;
      }

      on_discord_thread_create(t);
      for (auto m : *msgs_opt) {
        if (m.guild_id == 0) m.guild_id = guild_id;
        if (m.parent_id == 0) m.parent_id = t.forum_channel_id;
        if (m.is_bot || m.webhook_id.has_value()) {
          continue;
        }
        on_discord_message_create(m);
      }
    }
  }
}

void SyncCoordinator::suppress_unarchive_sync(uint64_t thread_id, int seconds) {
  if (thread_id == 0) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  const auto deadline = now + std::chrono::seconds(seconds);
  std::lock_guard<std::mutex> lock(pending_mtx_);
  for (auto it = suppress_unarchive_sync_until_.begin();
       it != suppress_unarchive_sync_until_.end();) {
    if (it->second <= now) {
      it = suppress_unarchive_sync_until_.erase(it);
    } else {
      ++it;
    }
  }
  suppress_unarchive_sync_until_[thread_id] = deadline;
}

bool SyncCoordinator::is_unarchive_sync_suppressed(uint64_t thread_id) {
  const auto now = std::chrono::steady_clock::now();
  std::lock_guard<std::mutex> lock(pending_mtx_);
  auto it = suppress_unarchive_sync_until_.find(thread_id);
  if (it == suppress_unarchive_sync_until_.end()) {
    return false;
  }
  if (it->second <= now) {
    suppress_unarchive_sync_until_.erase(it);
    return false;
  }
  return true;
}

void SyncCoordinator::clear_unarchive_sync_suppression(uint64_t thread_id) {
  std::lock_guard<std::mutex> lock(pending_mtx_);
  suppress_unarchive_sync_until_.erase(thread_id);
}

void SyncCoordinator::resolve_outbox_job_metadata(const OutboxJob& job, uint64_t& guild_id,
                                                  std::string& repo_full_name) const {
  uint64_t thread_id = 0;
  uint64_t forum_channel_id = 0;

  const auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_object()) {
    if (guild_id == 0) {
      guild_id = p.value<uint64_t>("guild_id", 0);
    }
    if (repo_full_name.empty()) {
      repo_full_name = p.value<std::string>("repo", "");
      if (repo_full_name.empty()) {
        repo_full_name = p.value<std::string>("repo_full_name", "");
      }
    }
    thread_id = p.value<uint64_t>("thread_id", 0);
    forum_channel_id = p.value<uint64_t>("forum_channel_id", 0);
  }

  const std::string_view key(job.ordering_key);
  auto parse_u64 = [](std::string_view sv) -> uint64_t {
    uint64_t out = 0;
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), out);
    return (ec == std::errc{} && ptr == sv.data() + sv.size()) ? out : 0;
  };

  if (thread_id == 0) {
    if (key.starts_with("dc2gh:")) {
      thread_id = parse_u64(key.substr(6));
    } else if (key.starts_with("dc2dc:")) {
      thread_id = parse_u64(key.substr(6));
    }
  }

  if (key.starts_with("gh:")) {
    const std::size_t hash_pos = key.find('#', 3);
    if (hash_pos != std::string_view::npos) {
      if (repo_full_name.empty()) {
        repo_full_name = std::string(key.substr(3, hash_pos - 3));
      }
      const std::size_t colon_pos = key.find(':', hash_pos + 1);
      if (colon_pos != std::string_view::npos && forum_channel_id == 0) {
        forum_channel_id = parse_u64(key.substr(colon_pos + 1));
      }
    }
  }

  if ((guild_id == 0 || repo_full_name.empty()) && thread_id != 0) {
    if (const auto th = db_.find_thread_by_id(thread_id)) {
      if (guild_id == 0) {
        guild_id = th->guild_id;
      }
      if (repo_full_name.empty()) {
        repo_full_name = th->repo_full_name;
      }
    }
  }

  if ((guild_id == 0 || repo_full_name.empty()) && forum_channel_id != 0) {
    const auto routes = db_.find_routes_by_forum(forum_channel_id);
    if (!routes.empty()) {
      if (guild_id == 0) {
        guild_id = routes.front().guild_id;
      }
      if (repo_full_name.empty() && routes.size() == 1) {
        repo_full_name = routes.front().repo_full_name;
      }
    }
  }

  if (guild_id == 0 && !repo_full_name.empty()) {
    const auto bindings = db_.find_bindings_by_repo(repo_full_name);
    if (bindings.size() == 1) {
      guild_id = bindings.front().guild_id;
    }
  }
}

void SyncCoordinator::backfill_outbox_job_metadata() {
  try {
    const auto missing = db_.find_jobs_without_metadata(200);
    std::size_t updated = 0;
    for (const auto& job : missing) {
      uint64_t gid = job.guild_id;
      std::string repo = job.repo_full_name;
      resolve_outbox_job_metadata(job, gid, repo);
      if (gid != job.guild_id || repo != job.repo_full_name) {
        db_.update_job_metadata(job.id, gid, repo);
        ++updated;
      }
    }
    if (updated > 0) {
      Logger::info("[outbox] Backfilled guild/repo metadata on " + std::to_string(updated) +
                   " queued job(s)");
    }
  } catch (const std::exception& ex) {
    Logger::warn(std::string("[outbox] Failed backfilling outbox job metadata: ") + ex.what());
  }
}

}  // namespace syncbot
