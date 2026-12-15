#ifndef SYNCBOT_SYNC_TAG_SYNC_MAPPER_HPP
#define SYNCBOT_SYNC_TAG_SYNC_MAPPER_HPP

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "storage/ISyncDatabase.hpp"

namespace syncbot {

struct ForumTagInfo {
  uint64_t id = 0;
  std::string name;
};

using CreateForumTagFn = std::function<std::optional<uint64_t>(uint64_t forum_channel_id,
                                                               const std::string& label_name)>;

class TagSyncMapper {
public:
  static constexpr std::size_t kMaxForumTags = 20;
  static constexpr std::size_t kMaxThreadTags = 5;

  explicit TagSyncMapper(ISyncDatabase& db);

  std::vector<uint64_t> github_labels_to_discord_tags(
      uint64_t forum_channel_id, const std::vector<std::string>& labels,
      const std::vector<ForumTagInfo>& existing_forum_tags, const CreateForumTagFn& create_tag_fn);

  std::vector<std::string> discord_tags_to_github_labels(
      uint64_t forum_channel_id, const std::vector<uint64_t>& tag_ids,
      const std::vector<ForumTagInfo>& existing_forum_tags);

  static std::string serialize_tags_json(const std::vector<uint64_t>& tag_ids);
  static std::vector<uint64_t> parse_tags_json(std::string_view json);
  static bool tag_sets_equal(std::vector<uint64_t> a, std::vector<uint64_t> b);

private:
  ISyncDatabase& db_;
};

}  // namespace syncbot

#endif  // SYNCBOT_SYNC_TAG_SYNC_MAPPER_HPP
