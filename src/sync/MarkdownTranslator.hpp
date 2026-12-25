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

struct DiscordComponentBlock {
  bool is_media_gallery = false;
  std::string text;                     // Used when is_media_gallery == false (type: 10)
  std::vector<std::string> image_urls;  // Used when is_media_gallery == true (type: 12, 1..10 items)
};

struct DiscordComponentMessage {
  std::vector<DiscordComponentBlock> blocks;

  std::size_t total_text_chars() const noexcept {
    std::size_t total = 0;
    for (const auto& b : blocks) {
      if (!b.is_media_gallery) {
        total += b.text.size();
      }
    }
    return total;
  }

  std::string canonical_fingerprint_input() const;
  std::string flatten_to_plain_text() const;
};

struct ComponentsV2PackOptions {
  std::size_t max_chars = 3950;
  std::size_t max_components = 40;
  std::size_t max_gallery_items = 10;
  std::size_t tail_char_headroom = 500;
  std::size_t tail_component_headroom = 5;
  bool apply_tail_headroom = true;
  std::string empty_placeholder = "*Empty comment.*";
  std::vector<std::size_t> overflow_reserve_indices;
  std::size_t overflow_prefix_reserve_bytes = 0;
};

class MarkdownTranslator {
public:
  static constexpr std::size_t kDefaultDiscordChunkLimit = 1950;
  static constexpr std::size_t kDefaultDiscordTruncateLimit = 1900;
  static constexpr std::size_t kDefaultComponentsV2CharLimit = 3950;
  static constexpr std::size_t kDefaultComponentsV2MaxComponents = 40;
  static constexpr std::size_t kMaxMediaGalleryItems = 10;
  static constexpr std::size_t kDefaultTailCharHeadroom = 500;
  static constexpr std::size_t kDefaultTailComponentHeadroom = 5;

  static std::string discord_to_github(std::string_view markdown,
                                       const DiscordToGitHubContext& ctx = {});

  static std::string github_to_discord(std::string_view markdown,
                                       const GitHubToDiscordContext& ctx = {});

  static std::vector<DiscordMessageSegment> split_github_to_discord_segments(
      std::string_view markdown, const GitHubToDiscordContext& ctx = {},
      std::size_t max_len = kDefaultDiscordChunkLimit);

  static std::vector<DiscordComponentMessage> split_github_to_discord_components(
      std::string_view markdown, const GitHubToDiscordContext& ctx = {},
      const ComponentsV2PackOptions& opts = {});

  static std::vector<DiscordComponentMessage> reconcile_components_for_edit(
      std::string_view markdown, std::size_t existing_count, const GitHubToDiscordContext& ctx = {},
      const ComponentsV2PackOptions& base_opts = {},
      const std::vector<std::size_t>& existing_anchor_indices = {},
      std::size_t overflow_prefix_reserve_bytes = 0);

  static std::vector<std::string> split_for_discord(
      std::string_view text, std::size_t max_len = kDefaultDiscordChunkLimit);

  static std::string truncate_for_discord(std::string_view text, std::string_view fallback_url = {},
                                          std::size_t max_len = kDefaultDiscordTruncateLimit);

  static std::string format_reply_quote(std::string_view author, std::string_view body,
                                        std::size_t max_chars = 250);

  // Deterministic content fingerprint for echo-loop edit detection.
  static std::string content_hash(std::string_view text);
};

}  // namespace syncbot

#endif  // SYNCBOT_SYNC_MARKDOWN_TRANSLATOR_HPP
