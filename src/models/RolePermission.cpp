#include "models/RolePermission.hpp"

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <unordered_map>

namespace syncbot {
namespace {

std::string to_lower_ascii(std::string_view s) {
  std::string out(s);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

std::pair<uint32_t, uint32_t> merged_role_rule(uint64_t role_id, const std::string& repo_full_name,
                                               const std::vector<RolePermissionRule>& guild_rules) {
  const RolePermissionRule* server_rule = nullptr;
  const RolePermissionRule* repo_rule = nullptr;
  const std::string lower_repo = to_lower_ascii(repo_full_name);
  for (const auto& rule : guild_rules) {
    if (rule.role_id != role_id) {
      continue;
    }
    if (rule.repo_full_name.empty()) {
      server_rule = &rule;
    } else if (!lower_repo.empty() && to_lower_ascii(rule.repo_full_name) == lower_repo) {
      repo_rule = &rule;
    }
  }

  uint32_t allow = server_rule ? (server_rule->allow_mask & kAllBotPermsMask) : 0;
  uint32_t deny = server_rule ? (server_rule->deny_mask & kAllBotPermsMask) : 0;
  if (repo_rule) {
    const uint32_t r_allow = repo_rule->allow_mask & kAllBotPermsMask;
    const uint32_t r_deny = repo_rule->deny_mask & kAllBotPermsMask;
    allow = (allow & ~r_deny) | r_allow;
    deny = (deny & ~r_allow) | r_deny;
  }
  // Ensure allow/deny bits stay mutually exclusive.
  deny &= ~allow;
  return {allow, deny};
}

}  // namespace

const std::vector<BotPermDescriptor>& all_bot_perms() {
  static const std::vector<BotPermDescriptor> kPerms = {
      {BotPerm::ManageBindings, "manage_bindings", "Manage Bindings (/bind, /unbind)"},
      {BotPerm::Import, "import", "Import History (/import)"},
      {BotPerm::ViewStatus, "view_status", "View Status (/status)"},
      {BotPerm::TriageAny, "triage_any", "Triage Any Thread (/mark, /close, /reopen)"},
      {BotPerm::TriageOwn, "triage_own", "Triage Own Threads (/mark, /close, /reopen)"},
      {BotPerm::CreateIssues, "create_issues", "Create Issues (/create & New Forum Post)"},
      {BotPerm::SyncComments, "sync_comments", "Sync Thread Comments (Discord -> GitHub)"},
  };
  return kPerms;
}

std::optional<BotPerm> bot_perm_from_string(std::string_view key) {
  const std::string lower = to_lower_ascii(key);
  for (const auto& desc : all_bot_perms()) {
    if (lower == desc.key) {
      return desc.perm;
    }
  }
  return std::nullopt;
}

std::string bot_perm_to_string(BotPerm perm) {
  for (const auto& desc : all_bot_perms()) {
    if (desc.perm == perm) {
      return desc.key;
    }
  }
  return "unknown";
}

std::optional<std::pair<uint32_t, uint32_t>> role_preset_masks(std::string_view preset) {
  const std::string lower = to_lower_ascii(preset);
  if (lower == "admin" || lower == "maintainer") {
    return std::make_pair(kAllBotPermsMask, uint32_t{0});
  }
  if (lower == "triage") {
    constexpr uint32_t kTriageAllow = perm_bit(BotPerm::TriageAny) | perm_bit(BotPerm::TriageOwn) |
                                      perm_bit(BotPerm::CreateIssues) |
                                      perm_bit(BotPerm::SyncComments);
    return std::make_pair(kTriageAllow, uint32_t{0});
  }
  if (lower == "creator") {
    return std::make_pair(kDefaultEveryonePermsMask, uint32_t{0});
  }
  if (lower == "restricted" || lower == "none") {
    return std::make_pair(uint32_t{0}, kAllBotPermsMask);
  }
  return std::nullopt;
}

std::string detect_role_preset_name(uint32_t allow_mask, uint32_t deny_mask) {
  const uint32_t a = allow_mask & kAllBotPermsMask;
  const uint32_t d = deny_mask & kAllBotPermsMask;
  if (a == kAllBotPermsMask && d == 0) {
    return "maintainer";
  }
  constexpr uint32_t kTriageAllow = perm_bit(BotPerm::TriageAny) | perm_bit(BotPerm::TriageOwn) |
                                    perm_bit(BotPerm::CreateIssues) |
                                    perm_bit(BotPerm::SyncComments);
  if (a == kTriageAllow && d == 0) {
    return "triage";
  }
  if (a == kDefaultEveryonePermsMask && d == 0) {
    return "creator";
  }
  if (a == 0 && d == kAllBotPermsMask) {
    return "restricted";
  }
  return "custom";
}

bool has_bot_perm(uint32_t mask, BotPerm perm) noexcept {
  const uint32_t bit = perm_bit(perm);
  return bit != 0 && (mask & bit) == bit;
}

uint32_t resolve_effective_permissions(uint64_t guild_id,
                                       const std::vector<uint64_t>& member_role_ids,
                                       bool is_guild_admin, const std::string& repo_full_name,
                                       const std::vector<RolePermissionRule>& guild_rules) {
  if (is_guild_admin) {
    return kAllBotPermsMask;
  }

  const auto [ev_allow, ev_deny] = merged_role_rule(guild_id, repo_full_name, guild_rules);
  uint32_t effective = (kDefaultEveryonePermsMask | ev_allow) & ~ev_deny;

  uint32_t role_allows = 0;
  uint32_t role_denies = 0;
  for (uint64_t rid : member_role_ids) {
    if (rid == 0 || rid == guild_id) {
      continue;
    }
    const auto [r_allow, r_deny] = merged_role_rule(rid, repo_full_name, guild_rules);
    role_allows |= r_allow;
    role_denies |= r_deny;
  }

  effective |= role_allows;
  effective &= ~role_denies;
  return effective & kAllBotPermsMask;
}

std::vector<RoleFlagState> inspect_single_role_permissions(
    uint64_t guild_id, uint64_t role_id, const std::string& repo_full_name,
    const std::vector<RolePermissionRule>& guild_rules) {
  const RolePermissionRule* ev_server = nullptr;
  const RolePermissionRule* ev_repo = nullptr;
  const RolePermissionRule* r_server = nullptr;
  const RolePermissionRule* r_repo = nullptr;

  const std::string lower_repo = to_lower_ascii(repo_full_name);
  for (const auto& rule : guild_rules) {
    if (rule.role_id == guild_id) {
      if (rule.repo_full_name.empty()) {
        ev_server = &rule;
      } else if (!lower_repo.empty() && to_lower_ascii(rule.repo_full_name) == lower_repo) {
        ev_repo = &rule;
      }
    }
    if (rule.role_id == role_id) {
      if (rule.repo_full_name.empty()) {
        r_server = &rule;
      } else if (!lower_repo.empty() && to_lower_ascii(rule.repo_full_name) == lower_repo) {
        r_repo = &rule;
      }
    }
  }

  std::vector<RoleFlagState> out;
  out.reserve(all_bot_perms().size());

  for (const auto& desc : all_bot_perms()) {
    const uint32_t bit = perm_bit(desc.perm);
    bool allowed = (kDefaultEveryonePermsMask & bit) != 0;
    PermSource source = PermSource::Default;

    if (ev_server) {
      if (ev_server->allow_mask & bit) {
        allowed = true;
        if (role_id == guild_id) source = PermSource::Server;
      } else if (ev_server->deny_mask & bit) {
        allowed = false;
        if (role_id == guild_id) source = PermSource::Server;
      }
    }
    if (ev_repo) {
      if (ev_repo->allow_mask & bit) {
        allowed = true;
        if (role_id == guild_id) source = PermSource::Repo;
      } else if (ev_repo->deny_mask & bit) {
        allowed = false;
        if (role_id == guild_id) source = PermSource::Repo;
      }
    }

    if (role_id != guild_id) {
      if (r_server) {
        if (r_server->allow_mask & bit) {
          allowed = true;
          source = PermSource::Server;
        } else if (r_server->deny_mask & bit) {
          allowed = false;
          source = PermSource::Server;
        }
      }
      if (r_repo) {
        if (r_repo->allow_mask & bit) {
          allowed = true;
          source = PermSource::Repo;
        } else if (r_repo->deny_mask & bit) {
          allowed = false;
          source = PermSource::Repo;
        }
      }
    }

    out.push_back(RoleFlagState{desc.perm, allowed, source});
  }
  return out;
}

}  // namespace syncbot
