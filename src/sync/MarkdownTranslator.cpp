#include "sync/MarkdownTranslator.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace syncbot {

namespace {

bool starts_with(std::string_view sv, std::string_view prefix) {
  return sv.size() >= prefix.size() && sv.substr(0, prefix.size()) == prefix;
}

bool starts_with_icase(std::string_view sv, std::string_view prefix) {
  if (sv.size() < prefix.size()) {
    return false;
  }
  for (std::size_t i = 0; i < prefix.size(); ++i) {
    if (std::tolower(static_cast<unsigned char>(sv[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

std::optional<uint64_t> parse_uint64_exact(std::string_view sv) {
  if (sv.empty()) {
    return std::nullopt;
  }
  uint64_t val = 0;
  for (char c : sv) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    uint64_t digit = static_cast<uint64_t>(c - '0');
    if (val > (UINT64_MAX - digit) / 10) {
      return std::nullopt;
    }
    val = val * 10 + digit;
  }
  return val;
}

struct Segment {
  bool is_code = false;
  std::string text;
};

std::vector<Segment> tokenize_code_segments(std::string_view input) {
  std::vector<Segment> segments;
  std::string current_prose;
  std::size_t i = 0;

  auto flush_prose = [&]() {
    if (!current_prose.empty()) {
      segments.push_back(Segment{false, std::move(current_prose)});
      current_prose.clear();
    }
  };

  while (i < input.size()) {
    const bool at_line_start = (i == 0 || input[i - 1] == '\n');
    if (at_line_start && input.substr(i, 3) == "```") {
      std::size_t fence_end = input.find("\n```", i + 3);
      if (fence_end != std::string_view::npos) {
        std::size_t line_end = input.find('\n', fence_end + 4);
        std::size_t end_pos = (line_end == std::string_view::npos) ? input.size() : line_end + 1;
        flush_prose();
        segments.push_back(Segment{true, std::string(input.substr(i, end_pos - i))});
        i = end_pos;
        continue;
      }
    }

    if (input[i] == '`') {
      std::size_t tick_count = 0;
      while (i + tick_count < input.size() && input[i + tick_count] == '`') {
        ++tick_count;
      }
      std::string closing(tick_count, '`');
      std::size_t close_pos = input.find(closing, i + tick_count);
      if (close_pos != std::string_view::npos) {
        std::size_t after = close_pos + tick_count;
        if (after == input.size() || input[after] != '`') {
          flush_prose();
          segments.push_back(Segment{true, std::string(input.substr(i, after - i))});
          i = after;
          continue;
        }
      }
    }

    current_prose.push_back(input[i]);
    ++i;
  }

  flush_prose();
  return segments;
}

std::string translate_discord_prose(std::string_view text, const DiscordToGitHubContext& ctx) {
  std::string out;
  out.reserve(text.size());

  std::size_t i = 0;
  while (i < text.size()) {
    if (i + 1 < text.size() && text[i] == '|' && text[i + 1] == '|') {
      std::size_t end = text.find("||", i + 2);
      if (end != std::string_view::npos) {
        std::string_view inner = text.substr(i + 2, end - (i + 2));
        out += "<details><summary>Spoiler</summary>\n\n";
        out.append(inner);
        out += "\n\n</details>";
        i = end + 2;
        continue;
      }
    }

    if (text[i] == '<') {
      std::size_t close = text.find('>', i + 1);
      if (close != std::string_view::npos && close - i <= 64) {
        std::string_view token = text.substr(i + 1, close - i - 1);
        if (starts_with(token, "@&")) {
          if (auto id = parse_uint64_exact(token.substr(2))) {
            auto name = ctx.resolve_role_name ? ctx.resolve_role_name(*id) : std::nullopt;
            out += "@" + name.value_or("role-" + std::to_string(*id));
            i = close + 1;
            continue;
          }
        } else if (starts_with(token, "@!")) {
          if (auto id = parse_uint64_exact(token.substr(2))) {
            auto name = ctx.resolve_username ? ctx.resolve_username(*id) : std::nullopt;
            out += "@" + name.value_or("user-" + std::to_string(*id));
            i = close + 1;
            continue;
          }
        } else if (starts_with(token, "@")) {
          if (auto id = parse_uint64_exact(token.substr(1))) {
            auto name = ctx.resolve_username ? ctx.resolve_username(*id) : std::nullopt;
            out += "@" + name.value_or("user-" + std::to_string(*id));
            i = close + 1;
            continue;
          }
        } else if (starts_with(token, "#")) {
          if (auto id = parse_uint64_exact(token.substr(1))) {
            auto name = ctx.resolve_channel_name ? ctx.resolve_channel_name(*id) : std::nullopt;
            out += "#" + name.value_or("channel-" + std::to_string(*id));
            i = close + 1;
            continue;
          }
        } else if (starts_with(token, ":") || starts_with(token, "a:")) {
          const std::size_t first_colon = token.find(':');
          const std::size_t second_colon = token.find(':', first_colon + 1);
          if (second_colon != std::string_view::npos &&
              parse_uint64_exact(token.substr(second_colon + 1)).has_value()) {
            std::string_view emoji_name =
                token.substr(first_colon + 1, second_colon - (first_colon + 1));
            out.push_back(':');
            out.append(emoji_name);
            out.push_back(':');
            i = close + 1;
            continue;
          }
        }
      }
    }

    out.push_back(text[i]);
    ++i;
  }

  return out;
}

std::string trim_whitespace(std::string_view sv) {
  std::size_t s = 0;
  while (s < sv.size() && (sv[s] == ' ' || sv[s] == '\t' || sv[s] == '\r' || sv[s] == '\n')) {
    ++s;
  }
  std::size_t e = sv.size();
  while (e > s &&
         (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) {
    --e;
  }
  return std::string(sv.substr(s, e - s));
}

std::optional<std::string> extract_html_attribute(std::string_view tag, std::string_view attr) {
  for (std::size_t i = 0; i < tag.size(); ++i) {
    if (i == 0 || !std::isspace(static_cast<unsigned char>(tag[i - 1]))) {
      continue;
    }
    if (!starts_with_icase(tag.substr(i), attr)) {
      continue;
    }
    std::size_t pos = i + attr.size();
    while (pos < tag.size() && std::isspace(static_cast<unsigned char>(tag[pos]))) {
      ++pos;
    }
    if (pos >= tag.size() || tag[pos] != '=') {
      continue;
    }
    ++pos;
    while (pos < tag.size() && std::isspace(static_cast<unsigned char>(tag[pos]))) {
      ++pos;
    }
    if (pos >= tag.size()) {
      return std::nullopt;
    }
    if (tag[pos] == '"' || tag[pos] == '\'') {
      const char quote = tag[pos++];
      const std::size_t end = tag.find(quote, pos);
      if (end != std::string_view::npos) {
        return trim_whitespace(tag.substr(pos, end - pos));
      }
      return std::nullopt;
    }
    const std::size_t start = pos;
    while (pos < tag.size() && !std::isspace(static_cast<unsigned char>(tag[pos])) &&
           tag[pos] != '>' && tag[pos] != '/') {
      ++pos;
    }
    return trim_whitespace(tag.substr(start, pos - start));
  }
  return std::nullopt;
}

std::string resolve_github_media_url(std::string_view raw_url, const GitHubToDiscordContext& ctx) {
  std::string url = trim_whitespace(raw_url);
  if (url.empty()) {
    return "";
  }
  if (starts_with_icase(url, "http://") || starts_with_icase(url, "https://")) {
    return url;
  }
  if (!ctx.repo_full_name.empty() && !starts_with(url, "#") && !starts_with_icase(url, "mailto:")) {
    while (starts_with(url, "./")) {
      url.erase(0, 2);
    }
    if (starts_with(url, "/")) {
      url.erase(0, 1);
    }
    return "https://github.com/" + ctx.repo_full_name + "/raw/HEAD/" + url;
  }
  return "";
}

struct ImageMatch {
  std::size_t length = 0;
  std::string url;
};

std::optional<ImageMatch> match_github_image_at(std::string_view rest,
                                                const GitHubToDiscordContext& ctx) {
  if (starts_with_icase(rest, "<img") &&
      (rest.size() == 4 || std::isspace(static_cast<unsigned char>(rest[4])))) {
    const std::size_t gt = rest.find('>');
    if (gt != std::string_view::npos) {
      const std::string_view tag = rest.substr(0, gt + 1);
      if (auto src = extract_html_attribute(tag, "src")) {
        std::string resolved = resolve_github_media_url(*src, ctx);
        if (!resolved.empty()) {
          return ImageMatch{gt + 1, std::move(resolved)};
        }
      }
    }
  }
  if (starts_with(rest, "![")) {
    const std::size_t close_bracket = rest.find("](", 2);
    const std::size_t nl = rest.find('\n');
    if (close_bracket != std::string_view::npos &&
        (nl == std::string_view::npos || close_bracket < nl)) {
      const std::size_t close_paren = rest.find(')', close_bracket + 2);
      if (close_paren != std::string_view::npos &&
          (nl == std::string_view::npos || close_paren < nl)) {
        std::string_view raw_url =
            rest.substr(close_bracket + 2, close_paren - (close_bracket + 2));
        // Strip optional title after whitespace inside ![](url "title")
        const std::size_t sp = raw_url.find(' ');
        if (sp != std::string_view::npos) {
          raw_url = raw_url.substr(0, sp);
        }
        std::string resolved = resolve_github_media_url(raw_url, ctx);
        if (!resolved.empty()) {
          return ImageMatch{close_paren + 1, std::move(resolved)};
        }
      }
    }
  }
  return std::nullopt;
}

std::string translate_github_prose(std::string_view text, const GitHubToDiscordContext& ctx,
                                   bool inline_image_urls = true) {
  std::string stage;
  stage.reserve(text.size());
  for (std::size_t i = 0; i < text.size();) {
    if (text[i] == '\r') {
      ++i;
      continue;
    }
    if (text.substr(i, 4) == "<!--") {
      std::size_t end = text.find("-->", i + 4);
      if (end != std::string_view::npos) {
        i = end + 3;
        continue;
      }
    }
    if (inline_image_urls) {
      if (auto img = match_github_image_at(text.substr(i), ctx)) {
        if (!stage.empty() && stage.back() != '\n') {
          stage.push_back('\n');
        }
        stage += img->url;
        i += img->length;
        if (i < text.size() && text[i] != '\n') {
          stage.push_back('\n');
        }
        continue;
      }
    }
    if (starts_with_icase(text.substr(i), "<br/>") || starts_with_icase(text.substr(i), "<br />") ||
        starts_with_icase(text.substr(i), "<br>")) {
      std::size_t gt = text.find('>', i);
      stage.push_back('\n');
      i = gt + 1;
      continue;
    }
    if (starts_with_icase(text.substr(i), "<kbd>")) {
      std::size_t end = text.find("</kbd>", i + 5);
      if (end == std::string_view::npos) {
        end = text.find("</KBD>", i + 5);
      }
      if (end != std::string_view::npos) {
        stage.push_back('`');
        stage.append(text.substr(i + 5, end - (i + 5)));
        stage.push_back('`');
        i = end + 6;
        continue;
      }
    }
    if (starts_with_icase(text.substr(i), "<details>")) {
      i += 9;
      continue;
    }
    if (starts_with_icase(text.substr(i), "</details>")) {
      i += 10;
      continue;
    }
    if (starts_with_icase(text.substr(i), "<summary>")) {
      std::size_t end = text.find("</summary>", i + 9);
      if (end != std::string_view::npos) {
        stage += "**";
        stage.append(text.substr(i + 9, end - (i + 9)));
        stage += "**\n";
        i = end + 10;
        continue;
      }
    }
    stage.push_back(text[i]);
    ++i;
  }

  std::string out;
  out.reserve(stage.size());
  std::size_t i = 0;
  while (i < stage.size()) {
    const bool line_start = (i == 0 || stage[i - 1] == '\n');
    if (line_start) {
      std::size_t indent = i;
      while (indent < stage.size() && (stage[indent] == ' ' || stage[indent] == '\t')) {
        ++indent;
      }
      std::string_view rest = std::string_view(stage).substr(indent);
      if (starts_with(rest, "- [ ] ") || starts_with(rest, "* [ ] ")) {
        out.append(stage.substr(i, indent - i));
        out += "\xE2\x98\x90 ";  // ☐
        i = indent + 6;
        continue;
      }
      if (starts_with(rest, "- [x] ") || starts_with(rest, "- [X] ") ||
          starts_with(rest, "* [x] ") || starts_with(rest, "* [X] ")) {
        out.append(stage.substr(i, indent - i));
        out += "\xE2\x98\x91 ";  // ☑
        i = indent + 6;
        continue;
      }
    }

    if (!ctx.repo_full_name.empty() && stage[i] == '[' && (i == 0 || stage[i - 1] != '!')) {
      std::size_t close_bracket = stage.find("](", i + 1);
      if (close_bracket != std::string::npos) {
        std::size_t close_paren = stage.find(')', close_bracket + 2);
        std::size_t newline_pos = stage.find('\n', i);
        if (close_paren != std::string::npos &&
            (newline_pos == std::string::npos || close_paren < newline_pos)) {
          std::string_view link_label =
              std::string_view(stage).substr(i + 1, close_bracket - (i + 1));
          std::string_view url =
              std::string_view(stage).substr(close_bracket + 2, close_paren - (close_bracket + 2));
          if (!url.empty() && url.find("://") == std::string_view::npos && !starts_with(url, "#") &&
              !starts_with(url, "mailto:")) {
            while (starts_with(url, "./")) {
              url.remove_prefix(2);
            }
            if (starts_with(url, "/")) {
              url.remove_prefix(1);
            }
            out.push_back('[');
            out.append(link_label);
            out += "](https://github.com/";
            out += ctx.repo_full_name;
            out += "/blob/HEAD/";
            out.append(url);
            out.push_back(')');
            i = close_paren + 1;
            continue;
          }
        }
      }
    }

    out.push_back(stage[i]);
    ++i;
  }

  return out;
}

struct FenceState {
  bool in_fence = false;
  std::string lang;
};

FenceState update_fence_state(FenceState state, std::string_view chunk) {
  std::size_t pos = 0;
  while (pos < chunk.size()) {
    std::size_t nl = chunk.find('\n', pos);
    std::string_view line =
        (nl == std::string_view::npos) ? chunk.substr(pos) : chunk.substr(pos, nl - pos);
    if (starts_with(line, "```")) {
      if (!state.in_fence) {
        state.in_fence = true;
        state.lang = std::string(line.substr(3));
        while (!state.lang.empty() && (state.lang.back() == '\r' || state.lang.back() == ' ')) {
          state.lang.pop_back();
        }
      } else {
        state.in_fence = false;
        state.lang.clear();
      }
    }
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }
  return state;
}

std::size_t walk_back_utf8(std::string_view s, std::size_t idx) {
  if (idx >= s.size()) {
    return s.size();
  }
  while (idx > 0 && (static_cast<unsigned char>(s[idx]) & 0xC0) == 0x80) {
    --idx;
  }
  return idx;
}

std::size_t advance_one_utf8_char(std::string_view s, std::size_t pos) {
  if (pos >= s.size()) {
    return s.size();
  }
  std::size_t next = pos + 1;
  while (next < s.size() && (static_cast<unsigned char>(s[next]) & 0xC0) == 0x80) {
    ++next;
  }
  return next;
}

// 5-tier split boundary finder (caller handles tier 1 block / whole-fence boundaries):
// Tier 2: newline ('\n')
// Tier 3: sentence end ('.', '!', '?' followed by whitespace or '\n')
// Tier 4: whitespace (' ', '\t')
// Tier 5: UTF-8-safe mid-word hard cut (last resort)
std::size_t find_best_cut_offset(std::string_view text, std::size_t pos, std::size_t available,
                                 bool prefer_upper_half) {
  if (pos + available >= text.size()) {
    return text.size();
  }
  std::size_t hard_limit = walk_back_utf8(text, pos + available);
  if (hard_limit <= pos) {
    return advance_one_utf8_char(text, pos);
  }

  auto search_range = [&](std::size_t floor) -> std::optional<std::size_t> {
    if (floor <= pos) {
      floor = pos + 1;
    }
    if (floor > hard_limit) {
      return std::nullopt;
    }

    // Tier 2: newline
    for (std::size_t i = hard_limit; i > floor - 1; --i) {
      if (text[i - 1] == '\n') {
        return i;
      }
      if (i == floor) break;
    }

    // Tier 3: sentence end ('.', '!', '?' followed by space/tab/newline)
    for (std::size_t i = hard_limit; i > floor; --i) {
      const char prev = text[i - 1];
      const char cur = (i < text.size()) ? text[i] : '\n';
      if ((prev == '.' || prev == '!' || prev == '?') &&
          (cur == ' ' || cur == '\t' || cur == '\n' || cur == '\r')) {
        std::size_t cut = i;
        if (cut < hard_limit && (text[cut] == ' ' || text[cut] == '\t')) {
          ++cut;
        }
        if (cut > pos && cut <= hard_limit) {
          return cut;
        }
      }
    }

    // Tier 4: whitespace
    for (std::size_t i = hard_limit; i > floor - 1; --i) {
      if (text[i - 1] == ' ' || text[i - 1] == '\t') {
        return i;
      }
      if (i == floor) break;
    }

    return std::nullopt;
  };

  if (prefer_upper_half) {
    if (auto cut = search_range(pos + available / 2)) {
      return *cut;
    }
  }
  if (auto cut = search_range(pos + available / 4)) {
    return *cut;
  }

  // Tier 5: UTF-8-safe hard cut
  return hard_limit;
}

std::string take_next_markdown_chunk(std::string_view text, std::size_t& pos, std::size_t max_len,
                                     FenceState& state, bool prefer_upper_half) {
  std::string prefix;
  if (state.in_fence) {
    prefix = "```" + state.lang + "\n";
  }

  const std::size_t reserve_tail = 4;  // "\n```" if fence stays open
  if (max_len <= prefix.size() + reserve_tail) {
    // Minimal forward progress fallback (should not happen under normal budgets)
    const std::size_t next = advance_one_utf8_char(text, pos);
    std::string_view slice = text.substr(pos, next - pos);
    state = update_fence_state(state, slice);
    pos = next;
    std::string chunk = prefix + std::string(slice);
    if (state.in_fence) {
      if (!chunk.empty() && chunk.back() != '\n') chunk.push_back('\n');
      chunk += "```";
    }
    return chunk;
  }

  const std::size_t available = max_len - prefix.size() - reserve_tail;
  if (pos + available >= text.size()) {
    std::string chunk = prefix + std::string(text.substr(pos));
    state = update_fence_state(state, text.substr(pos));
    pos = text.size();
    return chunk;
  }

  const std::size_t cut = find_best_cut_offset(text, pos, available, prefer_upper_half);
  std::string_view slice = text.substr(pos, cut - pos);
  state = update_fence_state(state, slice);

  std::string chunk = prefix + std::string(slice);
  if (state.in_fence) {
    if (!chunk.empty() && chunk.back() != '\n') {
      chunk.push_back('\n');
    }
    chunk += "```";
  }
  pos = cut;
  return chunk;
}

enum class TypedBlockKind {
  Text,
  CodeFence,
  Image,
};

struct TypedBlock {
  TypedBlockKind kind = TypedBlockKind::Text;
  std::string value;
};

std::vector<TypedBlock> parse_github_typed_blocks(std::string_view markdown,
                                                  const GitHubToDiscordContext& ctx) {
  std::vector<TypedBlock> blocks;
  std::string text_acc;

  auto flush_text = [&]() {
    std::string trimmed = trim_whitespace(text_acc);
    text_acc.clear();
    if (!trimmed.empty()) {
      if (!blocks.empty() && blocks.back().kind == TypedBlockKind::Text) {
        blocks.back().value += "\n" + trimmed;
      } else {
        blocks.push_back(TypedBlock{TypedBlockKind::Text, std::move(trimmed)});
      }
    }
  };

  for (const auto& seg : tokenize_code_segments(markdown)) {
    if (seg.is_code) {
      if (starts_with(seg.text, "```") && seg.text.find('\n') != std::string::npos) {
        flush_text();
        std::string fence = seg.text;
        while (!fence.empty() && fence.back() == '\n') {
          fence.pop_back();
        }
        blocks.push_back(TypedBlock{TypedBlockKind::CodeFence, std::move(fence)});
      } else {
        text_acc += seg.text;
      }
      continue;
    }

    std::string prose_buf;
    for (std::size_t i = 0; i < seg.text.size();) {
      if (auto img = match_github_image_at(std::string_view(seg.text).substr(i), ctx)) {
        if (!prose_buf.empty()) {
          text_acc += translate_github_prose(prose_buf, ctx, false);
          prose_buf.clear();
        }
        flush_text();
        blocks.push_back(TypedBlock{TypedBlockKind::Image, std::move(img->url)});
        i += img->length;
        continue;
      }
      prose_buf.push_back(seg.text[i]);
      ++i;
    }
    if (!prose_buf.empty()) {
      text_acc += translate_github_prose(prose_buf, ctx, false);
    }
  }
  flush_text();
  return blocks;
}

void append_text_block(DiscordComponentMessage& msg, std::string_view text) {
  if (text.empty()) {
    return;
  }
  if (!msg.blocks.empty() && !msg.blocks.back().is_media_gallery) {
    if (!msg.blocks.back().text.empty() && msg.blocks.back().text.back() != '\n') {
      msg.blocks.back().text.push_back('\n');
    }
    msg.blocks.back().text.append(text);
  } else {
    msg.blocks.push_back(DiscordComponentBlock{false, std::string(text), {}});
  }
}

void append_image_block(DiscordComponentMessage& msg, const std::string& url,
                        std::size_t max_gallery_items) {
  if (!msg.blocks.empty() && msg.blocks.back().is_media_gallery &&
      msg.blocks.back().image_urls.size() < max_gallery_items) {
    msg.blocks.back().image_urls.push_back(url);
  } else {
    msg.blocks.push_back(DiscordComponentBlock{true, "", {url}});
  }
}

std::vector<TypedBlock> message_to_typed_blocks(const DiscordComponentMessage& msg) {
  std::vector<TypedBlock> out;
  for (const auto& b : msg.blocks) {
    if (b.is_media_gallery) {
      for (const auto& url : b.image_urls) {
        out.push_back(TypedBlock{TypedBlockKind::Image, url});
      }
    } else if (!b.text.empty()) {
      out.push_back(TypedBlock{TypedBlockKind::Text, b.text});
    }
  }
  return out;
}

void trim_trailing_newlines(DiscordComponentMessage& msg) {
  for (auto& b : msg.blocks) {
    if (!b.is_media_gallery) {
      while (!b.text.empty() && (b.text.back() == '\n' || b.text.back() == '\r')) {
        b.text.pop_back();
      }
    }
  }
  msg.blocks.erase(
      std::remove_if(msg.blocks.begin(), msg.blocks.end(),
                     [](const DiscordComponentBlock& b) {
                       return b.is_media_gallery ? b.image_urls.empty() : b.text.empty();
                     }),
      msg.blocks.end());
}

void trim_leading_newlines(std::string& s) {
  std::size_t start = 0;
  while (start < s.size() && (s[start] == '\n' || s[start] == '\r')) {
    ++start;
  }
  if (start > 0) {
    s.erase(0, start);
  }
}

std::pair<DiscordComponentMessage, DiscordComponentMessage> split_message_with_target(
    const DiscordComponentMessage& msg, std::size_t target_first_chars,
    std::size_t target_first_comps, std::size_t max_chars, std::size_t max_comps,
    std::size_t max_gallery_items) {
  DiscordComponentMessage first;
  DiscordComponentMessage second;
  const auto items = message_to_typed_blocks(msg);

  bool moved_to_second = false;
  for (const auto& item : items) {
    if (moved_to_second) {
      if (item.kind == TypedBlockKind::Image) {
        append_image_block(second, item.value, max_gallery_items);
      } else {
        append_text_block(second, item.value);
      }
      continue;
    }

    if (item.kind == TypedBlockKind::Image) {
      const bool merges = !first.blocks.empty() && first.blocks.back().is_media_gallery &&
                          first.blocks.back().image_urls.size() < max_gallery_items;
      const std::size_t next_comps = first.blocks.size() + (merges ? 0 : 1);
      if (!first.blocks.empty() && next_comps > target_first_comps) {
        moved_to_second = true;
        append_image_block(second, item.value, max_gallery_items);
      } else {
        append_image_block(first, item.value, max_gallery_items);
      }
      continue;
    }

    // Text or CodeFence
    const bool merges = !first.blocks.empty() && !first.blocks.back().is_media_gallery;
    const std::size_t sep = (merges && !first.blocks.back().text.empty() &&
                             first.blocks.back().text.back() != '\n')
                                ? 1
                                : 0;
    const std::size_t used_chars = first.total_text_chars() + sep;
    const std::size_t next_comps = first.blocks.size() + (merges ? 0 : 1);

    if (used_chars + item.value.size() <= target_first_chars && next_comps <= target_first_comps) {
      append_text_block(first, item.value);
      continue;
    }

    // If this block fits in the remaining hard limit? We only want to stay under target_first_chars
    // unless putting it in second would violate max_chars/max_comps.
    if (!first.blocks.empty() && item.value.size() <= max_chars &&
        used_chars >= target_first_chars) {
      moved_to_second = true;
      append_text_block(second, item.value);
      continue;
    }

    if (next_comps > target_first_comps && !first.blocks.empty()) {
      moved_to_second = true;
      append_text_block(second, item.value);
      continue;
    }

    const std::size_t room =
        (target_first_chars > used_chars) ? (target_first_chars - used_chars) : 0;
    if (room < 16 && !first.blocks.empty()) {
      moved_to_second = true;
      append_text_block(second, item.value);
      continue;
    }

    FenceState state;
    std::size_t pos = 0;
    std::string head = take_next_markdown_chunk(item.value, pos, room, state, true);
    if (!head.empty()) {
      append_text_block(first, head);
    }
    moved_to_second = true;
    if (pos < item.value.size()) {
      std::string tail;
      if (state.in_fence) {
        tail = "```" + state.lang + "\n";
      }
      tail.append(item.value.substr(pos));
      if (!state.in_fence) {
        trim_leading_newlines(tail);
      }
      append_text_block(second, tail);
    }
  }

  trim_trailing_newlines(first);
  trim_trailing_newlines(second);
  // Suppress unused warnings if caller already bounded sizes
  (void)max_comps;
  return {std::move(first), std::move(second)};
}

}  // namespace

std::string DiscordComponentMessage::canonical_fingerprint_input() const {
  std::string out;
  for (const auto& b : blocks) {
    if (b.is_media_gallery) {
      for (const auto& url : b.image_urls) {
        out += "I:";
        out += url;
        out.push_back('\n');
      }
    } else {
      out += "T:";
      out += b.text;
      out.push_back('\n');
    }
  }
  return out;
}

std::string DiscordComponentMessage::flatten_to_plain_text() const {
  std::string out;
  for (const auto& b : blocks) {
    if (b.is_media_gallery) {
      for (const auto& url : b.image_urls) {
        if (!out.empty()) out.push_back('\n');
        out += url;
      }
    } else if (!b.text.empty()) {
      if (!out.empty()) out.push_back('\n');
      out += b.text;
    }
  }
  return out;
}

std::string MarkdownTranslator::discord_to_github(std::string_view markdown,
                                                  const DiscordToGitHubContext& ctx) {
  std::string out;
  for (const auto& seg : tokenize_code_segments(markdown)) {
    if (seg.is_code) {
      out += seg.text;
    } else {
      out += translate_discord_prose(seg.text, ctx);
    }
  }

  if (!ctx.attachments.empty()) {
    if (!out.empty() && out.back() != '\n') {
      out.push_back('\n');
    }
    if (!out.empty()) {
      out.push_back('\n');
    }
    for (const auto& att : ctx.attachments) {
      if (att.is_image) {
        out += "![" + att.filename + "](" + att.url + ")\n";
      } else {
        out += "[" + att.filename + "](" + att.url + ")\n";
      }
    }
  }

  while (!out.empty() && out.back() == '\n') {
    out.pop_back();
  }
  return out;
}

std::string MarkdownTranslator::github_to_discord(std::string_view markdown,
                                                  const GitHubToDiscordContext& ctx) {
  std::string out;
  for (const auto& seg : tokenize_code_segments(markdown)) {
    if (seg.is_code) {
      out += seg.text;
    } else {
      out += translate_github_prose(seg.text, ctx, true);
    }
  }
  while (!out.empty() && out.back() == '\n') {
    out.pop_back();
  }
  return out;
}

std::vector<DiscordMessageSegment> MarkdownTranslator::split_github_to_discord_segments(
    std::string_view markdown, const GitHubToDiscordContext& ctx, std::size_t max_len) {
  struct RawPiece {
    bool is_image = false;
    std::string value;
  };
  std::vector<RawPiece> pieces;
  std::string text_acc;

  auto flush_text = [&]() {
    std::string trimmed = trim_whitespace(text_acc);
    text_acc.clear();
    if (!trimmed.empty()) {
      if (!pieces.empty() && !pieces.back().is_image) {
        pieces.back().value += "\n" + trimmed;
      } else {
        pieces.push_back(RawPiece{false, std::move(trimmed)});
      }
    }
  };

  for (const auto& seg : tokenize_code_segments(markdown)) {
    if (seg.is_code) {
      text_acc += seg.text;
      continue;
    }
    std::string prose_buf;
    for (std::size_t i = 0; i < seg.text.size();) {
      if (auto img = match_github_image_at(std::string_view(seg.text).substr(i), ctx)) {
        if (!prose_buf.empty()) {
          text_acc += translate_github_prose(prose_buf, ctx, false);
          prose_buf.clear();
        }
        flush_text();
        pieces.push_back(RawPiece{true, std::move(img->url)});
        i += img->length;
        continue;
      }
      prose_buf.push_back(seg.text[i]);
      ++i;
    }
    if (!prose_buf.empty()) {
      text_acc += translate_github_prose(prose_buf, ctx, false);
    }
  }
  flush_text();

  if (pieces.empty()) {
    return {DiscordMessageSegment{"*Empty comment.*", ""}};
  }

  // Coalesce into ordered Discord message segments:
  // - Image before text stays as its own leading segment (rendered before text!)
  // - Image directly following text attaches to the last text chunk as an embed image
  std::vector<DiscordMessageSegment> result;
  for (std::size_t idx = 0; idx < pieces.size(); ++idx) {
    if (pieces[idx].is_image) {
      if (!result.empty() && result.back().image_url.empty()) {
        result.back().image_url = pieces[idx].value;
      } else {
        result.push_back(DiscordMessageSegment{"", pieces[idx].value});
      }
    } else {
      for (auto& chunk : split_for_discord(pieces[idx].value, max_len)) {
        result.push_back(DiscordMessageSegment{std::move(chunk), ""});
      }
    }
  }

  return result;
}

std::vector<DiscordComponentMessage> MarkdownTranslator::split_github_to_discord_components(
    std::string_view markdown, const GitHubToDiscordContext& ctx,
    const ComponentsV2PackOptions& opts) {
  const std::size_t base_max_chars = (opts.max_chars >= 64) ? opts.max_chars : 64;
  const std::size_t base_max_comps = (opts.max_components >= 1) ? opts.max_components : 1;
  const std::size_t max_gallery = (opts.max_gallery_items >= 1) ? opts.max_gallery_items : 1;

  auto has_overflow_reserve = [&](std::size_t idx) -> bool {
    return opts.overflow_prefix_reserve_bytes > 0 &&
           std::find(opts.overflow_reserve_indices.begin(), opts.overflow_reserve_indices.end(),
                     idx) != opts.overflow_reserve_indices.end();
  };
  auto char_cap_for = [&](std::size_t idx) -> std::size_t {
    std::size_t cap = base_max_chars;
    if (has_overflow_reserve(idx) && cap > opts.overflow_prefix_reserve_bytes + 64) {
      cap -= opts.overflow_prefix_reserve_bytes;
    }
    return cap;
  };
  auto comp_cap_for = [&](std::size_t idx) -> std::size_t {
    std::size_t cap = base_max_comps;
    if (has_overflow_reserve(idx) && cap > 2) {
      // Reserve 1 component slot in case this edit-overflow chunk starts with a Media Gallery.
      cap -= 1;
    }
    return cap;
  };

  const auto typed = parse_github_typed_blocks(markdown, ctx);
  if (typed.empty()) {
    return {DiscordComponentMessage{{DiscordComponentBlock{false, opts.empty_placeholder, {}}}}};
  }

  std::vector<DiscordComponentMessage> messages;
  DiscordComponentMessage current;
  constexpr std::size_t kMinTextSplitChunk = 64;

  auto flush_current = [&]() {
    trim_trailing_newlines(current);
    if (!current.blocks.empty()) {
      messages.push_back(std::move(current));
      current = DiscordComponentMessage{};
    }
  };

  for (const auto& block : typed) {
    if (block.kind == TypedBlockKind::Image) {
      const std::size_t comp_cap = comp_cap_for(messages.size());
      const bool merges = !current.blocks.empty() && current.blocks.back().is_media_gallery &&
                          current.blocks.back().image_urls.size() < max_gallery;
      if (!merges && current.blocks.size() >= comp_cap) {
        flush_current();
      }
      append_image_block(current, block.value, max_gallery);
      continue;
    }

    // Text or CodeFence
    if (block.kind == TypedBlockKind::CodeFence) {
      const std::size_t cur_char_cap = char_cap_for(messages.size());
      const std::size_t cur_comp_cap = comp_cap_for(messages.size());
      const bool merges = !current.blocks.empty() && !current.blocks.back().is_media_gallery;
      const std::size_t sep = (merges && !current.blocks.back().text.empty() &&
                               current.blocks.back().text.back() != '\n')
                                  ? 1
                                  : 0;
      const std::size_t used = current.total_text_chars() + sep;
      const std::size_t needed_comps = current.blocks.size() + (merges ? 0 : 1);

      if (used + block.value.size() <= cur_char_cap && needed_comps <= cur_comp_cap) {
        append_text_block(current, block.value);
        continue;
      }

      // Tier 1: Keep a whole fenced code block intact when it fits in a fresh message.
      const std::size_t next_char_cap = char_cap_for(messages.size() + (current.blocks.empty() ? 0 : 1));
      if (!current.blocks.empty() && block.value.size() <= next_char_cap) {
        flush_current();
        append_text_block(current, block.value);
        continue;
      }
      // Oversized single fenced code block (> next_char_cap): fall through to chunk splitter.
    }

    FenceState state;
    std::size_t pos = 0;
    const std::string_view text = block.value;
    while (pos < text.size()) {
      const std::size_t cur_char_cap = char_cap_for(messages.size());
      const std::size_t cur_comp_cap = comp_cap_for(messages.size());
      const bool merges = !current.blocks.empty() && !current.blocks.back().is_media_gallery;
      const std::size_t sep = (merges && !current.blocks.back().text.empty() &&
                               current.blocks.back().text.back() != '\n')
                                  ? 1
                                  : 0;
      const std::size_t used = current.total_text_chars() + sep;
      const std::size_t room = (cur_char_cap > used) ? (cur_char_cap - used) : 0;
      const std::size_t needed_comps = current.blocks.size() + (merges ? 0 : 1);

      if ((needed_comps > cur_comp_cap) || (!current.blocks.empty() && room < kMinTextSplitChunk)) {
        flush_current();
        continue;
      }

      if (!state.in_fence && (text.size() - pos) <= room) {
        append_text_block(current, text.substr(pos));
        break;
      }

      std::string piece = take_next_markdown_chunk(text, pos, room, state, true);
      if (!piece.empty()) {
        if (!state.in_fence && pos < text.size()) {
          while (!piece.empty() && (piece.back() == '\n' || piece.back() == '\r')) {
            piece.pop_back();
          }
        }
        append_text_block(current, piece);
      }
      if (pos < text.size()) {
        if (!state.in_fence) {
          while (pos < text.size() && (text[pos] == '\n' || text[pos] == '\r')) {
            ++pos;
          }
        }
        if (pos < text.size()) {
          flush_current();
        }
      }
    }
  }
  flush_current();

  if (messages.empty()) {
    return {DiscordComponentMessage{{DiscordComponentBlock{false, opts.empty_placeholder, {}}}}};
  }

  // Tail headroom pass (applies on final chunk, including single-message inputs when enabled).
  if (opts.apply_tail_headroom && (opts.tail_char_headroom > 0 || opts.tail_component_headroom > 0)) {
    for (int guard = 0; guard < 8; ++guard) {
      const std::size_t last_idx = messages.size() - 1;
      const std::size_t last_char_cap = char_cap_for(last_idx);
      const std::size_t last_comp_cap = comp_cap_for(last_idx);
      const std::size_t target_last_chars =
          (last_char_cap > opts.tail_char_headroom) ? (last_char_cap - opts.tail_char_headroom) : 0;
      const std::size_t target_last_comps = (last_comp_cap > opts.tail_component_headroom)
                                                ? (last_comp_cap - opts.tail_component_headroom)
                                                : 1;

      const auto& last = messages.back();
      const std::size_t last_chars = last.total_text_chars();
      const std::size_t last_comps = last.blocks.size();
      if (last_chars <= target_last_chars && last_comps <= target_last_comps) {
        break;
      }

      // Aim to leave roughly tail_char_headroom (or enough so second <= target_last_chars)
      // in the new final message while keeping the penultimate chunk <= last_char_cap.
      std::size_t target_first_chars = last_char_cap;
      if (last_chars > target_last_chars) {
        const std::size_t min_first = last_chars - target_last_chars;
        const std::size_t preferred_first =
            (last_chars > opts.tail_char_headroom) ? (last_chars - opts.tail_char_headroom)
                                                   : (last_chars / 2);
        target_first_chars = std::min(last_char_cap, std::max(min_first, preferred_first));
      }

      std::size_t target_first_comps = last_comp_cap;
      if (last_comps > target_last_comps) {
        const std::size_t min_first_c = last_comps - target_last_comps;
        const std::size_t preferred_first_c = (last_comps > opts.tail_component_headroom)
                                                  ? (last_comps - opts.tail_component_headroom)
                                                  : (last_comps / 2);
        target_first_comps = std::min(last_comp_cap, std::max(min_first_c, preferred_first_c));
      }

      auto [first, second] = split_message_with_target(last, target_first_chars, target_first_comps,
                                                       last_char_cap, last_comp_cap, max_gallery);
      if (first.blocks.empty() || second.blocks.empty()) {
        break;
      }
      if (first.total_text_chars() > last_char_cap || first.blocks.size() > last_comp_cap) {
        break;
      }

      messages.back() = std::move(first);
      messages.push_back(std::move(second));
    }
  }

  return messages;
}

std::vector<DiscordComponentMessage> MarkdownTranslator::reconcile_components_for_edit(
    std::string_view markdown, std::size_t existing_count, const GitHubToDiscordContext& ctx,
    const ComponentsV2PackOptions& base_opts,
    const std::vector<std::size_t>& existing_anchor_indices,
    std::size_t overflow_prefix_reserve_bytes) {
  ComponentsV2PackOptions tight_opts = base_opts;
  tight_opts.apply_tail_headroom = false;
  tight_opts.overflow_reserve_indices = existing_anchor_indices;
  tight_opts.overflow_prefix_reserve_bytes = overflow_prefix_reserve_bytes;

  ComponentsV2PackOptions headroom_opts = base_opts;
  headroom_opts.apply_tail_headroom = true;
  headroom_opts.overflow_reserve_indices = existing_anchor_indices;
  headroom_opts.overflow_prefix_reserve_bytes = overflow_prefix_reserve_bytes;

  auto tight = split_github_to_discord_components(markdown, ctx, tight_opts);
  auto with_headroom = split_github_to_discord_components(markdown, ctx, headroom_opts);

  if (existing_count == 0) {
    return with_headroom;
  }

  // Case 1: Content genuinely exceeds existing_count even packed tightly -> must grow.
  // Keep all existing anchor reserves AND reserve the first newly added chunk (existing_count).
  if (tight.size() > existing_count) {
    if (overflow_prefix_reserve_bytes > 0) {
      ComponentsV2PackOptions overflow_opts = headroom_opts;
      if (std::find(overflow_opts.overflow_reserve_indices.begin(),
                    overflow_opts.overflow_reserve_indices.end(),
                    existing_count) == overflow_opts.overflow_reserve_indices.end()) {
        overflow_opts.overflow_reserve_indices.push_back(existing_count);
      }
      return split_github_to_discord_components(markdown, ctx, overflow_opts);
    }
    return with_headroom;
  }

  // Case 2: Fits tightly in existing_count -> do NOT add an extra message just for headroom.
  if (tight.size() == existing_count) {
    return (with_headroom.size() == existing_count) ? with_headroom : tight;
  }

  // Case 3: Shrunk (tight.size() < existing_count).
  // Keep existing_count messages if reducing further would violate the tail headroom.
  if (with_headroom.size() == existing_count) {
    return with_headroom;
  }
  if (with_headroom.size() > existing_count) {
    return tight;
  }

  return with_headroom;
}

std::vector<std::string> MarkdownTranslator::split_for_discord(std::string_view text,
                                                               std::size_t max_len) {
  if (max_len < 64) {
    max_len = 64;
  }
  if (text.empty()) {
    return {""};
  }
  if (text.size() <= max_len) {
    return {std::string(text)};
  }

  std::vector<std::string> chunks;
  FenceState state;
  std::size_t pos = 0;

  while (pos < text.size()) {
    std::string prefix;
    if (state.in_fence) {
      prefix = "```" + state.lang + "\n";
    }

    const std::size_t reserve_tail = 4;
    const std::size_t available =
        (max_len > prefix.size() + reserve_tail) ? (max_len - prefix.size() - reserve_tail) : 32;

    if (pos + available >= text.size()) {
      std::string chunk = prefix + std::string(text.substr(pos));
      chunks.push_back(std::move(chunk));
      break;
    }

    std::size_t cut = pos + available;
    std::size_t nl = text.rfind('\n', cut);
    if (nl != std::string_view::npos && nl > pos + available / 2) {
      cut = nl + 1;
    } else {
      std::size_t sp = text.rfind(' ', cut);
      if (sp != std::string_view::npos && sp > pos + available / 2) {
        cut = sp + 1;
      }
    }

    std::string_view slice = text.substr(pos, cut - pos);
    state = update_fence_state(state, slice);

    std::string chunk = prefix + std::string(slice);
    if (state.in_fence) {
      if (!chunk.empty() && chunk.back() != '\n') {
        chunk.push_back('\n');
      }
      chunk += "```";
    }
    chunks.push_back(std::move(chunk));
    pos = cut;
  }

  return chunks;
}

std::string MarkdownTranslator::truncate_for_discord(std::string_view text,
                                                     std::string_view fallback_url,
                                                     std::size_t max_len) {
  if (text.size() <= max_len) {
    return std::string(text);
  }

  std::string suffix = "\n…";
  if (!fallback_url.empty()) {
    suffix += " ([View on GitHub](" + std::string(fallback_url) + "))";
  }

  const std::size_t fence_close_reserve = 4;
  const std::size_t limit = (max_len > suffix.size() + fence_close_reserve)
                                ? (max_len - suffix.size() - fence_close_reserve)
                                : 32;

  std::size_t cut = std::min(limit, text.size());
  std::size_t nl = text.rfind('\n', cut);
  if (nl != std::string_view::npos && nl > cut / 2) {
    cut = nl;
  }

  std::string_view slice = text.substr(0, cut);
  FenceState state = update_fence_state(FenceState{}, slice);

  std::string out(slice);
  if (state.in_fence) {
    if (!out.empty() && out.back() != '\n') {
      out.push_back('\n');
    }
    out += "```";
  }
  out += suffix;
  return out;
}

std::string MarkdownTranslator::format_reply_quote(std::string_view author, std::string_view body,
                                                   std::size_t max_chars) {
  std::string normalized;
  normalized.reserve(body.size());
  for (std::size_t i = 0; i < body.size(); ++i) {
    if (body[i] == '\r') {
      if (i + 1 < body.size() && body[i + 1] == '\n') {
        ++i;
      }
      normalized.push_back('\n');
    } else {
      normalized.push_back(body[i]);
    }
  }

  // Strip bot fallback attribution header if replying to a non-webhook mirrored GitHub comment.
  if (!author.empty()) {
    const std::string fallback_prefix = "**" + std::string(author) + "** on GitHub:\n";
    if (normalized.rfind(fallback_prefix, 0) == 0) {
      normalized.erase(0, fallback_prefix.size());
    }
  }

  while (!normalized.empty() &&
         (normalized.front() == ' ' || normalized.front() == '\t' || normalized.front() == '\n')) {
    normalized.erase(normalized.begin());
  }
  while (!normalized.empty() &&
         (normalized.back() == ' ' || normalized.back() == '\t' || normalized.back() == '\n')) {
    normalized.pop_back();
  }
  if (normalized.empty()) {
    return "";
  }

  // Keep up to 4 lines and max_chars bytes (UTF-8 boundary safe) so reply quotes stay compact.
  std::string excerpt;
  std::size_t lines = 0;
  std::size_t pos = 0;
  bool truncated = false;
  while (pos < normalized.size()) {
    const auto nl = normalized.find('\n', pos);
    std::string_view line = (nl == std::string_view::npos)
                                ? std::string_view(normalized).substr(pos)
                                : std::string_view(normalized).substr(pos, nl - pos);
    if (!excerpt.empty()) {
      if (lines >= 4 || excerpt.size() + 1 >= max_chars) {
        truncated = true;
        break;
      }
      excerpt.push_back('\n');
    }
    if (excerpt.size() + line.size() > max_chars) {
      std::size_t take = (max_chars > excerpt.size()) ? (max_chars - excerpt.size()) : 0;
      while (take > 0 && (static_cast<unsigned char>(line[take]) & 0xC0U) == 0x80U) {
        --take;
      }
      excerpt.append(line.substr(0, take));
      truncated = true;
      break;
    }
    excerpt.append(line);
    ++lines;
    if (nl == std::string_view::npos) {
      break;
    }
    pos = nl + 1;
  }

  while (!excerpt.empty() &&
         (excerpt.back() == ' ' || excerpt.back() == '\t' || excerpt.back() == '\n')) {
    excerpt.pop_back();
  }
  if (excerpt.empty()) {
    return "";
  }
  if (truncated) {
    excerpt += "...";
  }

  std::string out;
  if (!author.empty()) {
    out += "> **" + std::string(author) + "** wrote:\n";
  }
  std::size_t p = 0;
  while (p <= excerpt.size()) {
    const auto nl = excerpt.find('\n', p);
    const std::string_view l = (nl == std::string_view::npos)
                                   ? std::string_view(excerpt).substr(p)
                                   : std::string_view(excerpt).substr(p, nl - p);
    out += ">";
    if (!l.empty()) {
      out.push_back(' ');
      out.append(l);
    }
    if (nl == std::string_view::npos) {
      break;
    }
    out.push_back('\n');
    p = nl + 1;
  }
  return out;
}

std::string MarkdownTranslator::content_hash(std::string_view text) {
  uint64_t h1 = 14695981039346656037ULL;
  uint64_t h2 = 1099511628211ULL ^ static_cast<uint64_t>(text.size());

  for (unsigned char c : text) {
    h1 ^= c;
    h1 *= 1099511628211ULL;

    h2 += c + 0x9e3779b97f4a7c15ULL;
    h2 ^= (h2 >> 30);
    h2 *= 0xbf58476d1ce4e5b9ULL;
  }

  std::ostringstream oss;
  oss << std::hex << std::setfill('0') << std::setw(16) << h1 << std::setw(16) << h2;
  return oss.str();
}

}  // namespace syncbot
