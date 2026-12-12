#ifndef SYNCBOT_SYNC_MARKDOWN_TRANSLATOR_HPP
#define SYNCBOT_SYNC_MARKDOWN_TRANSLATOR_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace syncbot {

struct DiscordAttachmentRef {
  std::string filename;
  std::string url;
  bool is_image = false;
};

struct DiscordToGitHubContext {
  std::function<std::optional<std::string>(uint64_t user_id)> resolve_username;
  std::function<std::optional<std::string>(uint64_t channel_id)> resolve_channel_name;
  std::function<std::optional<std::string>(uint64_t role_id)> resolve_role_name;
  std::vector<DiscordAttachmentRef> attachments;
};

struct GitHubToDiscordContext {
  std::string repo_full_name;
};

struct DiscordMessageSegment {
  std::string text;
  std::string image_url;
};

class MarkdownTranslator {
public:
  static constexpr std::size_t kDefaultDiscordChunkLimit = 1950;
  static constexpr std::size_t kDefaultDiscordTruncateLimit = 1900;

  static std::string discord_to_github(std::string_view markdown,
                                       const DiscordToGitHubContext& ctx = {});

  static std::string github_to_discord(std::string_view markdown,
                                       const GitHubToDiscordContext& ctx = {});

  static std::vector<DiscordMessageSegment> split_github_to_discord_segments(
      std::string_view markdown,
      const GitHubToDiscordContext& ctx = {},
      std::size_t max_len = kDefaultDiscordChunkLimit);

  static std::vector<std::string> split_for_discord(
      std::string_view text,
      std::size_t max_len = kDefaultDiscordChunkLimit);

  static std::string truncate_for_discord(
      std::string_view text,
      std::string_view fallback_url = {},
      std::size_t max_len = kDefaultDiscordTruncateLimit);

  static std::string format_reply_quote(std::string_view author,
                                        std::string_view body,
                                        std::size_t max_chars = 250);

  // Deterministic content fingerprint for echo-loop edit detection.
  static std::string content_hash(std::string_view text);
};

}  // namespace syncbot

#endif  // SYNCBOT_SYNC_MARKDOWN_TRANSLATOR_HPP
