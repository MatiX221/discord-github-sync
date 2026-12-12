#ifdef _WIN32
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#endif

#include <httplib.h>

#include <cassert>
#include <chrono>
#include <iostream>
#include <string>
#include <thread>
#include <variant>
#include <vector>

#include "adapters/WebhookServer.hpp"
#include "auth/WebhookSignature.hpp"
#include "models/SyncedTypes.hpp"

namespace {

std::string make_sig_header(const std::string& secret, const std::string& body) {
  return "sha256=" + syncbot::WebhookSignature::compute_hmac_sha256_hex(secret, body);
}

void wait_until_healthy(httplib::Client& cli) {
  for (int i = 0; i < 30; ++i) {
    if (auto res = cli.Get("/health"); res && res->status == 200) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  assert(false && "WebhookServer failed to become healthy");
}

void post_webhook(httplib::Client& cli,
                  const std::string& secret,
                  const std::string& event_name,
                  const std::string& delivery_id,
                  const std::string& body,
                  int expected_status = 200) {
  httplib::Headers headers = {
      {"X-GitHub-Event", event_name},
      {"X-GitHub-Delivery", delivery_id},
      {"X-Hub-Signature-256", make_sig_header(secret, body)},
  };
  auto res = cli.Post("/webhook", headers, body, "application/json");
  assert(res && res->status == expected_status);
}

}  // namespace

int main() {
  const std::string secret = "test_webhook_secret";
  std::vector<syncbot::SyncEvent> captured;

  syncbot::WebhookServer server(
      "127.0.0.1", 18191, secret,
      [&captured](syncbot::SyncEvent ev) { captured.push_back(std::move(ev)); }, nullptr);
  server.start();

  httplib::Client cli("127.0.0.1", 18191);
  wait_until_healthy(cli);

  // Reject invalid HMAC signature
  {
    httplib::Headers bad_headers = {
        {"X-GitHub-Event", "pull_request"},
        {"X-GitHub-Delivery", "deliv-bad"},
        {"X-Hub-Signature-256", "sha256=deadbeef"},
    };
    auto res = cli.Post("/webhook", bad_headers, "{}", "application/json");
    assert(res && res->status == 401);
  }

  // PR opened -> captures initial head_sha
  post_webhook(cli, secret, "pull_request", "deliv-open", R"json({
    "action": "opened",
    "repository": {"full_name": "MatiX221/discord-github-sync"},
    "sender": {"login": "contributor", "html_url": "https://github.com/contributor"},
    "pull_request": {
      "number": 99,
      "state": "open",
      "title": "PR title",
      "body": "desc",
      "html_url": "https://github.com/MatiX221/discord-github-sync/pull/99",
      "user": {"login": "contributor", "html_url": "https://github.com/contributor"},
      "head": {"sha": "aaaa111", "label": "contributor:feat", "repo": {"owner": {"login": "contributor"}}},
      "labels": []
    }
  })json");

  // PR synchronize -> emits PullRequestSynchronizedEvent for open PR, skips closed PR
  post_webhook(cli, secret, "pull_request", "deliv-sync-open", R"json({
    "action": "synchronize",
    "before": "aaaa111",
    "after": "bbbb222",
    "repository": {"full_name": "MatiX221/discord-github-sync"},
    "sender": {"login": "contributor", "html_url": "https://github.com/contributor"},
    "pull_request": {
      "number": 99,
      "state": "open",
      "title": "PR title",
      "body": "desc",
      "html_url": "https://github.com/MatiX221/discord-github-sync/pull/99",
      "user": {"login": "contributor", "html_url": "https://github.com/contributor"},
      "head": {"sha": "bbbb222", "label": "contributor:feat", "repo": {"owner": {"login": "contributor"}}}
    }
  })json");

  post_webhook(cli, secret, "pull_request", "deliv-sync-closed", R"json({
    "action": "synchronize",
    "before": "bbbb222",
    "after": "cccc333",
    "repository": {"full_name": "MatiX221/discord-github-sync"},
    "sender": {"login": "contributor", "html_url": "https://github.com/contributor"},
    "pull_request": {
      "number": 99,
      "state": "closed",
      "title": "PR title",
      "head": {"sha": "cccc333", "label": "contributor:feat"}
    }
  })json");

  // Merged PR vs unmerged closed PR
  post_webhook(cli, secret, "pull_request", "deliv-merged", R"json({
    "action": "closed",
    "repository": {"full_name": "MatiX221/discord-github-sync"},
    "sender": {"login": "sender-user", "html_url": "https://github.com/sender-user"},
    "pull_request": {
      "number": 42,
      "title": "Add cool feature",
      "body": "PR description",
      "html_url": "https://github.com/MatiX221/discord-github-sync/pull/42",
      "merged": true,
      "merge_commit_sha": "a1b2c3d4e5f6789012345678901234567890abcd",
      "merged_by": {"login": "MatiX221", "html_url": "https://github.com/MatiX221"},
      "base": {"ref": "main", "label": "MatiX221:main"},
      "user": {"login": "author-user", "html_url": "https://github.com/author-user"},
      "labels": []
    }
  })json");

  post_webhook(cli, secret, "pull_request", "deliv-closed", R"json({
    "action": "closed",
    "repository": {"full_name": "MatiX221/discord-github-sync"},
    "sender": {"login": "MatiX221", "html_url": "https://github.com/MatiX221"},
    "pull_request": {
      "number": 43,
      "title": "Rejected PR",
      "body": "",
      "html_url": "https://github.com/MatiX221/discord-github-sync/pull/43",
      "merged": false,
      "merge_commit_sha": null,
      "merged_by": null,
      "base": {"ref": "main", "label": "MatiX221:main"},
      "user": {"login": "author-user", "html_url": "https://github.com/author-user"},
      "labels": []
    }
  })json");

  server.stop();

  assert(captured.size() == 4);

  const auto& opened = std::get<syncbot::IssueOpenedEvent>(captured[0]);
  assert(opened.entity_type == syncbot::EntityType::PullRequest);
  assert(opened.head_sha == "aaaa111");

  const auto& synced = std::get<syncbot::PullRequestSynchronizedEvent>(captured[1]);
  assert(synced.number == 99);
  assert(synced.before_sha == "aaaa111");
  assert(synced.after_sha == "bbbb222");
  assert(synced.head_label == "contributor:feat");
  assert(synced.head_owner == "contributor");
  assert(synced.actor == "contributor");

  const auto& merged_ev = std::get<syncbot::IssueStateChangedEvent>(captured[2]);
  assert(merged_ev.entity_type == syncbot::EntityType::PullRequest);
  assert(merged_ev.new_state == syncbot::IssueState::Closed);
  assert(merged_ev.merged == true);
  assert(merged_ev.actor == "MatiX221");
  assert(merged_ev.merge_commit_sha == "a1b2c3d4e5f6789012345678901234567890abcd");
  assert(merged_ev.base_branch_label == "MatiX221:main");

  const auto& closed_ev = std::get<syncbot::IssueStateChangedEvent>(captured[3]);
  assert(closed_ev.entity_type == syncbot::EntityType::PullRequest);
  assert(closed_ev.new_state == syncbot::IssueState::Closed);
  assert(closed_ev.merged == false);
  assert(closed_ev.merge_commit_sha.empty());

  std::cout << "test_webhook_server: ALL PASSED\n";
  return 0;
}
