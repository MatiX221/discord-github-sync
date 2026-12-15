#ifndef SYNCBOT_MODELS_ROLE_PERMISSION_HPP
#define SYNCBOT_MODELS_ROLE_PERMISSION_HPP

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace syncbot {

enum class BotPerm : uint32_t {
  None = 0,
  ManageBindings = 1u << 0,
  Import = 1u << 1,
  ViewStatus = 1u << 2,
  TriageAny = 1u << 3,
  TriageOwn = 1u << 4,
  CreateIssues = 1u << 5,
  SyncComments = 1u << 6,
};

constexpr uint32_t perm_bit(BotPerm p) noexcept {
  return static_cast<uint32_t>(p);
}

constexpr uint32_t kAllBotPermsMask =
    perm_bit(BotPerm::ManageBindings) | perm_bit(BotPerm::Import) | perm_bit(BotPerm::ViewStatus) |
    perm_bit(BotPerm::TriageAny) | perm_bit(BotPerm::TriageOwn) | perm_bit(BotPerm::CreateIssues) |
    perm_bit(BotPerm::SyncComments);

// Default permissions applied to @everyone when no explicit overrides exist.
constexpr uint32_t kDefaultEveryonePermsMask = perm_bit(BotPerm::TriageOwn) |
                                               perm_bit(BotPerm::CreateIssues) |
                                               perm_bit(BotPerm::SyncComments);

struct BotPermDescriptor {
  BotPerm perm;
  const char* key;
  const char* label;
};

struct RolePermissionRule {
  uint64_t guild_id = 0;
  uint64_t role_id = 0;        // guild_id represents @everyone
  std::string repo_full_name;  // empty = server-wide, "owner/repo" = repo override
  uint32_t allow_mask = 0;
  uint32_t deny_mask = 0;
  int64_t updated_at = 0;
};

enum class PermSource { Default, Server, Repo };

struct RoleFlagState {
  BotPerm perm = BotPerm::None;
  bool allowed = false;
  PermSource source = PermSource::Default;
};

const std::vector<BotPermDescriptor>& all_bot_perms();
std::optional<BotPerm> bot_perm_from_string(std::string_view key);
std::string bot_perm_to_string(BotPerm perm);

std::optional<std::pair<uint32_t, uint32_t>> role_preset_masks(std::string_view preset);
std::string detect_role_preset_name(uint32_t allow_mask, uint32_t deny_mask);

uint32_t resolve_effective_permissions(uint64_t guild_id,
                                       const std::vector<uint64_t>& member_role_ids,
                                       bool is_guild_admin, const std::string& repo_full_name,
                                       const std::vector<RolePermissionRule>& guild_rules);

bool has_bot_perm(uint32_t mask, BotPerm perm) noexcept;

std::vector<RoleFlagState> inspect_single_role_permissions(
    uint64_t guild_id, uint64_t role_id, const std::string& repo_full_name,
    const std::vector<RolePermissionRule>& guild_rules);

}  // namespace syncbot

#endif  // SYNCBOT_MODELS_ROLE_PERMISSION_HPP
