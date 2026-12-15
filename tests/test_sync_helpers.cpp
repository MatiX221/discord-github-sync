#include <cassert>
#include <iostream>
#include <string>
#include <vector>

#include "models/SyncedTypes.hpp"
#include "sync/SyncCoordinator.hpp"

namespace {

void test_title_formatting() {
  const std::string repo = "MatiX221/discord-github-sync";

  assert(syncbot::SyncCoordinator::format_thread_title_parts(
             repo, syncbot::EntityType::Issue, 42, "Fix bug", false, false) == "[#42] Fix bug");

  assert(syncbot::SyncCoordinator::format_thread_title_parts(repo, syncbot::EntityType::Issue, 42,
                                                             "Fix bug", true,
                                                             false) == "[Issue #42] Fix bug");

  assert(syncbot::SyncCoordinator::format_thread_title_parts(repo, syncbot::EntityType::PullRequest,
                                                             42, "Fix bug", true,
                                                             false) == "[PR #42] Fix bug");

  assert(syncbot::SyncCoordinator::format_thread_title_parts(repo, syncbot::EntityType::Issue, 42,
                                                             "Fix bug", false, true) ==
         "[MatiX221/discord-github-sync] [#42] Fix bug");

  assert(syncbot::SyncCoordinator::format_thread_title_parts(repo, syncbot::EntityType::PullRequest,
                                                             42, "Fix bug", true, true) ==
         "[MatiX221/discord-github-sync] [PR #42] Fix bug");

  const std::string long_title(120, 'x');
  const std::string cut = syncbot::SyncCoordinator::format_thread_title_parts(
      repo, syncbot::EntityType::Issue, 7, long_title, true, true);
  assert(cut.size() == 100);
  assert(cut.rfind("[MatiX221/discord-github-sync] [Issue #7] ", 0) == 0);
  assert(cut.substr(97) == "...");
}

void test_title_prefix_stripping() {
  const std::string repo = "MatiX221/discord-github-sync";

  assert(syncbot::SyncCoordinator::strip_thread_title_prefixes("[#42] Fix bug", 42, repo) ==
         "Fix bug");
  assert(syncbot::SyncCoordinator::strip_thread_title_prefixes("[Issue #42] Fix bug", 42, repo) ==
         "Fix bug");
  assert(syncbot::SyncCoordinator::strip_thread_title_prefixes("[PR #42] Fix bug", 42, repo) ==
         "Fix bug");
  assert(syncbot::SyncCoordinator::strip_thread_title_prefixes(
             "[MatiX221/discord-github-sync] [#42] Fix bug", 42, repo) == "Fix bug");
  assert(syncbot::SyncCoordinator::strip_thread_title_prefixes(
             "[MatiX221/discord-github-sync] [Issue #42] Fix bug", 42, repo) == "Fix bug");
  assert(syncbot::SyncCoordinator::strip_thread_title_prefixes(
             "[MatiX221/discord-github-sync] [PR #42] Fix bug", 42, repo) == "Fix bug");

  // Strips explicit repo prefix even without repo arg when followed by #[num]
  assert(syncbot::SyncCoordinator::strip_thread_title_prefixes(
             "[MatiX221/discord-github-sync] [#42] Fix bug", 42) == "Fix bug");

  // Strips known repo slug even if user deleted [#42] on Discord
  assert(syncbot::SyncCoordinator::strip_thread_title_prefixes(
             "[MatiX221/discord-github-sync] Updated title", 42, repo) == "Updated title");

  // Preserves legitimate user bracket tags when not a repo/issue prefix
  assert(syncbot::SyncCoordinator::strip_thread_title_prefixes("[UI] Button alignment", 42, repo) ==
         "[UI] Button alignment");
}

void test_manual_post_repo_matching() {
  using Status = syncbot::SyncCoordinator::ManualPostRepoMatch::Status;
  const std::vector<std::string> repos = {
      "MatiX221/discord-github-sync",
      "alice/shared-name",
      "bob/shared-name",
  };

  {
    const auto m = syncbot::SyncCoordinator::resolve_manual_post_repo_target(
        "[MatiX221/discord-github-sync] Crash on startup", repos);
    assert(m.status == Status::Matched);
    assert(m.repo_full_name == "MatiX221/discord-github-sync");
    assert(m.clean_title == "Crash on startup");
  }

  {
    const auto m = syncbot::SyncCoordinator::resolve_manual_post_repo_target(
        "[DISCORD-GITHUB-SYNC] Case-insensitive short name", repos);
    assert(m.status == Status::Matched);
    assert(m.repo_full_name == "MatiX221/discord-github-sync");
    assert(m.clean_title == "Case-insensitive short name");
  }

  {
    const auto m = syncbot::SyncCoordinator::resolve_manual_post_repo_target(
        "[shared-name] Ambiguous short name", repos);
    assert(m.status == Status::AmbiguousPrefix);
    assert(m.matching_repos.size() == 2);
  }

  {
    const auto m = syncbot::SyncCoordinator::resolve_manual_post_repo_target(
        "[bob/shared-name] Exact owner disambiguates", repos);
    assert(m.status == Status::Matched);
    assert(m.repo_full_name == "bob/shared-name");
    assert(m.clean_title == "Exact owner disambiguates");
  }

  {
    const auto m =
        syncbot::SyncCoordinator::resolve_manual_post_repo_target("Unprefixed title", repos);
    assert(m.status == Status::MissingPrefix);
  }

  {
    const auto m =
        syncbot::SyncCoordinator::resolve_manual_post_repo_target("[discord-github-sync]", repos);
    assert(m.status == Status::Matched);
    assert(m.clean_title.empty());
  }
}

}  // namespace

int main() {
  test_title_formatting();
  test_title_prefix_stripping();
  test_manual_post_repo_matching();
  std::cout << "test_sync_helpers: ALL PASSED\n";
  return 0;
}
