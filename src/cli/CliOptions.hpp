#ifndef SYNCBOT_CLI_CLI_OPTIONS_HPP
#define SYNCBOT_CLI_CLI_OPTIONS_HPP

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>

namespace syncbot {

enum class CliAction {
  Run,
  ShowHelp,
  ShowVersion,
  Error,
};

struct CliParseResult {
  CliAction action = CliAction::Run;
  int exit_code = 0;
  std::string error_message;
  std::string program_name = "discord-github-sync";
};

class CliOptions {
 public:
  static CliParseResult parse(int argc, const char* const* argv);

  static std::optional<int> handle(int argc,
                                   const char* const* argv,
                                   std::ostream& out,
                                   std::ostream& err);

  static std::string format_help(std::string_view program_name);

  static std::string format_version();
};

}  // namespace syncbot

#endif  // SYNCBOT_CLI_CLI_OPTIONS_HPP
