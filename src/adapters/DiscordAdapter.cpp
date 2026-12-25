#include "adapters/DiscordAdapter.hpp"

#include <dpp/dpp.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <dpp/nlohmann/json.hpp>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "logging/Logger.hpp"
#include "models/SyncedTypes.hpp"
#include "storage/ISyncDatabase.hpp"
#include "sync/MarkdownTranslator.hpp"
#include "sync/TagSyncMapper.hpp"

namespace syncbot {

namespace {

using json = nlohmann::json;

constexpr std::chrono::seconds kDiscordRestTimeout{25};
constexpr const char* kSyncWebhookName = "GitHub Sync";

bool is_image_attachment(const dpp::attachment& att) {
  if (!att.content_type.empty() && att.content_type.rfind("image/", 0) == 0) {
    return true;
  }
  std::string lower = att.filename;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return lower.ends_with(".png") || lower.ends_with(".jpg") || lower.ends_with(".jpeg") ||
         lower.ends_with(".gif") || lower.ends_with(".webp");
}

std::vector<DiscordAttachmentRef> convert_attachments(const std::vector<dpp::attachment>& atts) {
  std::vector<DiscordAttachmentRef> out;
  out.reserve(atts.size());
  for (const auto& att : atts) {
    out.push_back(DiscordAttachmentRef{att.filename, att.url, is_image_attachment(att)});
  }
  return out;
}

std::vector<uint64_t> convert_snowflakes(const std::vector<dpp::snowflake>& ids) {
  std::vector<uint64_t> out;
  out.reserve(ids.size());
  for (const auto& id : ids) {
    out.push_back(static_cast<uint64_t>(id));
  }
  return out;
}

std::string sanitize_webhook_username(std::string_view login) {
  std::string name = login.empty() ? "GitHub" : std::string(login);
  if (name.size() > 80) {
    name.resize(80);
  }
  std::string lower = name;
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  // Discord forbids "clyde" and "discord" inside webhook usernames.
  if (lower.find("discord") != std::string::npos || lower.find("clyde") != std::string::npos) {
    name += " (GH)";
  }
  return name;
}

bool is_archived_thread_error(uint16_t status, std::string_view msg, std::string_view body) {
  if (status != 400) {
    return false;
  }
  return msg.find("50083") != std::string_view::npos ||
         msg.find("Thread is archived") != std::string_view::npos ||
         body.find("50083") != std::string_view::npos ||
         body.find("Thread is archived") != std::string_view::npos;
}

template <typename ResultT>
void apply_http_error_metadata(ResultT& out, const dpp::confirmation_callback_t& cc) {
  const auto status = cc.http_info.status;
  out.error_message = cc.get_error().human_readable;
  if (out.error_message.empty()) {
    out.error_message = "Discord API HTTP " + std::to_string(status);
  }
  if constexpr (requires { out.thread_archived; }) {
    out.thread_archived = is_archived_thread_error(status, out.error_message, cc.http_info.body);
  }
  if (status == 429 || status >= 500 || status == 0) {
    out.retryable = true;
    if (cc.http_info.ratelimit_retry_after > 0) {
      out.retry_after_seconds = static_cast<int64_t>(cc.http_info.ratelimit_retry_after);
    } else if (cc.http_info.ratelimit_reset_after > 0) {
      out.retry_after_seconds = static_cast<int64_t>(cc.http_info.ratelimit_reset_after);
    }
    Logger::warn("[discord] Retryable REST error (HTTP " + std::to_string(status) +
                 "): " + out.error_message);
  } else {
    Logger::debug("[discord] Non-retryable REST error (HTTP " + std::to_string(status) +
                  "): " + out.error_message);
  }
}

DiscordThreadEvent to_discord_thread_event(const dpp::thread& t) {
  DiscordThreadEvent ev;
  ev.thread_id = static_cast<uint64_t>(t.id);
  ev.guild_id = static_cast<uint64_t>(t.guild_id);
  ev.forum_channel_id = static_cast<uint64_t>(t.parent_id);
  ev.owner_id = static_cast<uint64_t>(t.owner_id);
  ev.name = t.name;
  ev.archived = t.metadata.archived;
  ev.locked = t.metadata.locked;
  ev.applied_tags = convert_snowflakes(t.applied_tags);
  return ev;
}

constexpr uint32_t kComponentsV2Flag = 32768u;  // IS_COMPONENTS_V2 (1 << 15)

json build_components_v2_json(const std::vector<DiscordComponentBlock>& blocks) {
  json arr = json::array();
  for (const auto& b : blocks) {
    if (b.is_media_gallery) {
      if (b.image_urls.empty()) {
        continue;
      }
      json items = json::array();
      for (const auto& url : b.image_urls) {
        items.push_back(json{{"media", {{"url", url}}}});
      }
      arr.push_back(json{{"type", 12}, {"items", std::move(items)}});
    } else if (!b.text.empty()) {
      arr.push_back(json{{"type", 10}, {"content", b.text}});
    }
  }
  if (arr.empty()) {
    arr.push_back(json{{"type", 10}, {"content", "*Empty message.*"}});
  }
  return arr;
}

void collect_components_v2_text(const std::vector<dpp::component>& components,
                                std::vector<std::string>& parts) {
  for (const auto& c : components) {
    if (c.type == dpp::cot_text_display && !c.content.empty()) {
      parts.push_back(c.content);
    } else if (c.type == dpp::cot_media_gallery) {
      const std::size_t count = c.media_gallery_items.size();
      if (count <= 1) {
        parts.push_back("[image]");
      } else {
        parts.push_back("[" + std::to_string(count) + " images]");
      }
    } else if (!c.components.empty()) {
      collect_components_v2_text(c.components, parts);
    }
  }
}

std::string extract_components_v2_text(const std::vector<dpp::component>& components) {
  std::vector<std::string> parts;
  collect_components_v2_text(components, parts);
  std::string out;
  for (std::size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      out.push_back('\n');
    }
    out += parts[i];
  }
  return out;
}

void apply_http_error_metadata_from_http(auto& res, const dpp::http_request_completion_t& http,
                                         std::string_view op_label) {
  res.error_message = std::string(op_label) + " HTTP " + std::to_string(http.status);
  if (!http.body.empty()) {
    res.error_message += ": " + http.body;
  }
  if (http.status == 429 || http.status >= 500 || http.status == 0) {
    res.retryable = true;
    if (http.ratelimit_retry_after > 0) {
      res.retry_after_seconds = static_cast<int64_t>(http.ratelimit_retry_after);
    }
  }
}

DiscordMessageEvent to_discord_message_event(const dpp::message& msg) {
  DiscordMessageEvent ev;
  ev.message_id = static_cast<uint64_t>(msg.id);
  ev.channel_id = static_cast<uint64_t>(msg.channel_id);
  ev.guild_id = static_cast<uint64_t>(msg.guild_id);
  if (auto* ch = dpp::find_channel(msg.channel_id)) {
    ev.parent_id = static_cast<uint64_t>(ch->parent_id);
  }
  ev.author_id = static_cast<uint64_t>(msg.author.id);
  ev.author_username = msg.author.username;
  ev.author_avatar_url = msg.author.get_avatar_url();
  ev.is_bot = msg.author.is_bot();
  if (msg.webhook_id != 0) {
    ev.webhook_id = static_cast<uint64_t>(msg.webhook_id);
  }
  if (msg.message_reference.message_id != 0 && msg.message_reference.type == dpp::mrt_default) {
    ev.reply_to_message_id = static_cast<uint64_t>(msg.message_reference.message_id);
    if (msg.message_reference.channel_id != 0) {
      ev.reply_to_channel_id = static_cast<uint64_t>(msg.message_reference.channel_id);
    }
  }
  ev.content = msg.content;
  if (ev.content.empty() && !msg.components.empty()) {
    ev.content = extract_components_v2_text(msg.components);
  }
  ev.attachments = convert_attachments(msg.attachments);
  if (!msg.member.get_roles().empty() || msg.member.user_id != 0 || msg.member.guild_id != 0) {
    ev.author_has_roles = true;
    ev.author_roles = convert_snowflakes(msg.member.get_roles());
  }
  return ev;
}

}  // namespace

DiscordAdapter::DiscordAdapter(dpp::cluster& cluster) : cluster_(cluster) {
}

void DiscordAdapter::attach_callbacks(DiscordEventCallbacks callbacks) {
  callbacks_ = std::move(callbacks);

  cluster_.on_ready([this](const dpp::ready_t& event) {
    if (callbacks_.on_ready) {
      callbacks_.on_ready(event);
    }
  });

  cluster_.on_slashcommand([this](const dpp::slashcommand_t& event) {
    if (callbacks_.on_slash_command) {
      callbacks_.on_slash_command(event);
    }
  });

  cluster_.on_autocomplete([this](const dpp::autocomplete_t& event) {
    if (callbacks_.on_autocomplete) {
      callbacks_.on_autocomplete(event);
    }
  });

  cluster_.on_thread_create([this](const dpp::thread_create_t& event) {
    if (!callbacks_.on_thread_create) {
      return;
    }
    callbacks_.on_thread_create(to_discord_thread_event(event.created));
  });

  cluster_.on_thread_update([this](const dpp::thread_update_t& event) {
    if (!callbacks_.on_thread_update) {
      return;
    }
    callbacks_.on_thread_update(to_discord_thread_event(event.updated));
  });

  cluster_.on_thread_delete([this](const dpp::thread_delete_t& event) {
    if (!callbacks_.on_thread_delete) {
      return;
    }
    DiscordThreadDeleteEvent ev;
    ev.thread_id = static_cast<uint64_t>(event.deleted.id);
    ev.guild_id = static_cast<uint64_t>(event.deleted.guild_id);
    ev.forum_channel_id = static_cast<uint64_t>(event.deleted.parent_id);
    callbacks_.on_thread_delete(ev);
  });

  cluster_.on_message_create([this](const dpp::message_create_t& event) {
    if (!callbacks_.on_message_create) {
      return;
    }
    callbacks_.on_message_create(to_discord_message_event(event.msg));
  });

  cluster_.on_message_update([this](const dpp::message_update_t& event) {
    if (!callbacks_.on_message_update) {
      return;
    }
    callbacks_.on_message_update(to_discord_message_event(event.msg));
  });

  cluster_.on_message_delete([this](const dpp::message_delete_t& event) {
    if (!callbacks_.on_message_delete) {
      return;
    }
    DiscordMessageDeleteEvent ev;
    ev.message_id = static_cast<uint64_t>(event.id);
    ev.channel_id = static_cast<uint64_t>(event.channel_id);
    callbacks_.on_message_delete(ev);
  });
}

void DiscordAdapter::register_global_commands(const std::vector<dpp::slashcommand>& commands) {
  Logger::info("[discord] Registering " + std::to_string(commands.size()) +
               " global slash command(s)");
  cluster_.global_bulk_command_create(commands, [](const dpp::confirmation_callback_t& cc) {
    if (cc.is_error()) {
      Logger::error("[discord] Failed to register global slash commands: " +
                    cc.get_error().human_readable);
    } else {
      Logger::debug("[discord] Global slash commands synced cleanly");
    }
  });
}

void DiscordAdapter::reply_autocomplete(const dpp::autocomplete_t& event,
                                        const std::vector<dpp::command_option_choice>& choices) {
  dpp::interaction_response resp(dpp::ir_autocomplete_reply);
  const std::size_t limit = std::min<std::size_t>(choices.size(), 25);
  for (std::size_t i = 0; i < limit; ++i) {
    resp.add_autocomplete_choice(choices[i]);
  }
  cluster_.interaction_response_create(event.command.id, event.command.token, resp);
}

DiscordThreadCreateResult DiscordAdapter::create_forum_thread(
    uint64_t forum_channel_id, const std::string& title,
    const std::vector<DiscordComponentBlock>& blocks, const std::vector<uint64_t>& applied_tags) {
  auto promise = std::make_shared<std::promise<DiscordThreadCreateResult>>();
  auto future = promise->get_future();

  json tags = json::array();
  for (uint64_t tid : applied_tags) {
    tags.push_back(std::to_string(tid));
  }

  json payload = {
      {"name", title},
      {"auto_archive_duration", 10080},  // 1 week
      {"message",
       {
           {"flags", kComponentsV2Flag},
           {"components", build_components_v2_json(blocks)},
           {"allowed_mentions", {{"parse", json::array()}}},
       }},
  };
  if (!tags.empty()) {
    payload["applied_tags"] = std::move(tags);
  }

  cluster_.post_rest(
      API_PATH "/channels", std::to_string(forum_channel_id), "threads", dpp::m_post,
      payload.dump(), [promise](json&, const dpp::http_request_completion_t& http) {
        DiscordThreadCreateResult res;
        if (http.status >= 200 && http.status < 300) {
          res.ok = true;
          auto parsed = json::parse(http.body, nullptr, false);
          if (!parsed.is_discarded()) {
            if (parsed.contains("id") && parsed["id"].is_string()) {
              try {
                res.thread_id = std::stoull(parsed["id"].get<std::string>());
              } catch (const std::exception& ex) {
                Logger::debug(std::string("[discord] Failed to parse created thread id: ") +
                              ex.what());
              }
            }
            if (parsed.contains("message") && parsed["message"].is_object() &&
                parsed["message"].contains("id") && parsed["message"]["id"].is_string()) {
              try {
                res.starter_message_id = std::stoull(parsed["message"]["id"].get<std::string>());
              } catch (const std::exception& ex) {
                Logger::debug(std::string("[discord] Failed to parse starter message id: ") +
                              ex.what());
              }
            }
          }
          if (res.starter_message_id == 0) {
            // In Discord Forum threads, the initial starter message ID equals the thread ID.
            res.starter_message_id = res.thread_id;
          }
        } else {
          apply_http_error_metadata_from_http(res, http, "Discord create_forum_thread");
        }
        try {
          promise->set_value(std::move(res));
        } catch (const std::future_error&) {
        }
      });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] create_forum_thread timed out in forum " +
                 std::to_string(forum_channel_id));
    DiscordThreadCreateResult timeout_res;
    timeout_res.retryable = true;
    timeout_res.error_message = "Discord create_forum_thread timed out";
    return timeout_res;
  }
  return future.get();
}

DiscordSimpleResult DiscordAdapter::edit_thread(
    uint64_t thread_id, uint64_t /*guild_id*/, const std::optional<std::string>& name,
    std::optional<bool> archived, std::optional<bool> locked,
    const std::optional<std::vector<uint64_t>>& applied_tags) {
  auto patch_once = [&](const json& patch_payload) -> DiscordSimpleResult {
    auto promise = std::make_shared<std::promise<DiscordSimpleResult>>();
    auto future = promise->get_future();

    cluster_.post_rest(
        API_PATH "/channels", std::to_string(thread_id), "", dpp::m_patch, patch_payload.dump(),
        [promise](json&, const dpp::http_request_completion_t& http) {
          DiscordSimpleResult res;
          if (http.status >= 200 && http.status < 300) {
            res.ok = true;
          } else {
            res.error_message = "Discord PATCH thread HTTP " + std::to_string(http.status);
            if (!http.body.empty()) {
              res.error_message += ": " + http.body;
            }
            res.thread_archived =
                is_archived_thread_error(http.status, res.error_message, http.body);
            if (http.status == 429 || http.status >= 500 || http.status == 0) {
              res.retryable = true;
              if (http.ratelimit_retry_after > 0) {
                res.retry_after_seconds = static_cast<int64_t>(http.ratelimit_retry_after);
              }
            }
          }
          try {
            promise->set_value(std::move(res));
          } catch (const std::future_error&) {
          }
        });

    if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
      DiscordSimpleResult timeout_res;
      timeout_res.retryable = true;
      timeout_res.error_message = "Discord edit_thread timed out";
      return timeout_res;
    }
    return future.get();
  };

  json payload = json::object();
  if (name.has_value()) {
    payload["name"] = *name;
  }
  if (archived.has_value()) {
    payload["archived"] = *archived;
  }
  if (locked.has_value()) {
    payload["locked"] = *locked;
  }
  if (applied_tags.has_value()) {
    json tags = json::array();
    for (uint64_t tid : *applied_tags) {
      tags.push_back(std::to_string(tid));
    }
    payload["applied_tags"] = std::move(tags);
  }

  // Discord rejects modifying locked/tags/name while a thread is archived (error 50083).
  // When reopening (archived=false) alongside other fields, unarchive first, then apply the rest.
  if (archived.has_value() && !*archived && payload.size() > 1) {
    DiscordSimpleResult unarchive_res = patch_once(json{{"archived", false}});
    if (!unarchive_res.ok) {
      return unarchive_res;
    }
    json rest = payload;
    rest.erase("archived");
    return patch_once(rest);
  }

  DiscordSimpleResult res = patch_once(payload);
  if (!res.ok && res.thread_archived) {
    Logger::warn("[discord] PATCH thread " + std::to_string(thread_id) +
                 " returned 50083 (archived); temporarily unarchiving to apply update");
    DiscordSimpleResult unarchive_res = patch_once(json{{"archived", false}});
    if (!unarchive_res.ok) {
      return unarchive_res;
    }
    res = patch_once(payload);
    if (res.ok && !archived.has_value()) {
      // Preserve archived state when only metadata (name/tags/locked) was modified.
      patch_once(json{{"archived", true}});
    }
  }
  return res;
}

DiscordSimpleResult DiscordAdapter::delete_thread(uint64_t thread_id) {
  auto promise = std::make_shared<std::promise<DiscordSimpleResult>>();
  auto future = promise->get_future();

  cluster_.channel_delete(dpp::snowflake(thread_id),
                          [promise](const dpp::confirmation_callback_t& cc) {
                            DiscordSimpleResult res;
                            if (cc.is_error()) {
                              if (cc.http_info.status == 404) {
                                res.ok = true;
                              } else {
                                apply_http_error_metadata(res, cc);
                              }
                            } else {
                              res.ok = true;
                            }
                            try {
                              promise->set_value(std::move(res));
                            } catch (const std::future_error&) {
                            }
                          });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] delete_thread timed out for thread " + std::to_string(thread_id));
    DiscordSimpleResult timeout_res;
    timeout_res.retryable = true;
    timeout_res.error_message = "Discord delete_thread timed out";
    return timeout_res;
  }
  return future.get();
}

DiscordMessageResult DiscordAdapter::post_components_message(
    uint64_t thread_id, const std::vector<DiscordComponentBlock>& blocks,
    std::optional<uint64_t> reply_to_message_id) {
  auto promise = std::make_shared<std::promise<DiscordMessageResult>>();
  auto future = promise->get_future();

  json payload = {
      {"flags", kComponentsV2Flag},
      {"components", build_components_v2_json(blocks)},
      {"allowed_mentions", {{"parse", json::array()}}},
  };
  if (reply_to_message_id.has_value() && *reply_to_message_id != 0) {
    payload["message_reference"] = {
        {"message_id", std::to_string(*reply_to_message_id)},
        {"fail_if_not_exists", false},
    };
  }

  cluster_.post_rest(
      API_PATH "/channels", std::to_string(thread_id), "messages", dpp::m_post, payload.dump(),
      [promise](json&, const dpp::http_request_completion_t& http) {
        DiscordMessageResult res;
        if (http.status >= 200 && http.status < 300) {
          res.ok = true;
          auto parsed = json::parse(http.body, nullptr, false);
          if (!parsed.is_discarded() && parsed.contains("id") && parsed["id"].is_string()) {
            try {
              res.message_id = std::stoull(parsed["id"].get<std::string>());
            } catch (const std::exception& ex) {
              Logger::debug(std::string("[discord] Failed to parse posted message id: ") +
                            ex.what());
            }
          }
        } else {
          apply_http_error_metadata_from_http(res, http, "Discord post_components_message");
          res.thread_archived = is_archived_thread_error(http.status, res.error_message, http.body);
        }
        try {
          promise->set_value(std::move(res));
        } catch (const std::future_error&) {
        }
      });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] post_components_message timed out in thread " +
                 std::to_string(thread_id));
    DiscordMessageResult timeout_res;
    timeout_res.retryable = true;
    timeout_res.error_message = "Discord post_components_message timed out";
    return timeout_res;
  }
  return future.get();
}

DiscordSimpleResult DiscordAdapter::edit_components_message(
    uint64_t thread_id, uint64_t message_id, const std::vector<DiscordComponentBlock>& blocks) {
  auto promise = std::make_shared<std::promise<DiscordSimpleResult>>();
  auto future = promise->get_future();

  json payload = {
      {"flags", kComponentsV2Flag},
      {"components", build_components_v2_json(blocks)},
      {"allowed_mentions", {{"parse", json::array()}}},
  };

  cluster_.post_rest(
      API_PATH "/channels", std::to_string(thread_id), "messages/" + std::to_string(message_id),
      dpp::m_patch, payload.dump(), [promise](json&, const dpp::http_request_completion_t& http) {
        DiscordSimpleResult res;
        if (http.status >= 200 && http.status < 300) {
          res.ok = true;
        } else {
          apply_http_error_metadata_from_http(res, http, "Discord edit_components_message");
          res.thread_archived = is_archived_thread_error(http.status, res.error_message, http.body);
        }
        try {
          promise->set_value(std::move(res));
        } catch (const std::future_error&) {
        }
      });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] edit_components_message timed out for msg " +
                 std::to_string(message_id) + " in thread " + std::to_string(thread_id));
    DiscordSimpleResult timeout_res;
    timeout_res.retryable = true;
    timeout_res.error_message = "Discord edit_components_message timed out";
    return timeout_res;
  }
  return future.get();
}

DiscordSimpleResult DiscordAdapter::delete_message(uint64_t thread_id, uint64_t message_id) {
  auto promise = std::make_shared<std::promise<DiscordSimpleResult>>();
  auto future = promise->get_future();

  cluster_.message_delete(dpp::snowflake(message_id), dpp::snowflake(thread_id),
                          [promise](const dpp::confirmation_callback_t& cc) {
                            DiscordSimpleResult res;
                            if (cc.is_error()) {
                              if (cc.http_info.status == 404) {
                                res.ok = true;  // Already deleted on Discord
                              } else {
                                apply_http_error_metadata(res, cc);
                              }
                            } else {
                              res.ok = true;
                            }
                            try {
                              promise->set_value(std::move(res));
                            } catch (const std::future_error&) {
                            }
                          });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] delete_message timed out for msg " + std::to_string(message_id) +
                 " in thread " + std::to_string(thread_id));
    DiscordSimpleResult timeout_res;
    timeout_res.retryable = true;
    timeout_res.error_message = "Discord delete_message timed out";
    return timeout_res;
  }
  return future.get();
}

std::optional<ForumWebhook> DiscordAdapter::get_or_create_forum_webhook(uint64_t forum_channel_id,
                                                                        ISyncDatabase& db) {
  if (auto cached = db.find_forum_webhook(forum_channel_id)) {
    return cached;
  }

  auto list_promise = std::make_shared<std::promise<std::optional<ForumWebhook>>>();
  auto list_future = list_promise->get_future();

  cluster_.get_channel_webhooks(
      dpp::snowflake(forum_channel_id),
      [list_promise, forum_channel_id](const dpp::confirmation_callback_t& cc) {
        std::optional<ForumWebhook> found;
        if (!cc.is_error()) {
          const auto& webhooks = std::get<dpp::webhook_map>(cc.value);
          for (const auto& [id, wh] : webhooks) {
            if (wh.name == kSyncWebhookName && !wh.token.empty()) {
              found = ForumWebhook{forum_channel_id, static_cast<uint64_t>(id), wh.token};
              break;
            }
          }
        }
        try {
          list_promise->set_value(std::move(found));
        } catch (const std::future_error&) {
        }
      });

  if (list_future.wait_for(kDiscordRestTimeout) == std::future_status::ready) {
    if (auto existing = list_future.get(); existing.has_value()) {
      db.insert(*existing);
      return existing;
    }
  }

  auto create_promise = std::make_shared<std::promise<std::optional<ForumWebhook>>>();
  auto create_future = create_promise->get_future();

  dpp::webhook new_wh;
  new_wh.channel_id = dpp::snowflake(forum_channel_id);
  new_wh.name = kSyncWebhookName;

  cluster_.create_webhook(
      new_wh, [create_promise, forum_channel_id](const dpp::confirmation_callback_t& cc) {
        std::optional<ForumWebhook> created;
        if (!cc.is_error()) {
          const auto& wh = std::get<dpp::webhook>(cc.value);
          if (wh.id != 0 && !wh.token.empty()) {
            created = ForumWebhook{forum_channel_id, static_cast<uint64_t>(wh.id), wh.token};
          }
        }
        try {
          create_promise->set_value(std::move(created));
        } catch (const std::future_error&) {
        }
      });

  if (create_future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] Timed out creating webhook in forum " +
                 std::to_string(forum_channel_id));
    return std::nullopt;
  }
  auto created = create_future.get();
  if (created.has_value()) {
    db.insert(*created);
    Logger::info("[discord] Created forum webhook id=" + std::to_string(created->webhook_id) +
                 " in forum " + std::to_string(forum_channel_id));
  } else {
    Logger::warn("[discord] Could not create webhook in forum " + std::to_string(forum_channel_id) +
                 " (missing Manage Webhooks permission?); falling back to bot messages");
  }
  return created;
}

DiscordMessageResult DiscordAdapter::execute_webhook_components_in_thread(
    const ForumWebhook& webhook, uint64_t thread_id,
    const std::vector<DiscordComponentBlock>& blocks, const std::string& username,
    const std::string& avatar_url) {
  json payload = {
      {"username", sanitize_webhook_username(username)},
      {"flags", kComponentsV2Flag},
      {"components", build_components_v2_json(blocks)},
      {"allowed_mentions", {{"parse", json::array()}}},
  };
  if (!avatar_url.empty()) {
    payload["avatar_url"] = avatar_url;
  }

  const std::string url = "https://discord.com/api/v10/webhooks/" +
                          std::to_string(webhook.webhook_id) + "/" + webhook.webhook_token +
                          "?wait=true&thread_id=" + std::to_string(thread_id) +
                          "&with_components=true";

  auto promise = std::make_shared<std::promise<DiscordMessageResult>>();
  auto future = promise->get_future();

  cluster_.request(
      url, dpp::m_post,
      [promise](const dpp::http_request_completion_t& http) {
        DiscordMessageResult res;
        if (http.status >= 200 && http.status < 300) {
          res.ok = true;
          auto parsed = json::parse(http.body, nullptr, false);
          if (!parsed.is_discarded() && parsed.contains("id") && parsed["id"].is_string()) {
            try {
              res.message_id = std::stoull(parsed["id"].get<std::string>());
            } catch (const std::exception& ex) {
              Logger::debug(std::string("[discord] Failed to parse webhook message id: ") +
                            ex.what());
            }
          }
        } else {
          res.webhook_missing = (http.status == 404 || http.status == 401);
          apply_http_error_metadata_from_http(res, http, "Discord webhook execute");
          res.thread_archived = is_archived_thread_error(http.status, res.error_message, http.body);
        }
        try {
          promise->set_value(std::move(res));
        } catch (const std::future_error&) {
        }
      },
      payload.dump(), "application/json");

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] Webhook execute timed out in thread " + std::to_string(thread_id));
    DiscordMessageResult timeout_res;
    timeout_res.retryable = true;
    timeout_res.error_message = "Discord webhook execute timed out";
    return timeout_res;
  }
  return future.get();
}

DiscordSimpleResult DiscordAdapter::edit_webhook_components_in_thread(
    const ForumWebhook& webhook, uint64_t thread_id, uint64_t message_id,
    const std::vector<DiscordComponentBlock>& blocks) {
  json payload = {
      {"flags", kComponentsV2Flag},
      {"components", build_components_v2_json(blocks)},
      {"allowed_mentions", {{"parse", json::array()}}},
  };
  const std::string url = "https://discord.com/api/v10/webhooks/" +
                          std::to_string(webhook.webhook_id) + "/" + webhook.webhook_token +
                          "/messages/" + std::to_string(message_id) +
                          "?thread_id=" + std::to_string(thread_id) + "&with_components=true";

  auto promise = std::make_shared<std::promise<DiscordSimpleResult>>();
  auto future = promise->get_future();

  cluster_.request(
      url, dpp::m_patch,
      [promise](const dpp::http_request_completion_t& http) {
        DiscordSimpleResult res;
        if (http.status >= 200 && http.status < 300) {
          res.ok = true;
        } else {
          res.webhook_missing = (http.status == 404 || http.status == 401);
          apply_http_error_metadata_from_http(res, http, "Discord webhook edit");
          res.thread_archived = is_archived_thread_error(http.status, res.error_message, http.body);
        }
        try {
          promise->set_value(std::move(res));
        } catch (const std::future_error&) {
        }
      },
      payload.dump(), "application/json");

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] Webhook edit timed out for msg " + std::to_string(message_id) +
                 " in thread " + std::to_string(thread_id));
    DiscordSimpleResult timeout_res;
    timeout_res.retryable = true;
    timeout_res.error_message = "Discord webhook edit timed out";
    return timeout_res;
  }
  return future.get();
}

DiscordSimpleResult DiscordAdapter::delete_webhook_message_in_thread(const ForumWebhook& webhook,
                                                                     uint64_t thread_id,
                                                                     uint64_t message_id) {
  const std::string url = "https://discord.com/api/v10/webhooks/" +
                          std::to_string(webhook.webhook_id) + "/" + webhook.webhook_token +
                          "/messages/" + std::to_string(message_id) +
                          "?thread_id=" + std::to_string(thread_id);

  auto promise = std::make_shared<std::promise<DiscordSimpleResult>>();
  auto future = promise->get_future();

  cluster_.request(
      url, dpp::m_delete,
      [promise](const dpp::http_request_completion_t& http) {
        DiscordSimpleResult res;
        if ((http.status >= 200 && http.status < 300) || http.status == 404) {
          res.ok = true;
        } else {
          res.error_message = "Discord webhook delete HTTP " + std::to_string(http.status);
          if (!http.body.empty()) {
            res.error_message += ": " + http.body;
          }
          res.thread_archived = is_archived_thread_error(http.status, res.error_message, http.body);
          if (http.status == 429 || http.status >= 500 || http.status == 0) {
            res.retryable = true;
            if (http.ratelimit_retry_after > 0) {
              res.retry_after_seconds = static_cast<int64_t>(http.ratelimit_retry_after);
            }
          }
        }
        try {
          promise->set_value(std::move(res));
        } catch (const std::future_error&) {
        }
      },
      "", "application/json");

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] Webhook delete timed out for msg " + std::to_string(message_id) +
                 " in thread " + std::to_string(thread_id));
    DiscordSimpleResult timeout_res;
    timeout_res.retryable = true;
    timeout_res.error_message = "Discord webhook delete timed out";
    return timeout_res;
  }
  return future.get();
}

std::vector<ForumTagInfo> DiscordAdapter::get_forum_tags(uint64_t forum_channel_id) {
  if (auto* cached = dpp::find_channel(dpp::snowflake(forum_channel_id))) {
    std::vector<ForumTagInfo> tags;
    tags.reserve(cached->available_tags.size());
    for (const auto& t : cached->available_tags) {
      tags.push_back(ForumTagInfo{static_cast<uint64_t>(t.id), t.name});
    }
    return tags;
  }

  auto promise = std::make_shared<std::promise<std::vector<ForumTagInfo>>>();
  auto future = promise->get_future();

  cluster_.channel_get(dpp::snowflake(forum_channel_id),
                       [promise, forum_channel_id](const dpp::confirmation_callback_t& cc) {
                         std::vector<ForumTagInfo> tags;
                         if (cc.is_error()) {
                           Logger::warn("[discord] Failed to fetch forum tags for channel " +
                                        std::to_string(forum_channel_id) + ": " +
                                        cc.get_error().message);
                         } else {
                           const auto& ch = std::get<dpp::channel>(cc.value);
                           tags.reserve(ch.available_tags.size());
                           for (const auto& t : ch.available_tags) {
                             tags.push_back(ForumTagInfo{static_cast<uint64_t>(t.id), t.name});
                           }
                         }
                         try {
                           promise->set_value(std::move(tags));
                         } catch (const std::future_error&) {
                         }
                       });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] get_forum_tags timed out for channel " +
                 std::to_string(forum_channel_id));
    return {};
  }
  return future.get();
}

std::optional<uint64_t> DiscordAdapter::create_forum_tag(uint64_t forum_channel_id,
                                                         const std::string& name) {
  auto get_promise = std::make_shared<std::promise<std::optional<dpp::channel>>>();
  auto get_future = get_promise->get_future();

  cluster_.channel_get(dpp::snowflake(forum_channel_id),
                       [get_promise, forum_channel_id](const dpp::confirmation_callback_t& cc) {
                         std::optional<dpp::channel> ch;
                         if (cc.is_error()) {
                           Logger::warn("[discord] Failed to load forum channel " +
                                        std::to_string(forum_channel_id) +
                                        " before creating tag: " + cc.get_error().message);
                         } else {
                           ch = std::get<dpp::channel>(cc.value);
                         }
                         try {
                           get_promise->set_value(std::move(ch));
                         } catch (const std::future_error&) {
                         }
                       });

  if (get_future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] Timed out loading forum channel " + std::to_string(forum_channel_id) +
                 " to create tag '" + name + "'");
    return std::nullopt;
  }
  auto ch_opt = get_future.get();
  if (!ch_opt.has_value()) {
    return std::nullopt;
  }

  dpp::channel updated = *ch_opt;
  if (updated.available_tags.size() >= TagSyncMapper::kMaxForumTags) {
    Logger::warn("[discord] Cannot create tag '" + name + "' in forum " +
                 std::to_string(forum_channel_id) + ": 20-tag limit reached");
    return std::nullopt;
  }

  dpp::forum_tag new_tag;
  new_tag.name = name;
  updated.available_tags.push_back(new_tag);

  auto edit_promise = std::make_shared<std::promise<std::optional<uint64_t>>>();
  auto edit_future = edit_promise->get_future();

  cluster_.channel_edit(
      updated, [edit_promise, forum_channel_id, name](const dpp::confirmation_callback_t& cc) {
        std::optional<uint64_t> created_id;
        if (cc.is_error()) {
          Logger::warn("[discord] Failed to create forum tag '" + name + "' in channel " +
                       std::to_string(forum_channel_id) + ": " + cc.get_error().message);
        } else {
          const auto& res_ch = std::get<dpp::channel>(cc.value);
          for (const auto& t : res_ch.available_tags) {
            if (t.name == name) {
              created_id = static_cast<uint64_t>(t.id);
              Logger::info("[discord] Created forum tag '" + name +
                           "' (id=" + std::to_string(*created_id) + ") in channel " +
                           std::to_string(forum_channel_id));
              break;
            }
          }
        }
        try {
          edit_promise->set_value(created_id);
        } catch (const std::future_error&) {
        }
      });

  if (edit_future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] Timed out creating forum tag '" + name + "' in channel " +
                 std::to_string(forum_channel_id));
    return std::nullopt;
  }
  return edit_future.get();
}

std::optional<std::string> DiscordAdapter::resolve_username(uint64_t user_id) const {
  if (auto* user = dpp::find_user(dpp::snowflake(user_id))) {
    return user->username;
  }
  return std::nullopt;
}

std::optional<std::string> DiscordAdapter::resolve_channel_name(uint64_t channel_id) const {
  if (auto* ch = dpp::find_channel(dpp::snowflake(channel_id))) {
    return ch->name;
  }
  return std::nullopt;
}

std::optional<std::string> DiscordAdapter::resolve_role_name(uint64_t role_id) const {
  if (auto* role = dpp::find_role(dpp::snowflake(role_id))) {
    return role->name;
  }
  return std::nullopt;
}

DiscordThreadFetchResult DiscordAdapter::get_thread(uint64_t thread_id) {
  auto promise = std::make_shared<std::promise<DiscordThreadFetchResult>>();
  auto future = promise->get_future();

  cluster_.thread_get(dpp::snowflake(thread_id),
                      [promise, thread_id](const dpp::confirmation_callback_t& cc) {
                        DiscordThreadFetchResult res;
                        if (cc.is_error()) {
                          if (cc.http_info.status == 404 || cc.get_error().code == 10003) {
                            res.not_found = true;
                          } else {
                            Logger::warn("[discord] get_thread failed for thread " +
                                         std::to_string(thread_id) + ": " + cc.get_error().message);
                          }
                        } else {
                          res.ok = true;
                          res.thread = to_discord_thread_event(std::get<dpp::thread>(cc.value));
                        }
                        try {
                          promise->set_value(std::move(res));
                        } catch (const std::future_error&) {
                        }
                      });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] get_thread timed out for thread " + std::to_string(thread_id));
    return {};
  }
  return future.get();
}

std::optional<DiscordMessageEvent> DiscordAdapter::get_message(uint64_t channel_id,
                                                               uint64_t message_id) {
  if (channel_id == 0 || message_id == 0) {
    return std::nullopt;
  }
  auto promise = std::make_shared<std::promise<std::optional<DiscordMessageEvent>>>();
  auto future = promise->get_future();

  cluster_.message_get(dpp::snowflake(message_id), dpp::snowflake(channel_id),
                       [promise, channel_id, message_id](const dpp::confirmation_callback_t& cc) {
                         std::optional<DiscordMessageEvent> out;
                         if (cc.is_error()) {
                           Logger::debug("[discord] get_message failed for msg " +
                                         std::to_string(message_id) + " in channel " +
                                         std::to_string(channel_id) + ": " +
                                         cc.get_error().message);
                         } else {
                           out = to_discord_message_event(std::get<dpp::message>(cc.value));
                         }
                         try {
                           promise->set_value(std::move(out));
                         } catch (const std::future_error&) {
                         }
                       });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] get_message timed out for msg " + std::to_string(message_id) +
                 " in channel " + std::to_string(channel_id));
    return std::nullopt;
  }
  return future.get();
}

std::optional<std::vector<DiscordMessageEvent>> DiscordAdapter::get_messages_after(
    uint64_t channel_id, uint64_t after_message_id, uint64_t limit) {
  auto promise = std::make_shared<std::promise<std::optional<std::vector<DiscordMessageEvent>>>>();
  auto future = promise->get_future();

  const uint64_t clamped_limit = std::min<uint64_t>(std::max<uint64_t>(limit, 1), 100);
  cluster_.messages_get(
      dpp::snowflake(channel_id), 0, 0, dpp::snowflake(after_message_id), clamped_limit,
      [promise, channel_id](const dpp::confirmation_callback_t& cc) {
        std::optional<std::vector<DiscordMessageEvent>> out;
        if (cc.is_error()) {
          Logger::warn("[discord] get_messages_after failed for channel " +
                       std::to_string(channel_id) + ": " + cc.get_error().message);
        } else {
          const auto& msg_map = std::get<dpp::message_map>(cc.value);
          std::vector<DiscordMessageEvent> msgs;
          msgs.reserve(msg_map.size());
          for (const auto& [id, msg] : msg_map) {
            (void)id;
            msgs.push_back(to_discord_message_event(msg));
          }
          std::sort(msgs.begin(), msgs.end(),
                    [](const DiscordMessageEvent& a, const DiscordMessageEvent& b) {
                      return a.message_id < b.message_id;
                    });
          out = std::move(msgs);
        }
        try {
          promise->set_value(std::move(out));
        } catch (const std::future_error&) {
        }
      });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] get_messages_after timed out for channel " +
                 std::to_string(channel_id));
    return std::nullopt;
  }
  return future.get();
}

std::optional<std::vector<DiscordThreadEvent>> DiscordAdapter::get_active_threads(
    uint64_t guild_id) {
  auto promise = std::make_shared<std::promise<std::optional<std::vector<DiscordThreadEvent>>>>();
  auto future = promise->get_future();

  cluster_.threads_get_active(
      dpp::snowflake(guild_id), [promise, guild_id](const dpp::confirmation_callback_t& cc) {
        std::optional<std::vector<DiscordThreadEvent>> out;
        if (cc.is_error()) {
          Logger::warn("[discord] get_active_threads failed for guild " + std::to_string(guild_id) +
                       ": " + cc.get_error().message);
        } else {
          const auto& active = std::get<dpp::active_threads>(cc.value);
          std::vector<DiscordThreadEvent> threads;
          threads.reserve(active.size());
          for (const auto& [id, info] : active) {
            (void)id;
            threads.push_back(to_discord_thread_event(info.active_thread));
          }
          out = std::move(threads);
        }
        try {
          promise->set_value(std::move(out));
        } catch (const std::future_error&) {
        }
      });

  if (future.wait_for(kDiscordRestTimeout) != std::future_status::ready) {
    Logger::warn("[discord] get_active_threads timed out for guild " + std::to_string(guild_id));
    return std::nullopt;
  }
  return future.get();
}

DiscordMemberContext DiscordAdapter::get_member_context(uint64_t guild_id, uint64_t user_id,
                                                        bool has_hinted_roles,
                                                        const std::vector<uint64_t>& hinted_roles) {
  DiscordMemberContext ctx;
  if (guild_id == 0 || user_id == 0) {
    return ctx;
  }

  dpp::guild_member gm;
  bool have_member = false;
  if (has_hinted_roles) {
    std::vector<dpp::snowflake> role_sfs;
    role_sfs.reserve(hinted_roles.size());
    for (uint64_t rid : hinted_roles) {
      role_sfs.emplace_back(rid);
    }
    gm.guild_id = dpp::snowflake(guild_id);
    gm.user_id = dpp::snowflake(user_id);
    gm.set_roles(role_sfs);
    ctx.role_ids = hinted_roles;
    have_member = true;
  } else {
    auto cached = dpp::find_guild_member(dpp::snowflake(guild_id), dpp::snowflake(user_id));
    if (cached.user_id != 0) {
      gm = std::move(cached);
      ctx.role_ids = convert_snowflakes(gm.get_roles());
      have_member = true;
    } else {
      auto promise = std::make_shared<std::promise<std::optional<dpp::guild_member>>>();
      auto future = promise->get_future();
      cluster_.guild_get_member(
          dpp::snowflake(guild_id), dpp::snowflake(user_id),
          [promise, guild_id, user_id](const dpp::confirmation_callback_t& cc) {
            std::optional<dpp::guild_member> out;
            if (cc.is_error()) {
              Logger::debug("[discord] guild_get_member failed (guild=" + std::to_string(guild_id) +
                            ", user=" + std::to_string(user_id) + "): " + cc.get_error().message);
            } else {
              out = std::get<dpp::guild_member>(cc.value);
            }
            try {
              promise->set_value(std::move(out));
            } catch (const std::future_error&) {
            }
          });
      if (future.wait_for(kDiscordRestTimeout) == std::future_status::ready) {
        if (auto fetched = future.get(); fetched.has_value()) {
          gm = std::move(*fetched);
          ctx.role_ids = convert_snowflakes(gm.get_roles());
          have_member = true;
        }
      } else {
        Logger::warn("[discord] guild_get_member timed out (guild=" + std::to_string(guild_id) +
                     ", user=" + std::to_string(user_id) + ")");
      }
    }
  }

  if (auto* g = dpp::find_guild(dpp::snowflake(guild_id))) {
    if (g->owner_id == dpp::snowflake(user_id)) {
      ctx.is_guild_admin = true;
    } else if (have_member) {
      const dpp::permission perms = g->base_permissions(gm);
      if (perms.can(dpp::p_administrator) || perms.can(dpp::p_manage_guild)) {
        ctx.is_guild_admin = true;
      }
    }
  }

  return ctx;
}

}  // namespace syncbot
