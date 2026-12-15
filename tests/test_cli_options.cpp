#include <cassert>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>

#include "cli/CliOptions.hpp"
#include "version.hpp"

namespace {

void test_no_args_runs_bot() {
  const char* argv[] = {"/usr/local/bin/discord-github-sync"};
  const auto parsed = syncbot::CliOptions::parse(1, argv);
  assert(parsed.action == syncbot::CliAction::Run);
  assert(parsed.exit_code == 0);
  assert(parsed.program_name == "discord-github-sync");

  std::ostringstream out;
  std::ostringstream err;
  const std::optional<int> code = syncbot::CliOptions::handle(1, argv, out, err);
  assert(!code.has_value());
  assert(out.str().empty());
  assert(err.str().empty());
}

void test_windows_backslash_program_name_and_empty_argv() {
  const char* argv[] = {R"(C:\app\discord-github-sync.exe)", "--help"};
  const auto parsed = syncbot::CliOptions::parse(2, argv);
  assert(parsed.action == syncbot::CliAction::ShowHelp);
  assert(parsed.program_name == "discord-github-sync.exe");

  const auto null_parsed = syncbot::CliOptions::parse(0, nullptr);
  assert(null_parsed.action == syncbot::CliAction::Run);
  assert(null_parsed.program_name == "discord-github-sync");
}

void test_help_flags() {
  for (const char* flag : {"--help", "-h"}) {
    const char* argv[] = {"discord-github-sync", flag};
    std::ostringstream out;
    std::ostringstream err;
    const std::optional<int> code = syncbot::CliOptions::handle(2, argv, out, err);
    assert(code.has_value());
    assert(*code == 0);
    assert(err.str().empty());
    assert(out.str().find("Usage: discord-github-sync [OPTIONS]") != std::string::npos);
    assert(out.str().find("DISCORD_TOKEN") != std::string::npos);
    assert(out.str().find("GITHUB_WEBHOOK_SECRET") != std::string::npos);
    assert(out.str().find("--version") != std::string::npos);
  }
}

void test_version_flags() {
  for (const char* flag : {"--version", "-v", "-V"}) {
    const char* argv[] = {"discord-github-sync", flag};
    std::ostringstream out;
    std::ostringstream err;
    const std::optional<int> code = syncbot::CliOptions::handle(2, argv, out, err);
    assert(code.has_value());
    assert(*code == 0);
    assert(err.str().empty());
    assert(out.str().find(std::string(syncbot::build_info::PROJECT_VERSION)) != std::string::npos);
    assert(out.str().find(std::string(syncbot::build_info::GIT_COMMIT_SHA)) != std::string::npos);
  }
}

void test_unknown_and_positional_args() {
  for (const char* bad_arg : {"--bogus", "-x", "unexpected-positional"}) {
    const char* argv[] = {"/opt/bin/sync-bot", bad_arg};
    std::ostringstream out;
    std::ostringstream err;
    const std::optional<int> code = syncbot::CliOptions::handle(2, argv, out, err);
    assert(code.has_value());
    assert(*code == 2);
    assert(out.str().empty());
    assert(err.str().find(bad_arg) != std::string::npos);
    assert(err.str().find("sync-bot --help") != std::string::npos);
  }
}

}  // namespace

int main() {
  test_no_args_runs_bot();
  test_windows_backslash_program_name_and_empty_argv();
  test_help_flags();
  test_version_flags();
  test_unknown_and_positional_args();
  std::cout << "test_cli_options: ALL PASSED\n";
  return 0;
}
