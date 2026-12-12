#include <cassert>
#include <iostream>
#include <vector>

#include "models/RolePermission.hpp"

namespace {

constexpr uint64_t kGuildId = 100000000000000001ULL;
constexpr uint64_t kVerifiedRole = 200000000000000001ULL;
constexpr uint64_t kModRole = 200000000000000002ULL;
constexpr uint64_t kMutedRole = 200000000000000003ULL;

void test_presets_and_strings() {
  assert(syncbot::all_bot_perms().size() == 7);
  assert(syncbot::bot_perm_from_string("manage_bindings") == syncbot::BotPerm::ManageBindings);
  assert(syncbot::bot_perm_from_string("SYNC_COMMENTS") == syncbot::BotPerm::SyncComments);
  assert(!syncbot::bot_perm_from_string("nonexistent").has_value());

  const auto maintainer = syncbot::role_preset_masks("maintainer");
  assert(maintainer.has_value());
  assert(maintainer == syncbot::role_preset_masks("admin"));
  assert(maintainer->first == syncbot::kAllBotPermsMask && maintainer->second == 0);
  assert(syncbot::detect_role_preset_name(maintainer->first, maintainer->second) == "maintainer");

  const auto triage = syncbot::role_preset_masks("triage");
  assert(triage.has_value());
  assert(syncbot::detect_role_preset_name(triage->first, triage->second) == "triage");
  assert(syncbot::has_bot_perm(triage->first, syncbot::BotPerm::TriageAny));
  assert(!syncbot::has_bot_perm(triage->first, syncbot::BotPerm::ManageBindings));

  const auto creator = syncbot::role_preset_masks("creator");
  assert(creator.has_value());
  assert(syncbot::detect_role_preset_name(creator->first, creator->second) == "creator");
  assert(creator->first == syncbot::kDefaultEveryonePermsMask);

  const auto restricted = syncbot::role_preset_masks("restricted");
  assert(restricted.has_value());
  assert(restricted->first == 0 && restricted->second == syncbot::kAllBotPermsMask);
  assert(syncbot::detect_role_preset_name(restricted->first, restricted->second) == "restricted");

  assert(syncbot::detect_role_preset_name(syncbot::perm_bit(syncbot::BotPerm::ViewStatus), 0) ==
         "custom");
}

void test_resolution_and_overrides() {
  std::vector<syncbot::RolePermissionRule> empty_rules;

  // Baseline @everyone permissions with no rules.
  const uint32_t baseline = syncbot::resolve_effective_permissions(
      kGuildId, {}, false, "owner/repo", empty_rules);
  assert(baseline == syncbot::kDefaultEveryonePermsMask);
  assert(syncbot::has_bot_perm(baseline, syncbot::BotPerm::CreateIssues));
  assert(syncbot::has_bot_perm(baseline, syncbot::BotPerm::SyncComments));
  assert(syncbot::has_bot_perm(baseline, syncbot::BotPerm::TriageOwn));
  assert(!syncbot::has_bot_perm(baseline, syncbot::BotPerm::ManageBindings));

  // Build realistic hybrid rules:
  // 1) @everyone restricted globally
  // 2) @Verified restores creator preset globally
  // 3) @Mod gets triage preset globally + Import specifically on owner/repo-a
  // 4) @Muted explicitly denies CreateIssues + SyncComments
  std::vector<syncbot::RolePermissionRule> rules;
  {
    syncbot::RolePermissionRule r;
    r.guild_id = kGuildId;
    r.role_id = kGuildId;
    r.deny_mask = syncbot::kAllBotPermsMask;
    rules.push_back(r);
  }
  {
    syncbot::RolePermissionRule r;
    r.guild_id = kGuildId;
    r.role_id = kVerifiedRole;
    r.allow_mask = syncbot::kDefaultEveryonePermsMask;
    rules.push_back(r);
  }
  {
    syncbot::RolePermissionRule r;
    r.guild_id = kGuildId;
    r.role_id = kModRole;
    r.allow_mask = syncbot::role_preset_masks("triage")->first;
    rules.push_back(r);
  }
  {
    syncbot::RolePermissionRule r;
    r.guild_id = kGuildId;
    r.role_id = kModRole;
    r.repo_full_name = "owner/repo-a";
    r.allow_mask = syncbot::perm_bit(syncbot::BotPerm::Import);
    r.deny_mask = syncbot::perm_bit(syncbot::BotPerm::SyncComments);
    rules.push_back(r);
  }
  {
    syncbot::RolePermissionRule r;
    r.guild_id = kGuildId;
    r.role_id = kMutedRole;
    r.deny_mask = syncbot::perm_bit(syncbot::BotPerm::CreateIssues) |
                  syncbot::perm_bit(syncbot::BotPerm::SyncComments);
    rules.push_back(r);
  }

  // Unverified user has nothing.
  assert(syncbot::resolve_effective_permissions(kGuildId, {}, false, "owner/repo-a", rules) == 0);

  // Guild admin always bypasses restrictions.
  assert(syncbot::resolve_effective_permissions(kGuildId, {kMutedRole}, true, "owner/repo-a",
                                                rules) == syncbot::kAllBotPermsMask);

  // Verified user overrides @everyone deny.
  const uint32_t verified_mask =
      syncbot::resolve_effective_permissions(kGuildId, {kVerifiedRole}, false, "owner/repo-b", rules);
  assert(syncbot::has_bot_perm(verified_mask, syncbot::BotPerm::CreateIssues));
  assert(syncbot::has_bot_perm(verified_mask, syncbot::BotPerm::SyncComments));
  assert(!syncbot::has_bot_perm(verified_mask, syncbot::BotPerm::TriageAny));

  // Verified + Muted -> explicit non-@everyone deny wins.
  const uint32_t muted_mask = syncbot::resolve_effective_permissions(
      kGuildId, {kVerifiedRole, kMutedRole}, false, "owner/repo-b", rules);
  assert(!syncbot::has_bot_perm(muted_mask, syncbot::BotPerm::CreateIssues));
  assert(!syncbot::has_bot_perm(muted_mask, syncbot::BotPerm::SyncComments));
  assert(syncbot::has_bot_perm(muted_mask, syncbot::BotPerm::TriageOwn));

  // Mod on repo-a (case-insensitive check) inherits TriageAny + repo Import, denies SyncComments.
  const uint32_t mod_repo_a = syncbot::resolve_effective_permissions(
      kGuildId, {kModRole}, false, "Owner/Repo-A", rules);
  assert(syncbot::has_bot_perm(mod_repo_a, syncbot::BotPerm::TriageAny));
  assert(syncbot::has_bot_perm(mod_repo_a, syncbot::BotPerm::Import));
  assert(!syncbot::has_bot_perm(mod_repo_a, syncbot::BotPerm::SyncComments));
  assert(!syncbot::has_bot_perm(mod_repo_a, syncbot::BotPerm::ManageBindings));

  // Mod on repo-b does NOT get repo-a's Import override or SyncComments deny.
  const uint32_t mod_repo_b = syncbot::resolve_effective_permissions(
      kGuildId, {kModRole}, false, "owner/repo-b", rules);
  assert(!syncbot::has_bot_perm(mod_repo_b, syncbot::BotPerm::Import));
  assert(syncbot::has_bot_perm(mod_repo_b, syncbot::BotPerm::SyncComments));
}

void test_inspect_single_role() {
  std::vector<syncbot::RolePermissionRule> rules;
  {
    syncbot::RolePermissionRule r;
    r.guild_id = kGuildId;
    r.role_id = kGuildId;
    r.deny_mask = syncbot::perm_bit(syncbot::BotPerm::CreateIssues);
    rules.push_back(r);
  }
  {
    syncbot::RolePermissionRule r;
    r.guild_id = kGuildId;
    r.role_id = kModRole;
    r.allow_mask = syncbot::perm_bit(syncbot::BotPerm::ViewStatus);
    rules.push_back(r);
  }
  {
    syncbot::RolePermissionRule r;
    r.guild_id = kGuildId;
    r.role_id = kModRole;
    r.repo_full_name = "owner/repo-a";
    r.allow_mask = syncbot::perm_bit(syncbot::BotPerm::CreateIssues);
    rules.push_back(r);
  }

  const auto ev_flags =
      syncbot::inspect_single_role_permissions(kGuildId, kGuildId, "", rules);
  assert(ev_flags.size() == 7);
  for (const auto& f : ev_flags) {
    if (f.perm == syncbot::BotPerm::CreateIssues) {
      assert(!f.allowed && f.source == syncbot::PermSource::Server);
    } else if (f.perm == syncbot::BotPerm::SyncComments) {
      assert(f.allowed && f.source == syncbot::PermSource::Default);
    }
  }

  const auto mod_flags =
      syncbot::inspect_single_role_permissions(kGuildId, kModRole, "Owner/Repo-A", rules);
  assert(mod_flags.size() == 7);
  for (const auto& f : mod_flags) {
    if (f.perm == syncbot::BotPerm::ViewStatus) {
      assert(f.allowed && f.source == syncbot::PermSource::Server);
    } else if (f.perm == syncbot::BotPerm::CreateIssues) {
      assert(f.allowed && f.source == syncbot::PermSource::Repo);
    } else if (f.perm == syncbot::BotPerm::ManageBindings) {
      assert(!f.allowed && f.source == syncbot::PermSource::Default);
    }
  }
}

}  // namespace

int main() {
  test_presets_and_strings();
  test_resolution_and_overrides();
  test_inspect_single_role();
  std::cout << "test_role_permissions: ALL PASSED\n";
  return 0;
}
