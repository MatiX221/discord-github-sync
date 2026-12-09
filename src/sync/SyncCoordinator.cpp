#include "sync/SyncCoordinator.hpp"

#include <dpp/dpp.h>
#include <dpp/nlohmann/json.hpp>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "adapters/DiscordAdapter.hpp"
#include "adapters/GitHubClient.hpp"
#include "auth/GitHubAppAuthProvider.hpp"
#include "auth/HybridAuthProvider.hpp"
#include "config/AppConfig.hpp"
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

std::string strip_issue_prefix(const std::string& thread_title, int number) {
  const std::string p1 = "[#" + std::to_string(number) + "] ";
  const std::string p2 = "[Issue #" + std::to_string(number) + "] ";
  const std::string p3 = "[PR #" + std::to_string(number) + "] ";
  if (thread_title.rfind(p1, 0) == 0) return thread_title.substr(p1.size());
  if (thread_title.rfind(p2, 0) == 0) return thread_title.substr(p2.size());
  if (thread_title.rfind(p3, 0) == 0) return thread_title.substr(p3.size());
  return thread_title;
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

JobExecutionResult map_github_failure(const GitHubHttpResult& res,
                                      HybridAuthProvider& auth,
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

SyncCoordinator::SyncCoordinator(const AppConfig& config,
                                 ISyncDatabase& db,
                                 HybridAuthProvider& auth_provider,
                                 GitHubClient& github_client,
                                 DiscordAdapter& discord_adapter,
                                 TagSyncMapper& tag_mapper,
                                 OutboxWorker& outbox_worker)
    : config_(config),
      db_(db),
      auth_provider_(auth_provider),
      github_client_(github_client),
      discord_adapter_(discord_adapter),
      tag_mapper_(tag_mapper),
      outbox_worker_(outbox_worker) {}

void SyncCoordinator::wire_discord_events() {
  DiscordEventCallbacks cb;
  cb.on_ready = [this](const dpp::ready_t& ev) { on_ready(ev); };
  cb.on_slash_command = [this](const dpp::slashcommand_t& ev) { on_slash_command(ev); };
  cb.on_thread_create = [this](const DiscordThreadEvent& ev) { on_discord_thread_create(ev); };
  cb.on_thread_update = [this](const DiscordThreadEvent& ev) { on_discord_thread_update(ev); };
  cb.on_message_create = [this](const DiscordMessageEvent& ev) { on_discord_message_create(ev); };
  cb.on_message_update = [this](const DiscordMessageEvent& ev) { on_discord_message_update(ev); };
  cb.on_message_delete = [this](const DiscordMessageDeleteEvent& ev) {
    on_discord_message_delete(ev);
  };
  discord_adapter_.attach_callbacks(std::move(cb));
}

void SyncCoordinator::on_ready(const dpp::ready_t& /*event*/) {
  if (!dpp::run_once<struct syncbot_register_slash_commands>()) {
    return;
  }

  const dpp::snowflake app_id = discord_adapter_.cluster().me.id;

  dpp::slashcommand bind_cmd("bind", "Bind a GitHub repository to Discord Forum channel(s)", app_id);
  bind_cmd.set_default_permissions(dpp::p_manage_guild)
      .add_option(dpp::command_option(dpp::co_string, "repo", "Repository in owner/repo format", true))
      .add_option(
          dpp::command_option(dpp::co_channel, "issues_channel", "Forum channel for Issues", false)
              .add_channel_type(dpp::CHANNEL_FORUM))
      .add_option(
          dpp::command_option(dpp::co_channel, "prs_channel", "Forum channel for Pull Requests", false)
              .add_channel_type(dpp::CHANNEL_FORUM))
      .add_option(
          dpp::command_option(dpp::co_string, "auth", "Authentication mode", false)
              .add_choice(dpp::command_option_choice("GitHub App (OAuth verified)", std::string("app")))
              .add_choice(dpp::command_option_choice("PAT (host token)", std::string("pat"))));

  dpp::slashcommand unbind_cmd("unbind", "Unbind a GitHub repository from this server", app_id);
  unbind_cmd.set_default_permissions(dpp::p_manage_guild)
      .add_option(dpp::command_option(dpp::co_string, "repo", "Repository in owner/repo format", true))
      .add_option(
          dpp::command_option(dpp::co_string, "target", "Which route to remove", false)
              .add_choice(dpp::command_option_choice("All (Issues & PRs)", std::string("all")))
              .add_choice(dpp::command_option_choice("Issues only", std::string("issues")))
              .add_choice(dpp::command_option_choice("Pull Requests only", std::string("prs"))));

  dpp::slashcommand close_cmd("close", "Close the linked GitHub Issue/PR and archive this thread",
                              app_id);
  close_cmd.add_option(
      dpp::command_option(dpp::co_string, "reason", "Close reason (Issues only)", false)
          .add_choice(dpp::command_option_choice("Completed", std::string("completed")))
          .add_choice(dpp::command_option_choice("Not planned", std::string("not_planned"))));

  dpp::slashcommand reopen_cmd("reopen", "Reopen the linked GitHub Issue/PR and unarchive this thread",
                               app_id);

  dpp::slashcommand status_cmd("status", "Show bound repositories, routes, and sync queue health",
                               app_id);
  status_cmd.set_default_permissions(dpp::p_manage_guild);

  dpp::slashcommand import_cmd("import", "Import existing GitHub Issues/PRs into bound Forum(s)",
                               app_id);
  import_cmd.set_default_permissions(dpp::p_manage_guild)
      .add_option(dpp::command_option(dpp::co_string, "repo", "Repository in owner/repo format", true))
      .add_option(
          dpp::command_option(dpp::co_string, "state", "Issue state filter", false)
              .add_choice(dpp::command_option_choice("Open", std::string("open")))
              .add_choice(dpp::command_option_choice("Closed", std::string("closed")))
              .add_choice(dpp::command_option_choice("All", std::string("all"))))
      .add_option(dpp::command_option(dpp::co_integer, "limit", "Max items to import (1-100)", false)
                      .set_min_value(int64_t{1})
                      .set_max_value(int64_t{100}));

  dpp::slashcommand help_cmd("help", "Show bot commands and setup instructions", app_id);
  help_cmd.add_option(
      dpp::command_option(dpp::co_string, "command", "Specific command to inspect", false)
          .add_choice(dpp::command_option_choice("bind", std::string("bind")))
          .add_choice(dpp::command_option_choice("unbind", std::string("unbind")))
          .add_choice(dpp::command_option_choice("close", std::string("close")))
          .add_choice(dpp::command_option_choice("reopen", std::string("reopen")))
          .add_choice(dpp::command_option_choice("status", std::string("status")))
          .add_choice(dpp::command_option_choice("import", std::string("import"))));

  discord_adapter_.register_global_commands(
      {bind_cmd, unbind_cmd, close_cmd, reopen_cmd, status_cmd, import_cmd, help_cmd});
}

void SyncCoordinator::on_slash_command(const dpp::slashcommand_t& event) {
  const std::string cmd = event.command.get_command_name();
  if (cmd == "bind") {
    handle_bind_command(event);
  } else if (cmd == "unbind") {
    handle_unbind_command(event);
  } else if (cmd == "close") {
    handle_close_or_reopen_command(event, true);
  } else if (cmd == "reopen") {
    handle_close_or_reopen_command(event, false);
  } else if (cmd == "status") {
    handle_status_command(event);
  } else if (cmd == "import") {
    handle_import_command(event);
  } else if (cmd == "help") {
    handle_help_command(event);
  }
}

void SyncCoordinator::handle_bind_command(const dpp::slashcommand_t& event) {
  const auto repo_opt = get_opt_string(event, "repo");
  const auto issues_ch = get_opt_snowflake(event, "issues_channel");
  const auto prs_ch = get_opt_snowflake(event, "prs_channel");
  const auto auth_opt = get_opt_string(event, "auth");

  if (!repo_opt.has_value() || !is_valid_repo_slug(*repo_opt)) {
    event.reply(dpp::message("Please provide a valid repository in `owner/repo` format.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }
  if (!issues_ch.has_value() && !prs_ch.has_value()) {
    event.reply(dpp::message("Specify at least one Forum channel (`issues_channel` or `prs_channel`).")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  AuthMode selected_mode = AuthMode::Pat;
  if (auth_opt.has_value()) {
    try {
      selected_mode = auth_mode_from_string(*auth_opt);
    } catch (...) {
      event.reply(dpp::message("Invalid `auth` mode; choose `app` or `pat`.")
                      .set_flags(dpp::m_ephemeral));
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
    const auto installation_id = db_.find_installation_id(repo);
    if (!installation_id.has_value()) {
      event.reply(dpp::message("The GitHub App is not installed on `" + repo +
                               "` yet. Install the GitHub App on that repository first, then run "
                               "`/bind` again.")
                      .set_flags(dpp::m_ephemeral));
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

    const std::string redirect_uri = config_.public_base_url + "/oauth/callback";
    const std::string auth_url = "https://github.com/login/oauth/authorize?client_id=" +
                                 url_encode(config_.github_client_id) + "&redirect_uri=" +
                                 url_encode(redirect_uri) + "&state=" + url_encode(pv.nonce);

    event.reply(dpp::message("Verify you have write/admin access to `" + repo +
                             "` to complete binding:\n[Authorize with GitHub](" + auth_url +
                             ")\n*This private link expires in 10 minutes.*")
                    .set_flags(dpp::m_ephemeral));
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

  if (issues_ch.has_value()) {
    db_.insert(ChannelRoute{guild_id, repo, EntityType::Issue, *issues_ch, true});
  }
  if (prs_ch.has_value()) {
    db_.insert(ChannelRoute{guild_id, repo, EntityType::PullRequest, *prs_ch, true});
  }

  std::string msg = "Bound `" + repo + "` (PAT mode):";
  if (issues_ch.has_value()) {
    msg += "\n• Issues → <#" + std::to_string(*issues_ch) + ">";
  }
  if (prs_ch.has_value()) {
    msg += "\n• Pull Requests → <#" + std::to_string(*prs_ch) + ">";
  }
  msg += "\n*(Ensure your PAT has `Issues` and `Pull requests` Read and write permissions.)*";
  event.edit_original_response(dpp::message(msg));
}

std::pair<bool, std::string> SyncCoordinator::handle_oauth_callback(const std::string& code,
                                                                    const std::string& state) {
  const int64_t now = current_epoch_seconds();
  auto pv = db_.consume_pending_verification(state, now);
  if (!pv.has_value() || pv->expires_at < now) {
    return {false, "This verification link is invalid or has expired. Run /bind again in Discord."};
  }

  const std::string redirect_uri = config_.public_base_url + "/oauth/callback";
  auto user_token = github_client_.exchange_oauth_code(
      config_.github_client_id, config_.github_client_secret, code, redirect_uri);
  if (!user_token.has_value()) {
    return {false, "Failed to exchange GitHub OAuth code."};
  }

  if (!github_client_.user_has_repo_write_access(*user_token, pv->repo_full_name)) {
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

  if (pv->issues_channel_id.has_value()) {
    db_.insert(ChannelRoute{pv->guild_id, pv->repo_full_name, EntityType::Issue,
                            *pv->issues_channel_id, true});
  }
  if (pv->prs_channel_id.has_value()) {
    db_.insert(ChannelRoute{pv->guild_id, pv->repo_full_name, EntityType::PullRequest,
                            *pv->prs_channel_id, true});
  }

  return {true, "Verified and bound " + pv->repo_full_name + " to your Discord server."};
}

void SyncCoordinator::handle_unbind_command(const dpp::slashcommand_t& event) {
  const auto repo_opt = get_opt_string(event, "repo");
  const std::string target = get_opt_string(event, "target").value_or("all");

  if (!repo_opt.has_value() || !is_valid_repo_slug(*repo_opt)) {
    event.reply(dpp::message("Provide a valid `owner/repo` repository.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  std::optional<EntityType> type_filter;
  if (target == "issues") {
    type_filter = EntityType::Issue;
  } else if (target == "prs") {
    type_filter = EntityType::PullRequest;
  }

  db_.delete_route(guild_id, *repo_opt, type_filter);
  db_.delete_binding_if_unused(guild_id, *repo_opt);

  event.reply(dpp::message("Unbound `" + *repo_opt + "` (" + target + ") in this server.")
                  .set_flags(dpp::m_ephemeral));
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

  const IssueState target_state = closing ? IssueState::Closed : IssueState::Open;
  if (thread_opt->state == target_state) {
    event.reply(dpp::message("This item is already **" + issue_state_to_string(target_state) + "**.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const std::optional<std::string> reason =
      (closing && thread_opt->entity_type == EntityType::Issue) ? get_opt_string(event, "reason")
                                                                : std::nullopt;

  event.thinking(false);

  thread_opt->state = target_state;
  db_.update(*thread_opt);

  json gh_payload = {
      {"guild_id", thread_opt->guild_id},
      {"repo", thread_opt->repo_full_name},
      {"number", thread_opt->number},
      {"state", issue_state_to_string(target_state)},
  };
  if (reason.has_value()) {
    gh_payload["state_reason"] = *reason;
  }
  outbox_worker_.enqueue(discord_to_github_key(thread_id), TargetPlatform::GitHub,
                         OutboxAction::SetIssueState, gh_payload.dump());

  json dc_payload = {
      {"thread_id", thread_id},
      {"guild_id", thread_opt->guild_id},
      {"archived", closing},
      {"locked", closing},
  };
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
  event.edit_original_response(dpp::message(reply_text));
}

void SyncCoordinator::handle_status_command(const dpp::slashcommand_t& event) {
  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  const auto bindings = db_.find_bindings_by_guild(guild_id);
  const auto routes = db_.find_routes_by_guild(guild_id);
  const std::size_t pending_jobs = db_.pending_job_count();
  const std::size_t failed_jobs = db_.failed_job_count(config_.outbox_max_retries);

  std::ostringstream oss;
  oss << "**GitHub Sync Status**\n";
  oss << "• Outbox queue: `" << pending_jobs << "` pending, `" << failed_jobs << "` halted\n";

  if (failed_jobs > 0) {
    const auto failed = db_.find_failed_jobs(config_.outbox_max_retries, 3);
    if (!failed.empty()) {
      oss << "\n**Recent Halted Errors:**\n";
      for (const auto& j : failed) {
        std::string err = j.last_error;
        if (err.size() > 180) {
          err.resize(177);
          err += "...";
        }
        oss << "• `#" << j.id << " " << outbox_action_to_string(j.action) << "`: " << err << "\n";
      }
    }
  }

  if (bindings.empty()) {
    oss << "• No repositories bound in this server yet. Use `/bind` to link one.";
  } else {
    oss << "\n**Bound Repositories:**\n";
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

void SyncCoordinator::handle_import_command(const dpp::slashcommand_t& event) {
  const auto repo_opt = get_opt_string(event, "repo");
  if (!repo_opt.has_value() || !is_valid_repo_slug(*repo_opt)) {
    event.reply(dpp::message("Provide a valid `owner/repo` repository.")
                    .set_flags(dpp::m_ephemeral));
    return;
  }

  const uint64_t guild_id = static_cast<uint64_t>(event.command.guild_id);
  const std::string repo = *repo_opt;
  if (!db_.find_binding(guild_id, repo).has_value()) {
    event.reply(dpp::message("Repository `" + repo + "` is not bound in this server.")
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
    event.edit_original_response(dpp::message(std::string("Import failed: ") + ex.what()));
    return;
  }

  int queued = 0;
  int skipped = 0;
  for (const auto& item : items) {
    const auto routes = db_.find_active_routes(repo, item.entity_type);
    for (const auto& route : routes) {
      if (route.guild_id != guild_id) {
        continue;
      }
      if (db_.find_thread_by_issue(repo, item.number, route.forum_channel_id).has_value()) {
        ++skipped;
        continue;
      }
      IssueOpenedEvent ev;
      ev.repo_full_name = repo;
      ev.number = item.number;
      ev.entity_type = item.entity_type;
      ev.title = item.title;
      ev.body = item.body;
      ev.author = item.author;
      ev.author_avatar_url = item.author_avatar_url;
      ev.html_url = item.html_url;
      ev.labels = item.labels;
      enqueue_github_to_discord_issue(ev, route);

      if (item.state == IssueState::Closed) {
        json close_payload = {
            {"repo", repo},
            {"number", item.number},
            {"forum_channel_id", route.forum_channel_id},
            {"archived", true},
            {"locked", true},
        };
        outbox_worker_.enqueue(github_ordering_key(repo, item.number, route.forum_channel_id),
                               TargetPlatform::Discord, OutboxAction::UpdateDiscordThread,
                               close_payload.dump());
      }
      ++queued;
    }
  }

  event.edit_original_response(dpp::message("Imported `" + repo + "`: queued `" +
                                            std::to_string(queued) + "` threads, skipped `" +
                                            std::to_string(skipped) + "` already synced."));
}

void SyncCoordinator::handle_help_command(const dpp::slashcommand_t& event) {
  const auto cmd_filter = get_opt_string(event, "command");
  std::string msg;

  if (!cmd_filter.has_value()) {
    msg =
        "**GitHub ↔ Discord Sync Bot Help**\n\n"
        "**Admin Commands** *(Manage Server required, replies are private)*\n"
        "• `/bind repo:<owner/repo> [issues_channel] [prs_channel] [auth]` — Link a repo to Forum "
        "channel(s) for Issues, PRs, or both.\n"
        "• `/unbind repo:<owner/repo> [target]` — Remove Issue, PR, or all routes.\n"
        "• `/import repo:<owner/repo> [state] [limit]` — Backfill existing Issues/PRs.\n"
        "• `/status` — View bound repos, routes, and outbox queue health.\n\n"
        "**Thread Commands** *(inside synced Forum threads)*\n"
        "• `/close [reason]` — Close the linked Issue/PR and archive the thread.\n"
        "• `/reopen` — Reopen the linked Issue/PR and unarchive the thread.\n"
        "• `/help [command]` — Show this guide.\n\n"
        "**How Sync Works**\n"
        "• New GitHub Issues/PRs create Forum threads; replies sync both ways (with GitHub author "
        "name & avatar via channel webhook when `Manage Webhooks` is granted).\n"
        "• Creating a post in an Issues-enabled Forum creates a GitHub Issue; edits, deletions, "
        "closures, and Forum tags ↔ GitHub labels stay mirrored.";
  } else if (*cmd_filter == "bind") {
    msg =
        "**/bind** `repo:<owner/repo>` `[issues_channel:#forum]` `[prs_channel:#forum]` "
        "`[auth:app|pat]`\n"
        "Links a repository to separate Forum channels (one for Issues, one for PRs) or the same "
        "Forum channel for both. In GitHub App mode, you'll get a private OAuth link to verify "
        "write access.";
  } else if (*cmd_filter == "unbind") {
    msg = "**/unbind** `repo:<owner/repo>` `[target:all|issues|prs]`\nRemoves routing for the repo.";
  } else if (*cmd_filter == "close") {
    msg = "**/close** `[reason:completed|not_planned]`\nCloses the linked Issue/PR on GitHub and "
          "archives/locks the Discord thread.";
  } else if (*cmd_filter == "reopen") {
    msg = "**/reopen**\nReopens the linked Issue/PR on GitHub and unarchives/unlocks this thread.";
  } else if (*cmd_filter == "status") {
    msg = "**/status**\nDisplays all bound repositories, active Forum routes, and outbox queue depth.";
  } else if (*cmd_filter == "import") {
    msg = "**/import** `repo:<owner/repo>` `[state:open|closed|all]` `[limit:1-100]`\nQueues "
          "existing GitHub Issues/PRs into the outbox worker.";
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

  bool issues_enabled = false;
  bool prs_enabled = false;
  std::string repo;
  for (const auto& r : routes) {
    if (!r.enabled) continue;
    repo = r.repo_full_name;
    if (r.entity_type == EntityType::Issue) issues_enabled = true;
    if (r.entity_type == EntityType::PullRequest) prs_enabled = true;
  }

  if (!issues_enabled && prs_enabled) {
    json notice = {
        {"thread_id", event.thread_id},
        {"content",
         "Pull Requests must be opened directly on GitHub (`" + repo +
             "`). Archiving this thread."},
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
    return;
  }

  if (issues_enabled && !repo.empty()) {
    std::lock_guard<std::mutex> lock(pending_mtx_);
    pending_thread_creates_[event.thread_id] = PendingThreadCreate{
        event.guild_id, event.forum_channel_id, repo, event.name, event.applied_tags};
    creating_threads_.insert(event.thread_id);
  }
}

void SyncCoordinator::on_discord_message_create(const DiscordMessageEvent& event) {
  if (event.is_bot || event.webhook_id.has_value()) {
    return;
  }

  DiscordToGitHubContext md_ctx;
  md_ctx.resolve_username = [this](uint64_t id) { return discord_adapter_.resolve_username(id); };
  md_ctx.resolve_channel_name = [this](uint64_t id) {
    return discord_adapter_.resolve_channel_name(id);
  };
  md_ctx.resolve_role_name = [this](uint64_t id) { return discord_adapter_.resolve_role_name(id); };
  md_ctx.attachments = event.attachments;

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

    const std::string translated = MarkdownTranslator::discord_to_github(event.content, md_ctx);
    const std::string gh_body =
        translated + "\n\n---\n*Opened via Discord by **" + event.author_username + "***";
    const auto forum_tags = discord_adapter_.get_forum_tags(pending->forum_channel_id);
    const auto labels = tag_mapper_.discord_tags_to_github_labels(
        pending->forum_channel_id, pending->applied_tags, forum_tags);

    json payload = {
        {"guild_id", pending->guild_id},
        {"forum_channel_id", pending->forum_channel_id},
        {"thread_id", event.channel_id},
        {"starter_message_id", event.message_id},
        {"repo", pending->repo_full_name},
        {"title", pending->title},
        {"body", gh_body},
        {"labels", labels},
        {"applied_tags_json", TagSyncMapper::serialize_tags_json(pending->applied_tags)},
        {"content_hash", MarkdownTranslator::content_hash(gh_body)},
    };
    outbox_worker_.enqueue(discord_to_github_key(event.channel_id), TargetPlatform::GitHub,
                           OutboxAction::CreateIssue, payload.dump());
    return;
  }

  auto thread_opt = db_.find_thread_by_id(event.channel_id);
  bool is_creating = false;
  if (!thread_opt.has_value()) {
    std::lock_guard<std::mutex> lock(pending_mtx_);
    is_creating = creating_threads_.count(event.channel_id) > 0;
  }
  if (!thread_opt.has_value() && !is_creating) {
    return;
  }

  const std::string translated = MarkdownTranslator::discord_to_github(event.content, md_ctx);
  if (translated.empty()) {
    return;
  }
  const std::string gh_comment =
      "**" + event.author_username + "** on Discord:\n\n" + translated;

  if (thread_opt.has_value()) {
    SyncedMessage rec;
    rec.discord_message_id = event.message_id;
    rec.thread_id = event.channel_id;
    rec.is_starter = false;
    rec.content_hash = MarkdownTranslator::content_hash(gh_comment);
    db_.insert(rec);
  }

  json payload = {
      {"thread_id", event.channel_id},
      {"discord_message_id", event.message_id},
      {"body", gh_comment},
      {"content_hash", MarkdownTranslator::content_hash(gh_comment)},
  };
  outbox_worker_.enqueue(discord_to_github_key(event.channel_id), TargetPlatform::GitHub,
                         OutboxAction::CreateComment, payload.dump());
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
  if (!thread_opt.has_value()) {
    return;
  }

  DiscordToGitHubContext md_ctx;
  md_ctx.resolve_username = [this](uint64_t id) { return discord_adapter_.resolve_username(id); };
  md_ctx.resolve_channel_name = [this](uint64_t id) {
    return discord_adapter_.resolve_channel_name(id);
  };
  md_ctx.resolve_role_name = [this](uint64_t id) { return discord_adapter_.resolve_role_name(id); };
  md_ctx.attachments = event.attachments;

  const std::string translated = MarkdownTranslator::discord_to_github(event.content, md_ctx);
  const std::string gh_text =
      msg_opt->is_starter
          ? (translated + "\n\n---\n*Opened via Discord by **" + event.author_username + "***")
          : ("**" + event.author_username + "** on Discord:\n\n" + translated);
  const std::string new_hash = MarkdownTranslator::content_hash(gh_text);
  if (new_hash == msg_opt->content_hash) {
    return;
  }

  msg_opt->content_hash = new_hash;
  db_.update(*msg_opt);

  if (msg_opt->is_starter) {
    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"number", thread_opt->number},
        {"body", gh_text},
    };
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::EditIssueOrStarter, payload.dump());
  } else if (msg_opt->github_comment_id.has_value()) {
    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"comment_id", *msg_opt->github_comment_id},
        {"body", gh_text},
    };
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::EditComment, payload.dump());
  }
}

void SyncCoordinator::on_discord_message_delete(const DiscordMessageDeleteEvent& event) {
  auto msg_opt = db_.find_message_by_discord_id(event.message_id);
  if (!msg_opt.has_value() || msg_opt->is_starter) {
    return;
  }
  auto thread_opt = db_.find_thread_by_id(msg_opt->thread_id);
  db_.delete_message(event.message_id);

  if (thread_opt.has_value() && msg_opt->github_comment_id.has_value()) {
    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"comment_id", *msg_opt->github_comment_id},
    };
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::DeleteComment, payload.dump());
  }
}

void SyncCoordinator::on_discord_thread_update(const DiscordThreadEvent& event) {
  auto thread_opt = db_.find_thread_by_id(event.thread_id);
  if (!thread_opt.has_value()) {
    return;
  }

  bool dirty = false;
  const IssueState desired_state = event.archived ? IssueState::Closed : IssueState::Open;
  if (desired_state != thread_opt->state) {
    thread_opt->state = desired_state;
    dirty = true;

    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"number", thread_opt->number},
        {"state", issue_state_to_string(desired_state)},
    };
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::SetIssueState, payload.dump());
  }

  if (!event.name.empty() && event.name != thread_opt->title) {
    thread_opt->title = event.name;
    dirty = true;

    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"number", thread_opt->number},
        {"title", strip_issue_prefix(event.name, thread_opt->number)},
    };
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::EditIssueOrStarter, payload.dump());
  }

  const auto prev_tags = TagSyncMapper::parse_tags_json(thread_opt->applied_tags_json);
  if (!TagSyncMapper::tag_sets_equal(event.applied_tags, prev_tags)) {
    thread_opt->applied_tags_json = TagSyncMapper::serialize_tags_json(event.applied_tags);
    dirty = true;

    const auto forum_tags = discord_adapter_.get_forum_tags(thread_opt->forum_channel_id);
    const auto labels = tag_mapper_.discord_tags_to_github_labels(
        thread_opt->forum_channel_id, event.applied_tags, forum_tags);
    json payload = {
        {"guild_id", thread_opt->guild_id},
        {"repo", thread_opt->repo_full_name},
        {"number", thread_opt->number},
        {"labels", labels},
    };
    outbox_worker_.enqueue(discord_to_github_key(thread_opt->thread_id), TargetPlatform::GitHub,
                           OutboxAction::SyncLabels, payload.dump());
  }

  if (dirty) {
    db_.update(*thread_opt);
  }
}

void SyncCoordinator::handle_sync_event(SyncEvent event) {
  std::visit(
      [this](const auto& ev) {
        using T = std::decay_t<decltype(ev)>;
        if constexpr (std::is_same_v<T, IssueOpenedEvent>) {
          handle_issue_opened(ev);
        } else if constexpr (std::is_same_v<T, IssueEditedEvent>) {
          handle_issue_edited(ev);
        } else if constexpr (std::is_same_v<T, IssueStateChangedEvent>) {
          handle_issue_state_changed(ev);
        } else if constexpr (std::is_same_v<T, IssueLabelsChangedEvent>) {
          handle_issue_labels_changed(ev);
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

std::string SyncCoordinator::format_thread_title(uint64_t guild_id,
                                                 const std::string& repo_full_name,
                                                 EntityType type,
                                                 int number,
                                                 const std::string& raw_title) {
  bool shared_forum = false;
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

  std::string prefix;
  if (shared_forum) {
    prefix = (type == EntityType::PullRequest ? "[PR #" : "[Issue #") + std::to_string(number) +
             "] ";
  } else {
    prefix = "[#" + std::to_string(number) + "] ";
  }

  std::string title = prefix + raw_title;
  if (title.size() > 100) {
    title.resize(97);
    title += "...";
  }
  return title;
}

void SyncCoordinator::enqueue_github_to_discord_issue(const IssueOpenedEvent& ev,
                                                      const ChannelRoute& route) {
  const std::string formatted_title =
      format_thread_title(route.guild_id, ev.repo_full_name, ev.entity_type, ev.number, ev.title);

  const std::string translated =
      MarkdownTranslator::github_to_discord(ev.body, GitHubToDiscordContext{ev.repo_full_name});
  const std::string header = "**" + ev.author + "** opened on GitHub" +
                             (ev.html_url.empty() ? "" : " ([View](" + ev.html_url + "))") +
                             ":\n\n";
  const std::string full_body =
      header + (translated.empty() ? "*No description provided.*" : translated);
  const std::string starter_body =
      MarkdownTranslator::truncate_for_discord(full_body, ev.html_url);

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
      {"body", starter_body},
      {"applied_tags", tag_ids},
      {"content_hash", MarkdownTranslator::content_hash(starter_body)},
  };
  outbox_worker_.enqueue(github_ordering_key(ev.repo_full_name, ev.number, route.forum_channel_id),
                         TargetPlatform::Discord, OutboxAction::CreateThread, payload.dump());
}

void SyncCoordinator::handle_issue_opened(const IssueOpenedEvent& ev) {
  if (ev.installation_id.has_value()) {
    db_.upsert_repo_installation(ev.repo_full_name, *ev.installation_id);
  }
  const auto routes = db_.find_active_routes(ev.repo_full_name, ev.entity_type);
  for (const auto& route : routes) {
    if (db_.find_thread_by_issue(ev.repo_full_name, ev.number, route.forum_channel_id).has_value()) {
      continue;
    }
    enqueue_github_to_discord_issue(ev, route);
  }
}

void SyncCoordinator::handle_issue_edited(const IssueEditedEvent& ev) {
  const auto threads = db_.find_threads_by_issue(ev.repo_full_name, ev.number);
  for (auto th : threads) {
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

    if (auto starter = db_.find_starter_message(th.thread_id)) {
      const std::string translated =
          MarkdownTranslator::github_to_discord(ev.body, GitHubToDiscordContext{ev.repo_full_name});
      const std::string body = MarkdownTranslator::truncate_for_discord(
          translated.empty() ? "*No description provided.*" : translated);
      const std::string new_hash = MarkdownTranslator::content_hash(body);
      if (new_hash != starter->content_hash) {
        starter->content_hash = new_hash;
        db_.update(*starter);
        json payload = {
            {"thread_id", th.thread_id},
            {"forum_channel_id", th.forum_channel_id},
            {"discord_message_id", starter->discord_message_id},
            {"body", body},
        };
        if (starter->webhook_id.has_value()) {
          payload["webhook_id"] = *starter->webhook_id;
        }
        outbox_worker_.enqueue(
            github_ordering_key(ev.repo_full_name, ev.number, th.forum_channel_id),
            TargetPlatform::Discord, OutboxAction::EditDiscordMessage, payload.dump());
      }
    }
  }
}

void SyncCoordinator::handle_issue_state_changed(const IssueStateChangedEvent& ev) {
  const auto threads = db_.find_threads_by_issue(ev.repo_full_name, ev.number);
  for (auto th : threads) {
    if (th.state == ev.new_state) {
      continue;
    }
    th.state = ev.new_state;
    db_.update(th);

    const bool closed = (ev.new_state == IssueState::Closed);
    std::string notice = (ev.entity_type == EntityType::PullRequest ? "Pull Request #" : "Issue #") +
                         std::to_string(ev.number) + " was **" +
                         issue_state_to_string(ev.new_state) + "**";
    if (closed && ev.state_reason.has_value() && !ev.state_reason->empty()) {
      notice += " as `" + *ev.state_reason + "`";
    }
    if (!ev.actor.empty()) {
      notice += " by **" + ev.actor + "**";
    }
    notice += " on GitHub.";

    json msg_payload = {
        {"thread_id", th.thread_id},
        {"forum_channel_id", th.forum_channel_id},
        {"content", notice},
    };
    outbox_worker_.enqueue(github_ordering_key(ev.repo_full_name, ev.number, th.forum_channel_id),
                           TargetPlatform::Discord, OutboxAction::PostDiscordMessage,
                           msg_payload.dump());

    json thread_payload = {
        {"thread_id", th.thread_id},
        {"guild_id", th.guild_id},
        {"archived", closed},
        {"locked", closed},
    };
    outbox_worker_.enqueue(github_ordering_key(ev.repo_full_name, ev.number, th.forum_channel_id),
                           TargetPlatform::Discord, OutboxAction::UpdateDiscordThread,
                           thread_payload.dump());
  }
}

void SyncCoordinator::handle_issue_labels_changed(const IssueLabelsChangedEvent& ev) {
  const auto threads = db_.find_threads_by_issue(ev.repo_full_name, ev.number);
  for (auto th : threads) {
    const auto forum_tags = discord_adapter_.get_forum_tags(th.forum_channel_id);
    const auto new_tags = tag_mapper_.github_labels_to_discord_tags(
        th.forum_channel_id, ev.labels, forum_tags,
        [this](uint64_t fid, const std::string& label) {
          return discord_adapter_.create_forum_tag(fid, label);
        });

    const auto existing_tags = TagSyncMapper::parse_tags_json(th.applied_tags_json);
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
  }
}

void SyncCoordinator::handle_comment_created(const CommentCreatedEvent& ev) {
  if (!db_.find_messages_by_github_id(ev.comment_id).empty()) {
    return;
  }

  const auto routes = db_.find_active_routes(ev.repo_full_name, ev.entity_type);
  const std::string translated =
      MarkdownTranslator::github_to_discord(ev.body, GitHubToDiscordContext{ev.repo_full_name});
  const auto chunks = MarkdownTranslator::split_for_discord(
      translated.empty() ? "*Empty comment.*" : translated);

  for (const auto& route : routes) {
    for (std::size_t idx = 0; idx < chunks.size(); ++idx) {
      json payload = {
          {"repo", ev.repo_full_name},
          {"number", ev.number},
          {"forum_channel_id", route.forum_channel_id},
          {"content", chunks[idx]},
          {"author", ev.author},
          {"author_avatar_url", ev.author_avatar_url},
          {"content_hash", MarkdownTranslator::content_hash(chunks[idx])},
      };
      if (idx == 0) {
        payload["github_comment_id"] = ev.comment_id;
      }
      outbox_worker_.enqueue(
          github_ordering_key(ev.repo_full_name, ev.number, route.forum_channel_id),
          TargetPlatform::Discord, OutboxAction::PostDiscordMessage, payload.dump());
    }
  }
}

void SyncCoordinator::handle_comment_edited(const CommentEditedEvent& ev) {
  const auto msgs = db_.find_messages_by_github_id(ev.comment_id);
  for (auto msg : msgs) {
    auto th_opt = db_.find_thread_by_id(msg.thread_id);
    if (!th_opt.has_value()) {
      continue;
    }
    const std::string translated =
        MarkdownTranslator::github_to_discord(ev.body, GitHubToDiscordContext{ev.repo_full_name});
    const std::string truncated = MarkdownTranslator::truncate_for_discord(translated);
    const std::string new_hash = MarkdownTranslator::content_hash(truncated);
    if (new_hash == msg.content_hash) {
      continue;
    }

    msg.content_hash = new_hash;
    db_.update(msg);

    json payload = {
        {"thread_id", msg.thread_id},
        {"forum_channel_id", th_opt->forum_channel_id},
        {"discord_message_id", msg.discord_message_id},
        {"body", msg.webhook_id.has_value() ? truncated
                                            : ("**" + ev.author + "** on GitHub:\n" + truncated)},
    };
    if (msg.webhook_id.has_value()) {
      payload["webhook_id"] = *msg.webhook_id;
    }
    outbox_worker_.enqueue(
        github_ordering_key(ev.repo_full_name, ev.number, th_opt->forum_channel_id),
        TargetPlatform::Discord, OutboxAction::EditDiscordMessage, payload.dump());
  }
}

void SyncCoordinator::handle_comment_deleted(const CommentDeletedEvent& ev) {
  const auto msgs = db_.find_messages_by_github_id(ev.comment_id);
  for (const auto& msg : msgs) {
    auto th_opt = db_.find_thread_by_id(msg.thread_id);
    db_.delete_message(msg.discord_message_id);
    if (!th_opt.has_value()) {
      continue;
    }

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
  const std::string repo = p.value("repo", "");
  const std::string title = p.value("title", "");
  const std::string body = p.value("body", "");
  const std::vector<std::string> labels = p.value("labels", std::vector<std::string>{});

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  auto res = github_client_.create_issue(repo, title, body, labels, mode, inst_id);
  if (!res.http.is_success()) {
    return map_github_failure(res.http, auth_provider_, inst_id);
  }

  SyncedThread th;
  th.thread_id = thread_id;
  th.guild_id = guild_id;
  th.forum_channel_id = forum_id;
  th.repo_full_name = repo;
  th.number = res.issue_number;
  th.entity_type = EntityType::Issue;
  th.state = IssueState::Open;
  th.title = title;
  th.applied_tags_json = p.value("applied_tags_json", "[]");
  db_.insert(th);

  SyncedMessage starter;
  starter.discord_message_id = starter_id;
  starter.thread_id = thread_id;
  starter.is_starter = true;
  starter.content_hash = p.value("content_hash", "");
  db_.insert(starter);

  {
    std::lock_guard<std::mutex> lock(pending_mtx_);
    creating_threads_.erase(thread_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_create_comment(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t thread_id = p.value<uint64_t>("thread_id", 0);
  const uint64_t discord_msg_id = p.value<uint64_t>("discord_message_id", 0);
  const std::string body = p.value("body", "");

  auto th_opt = db_.find_thread_by_id(thread_id);
  if (!th_opt.has_value()) {
    return JobExecutionResult::permanent_error("Thread not linked to any GitHub issue");
  }

  const auto [mode, inst_id] = resolve_repo_auth(th_opt->guild_id, th_opt->repo_full_name);
  auto res = github_client_.create_comment(th_opt->repo_full_name, th_opt->number, body, mode, inst_id);
  if (!res.http.is_success()) {
    return map_github_failure(res.http, auth_provider_, inst_id);
  }

  SyncedMessage msg;
  msg.discord_message_id = discord_msg_id;
  msg.thread_id = thread_id;
  msg.github_comment_id = res.comment_id;
  msg.is_starter = false;
  msg.content_hash = p.value("content_hash", "");
  db_.insert(msg);
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_edit_issue_or_starter(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const std::string repo = p.value("repo", "");
  const int number = p.value("number", 0);
  std::optional<std::string> title;
  std::optional<std::string> body;
  if (p.contains("title") && p["title"].is_string()) title = p["title"].get<std::string>();
  if (p.contains("body") && p["body"].is_string()) body = p["body"].get<std::string>();

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  auto res = github_client_.edit_issue(repo, number, title, body, mode, inst_id);
  if (!res.is_success()) {
    return map_github_failure(res, auth_provider_, inst_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_edit_comment(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const std::string repo = p.value("repo", "");
  const int64_t comment_id = p.value<int64_t>("comment_id", 0);
  const std::string body = p.value("body", "");

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  auto res = github_client_.edit_comment(repo, comment_id, body, mode, inst_id);
  if (!res.is_success()) {
    return map_github_failure(res, auth_provider_, inst_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_delete_comment(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const std::string repo = p.value("repo", "");
  const int64_t comment_id = p.value<int64_t>("comment_id", 0);

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  auto res = github_client_.delete_comment(repo, comment_id, mode, inst_id);
  if (!res.is_success() && res.status != 404) {
    return map_github_failure(res, auth_provider_, inst_id);
  }
  return JobExecutionResult::ok();
}

JobExecutionResult SyncCoordinator::run_set_issue_state(const OutboxJob& job) {
  auto p = json::parse(job.payload_json, nullptr, false);
  if (p.is_discarded()) return JobExecutionResult::permanent_error("Invalid JSON");

  const uint64_t guild_id = p.value<uint64_t>("guild_id", 0);
  const std::string repo = p.value("repo", "");
  const int number = p.value("number", 0);
  const IssueState state = issue_state_from_string(p.value("state", "open"));
  std::optional<std::string> reason;
  if (p.contains("state_reason") && p["state_reason"].is_string()) {
    reason = p["state_reason"].get<std::string>();
  }

  const auto [mode, inst_id] = resolve_repo_auth(guild_id, repo);
  auto res = github_client_.set_issue_state(repo, number, state, reason, mode, inst_id);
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
  const std::string body = p.value("body", "");
  const std::vector<uint64_t> tags = p.value("applied_tags", std::vector<uint64_t>{});

  if (db_.find_thread_by_issue(repo, number, forum_id).has_value()) {
    return JobExecutionResult::ok();
  }

  auto res = discord_adapter_.create_forum_thread(forum_id, title, body, tags);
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
  db_.insert(th);

  if (res.starter_message_id != 0) {
    SyncedMessage starter;
    starter.discord_message_id = res.starter_message_id;
    starter.thread_id = res.thread_id;
    starter.is_starter = true;
    starter.content_hash = p.value("content_hash", "");
    db_.insert(starter);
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

  const std::string content = p.value("content", "");
  const std::string author = p.value("author", "");
  const std::string avatar_url = p.value("author_avatar_url", "");

  DiscordMessageResult res;
  std::optional<uint64_t> used_webhook_id;

  if (!author.empty() && forum_id != 0) {
    if (auto wh = discord_adapter_.get_or_create_forum_webhook(forum_id, db_)) {
      res = discord_adapter_.execute_webhook_in_thread(*wh, thread_id, content, author, avatar_url);
      if (res.webhook_missing) {
        db_.delete_forum_webhook(forum_id);
        if (auto recreated = discord_adapter_.get_or_create_forum_webhook(forum_id, db_)) {
          res = discord_adapter_.execute_webhook_in_thread(*recreated, thread_id, content, author,
                                                           avatar_url);
          if (res.ok) {
            used_webhook_id = recreated->webhook_id;
          }
        }
      } else if (res.ok) {
        used_webhook_id = wh->webhook_id;
      }
    }
  }

  if (!res.ok && !res.retryable) {
    const std::string fallback_content =
        author.empty() ? content : ("**" + author + "** on GitHub:\n" + content);
    res = discord_adapter_.post_message(thread_id, fallback_content);
  }

  if (!res.ok) {
    return res.retryable ? JobExecutionResult::retry(res.error_message, res.retry_after_seconds)
                         : JobExecutionResult::permanent_error(res.error_message);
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
  const std::string body = p.value("body", "");

  DiscordSimpleResult res;
  if (p.contains("webhook_id") && forum_id != 0) {
    if (auto wh = db_.find_forum_webhook(forum_id)) {
      res = discord_adapter_.edit_webhook_message_in_thread(*wh, thread_id, message_id, body);
    } else {
      return JobExecutionResult::permanent_error("Forum webhook missing for webhook message edit");
    }
  } else {
    res = discord_adapter_.edit_message(thread_id, message_id, body);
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

  DiscordSimpleResult res;
  if (p.contains("webhook_id") && forum_id != 0) {
    if (auto wh = db_.find_forum_webhook(forum_id)) {
      res = discord_adapter_.delete_webhook_message_in_thread(*wh, thread_id, message_id);
    } else {
      res = discord_adapter_.delete_message(thread_id, message_id);
    }
  } else {
    res = discord_adapter_.delete_message(thread_id, message_id);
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

  auto res = discord_adapter_.edit_thread(thread_id, guild_id, name, archived, locked, tags);
  if (!res.ok) {
    return res.retryable ? JobExecutionResult::retry(res.error_message, res.retry_after_seconds)
                         : JobExecutionResult::permanent_error(res.error_message);
  }
  return JobExecutionResult::ok();
}

}  // namespace syncbot
