#include "sync/TagSyncMapper.hpp"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include "logging/Logger.hpp"
#include "storage/ISyncDatabase.hpp"

namespace syncbot {

namespace {

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv);
  for (char& c : out) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return out;
}

std::string truncate_tag_name(std::string_view label) {
  if (label.size() <= 20) {
    return std::string(label);
  }
  return std::string(label.substr(0, 20));
}

}  // namespace

TagSyncMapper::TagSyncMapper(ISyncDatabase& db) : db_(db) {
}

std::vector<uint64_t> TagSyncMapper::github_labels_to_discord_tags(
    uint64_t forum_channel_id, const std::vector<std::string>& labels,
    const std::vector<ForumTagInfo>& existing_forum_tags, const CreateForumTagFn& create_tag_fn) {
  std::vector<uint64_t> result;
  std::size_t forum_tag_count = existing_forum_tags.size();

  for (const auto& label : labels) {
    if (result.size() >= kMaxThreadTags) {
      break;
    }

    uint64_t resolved_tag_id = 0;
    bool has_tag = false;
    if (const auto db_tag = db_.find_discord_tag(forum_channel_id, label)) {
      resolved_tag_id = *db_tag;
      has_tag = true;
    }
    const std::string lower_label = to_lower_ascii(label);
    const std::string lower_truncated = to_lower_ascii(truncate_tag_name(label));

    if (has_tag && !existing_forum_tags.empty()) {
      const bool still_present =
          std::any_of(existing_forum_tags.begin(), existing_forum_tags.end(),
                      [resolved_tag_id](const ForumTagInfo& t) { return t.id == resolved_tag_id; });
      if (!still_present) {
        has_tag = false;
        resolved_tag_id = 0;
      }
    }

    if (!has_tag) {
      for (const auto& existing : existing_forum_tags) {
        const std::string existing_lower = to_lower_ascii(existing.name);
        if (existing_lower == lower_label || existing_lower == lower_truncated) {
          resolved_tag_id = existing.id;
          has_tag = true;
          db_.upsert_tag_mapping(forum_channel_id, label, resolved_tag_id);
          break;
        }
      }
    }

    if (!has_tag && create_tag_fn && forum_tag_count < kMaxForumTags) {
      if (auto created = create_tag_fn(forum_channel_id, truncate_tag_name(label))) {
        resolved_tag_id = *created;
        has_tag = true;
        ++forum_tag_count;
        db_.upsert_tag_mapping(forum_channel_id, label, resolved_tag_id);
        Logger::info("[tags] Created forum tag '" + truncate_tag_name(label) + "' in forum " +
                     std::to_string(forum_channel_id));
      }
    } else if (!has_tag && create_tag_fn && forum_tag_count >= kMaxForumTags) {
      Logger::warn("[tags] Forum " + std::to_string(forum_channel_id) +
                   " reached 20-tag limit; skipping label '" + label + "'");
    }

    if (has_tag && std::find(result.begin(), result.end(), resolved_tag_id) == result.end()) {
      result.push_back(resolved_tag_id);
    }
  }

  return result;
}

std::vector<std::string> TagSyncMapper::discord_tags_to_github_labels(
    uint64_t forum_channel_id, const std::vector<uint64_t>& tag_ids,
    const std::vector<ForumTagInfo>& existing_forum_tags) {
  std::vector<std::string> labels;
  for (uint64_t tag_id : tag_ids) {
    if (auto mapped = db_.find_github_label(forum_channel_id, tag_id)) {
      if (std::find(labels.begin(), labels.end(), *mapped) == labels.end()) {
        labels.push_back(*mapped);
      }
      continue;
    }

    for (const auto& existing : existing_forum_tags) {
      if (existing.id == tag_id && !existing.name.empty()) {
        db_.upsert_tag_mapping(forum_channel_id, existing.name, tag_id);
        if (std::find(labels.begin(), labels.end(), existing.name) == labels.end()) {
          labels.push_back(existing.name);
        }
        break;
      }
    }
  }
  return labels;
}

std::string TagSyncMapper::serialize_tags_json(const std::vector<uint64_t>& tag_ids) {
  std::vector<uint64_t> sorted = tag_ids;
  std::sort(sorted.begin(), sorted.end());
  sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

  std::ostringstream oss;
  oss << '[';
  for (std::size_t i = 0; i < sorted.size(); ++i) {
    if (i > 0) {
      oss << ',';
    }
    oss << sorted[i];
  }
  oss << ']';
  return oss.str();
}

std::vector<uint64_t> TagSyncMapper::parse_tags_json(std::string_view json) {
  std::vector<uint64_t> result;
  uint64_t current = 0;
  bool in_num = false;
  for (char c : json) {
    if (c >= '0' && c <= '9') {
      current = current * 10 + static_cast<uint64_t>(c - '0');
      in_num = true;
    } else if (in_num) {
      result.push_back(current);
      current = 0;
      in_num = false;
    }
  }
  if (in_num) {
    result.push_back(current);
  }
  return result;
}

bool TagSyncMapper::tag_sets_equal(std::vector<uint64_t> a, std::vector<uint64_t> b) {
  std::sort(a.begin(), a.end());
  a.erase(std::unique(a.begin(), a.end()), a.end());
  std::sort(b.begin(), b.end());
  b.erase(std::unique(b.begin(), b.end()), b.end());
  return a == b;
}

}  // namespace syncbot
