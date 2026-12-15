#include "cli/CliOptions.hpp"

#include <cstddef>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>

#include "version.hpp"

namespace syncbot {

namespace {

std::string extract_program_name(int argc, const char* const* argv) {
  if (argc <= 0 || argv == nullptr || argv[0] == nullptr || argv[0][0] == '\0') {
    return "discord-github-sync";
  }
  const std::string_view raw(argv[0]);
  const std::size_t slash_pos = raw.find_last_of("/\\");
  const std::string_view base =
      (slash_pos == std::string_view::npos) ? raw : raw.substr(slash_pos + 1);
  return base.empty() ? std::string("discord-github-sync") : std::string(base);
}

}  // namespace

CliParseResult CliOptions::parse(int argc, const char* const* argv) {
  CliParseResult result;
  result.program_name = extract_program_name(argc, argv);

  if (argc <= 1 || argv == nullptr) {
    result.action = CliAction::Run;
    result.exit_code = 0;
    return result;
  }

  for (int i = 1; i < argc; ++i) {
    if (argv[i] == nullptr) {
      continue;
    }
    const std::string_view arg(argv[i]);
    if (arg == "--help" || arg == "-h") {
      result.action = CliAction::ShowHelp;
      result.exit_code = 0;
      return result;
    }
    if (arg == "--version" || arg == "-v" || arg == "-V") {
      result.action = CliAction::ShowVersion;
      result.exit_code = 0;
      return result;
    }

    result.action = CliAction::Error;
    result.exit_code = 2;
    result.error_message = "Unknown or unexpected argument: " + std::string(arg);
    return result;
  }

  result.action = CliAction::Run;
  result.exit_code = 0;
  return result;
}

std::optional<int> CliOptions::handle(int argc,
                                      const char* const* argv,
                                      std::ostream& out,
                                      std::ostream& err) {
  const CliParseResult parsed = parse(argc, argv);
  switch (parsed.action) {
    case CliAction::Run:
      return std::nullopt;
    case CliAction::ShowHelp:
      out << format_help(parsed.program_name);
      return parsed.exit_code;
    case CliAction::ShowVersion:
      out << format_version();
      return parsed.exit_code;
    case CliAction::Error:
      err << parsed.error_message << "\nRun '" << parsed.program_name
          << " --help' for usage.\n";
      return parsed.exit_code;
  }
  return std::nullopt;
}

std::string CliOptions::format_help(std::string_view program_name) {
  const std::string_view name =
      program_name.empty() ? std::string_view("discord-github-sync") : program_name;
  std::ostringstream oss;
  oss << "Usage: " << name << " [OPTIONS]\n\n"
      << "Bi-directional GitHub <-> Discord forum thread synchronization bot.\n\n"
      << "Options:\n"
      << "  -h, --help         Show this help message and exit\n"
      << "  -v, -V, --version  Show version and git commit metadata and exit\n\n"
      << "Required Environment Variables:\n"
      << "  DISCORD_TOKEN          Discord bot token\n"
      << "  GITHUB_WEBHOOK_SECRET  Shared secret for GitHub webhook HMAC verification\n"
      << "  GitHub Auth            Set GITHUB_PAT or full GitHub App credentials\n"
      << "                         (GITHUB_APP_ID, GITHUB_APP_PRIVATE_KEY_PATH,\n"
      << "                          GITHUB_CLIENT_ID, GITHUB_CLIENT_SECRET, PUBLIC_BASE_URL)\n\n"
      << "Common Optional Environment Variables:\n"
      << "  DB_DRIVER              auto (default), sqlite, postgres, mysql, or mongodb\n"
      << "  DB_URI / DB_PATH       Database connection URI or SQLite path (/data/sync.db)\n"
      << "  WEBHOOK_HOST           HTTP bind address (default: 0.0.0.0)\n"
      << "  PORT                   HTTP webhook/health port (default: 8080)\n"
      << "  LOG_LEVEL              debug, info (default), warn, error, or none\n"
      << "  LOG_FILE               Log file path, empty (default), or none/off\n"
      << "  LOG_MAX_SIZE_MB        Max single log file size in MiB (default: 10)\n";
  return oss.str();
}

std::string CliOptions::format_version() {
  std::ostringstream oss;
  oss << "discord-github-sync " << build_info::PROJECT_VERSION << " ("
      << build_info::GIT_COMMIT_SHA << ")\n";
  return oss.str();
}

}  // namespace syncbot
