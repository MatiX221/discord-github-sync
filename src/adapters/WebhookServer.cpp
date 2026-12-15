#include "adapters/WebhookServer.hpp"

#include <httplib.h>

#include <cstddef>
#include <cstdint>
#include <dpp/nlohmann/json.hpp>
#include <iostream>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "auth/WebhookSignature.hpp"
#include "logging/Logger.hpp"
#include "models/ChannelRoute.hpp"
#include "models/SyncedTypes.hpp"

namespace syncbot {

namespace {

using json = nlohmann::json;

constexpr std::size_t kMaxWebhookPayloadBytes = 10 * 1024 * 1024;

std::string safe_string(const json& obj, const char* key, const std::string& fallback = "") {
  if (obj.contains(key) && obj[key].is_string()) {
    return obj[key].get<std::string>();
  }
  return fallback;
}

std::vector<std::string> extract_labels(const json& issue_or_pr) {
  std::vector<std::string> labels;
  if (issue_or_pr.contains("labels") && issue_or_pr["labels"].is_array()) {
    for (const auto& lbl : issue_or_pr["labels"]) {
      if (lbl.is_object()) {
        std::string name = safe_string(lbl, "name");
        if (!name.empty()) {
          labels.push_back(std::move(name));
        }
      }
    }
  }
  return labels;
}

std::string html_escape(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  for (char c : input) {
    switch (c) {
      case '&':
        out += "&amp;";
        break;
      case '<':
        out += "&lt;";
        break;
      case '>':
        out += "&gt;";
        break;
      case '"':
        out += "&quot;";
        break;
      case '\'':
        out += "&#39;";
        break;
      default:
        out.push_back(c);
        break;
    }
  }
  return out;
}

std::string render_oauth_html(bool ok, const std::string& message) {
  const std::string title = ok ? "Repository Linked" : "Verification Failed";
  const std::string color = ok ? "#238636" : "#da3633";
  return "<!doctype html><html><head><meta charset=\"utf-8\"><title>" + title +
         "</title><style>body{font-family:system-ui,sans-serif;background:#0d1117;color:#e6edf3;"
         "display:flex;align-items:center;justify-content:center;min-height:100vh;margin:0;}"
         ".card{background:#161b22;border:1px solid #30363d;border-radius:10px;padding:28px 32px;"
         "max-width:480px;}.badge{color:" +
         color +
         ";font-weight:700;margin-bottom:8px;}</style></head><body><div class=\"card\">"
         "<div class=\"badge\">" +
         title + "</div><p>" + html_escape(message) +
         "</p><p>You can close this browser tab and return to Discord.</p></div></body></html>";
}

}  // namespace

WebhookServer::WebhookServer(std::string host, uint16_t port, std::string webhook_secret,
                             SyncEventHandler event_handler, OAuthCallbackHandler oauth_handler)
    : host_(std::move(host)),
      port_(port),
      webhook_secret_(std::move(webhook_secret)),
      event_handler_(std::move(event_handler)),
      oauth_handler_(std::move(oauth_handler)),
      server_(std::make_unique<httplib::Server>()) {
  server_->set_payload_max_length(kMaxWebhookPayloadBytes);
  register_routes();
}

WebhookServer::~WebhookServer() {
  stop();
}

void WebhookServer::register_routes() {
  auto health_handler = [](const httplib::Request&, httplib::Response& res) {
    res.status = 200;
    res.set_content(R"({"status":"ok"})", "application/json");
  };
  server_->Get("/health", health_handler);
  server_->Get("/healthz", health_handler);

  server_->Get("/oauth/callback", [this](const httplib::Request& req, httplib::Response& res) {
    if (!oauth_handler_) {
      Logger::warn("[oauth] Callback rejected: OAuth verification disabled");
      res.status = 501;
      res.set_content(render_oauth_html(false, "OAuth verification is not enabled on this server."),
                      "text/html; charset=utf-8");
      return;
    }
    const std::string code = req.get_param_value("code");
    const std::string state = req.get_param_value("state");
    if (code.empty() || state.empty()) {
      Logger::warn("[oauth] Callback rejected: missing 'code' or 'state' parameter");
      res.status = 400;
      res.set_content(render_oauth_html(false, "Missing 'code' or 'state' query parameter."),
                      "text/html; charset=utf-8");
      return;
    }

    try {
      auto [ok, msg] = oauth_handler_(code, state);
      if (ok) {
        Logger::info("[oauth] Callback succeeded: " + msg);
      } else {
        Logger::warn("[oauth] Callback failed: " + msg);
      }
      res.status = ok ? 200 : 400;
      res.set_content(render_oauth_html(ok, msg), "text/html; charset=utf-8");
    } catch (const std::exception& ex) {
      Logger::error(std::string("[oauth] Unhandled exception in OAuth callback: ") + ex.what());
      res.status = 500;
      res.set_content(render_oauth_html(false, "Internal server error during OAuth callback."),
                      "text/html; charset=utf-8");
    } catch (...) {
      Logger::error("[oauth] Unknown exception in OAuth callback");
      res.status = 500;
      res.set_content(render_oauth_html(false, "Internal server error during OAuth callback."),
                      "text/html; charset=utf-8");
    }
  });

  auto webhook_handler = [this](const httplib::Request& req, httplib::Response& res) {
    const std::string gh_event = req.get_header_value("X-GitHub-Event");
    const std::string delivery = req.get_header_value("X-GitHub-Delivery");
    const std::string signature = req.get_header_value("X-Hub-Signature-256");
    if (!WebhookSignature::verify_sha256(webhook_secret_, req.body, signature)) {
      Logger::warn("[webhook] 401 invalid signature for event=" + gh_event + " delivery=" +
                   delivery + " (check GITHUB_WEBHOOK_SECRET matches GitHub App / repo webhook)");
      res.status = 401;
      res.set_content("invalid signature", "text/plain");
      return;
    }

    if (gh_event == "ping") {
      Logger::info("[webhook] ping ok (delivery=" + delivery + ")");
      res.status = 200;
      res.set_content("pong", "text/plain");
      return;
    }

    auto payload = json::parse(req.body, nullptr, false);
    if (payload.is_discarded() || !payload.is_object()) {
      Logger::warn("[webhook] 400 invalid json for event=" + gh_event + " delivery=" + delivery);
      res.status = 400;
      res.set_content("invalid json", "text/plain");
      return;
    }

    const std::string action = safe_string(payload, "action");
    std::string repo_name;
    if (payload.contains("repository") && payload["repository"].is_object()) {
      repo_name = safe_string(payload["repository"], "full_name");
    }
    Logger::info("[webhook] event=" + gh_event + " action=" + action +
                 (repo_name.empty() ? "" : (" repo=" + repo_name)) + " delivery=" + delivery);
    std::optional<int64_t> installation_id;
    if (payload.contains("installation") && payload["installation"].is_object() &&
        payload["installation"].contains("id")) {
      installation_id = payload["installation"]["id"].get<int64_t>();
    }

    try {
      if (gh_event == "installation" || gh_event == "installation_repositories") {
        if (installation_id.has_value() && event_handler_) {
          InstallationEvent ev;
          ev.installation_id = *installation_id;
          ev.action = action;

          auto extract_repo_list = [](const json& arr, std::vector<std::string>& dest) {
            if (!arr.is_array()) return;
            for (const auto& r : arr) {
              if (r.is_object()) {
                std::string full = safe_string(r, "full_name");
                if (!full.empty()) {
                  dest.push_back(std::move(full));
                }
              }
            }
          };

          if (payload.contains("repositories")) {
            if (action == "deleted") {
              extract_repo_list(payload["repositories"], ev.repositories_removed);
            } else {
              extract_repo_list(payload["repositories"], ev.repositories_added);
            }
          }
          if (payload.contains("repositories_added")) {
            extract_repo_list(payload["repositories_added"], ev.repositories_added);
          }
          if (payload.contains("repositories_removed")) {
            extract_repo_list(payload["repositories_removed"], ev.repositories_removed);
          }
          event_handler_(std::move(ev));
        }
        res.status = 200;
        res.set_content("ok", "text/plain");
        return;
      }

      if (!payload.contains("repository") || !payload["repository"].is_object()) {
        res.status = 200;
        res.set_content("ignored", "text/plain");
        return;
      }
      const std::string repo = safe_string(payload["repository"], "full_name");
      if (repo.empty() || !event_handler_) {
        res.status = 200;
        res.set_content("ignored", "text/plain");
        return;
      }

      if (gh_event == "issues" || gh_event == "pull_request") {
        const bool is_pr_event = (gh_event == "pull_request");
        const char* item_key = is_pr_event ? "pull_request" : "issue";
        if (!payload.contains(item_key) || !payload[item_key].is_object()) {
          Logger::warn("[webhook] 400 missing " + std::string(item_key) +
                       " object for event=" + gh_event + " delivery=" + delivery);
          res.status = 400;
          res.set_content("missing issue/pull_request object", "text/plain");
          return;
        }

        const json& item = payload[item_key];
        // GitHub fires "issues" for PRs too on some events; handle PRs exclusively via "pull_request".
        if (!is_pr_event && item.contains("pull_request")) {
          res.status = 200;
          res.set_content("pr handled via pull_request event", "text/plain");
          return;
        }

        const EntityType entity_type = is_pr_event ? EntityType::PullRequest : EntityType::Issue;
        const int number = item.value("number", 0);
        const std::string title = safe_string(item, "title");
        const std::string body = safe_string(item, "body");
        const std::string html_url = safe_string(item, "html_url");
        std::string author = "unknown";
        std::string author_url;
        std::string avatar_url;
        if (item.contains("user") && item["user"].is_object()) {
          author = safe_string(item["user"], "login", "unknown");
          author_url = safe_string(item["user"], "html_url");
          avatar_url = safe_string(item["user"], "avatar_url");
        }
        std::string actor = author;
        std::string actor_url = author_url;
        if (payload.contains("sender") && payload["sender"].is_object()) {
          actor = safe_string(payload["sender"], "login", actor);
          const std::string sender_url = safe_string(payload["sender"], "html_url");
          if (!sender_url.empty()) {
            actor_url = sender_url;
          }
        }
        if (actor_url.empty() && !actor.empty()) {
          actor_url = "https://github.com/" + actor;
        }

        if (action == "opened") {
          IssueOpenedEvent ev;
          ev.repo_full_name = repo;
          ev.number = number;
          ev.entity_type = entity_type;
          ev.title = title;
          ev.body = body;
          ev.author = author;
          ev.author_avatar_url = avatar_url;
          ev.html_url = html_url;
          ev.labels = extract_labels(item);
          ev.installation_id = installation_id;
          if (is_pr_event && item.contains("head") && item["head"].is_object()) {
            ev.head_sha = safe_string(item["head"], "sha");
          }
          event_handler_(std::move(ev));
        } else if (action == "edited") {
          IssueEditedEvent ev;
          ev.repo_full_name = repo;
          ev.number = number;
          ev.entity_type = entity_type;
          ev.title = title;
          ev.body = body;
          ev.author = actor;
          ev.labels = extract_labels(item);
          event_handler_(std::move(ev));
        } else if (action == "closed" || action == "reopened") {
          IssueStateChangedEvent ev;
          ev.repo_full_name = repo;
          ev.number = number;
          ev.entity_type = entity_type;
          ev.new_state = (action == "closed") ? IssueState::Closed : IssueState::Open;
          if (item.contains("state_reason") && item["state_reason"].is_string()) {
            ev.state_reason = item["state_reason"].get<std::string>();
          }
          ev.actor = actor;
          ev.actor_url = actor_url;
          if (is_pr_event && action == "closed") {
            ev.merged = item.value("merged", false);
            if (ev.merged) {
              if (item.contains("merged_by") && item["merged_by"].is_object()) {
                const std::string mb = safe_string(item["merged_by"], "login");
                if (!mb.empty()) {
                  ev.actor = mb;
                  ev.actor_url =
                      safe_string(item["merged_by"], "html_url", "https://github.com/" + mb);
                }
              }
              ev.merge_commit_sha = safe_string(item, "merge_commit_sha");
              if (item.contains("base") && item["base"].is_object()) {
                ev.base_branch_label = safe_string(item["base"], "label");
                if (ev.base_branch_label.empty()) {
                  ev.base_branch_label = safe_string(item["base"], "ref");
                }
              }
            }
          }
          event_handler_(std::move(ev));
        } else if (action == "labeled" || action == "unlabeled") {
          IssueLabelsChangedEvent ev;
          ev.repo_full_name = repo;
          ev.number = number;
          ev.entity_type = entity_type;
          ev.labels = extract_labels(item);
          event_handler_(std::move(ev));
        } else if (action == "deleted") {
          IssueDeletedEvent ev;
          ev.repo_full_name = repo;
          ev.number = number;
          ev.entity_type = entity_type;
          ev.actor = actor;
          event_handler_(std::move(ev));
        } else if (is_pr_event && action == "synchronize" &&
                   safe_string(item, "state", "open") == "open") {
          PullRequestSynchronizedEvent ev;
          ev.repo_full_name = repo;
          ev.number = number;
          ev.before_sha = safe_string(payload, "before");
          ev.after_sha = safe_string(payload, "after");
          if (item.contains("head") && item["head"].is_object()) {
            const auto& head = item["head"];
            if (ev.after_sha.empty()) {
              ev.after_sha = safe_string(head, "sha");
            }
            ev.head_label = safe_string(head, "label");
            if (ev.head_label.empty()) {
              ev.head_label = safe_string(head, "ref");
            }
            if (head.contains("repo") && head["repo"].is_object() &&
                head["repo"].contains("owner") && head["repo"]["owner"].is_object()) {
              ev.head_owner = safe_string(head["repo"]["owner"], "login");
            } else if (head.contains("user") && head["user"].is_object()) {
              ev.head_owner = safe_string(head["user"], "login");
            }
          }
          ev.actor = actor;
          ev.actor_url = actor_url;
          event_handler_(std::move(ev));
        }
      } else if (gh_event == "issue_comment") {
        if (!payload.contains("issue") || !payload["issue"].is_object() ||
            !payload.contains("comment") || !payload["comment"].is_object()) {
          Logger::warn("[webhook] 400 missing issue/comment object for delivery=" + delivery);
          res.status = 400;
          res.set_content("missing issue/comment object", "text/plain");
          return;
        }

        const json& issue = payload["issue"];
        const json& comment = payload["comment"];
        const EntityType entity_type =
            issue.contains("pull_request") ? EntityType::PullRequest : EntityType::Issue;
        const int number = issue.value("number", 0);
        const int64_t comment_id = comment.value<int64_t>("id", 0);
        const std::string body = safe_string(comment, "body");
        const std::string html_url = safe_string(comment, "html_url");
        std::string author = "unknown";
        std::string avatar_url;
        if (comment.contains("user") && comment["user"].is_object()) {
          author = safe_string(comment["user"], "login", "unknown");
          avatar_url = safe_string(comment["user"], "avatar_url");
        }

        if (action == "created") {
          CommentCreatedEvent ev;
          ev.repo_full_name = repo;
          ev.number = number;
          ev.entity_type = entity_type;
          ev.comment_id = comment_id;
          ev.body = body;
          ev.author = author;
          ev.author_avatar_url = avatar_url;
          ev.html_url = html_url;
          event_handler_(std::move(ev));
        } else if (action == "edited") {
          CommentEditedEvent ev;
          ev.repo_full_name = repo;
          ev.number = number;
          ev.comment_id = comment_id;
          ev.body = body;
          ev.author = author;
          event_handler_(std::move(ev));
        } else if (action == "deleted") {
          CommentDeletedEvent ev;
          ev.repo_full_name = repo;
          ev.number = number;
          ev.comment_id = comment_id;
          event_handler_(std::move(ev));
        } else {
          Logger::debug("[webhook] Ignored issue_comment action=" + action +
                        " delivery=" + delivery);
        }
      } else {
        Logger::debug("[webhook] Ignored unhandled event=" + gh_event + " action=" + action +
                      " delivery=" + delivery);
      }
    } catch (const std::exception& ex) {
      Logger::error("[webhook] Unhandled exception handling event=" + gh_event +
                    " action=" + action + " delivery=" + delivery + ": " + ex.what());
      res.status = 500;
      res.set_content("internal error", "text/plain");
      return;
    } catch (...) {
      Logger::error("[webhook] Unknown exception handling event=" + gh_event + " action=" + action +
                    " delivery=" + delivery);
      res.status = 500;
      res.set_content("internal error", "text/plain");
      return;
    }

    res.status = 200;
    res.set_content("ok", "text/plain");
  };

  server_->Post("/webhook", webhook_handler);
  server_->Post("/", webhook_handler);
}

void WebhookServer::start() {
  bool expected = false;
  if (!running_.compare_exchange_strong(expected, true)) {
    return;
  }

  if (!server_->bind_to_port(host_, static_cast<int>(port_))) {
    running_.store(false);
    Logger::error("[webhook] Failed to bind HTTP server to " + host_ + ":" + std::to_string(port_));
    throw std::runtime_error("WebhookServer failed to bind to " + host_ + ":" +
                             std::to_string(port_));
  }

  Logger::info("[webhook] HTTP server bound on " + host_ + ":" + std::to_string(port_));
  listen_thread_ = std::thread([this]() { server_->listen_after_bind(); });
}

void WebhookServer::stop() {
  bool expected = true;
  if (!running_.compare_exchange_strong(expected, false)) {
    return;
  }
  if (server_) {
    server_->stop();
  }
  if (listen_thread_.joinable()) {
    listen_thread_.join();
  }
  Logger::info("[webhook] HTTP server stopped");
}

}  // namespace syncbot
