#ifndef SYNCBOT_ADAPTERS_GITHUB_CLIENT_HPP
#define SYNCBOT_ADAPTERS_GITHUB_CLIENT_HPP

#include <dpp/dpp.h>

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "auth/IGitHubAuthProvider.hpp"
#include "models/ChannelRoute.hpp"
#include "models/RepoBinding.hpp"
#include "models/SyncedTypes.hpp"

namespace syncbot {

struct GitHubHttpResult {
  int status = 0;
  std::string body;
  std::optional<int64_t> retry_after_seconds;
  std::string error_message;

  bool is_success() const noexcept { return status >= 200 && status < 300; }
  bool is_retryable() const noexcept {
    return status == 0 || status == 429 || status >= 500 || retry_after_seconds.has_value();
  }
};

struct GitHubRepoCheck {
  bool ok = false;
  bool has_write_access = false;
  int http_status = 0;
  std::string error_message;
};

struct GitHubIssueCreateResult {
  GitHubHttpResult http;
  int issue_number = 0;
  std::string html_url;
};

struct GitHubCommentCreateResult {
  GitHubHttpResult http;
  int64_t comment_id = 0;
  std::string html_url;
};

struct GitHubOAuthToken {
  std::string access_token;
  std::string refresh_token;
  int64_t expires_in = 0;
};

struct GitHubIssueSummary {
  int number = 0;
  EntityType entity_type = EntityType::Issue;
  IssueState state = IssueState::Open;
  bool merged = false;
  std::optional<std::string> state_reason;
  std::string title;
  std::string body;
  std::string author;
  std::string author_avatar_url;
  std::string html_url;
  std::vector<std::string> labels;
};

struct GitHubPullRequestMergeInfo {
  bool merged = false;
  std::string merged_by;
  std::string merged_by_url;
  std::string merge_commit_sha;
  std::string base_branch_label;
  std::string head_sha;
  std::string head_label;
  std::string head_owner;
};

struct GitHubCompareCommit {
  std::string sha;
  std::string html_url;
  std::string message;
  std::string author;
};

struct GitHubCompareResult {
  bool ok = false;
  bool not_found = false;
  std::string status;
  int ahead_by = 0;
  int behind_by = 0;
  int total_commits = 0;
  std::string html_url;
  std::vector<GitHubCompareCommit> commits;
};

struct GitHubCommentSummary {
  int64_t comment_id = 0;
  int number = 0;
  std::string body;
  std::string author;
  std::string author_avatar_url;
  std::string html_url;
};

class GitHubClient {
public:
  GitHubClient(dpp::cluster& cluster, IGitHubAuthProvider& auth_provider);

  std::pair<int, std::string> exchange_installation_token(const std::string& url,
                                                          const std::string& bearer_jwt,
                                                          const std::string& body);

  std::optional<int64_t> fetch_repo_installation_id(const std::string& repo_full_name,
                                                    const std::string& bearer_jwt);

  GitHubRepoCheck verify_repo(const std::string& repo_full_name,
                              std::optional<AuthMode> preferred_mode = std::nullopt,
                              std::optional<int64_t> installation_id = std::nullopt);

  GitHubIssueCreateResult create_issue(
      const std::string& repo_full_name,
      const std::string& title,
      const std::string& body,
      const std::vector<std::string>& labels,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id,
      const std::optional<std::string>& user_token_override = std::nullopt);

  GitHubHttpResult edit_issue(
      const std::string& repo_full_name,
      int number,
      const std::optional<std::string>& title,
      const std::optional<std::string>& body,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id,
      const std::optional<std::string>& user_token_override = std::nullopt);

  GitHubHttpResult set_issue_state(
      const std::string& repo_full_name,
      int number,
      IssueState state,
      const std::optional<std::string>& state_reason,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id,
      const std::optional<std::string>& user_token_override = std::nullopt);

  GitHubHttpResult set_issue_labels(const std::string& repo_full_name,
                                    int number,
                                    const std::vector<std::string>& labels,
                                    std::optional<AuthMode> mode,
                                    std::optional<int64_t> installation_id);

  std::optional<std::vector<std::string>> get_issue_labels(const std::string& repo_full_name,
                                                           int number,
                                                           std::optional<AuthMode> mode,
                                                           std::optional<int64_t> installation_id);

  std::optional<int> find_duplicate_canonical_issue(const std::string& repo_full_name,
                                                    int number,
                                                    std::optional<AuthMode> mode,
                                                    std::optional<int64_t> installation_id);

  std::optional<GitHubPullRequestMergeInfo> get_pull_request_merge_info(
      const std::string& repo_full_name,
      int number,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id);

  GitHubCompareResult compare_commits(const std::string& repo_full_name,
                                      const std::string& before_ref,
                                      const std::string& after_ref,
                                      std::optional<AuthMode> mode,
                                      std::optional<int64_t> installation_id);

  GitHubCommentCreateResult create_comment(
      const std::string& repo_full_name,
      int number,
      const std::string& body,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id,
      const std::optional<std::string>& user_token_override = std::nullopt);

  GitHubHttpResult edit_comment(
      const std::string& repo_full_name,
      int64_t comment_id,
      const std::string& body,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id,
      const std::optional<std::string>& user_token_override = std::nullopt);

  GitHubHttpResult delete_comment(
      const std::string& repo_full_name,
      int64_t comment_id,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id,
      const std::optional<std::string>& user_token_override = std::nullopt);

  std::optional<GitHubIssueSummary> get_issue(const std::string& repo_full_name,
                                              int number,
                                              std::optional<AuthMode> mode,
                                              std::optional<int64_t> installation_id,
                                              bool* not_found_out = nullptr);

  std::vector<GitHubIssueSummary> list_issues(const std::string& repo_full_name,
                                              const std::string& state,
                                              int limit,
                                              std::optional<AuthMode> mode,
                                              std::optional<int64_t> installation_id);

  std::vector<GitHubCommentSummary> list_issue_comments(const std::string& repo_full_name,
                                                          int number,
                                                          std::optional<AuthMode> mode,
                                                          std::optional<int64_t> installation_id);

  std::optional<std::vector<GitHubIssueSummary>> list_issues_since(
      const std::string& repo_full_name,
      const std::string& since_iso,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id,
      int max_pages = 10);

  std::optional<std::vector<GitHubCommentSummary>> list_repo_comments_since(
      const std::string& repo_full_name,
      const std::string& since_iso,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id,
      int max_pages = 10);

  // OAuth helpers for GitHub App /bind verification and /link user attribution
  std::optional<std::string> exchange_oauth_code(const std::string& client_id,
                                                 const std::string& client_secret,
                                                 const std::string& code,
                                                 const std::string& redirect_uri);

  std::optional<GitHubOAuthToken> exchange_oauth_code_full(const std::string& client_id,
                                                           const std::string& client_secret,
                                                           const std::string& code,
                                                           const std::string& redirect_uri);

  std::optional<GitHubOAuthToken> refresh_oauth_token(const std::string& client_id,
                                                      const std::string& client_secret,
                                                      const std::string& refresh_token);

  std::optional<std::string> fetch_authenticated_login(const std::string& user_access_token);

  bool user_has_repo_write_access(const std::string& user_access_token,
                                  const std::string& repo_full_name);

private:
  GitHubHttpResult request_raw(const std::string& url,
                               dpp::http_method method,
                               const std::string& body,
                               const std::multimap<std::string, std::string>& headers);

  GitHubHttpResult request_authed(
      const std::string& repo_full_name,
      const std::string& path,
      dpp::http_method method,
      const std::string& body,
      std::optional<AuthMode> mode,
      std::optional<int64_t> installation_id,
      const std::optional<std::string>& user_token_override = std::nullopt);

  dpp::cluster& cluster_;
  IGitHubAuthProvider& auth_provider_;
};

}  // namespace syncbot

#endif  // SYNCBOT_ADAPTERS_GITHUB_CLIENT_HPP
