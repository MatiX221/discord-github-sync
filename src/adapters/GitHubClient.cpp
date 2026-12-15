#include "adapters/GitHubClient.hpp"

#include <dpp/dpp.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <dpp/nlohmann/json.hpp>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "auth/IGitHubAuthProvider.hpp"
#include "logging/Logger.hpp"
#include "models/ChannelRoute.hpp"
#include "models/RepoBinding.hpp"
#include "models/SyncedTypes.hpp"

namespace syncbot {

namespace {

using json = nlohmann::json;

constexpr std::chrono::seconds kHttpTimeout{25};
constexpr const char* kGitHubApiVersion = "2022-11-28";
constexpr const char* kUserAgent = "discord-github-sync/0.1";

int64_t current_epoch_seconds() {
  return std::chrono::duration_cast<std::chrono::seconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::optional<int64_t> parse_int64_str(const std::string& s) {
  if (s.empty()) {
    return std::nullopt;
  }
  try {
    std::size_t idx = 0;
    int64_t val = std::stoll(s, &idx);
    if (idx != s.size()) {
      return std::nullopt;
    }
    return val;
  } catch (...) {
    return std::nullopt;
  }
}

std::optional<int64_t> extract_retry_after(const dpp::http_request_completion_t& res) {
  std::optional<int64_t> rate_remaining;
  std::optional<int64_t> rate_reset;
  for (const auto& [k, v] : res.headers) {
    const std::string key = to_lower_ascii(k);
    if (key == "retry-after") {
      if (auto sec = parse_int64_str(v); sec.has_value() && *sec > 0) {
        return sec;
      }
    } else if (key == "x-ratelimit-remaining") {
      rate_remaining = parse_int64_str(v);
    } else if (key == "x-ratelimit-reset") {
      rate_reset = parse_int64_str(v);
    }
  }

  if (rate_remaining.has_value() && *rate_remaining == 0 && rate_reset.has_value()) {
    const int64_t delta = *rate_reset - current_epoch_seconds();
    if (delta > 0) {
      return delta + 1;
    }
  }
  return std::nullopt;
}

bool is_valid_repo_name(std::string_view repo) {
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

}  // namespace

GitHubClient::GitHubClient(dpp::cluster& cluster, IGitHubAuthProvider& auth_provider)
    : cluster_(cluster), auth_provider_(auth_provider) {
}

GitHubHttpResult GitHubClient::request_raw(const std::string& url, dpp::http_method method,
                                           const std::string& body,
                                           const std::multimap<std::string, std::string>& headers) {
  auto promise = std::make_shared<std::promise<GitHubHttpResult>>();
  auto future = promise->get_future();

  cluster_.request(
      url, method,
      [promise](const dpp::http_request_completion_t& res) {
        GitHubHttpResult out;
        out.status = static_cast<int>(res.status);
        out.body = res.body;
        out.retry_after_seconds = extract_retry_after(res);
        if (res.error != dpp::h_success && out.status == 0) {
          out.error_message = "HTTP transport error";
        } else if (out.status >= 400) {
          out.error_message = "HTTP " + std::to_string(out.status);
        }
        try {
          promise->set_value(std::move(out));
        } catch (const std::future_error&) {
        }
      },
      body, "application/json", headers);

  if (future.wait_for(kHttpTimeout) != std::future_status::ready) {
    Logger::warn("[github] HTTP request timed out: " + url);
    GitHubHttpResult timeout_res;
    timeout_res.status = 0;
    timeout_res.error_message = "GitHub HTTP request timed out";
    return timeout_res;
  }
  GitHubHttpResult result = future.get();
  if (result.status == 0 || result.status == 429 || result.status >= 500) {
    Logger::warn("[github] Request failed (" + std::to_string(result.status) + ", " +
                 result.error_message + "): " + url);
  } else if (result.status >= 400) {
    Logger::debug("[github] HTTP " + std::to_string(result.status) + " for " + url);
  }
  return result;
}

GitHubHttpResult GitHubClient::request_authed(
    const std::string& repo_full_name, const std::string& path, dpp::http_method method,
    const std::string& body, std::optional<AuthMode> mode, std::optional<int64_t> installation_id,
    const std::optional<std::string>& user_token_override) {
  if (!is_valid_repo_name(repo_full_name)) {
    Logger::warn("[github] Rejected request for invalid repository name: " + repo_full_name);
    GitHubHttpResult invalid;
    invalid.status = 400;
    invalid.error_message = "Invalid repository name: " + repo_full_name;
    return invalid;
  }

  std::string auth_hdr;
  if (user_token_override.has_value() && !user_token_override->empty()) {
    auth_hdr = "Bearer " + *user_token_override;
  } else {
    AuthHeaderResult auth = auth_provider_.get_auth_header(repo_full_name, mode, installation_id);
    auth_hdr = std::move(auth.authorization_header);
  }
  std::multimap<std::string, std::string> headers = {
      {"Authorization", std::move(auth_hdr)},
      {"Accept", "application/vnd.github+json"},
      {"X-GitHub-Api-Version", kGitHubApiVersion},
      {"User-Agent", kUserAgent},
  };

  return request_raw("https://api.github.com" + path, method, body, headers);
}

std::pair<int, std::string> GitHubClient::exchange_installation_token(const std::string& url,
                                                                      const std::string& bearer_jwt,
                                                                      const std::string& body) {
  std::multimap<std::string, std::string> headers = {
      {"Authorization", "Bearer " + bearer_jwt},
      {"Accept", "application/vnd.github+json"},
      {"X-GitHub-Api-Version", kGitHubApiVersion},
      {"User-Agent", kUserAgent},
  };
  GitHubHttpResult res = request_raw(url, dpp::m_post, body, headers);
  return {res.status, res.body};
}

std::optional<int64_t> GitHubClient::fetch_repo_installation_id(const std::string& repo_full_name,
                                                                const std::string& bearer_jwt) {
  if (!is_valid_repo_name(repo_full_name) || bearer_jwt.empty()) {
    return std::nullopt;
  }
  std::multimap<std::string, std::string> headers = {
      {"Authorization", "Bearer " + bearer_jwt},
      {"Accept", "application/vnd.github+json"},
      {"X-GitHub-Api-Version", kGitHubApiVersion},
      {"User-Agent", kUserAgent},
  };
  GitHubHttpResult res = request_raw(
      "https://api.github.com/repos/" + repo_full_name + "/installation", dpp::m_get, "", headers);
  if (!res.is_success()) {
    Logger::debug("[github] No installation found for " + repo_full_name + " (HTTP " +
                  std::to_string(res.status) + ")");
    return std::nullopt;
  }
  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.contains("id") || !parsed["id"].is_number_integer()) {
    Logger::warn("[github] Invalid installation payload for " + repo_full_name);
    return std::nullopt;
  }
  const int64_t inst_id = parsed["id"].get<int64_t>();
  Logger::debug("[github] Resolved installation " + std::to_string(inst_id) + " for " +
                repo_full_name);
  return inst_id;
}

GitHubRepoCheck GitHubClient::verify_repo(const std::string& repo_full_name,
                                          std::optional<AuthMode> preferred_mode,
                                          std::optional<int64_t> installation_id) {
  GitHubRepoCheck check;
  try {
    GitHubHttpResult res = request_authed(repo_full_name, "/repos/" + repo_full_name, dpp::m_get,
                                          "", preferred_mode, installation_id);
    check.http_status = res.status;
    if (!res.is_success()) {
      check.error_message =
          res.error_message.empty() ? "Failed to verify repository" : res.error_message;
      Logger::warn("[github] verify_repo failed for " + repo_full_name + ": " +
                   check.error_message);
      return check;
    }

    auto parsed = json::parse(res.body, nullptr, false);
    check.ok = true;
    if (!parsed.is_discarded() && parsed.contains("permissions") &&
        parsed["permissions"].is_object()) {
      const auto& perms = parsed["permissions"];
      check.has_write_access = perms.value("admin", false) || perms.value("maintain", false) ||
                               perms.value("push", false);
    } else {
      // GitHub App installation tokens may omit the "permissions" object on /repos/{owner}/{repo}
      check.has_write_access = true;
    }
    return check;
  } catch (const std::exception& ex) {
    check.error_message = ex.what();
    Logger::warn("[github] verify_repo exception for " + repo_full_name + ": " + ex.what());
    return check;
  }
}

GitHubIssueCreateResult GitHubClient::create_issue(
    const std::string& repo_full_name, const std::string& title, const std::string& body,
    const std::vector<std::string>& labels, std::optional<AuthMode> mode,
    std::optional<int64_t> installation_id, const std::optional<std::string>& user_token_override) {
  json payload = {
      {"title", title},
      {"body", body},
  };
  if (!labels.empty()) {
    payload["labels"] = labels;
  }

  GitHubIssueCreateResult out;
  out.http = request_authed(repo_full_name, "/repos/" + repo_full_name + "/issues", dpp::m_post,
                            payload.dump(), mode, installation_id, user_token_override);
  if (out.http.is_success()) {
    auto parsed = json::parse(out.http.body, nullptr, false);
    if (!parsed.is_discarded()) {
      out.issue_number = parsed.value("number", 0);
      out.html_url = parsed.value("html_url", "");
      Logger::debug("[github] Created issue #" + std::to_string(out.issue_number) + " in " +
                    repo_full_name);
    } else {
      Logger::warn("[github] create_issue succeeded but response JSON was invalid for " +
                   repo_full_name);
    }
  }
  return out;
}

GitHubHttpResult GitHubClient::edit_issue(const std::string& repo_full_name, int number,
                                          const std::optional<std::string>& title,
                                          const std::optional<std::string>& body,
                                          std::optional<AuthMode> mode,
                                          std::optional<int64_t> installation_id,
                                          const std::optional<std::string>& user_token_override) {
  json payload = json::object();
  if (title.has_value()) {
    payload["title"] = *title;
  }
  if (body.has_value()) {
    payload["body"] = *body;
  }
  return request_authed(repo_full_name,
                        "/repos/" + repo_full_name + "/issues/" + std::to_string(number),
                        dpp::m_patch, payload.dump(), mode, installation_id, user_token_override);
}

GitHubHttpResult GitHubClient::set_issue_state(
    const std::string& repo_full_name, int number, IssueState state,
    const std::optional<std::string>& state_reason, std::optional<AuthMode> mode,
    std::optional<int64_t> installation_id, const std::optional<std::string>& user_token_override) {
  json payload = {
      {"state", issue_state_to_string(state)},
  };
  if (state == IssueState::Closed && state_reason.has_value() && !state_reason->empty()) {
    payload["state_reason"] = *state_reason;
  } else if (state == IssueState::Open) {
    payload["state_reason"] = "reopened";
  }

  return request_authed(repo_full_name,
                        "/repos/" + repo_full_name + "/issues/" + std::to_string(number),
                        dpp::m_patch, payload.dump(), mode, installation_id, user_token_override);
}

GitHubHttpResult GitHubClient::set_issue_labels(const std::string& repo_full_name, int number,
                                                const std::vector<std::string>& labels,
                                                std::optional<AuthMode> mode,
                                                std::optional<int64_t> installation_id) {
  json payload = {{"labels", labels}};
  return request_authed(
      repo_full_name, "/repos/" + repo_full_name + "/issues/" + std::to_string(number) + "/labels",
      dpp::m_put, payload.dump(), mode, installation_id);
}

std::optional<std::vector<std::string>> GitHubClient::get_issue_labels(
    const std::string& repo_full_name, int number, std::optional<AuthMode> mode,
    std::optional<int64_t> installation_id) {
  GitHubHttpResult res = request_authed(
      repo_full_name, "/repos/" + repo_full_name + "/issues/" + std::to_string(number) + "/labels",
      dpp::m_get, "", mode, installation_id);
  if (!res.is_success()) {
    return std::nullopt;
  }
  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_array()) {
    return std::nullopt;
  }
  std::vector<std::string> labels;
  for (const auto& lbl : parsed) {
    if (lbl.is_object() && lbl.contains("name") && lbl["name"].is_string()) {
      labels.push_back(lbl["name"].get<std::string>());
    }
  }
  return labels;
}

std::optional<int> GitHubClient::find_duplicate_canonical_issue(
    const std::string& repo_full_name, int number, std::optional<AuthMode> mode,
    std::optional<int64_t> installation_id) {
  if (!is_valid_repo_name(repo_full_name) || number <= 0) {
    return std::nullopt;
  }
  const auto slash = repo_full_name.find('/');
  const std::string owner = repo_full_name.substr(0, slash);
  const std::string name = repo_full_name.substr(slash + 1);

  static constexpr const char* kQuery = R"gql(
query($owner: String!, $name: String!, $number: Int!) {
  repository(owner: $owner, name: $name) {
    issueOrPullRequest(number: $number) {
      ... on Issue {
        timelineItems(itemTypes: [MARKED_AS_DUPLICATE_EVENT], last: 1) {
          nodes {
            ... on MarkedAsDuplicateEvent {
              canonical {
                ... on Issue { number }
                ... on PullRequest { number }
              }
            }
          }
        }
      }
      ... on PullRequest {
        timelineItems(itemTypes: [MARKED_AS_DUPLICATE_EVENT], last: 1) {
          nodes {
            ... on MarkedAsDuplicateEvent {
              canonical {
                ... on Issue { number }
                ... on PullRequest { number }
              }
            }
          }
        }
      }
    }
  }
}
)gql";

  json payload = {
      {"query", kQuery},
      {"variables", {{"owner", owner}, {"name", name}, {"number", number}}},
  };
  GitHubHttpResult res = request_authed(repo_full_name, "/graphql", dpp::m_post, payload.dump(),
                                        mode, installation_id);
  if (!res.is_success()) {
    return std::nullopt;
  }
  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.contains("data") || !parsed["data"].is_object()) {
    return std::nullopt;
  }
  const auto& repo_obj = parsed["data"].value("repository", json::object());
  if (!repo_obj.is_object() || !repo_obj.contains("issueOrPullRequest") ||
      !repo_obj["issueOrPullRequest"].is_object()) {
    return std::nullopt;
  }
  const auto& item = repo_obj["issueOrPullRequest"];
  if (!item.contains("timelineItems") || !item["timelineItems"].is_object()) {
    return std::nullopt;
  }
  const auto& nodes = item["timelineItems"].value("nodes", json::array());
  if (!nodes.is_array() || nodes.empty()) {
    return std::nullopt;
  }
  const auto& last = nodes.back();
  if (last.is_object() && last.contains("canonical") && last["canonical"].is_object() &&
      last["canonical"].contains("number") && last["canonical"]["number"].is_number_integer()) {
    return last["canonical"]["number"].get<int>();
  }
  return std::nullopt;
}

std::optional<GitHubPullRequestMergeInfo> GitHubClient::get_pull_request_merge_info(
    const std::string& repo_full_name, int number, std::optional<AuthMode> mode,
    std::optional<int64_t> installation_id) {
  GitHubHttpResult res = request_authed(
      repo_full_name, "/repos/" + repo_full_name + "/pulls/" + std::to_string(number), dpp::m_get,
      "", mode, installation_id);
  if (!res.is_success()) {
    return std::nullopt;
  }
  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return std::nullopt;
  }

  GitHubPullRequestMergeInfo info;
  info.merged = parsed.value("merged", false);
  if (parsed.contains("merge_commit_sha") && parsed["merge_commit_sha"].is_string()) {
    info.merge_commit_sha = parsed["merge_commit_sha"].get<std::string>();
  }
  if (parsed.contains("merged_by") && parsed["merged_by"].is_object()) {
    info.merged_by = parsed["merged_by"].value("login", "");
    info.merged_by_url = parsed["merged_by"].value("html_url", "");
    if (info.merged_by_url.empty() && !info.merged_by.empty()) {
      info.merged_by_url = "https://github.com/" + info.merged_by;
    }
  }
  if (parsed.contains("base") && parsed["base"].is_object()) {
    info.base_branch_label = parsed["base"].value("label", "");
    if (info.base_branch_label.empty()) {
      info.base_branch_label = parsed["base"].value("ref", "");
    }
  }
  if (parsed.contains("head") && parsed["head"].is_object()) {
    const auto& head = parsed["head"];
    info.head_sha = head.value("sha", "");
    info.head_label = head.value("label", "");
    if (info.head_label.empty()) {
      info.head_label = head.value("ref", "");
    }
    if (head.contains("repo") && head["repo"].is_object() && head["repo"].contains("owner") &&
        head["repo"]["owner"].is_object()) {
      info.head_owner = head["repo"]["owner"].value("login", "");
    } else if (head.contains("user") && head["user"].is_object()) {
      info.head_owner = head["user"].value("login", "");
    }
  }
  return info;
}

GitHubCompareResult GitHubClient::compare_commits(const std::string& repo_full_name,
                                                  const std::string& before_ref,
                                                  const std::string& after_ref,
                                                  std::optional<AuthMode> mode,
                                                  std::optional<int64_t> installation_id) {
  GitHubCompareResult out;
  if (before_ref.empty() || after_ref.empty()) {
    return out;
  }
  const std::string path = "/repos/" + repo_full_name + "/compare/" + url_encode(before_ref) +
                           "..." + url_encode(after_ref);
  GitHubHttpResult res =
      request_authed(repo_full_name, path, dpp::m_get, "", mode, installation_id);
  if (res.status == 404) {
    out.not_found = true;
    return out;
  }
  if (!res.is_success()) {
    return out;
  }
  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return out;
  }

  out.ok = true;
  out.status = parsed.value("status", "");
  out.ahead_by = parsed.value("ahead_by", 0);
  out.behind_by = parsed.value("behind_by", 0);
  out.total_commits = parsed.value("total_commits", 0);
  out.html_url = parsed.value("html_url", "");

  if (parsed.contains("commits") && parsed["commits"].is_array()) {
    for (const auto& c : parsed["commits"]) {
      if (!c.is_object()) continue;
      GitHubCompareCommit gc;
      gc.sha = c.value("sha", "");
      gc.html_url = c.value("html_url", "");
      if (c.contains("commit") && c["commit"].is_object()) {
        if (c["commit"].contains("message") && c["commit"]["message"].is_string()) {
          gc.message = c["commit"]["message"].get<std::string>();
        }
        if (c["commit"].contains("author") && c["commit"]["author"].is_object()) {
          gc.author = c["commit"]["author"].value("name", "");
        }
      }
      if (c.contains("author") && c["author"].is_object()) {
        std::string login = c["author"].value("login", "");
        if (!login.empty()) {
          gc.author = std::move(login);
        }
      }
      out.commits.push_back(std::move(gc));
    }
  }
  return out;
}

GitHubCommentCreateResult GitHubClient::create_comment(
    const std::string& repo_full_name, int number, const std::string& body,
    std::optional<AuthMode> mode, std::optional<int64_t> installation_id,
    const std::optional<std::string>& user_token_override) {
  json payload = {{"body", body}};
  GitHubCommentCreateResult out;
  out.http =
      request_authed(repo_full_name,
                     "/repos/" + repo_full_name + "/issues/" + std::to_string(number) + "/comments",
                     dpp::m_post, payload.dump(), mode, installation_id, user_token_override);
  if (out.http.is_success()) {
    auto parsed = json::parse(out.http.body, nullptr, false);
    if (!parsed.is_discarded()) {
      out.comment_id = parsed.value<int64_t>("id", 0);
      out.html_url = parsed.value("html_url", "");
      Logger::debug("[github] Created comment id=" + std::to_string(out.comment_id) + " on " +
                    repo_full_name + "#" + std::to_string(number));
    } else {
      Logger::warn("[github] create_comment succeeded but response JSON was invalid for " +
                   repo_full_name + "#" + std::to_string(number));
    }
  }
  return out;
}

GitHubHttpResult GitHubClient::edit_comment(const std::string& repo_full_name, int64_t comment_id,
                                            const std::string& body, std::optional<AuthMode> mode,
                                            std::optional<int64_t> installation_id,
                                            const std::optional<std::string>& user_token_override) {
  json payload = {{"body", body}};
  return request_authed(
      repo_full_name, "/repos/" + repo_full_name + "/issues/comments/" + std::to_string(comment_id),
      dpp::m_patch, payload.dump(), mode, installation_id, user_token_override);
}

GitHubHttpResult GitHubClient::delete_comment(
    const std::string& repo_full_name, int64_t comment_id, std::optional<AuthMode> mode,
    std::optional<int64_t> installation_id, const std::optional<std::string>& user_token_override) {
  return request_authed(
      repo_full_name, "/repos/" + repo_full_name + "/issues/comments/" + std::to_string(comment_id),
      dpp::m_delete, "", mode, installation_id, user_token_override);
}

namespace {

int parse_issue_number_from_url(std::string_view url) {
  const auto slash = url.rfind('/');
  if (slash == std::string_view::npos || slash + 1 >= url.size()) {
    return 0;
  }
  const std::string_view tail = url.substr(slash + 1);
  int num = 0;
  const auto [ptr, ec] = std::from_chars(tail.data(), tail.data() + tail.size(), num);
  if (ec != std::errc{} || ptr != tail.data() + tail.size() || num <= 0) {
    return 0;
  }
  return num;
}

GitHubIssueSummary parse_issue_summary(const json& item) {
  GitHubIssueSummary s;
  s.number = item.value("number", 0);
  s.entity_type = item.contains("pull_request") ? EntityType::PullRequest : EntityType::Issue;
  const std::string st = item.value("state", "open");
  s.state = (st == "closed") ? IssueState::Closed : IssueState::Open;
  if (item.contains("pull_request") && item["pull_request"].is_object() &&
      item["pull_request"].contains("merged_at") && !item["pull_request"]["merged_at"].is_null()) {
    s.merged = true;
  }
  if (item.contains("state_reason") && item["state_reason"].is_string()) {
    const std::string reason = item["state_reason"].get<std::string>();
    if (!reason.empty()) {
      s.state_reason = reason;
    }
  }
  s.title = item.value("title", "");
  if (item.contains("body") && item["body"].is_string()) {
    s.body = item["body"].get<std::string>();
  }
  if (item.contains("user") && item["user"].is_object()) {
    s.author = item["user"].value("login", "unknown");
    s.author_avatar_url = item["user"].value("avatar_url", "");
  }
  s.html_url = item.value("html_url", "");
  if (item.contains("labels") && item["labels"].is_array()) {
    for (const auto& lbl : item["labels"]) {
      if (lbl.is_object() && lbl.contains("name") && lbl["name"].is_string()) {
        s.labels.push_back(lbl["name"].get<std::string>());
      }
    }
  }
  return s;
}

GitHubCommentSummary parse_comment_summary(const json& item, int fallback_number) {
  GitHubCommentSummary c;
  c.comment_id = item.value<int64_t>("id", 0);
  if (c.comment_id <= 0) {
    return c;
  }
  c.number = fallback_number;
  if (c.number <= 0 && item.contains("issue_url") && item["issue_url"].is_string()) {
    c.number = parse_issue_number_from_url(item["issue_url"].get<std::string>());
  }
  if (item.contains("body") && item["body"].is_string()) {
    c.body = item["body"].get<std::string>();
  }
  if (item.contains("user") && item["user"].is_object()) {
    c.author = item["user"].value("login", "unknown");
    c.author_avatar_url = item["user"].value("avatar_url", "");
  } else {
    c.author = "unknown";
  }
  c.html_url = item.value("html_url", "");
  return c;
}

}  // namespace

std::optional<GitHubIssueSummary> GitHubClient::get_issue(const std::string& repo_full_name,
                                                          int number, std::optional<AuthMode> mode,
                                                          std::optional<int64_t> installation_id,
                                                          bool* not_found_out) {
  if (not_found_out != nullptr) {
    *not_found_out = false;
  }
  const std::string path = "/repos/" + repo_full_name + "/issues/" + std::to_string(number);
  GitHubHttpResult res =
      request_authed(repo_full_name, path, dpp::m_get, "", mode, installation_id);
  if (res.status == 404 || res.status == 410) {
    if (not_found_out != nullptr) {
      *not_found_out = true;
    }
    return std::nullopt;
  }
  if (!res.is_success()) {
    return std::nullopt;
  }
  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return std::nullopt;
  }
  return parse_issue_summary(parsed);
}

std::vector<GitHubIssueSummary> GitHubClient::list_issues(const std::string& repo_full_name,
                                                          const std::string& state, int limit,
                                                          std::optional<AuthMode> mode,
                                                          std::optional<int64_t> installation_id) {
  const int per_page = std::clamp(limit, 1, 100);
  const std::string path = "/repos/" + repo_full_name + "/issues?state=" + url_encode(state) +
                           "&sort=created&direction=asc&per_page=" + std::to_string(per_page);
  GitHubHttpResult res =
      request_authed(repo_full_name, path, dpp::m_get, "", mode, installation_id);
  if (!res.is_success()) {
    const std::string msg =
        "GitHub list_issues failed (HTTP " + std::to_string(res.status) + "): " + res.body;
    Logger::error("[github] " + msg);
    throw std::runtime_error(msg);
  }

  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_array()) {
    Logger::error("[github] list_issues returned invalid JSON for " + repo_full_name);
    throw std::runtime_error("GitHub list_issues returned invalid JSON");
  }

  std::vector<GitHubIssueSummary> items;
  items.reserve(parsed.size());
  for (const auto& item : parsed) {
    items.push_back(parse_issue_summary(item));
  }
  return items;
}

std::vector<GitHubCommentSummary> GitHubClient::list_issue_comments(
    const std::string& repo_full_name, int number, std::optional<AuthMode> mode,
    std::optional<int64_t> installation_id) {
  std::vector<GitHubCommentSummary> comments;
  for (int page = 1; page <= 10; ++page) {
    const std::string path = "/repos/" + repo_full_name + "/issues/" + std::to_string(number) +
                             "/comments?per_page=100&page=" + std::to_string(page);
    GitHubHttpResult res =
        request_authed(repo_full_name, path, dpp::m_get, "", mode, installation_id);
    if (!res.is_success()) {
      break;
    }
    auto parsed = json::parse(res.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array() || parsed.empty()) {
      break;
    }

    for (const auto& item : parsed) {
      GitHubCommentSummary c = parse_comment_summary(item, number);
      if (c.comment_id > 0) {
        comments.push_back(std::move(c));
      }
    }
    if (parsed.size() < 100) {
      break;
    }
  }
  return comments;
}

std::optional<std::vector<GitHubIssueSummary>> GitHubClient::list_issues_since(
    const std::string& repo_full_name, const std::string& since_iso, std::optional<AuthMode> mode,
    std::optional<int64_t> installation_id, int max_pages) {
  std::vector<GitHubIssueSummary> items;
  const int pages = std::clamp(max_pages, 1, 50);
  for (int page = 1; page <= pages; ++page) {
    const std::string path =
        "/repos/" + repo_full_name + "/issues?state=all&since=" + url_encode(since_iso) +
        "&sort=updated&direction=asc&per_page=100&page=" + std::to_string(page);
    GitHubHttpResult res =
        request_authed(repo_full_name, path, dpp::m_get, "", mode, installation_id);
    if (!res.is_success()) {
      return std::nullopt;
    }
    auto parsed = json::parse(res.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array()) {
      return std::nullopt;
    }
    if (parsed.empty()) {
      break;
    }
    for (const auto& item : parsed) {
      items.push_back(parse_issue_summary(item));
    }
    if (parsed.size() < 100) {
      break;
    }
  }
  return items;
}

std::optional<std::vector<GitHubCommentSummary>> GitHubClient::list_repo_comments_since(
    const std::string& repo_full_name, const std::string& since_iso, std::optional<AuthMode> mode,
    std::optional<int64_t> installation_id, int max_pages) {
  std::vector<GitHubCommentSummary> comments;
  const int pages = std::clamp(max_pages, 1, 50);
  for (int page = 1; page <= pages; ++page) {
    const std::string path =
        "/repos/" + repo_full_name + "/issues/comments?since=" + url_encode(since_iso) +
        "&sort=updated&direction=asc&per_page=100&page=" + std::to_string(page);
    GitHubHttpResult res =
        request_authed(repo_full_name, path, dpp::m_get, "", mode, installation_id);
    if (!res.is_success()) {
      return std::nullopt;
    }
    auto parsed = json::parse(res.body, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array()) {
      return std::nullopt;
    }
    if (parsed.empty()) {
      break;
    }
    for (const auto& item : parsed) {
      GitHubCommentSummary c = parse_comment_summary(item, 0);
      if (c.comment_id > 0 && c.number > 0) {
        comments.push_back(std::move(c));
      }
    }
    if (parsed.size() < 100) {
      break;
    }
  }
  return comments;
}

std::optional<std::string> GitHubClient::exchange_oauth_code(const std::string& client_id,
                                                             const std::string& client_secret,
                                                             const std::string& code,
                                                             const std::string& redirect_uri) {
  if (auto tok = exchange_oauth_code_full(client_id, client_secret, code, redirect_uri)) {
    return tok->access_token;
  }
  return std::nullopt;
}

std::optional<GitHubOAuthToken> GitHubClient::exchange_oauth_code_full(
    const std::string& client_id, const std::string& client_secret, const std::string& code,
    const std::string& redirect_uri) {
  json payload = {
      {"client_id", client_id},
      {"client_secret", client_secret},
      {"code", code},
      {"redirect_uri", redirect_uri},
  };
  std::multimap<std::string, std::string> headers = {
      {"Accept", "application/json"},
      {"User-Agent", kUserAgent},
  };

  GitHubHttpResult res = request_raw("https://github.com/login/oauth/access_token", dpp::m_post,
                                     payload.dump(), headers);
  if (!res.is_success()) {
    Logger::warn("[github] OAuth code exchange HTTP failed (" + std::to_string(res.status) + ")");
    return std::nullopt;
  }
  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.contains("access_token") ||
      !parsed["access_token"].is_string()) {
    Logger::warn("[github] OAuth code exchange response missing access_token");
    return std::nullopt;
  }
  GitHubOAuthToken out;
  out.access_token = parsed["access_token"].get<std::string>();
  if (parsed.contains("refresh_token") && parsed["refresh_token"].is_string()) {
    out.refresh_token = parsed["refresh_token"].get<std::string>();
  }
  if (parsed.contains("expires_in") && parsed["expires_in"].is_number_integer()) {
    out.expires_in = parsed["expires_in"].get<int64_t>();
  }
  return out;
}

std::optional<GitHubOAuthToken> GitHubClient::refresh_oauth_token(
    const std::string& client_id, const std::string& client_secret,
    const std::string& refresh_token) {
  if (refresh_token.empty()) {
    return std::nullopt;
  }
  json payload = {
      {"client_id", client_id},
      {"client_secret", client_secret},
      {"grant_type", "refresh_token"},
      {"refresh_token", refresh_token},
  };
  std::multimap<std::string, std::string> headers = {
      {"Accept", "application/json"},
      {"User-Agent", kUserAgent},
  };

  GitHubHttpResult res = request_raw("https://github.com/login/oauth/access_token", dpp::m_post,
                                     payload.dump(), headers);
  if (!res.is_success()) {
    Logger::warn("[github] OAuth token refresh HTTP failed (" + std::to_string(res.status) + ")");
    return std::nullopt;
  }
  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.contains("access_token") ||
      !parsed["access_token"].is_string()) {
    Logger::warn("[github] OAuth token refresh response missing access_token");
    return std::nullopt;
  }
  GitHubOAuthToken out;
  out.access_token = parsed["access_token"].get<std::string>();
  out.refresh_token = (parsed.contains("refresh_token") && parsed["refresh_token"].is_string())
                          ? parsed["refresh_token"].get<std::string>()
                          : refresh_token;
  if (parsed.contains("expires_in") && parsed["expires_in"].is_number_integer()) {
    out.expires_in = parsed["expires_in"].get<int64_t>();
  }
  return out;
}

std::optional<std::string> GitHubClient::fetch_authenticated_login(
    const std::string& user_access_token) {
  if (user_access_token.empty()) {
    return std::nullopt;
  }
  std::multimap<std::string, std::string> headers = {
      {"Authorization", "Bearer " + user_access_token},
      {"Accept", "application/vnd.github+json"},
      {"X-GitHub-Api-Version", kGitHubApiVersion},
      {"User-Agent", kUserAgent},
  };
  GitHubHttpResult res = request_raw("https://api.github.com/user", dpp::m_get, "", headers);
  if (!res.is_success()) {
    Logger::warn("[github] fetch_authenticated_login failed (HTTP " + std::to_string(res.status) +
                 ")");
    return std::nullopt;
  }
  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.contains("login") || !parsed["login"].is_string()) {
    Logger::warn("[github] fetch_authenticated_login returned unexpected JSON payload");
    return std::nullopt;
  }
  return parsed["login"].get<std::string>();
}

bool GitHubClient::user_has_repo_write_access(const std::string& user_access_token,
                                              const std::string& repo_full_name) {
  if (!is_valid_repo_name(repo_full_name) || user_access_token.empty()) {
    return false;
  }
  std::multimap<std::string, std::string> headers = {
      {"Authorization", "Bearer " + user_access_token},
      {"Accept", "application/vnd.github+json"},
      {"X-GitHub-Api-Version", kGitHubApiVersion},
      {"User-Agent", kUserAgent},
  };

  GitHubHttpResult res =
      request_raw("https://api.github.com/repos/" + repo_full_name, dpp::m_get, "", headers);
  if (!res.is_success()) {
    Logger::warn("[github] user_has_repo_write_access check failed for " + repo_full_name +
                 " (HTTP " + std::to_string(res.status) + ")");
    return false;
  }

  auto parsed = json::parse(res.body, nullptr, false);
  if (parsed.is_discarded() || !parsed.contains("permissions") ||
      !parsed["permissions"].is_object()) {
    return false;
  }
  const auto& perms = parsed["permissions"];
  return perms.value("admin", false) || perms.value("maintain", false) ||
         perms.value("push", false);
}

}  // namespace syncbot
