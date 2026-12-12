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
  while (e > s && (sv[e - 1] == ' ' || sv[e - 1] == '\t' || sv[e - 1] == '\r' || sv[e - 1] == '\n')) {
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
        std::string_view raw_url = rest.substr(close_bracket + 2, close_paren - (close_bracket + 2));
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

std::string translate_github_prose(std::string_view text,
                                   const GitHubToDiscordContext& ctx,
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
    if (starts_with_icase(text.substr(i), "<br/>") ||
        starts_with_icase(text.substr(i), "<br />") ||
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

    if (!ctx.repo_full_name.empty() && stage[i] == '[' &&
        (i == 0 || stage[i - 1] != '!')) {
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
          if (!url.empty() && url.find("://") == std::string_view::npos &&
              !starts_with(url, "#") && !starts_with(url, "mailto:")) {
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
        while (!state.lang.empty() &&
               (state.lang.back() == '\r' || state.lang.back() == ' ')) {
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

}  // namespace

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
    std::string_view markdown,
    const GitHubToDiscordContext& ctx,
    std::size_t max_len) {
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
  const std::size_t limit =
      (max_len > suffix.size() + fence_close_reserve) ? (max_len - suffix.size() - fence_close_reserve) : 32;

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

std::string MarkdownTranslator::format_reply_quote(std::string_view author,
                                                   std::string_view body,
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
