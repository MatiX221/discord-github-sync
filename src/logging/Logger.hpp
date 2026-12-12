#ifndef SYNCBOT_LOGGING_LOGGER_HPP
#define SYNCBOT_LOGGING_LOGGER_HPP

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string_view>

namespace syncbot {

enum class LogLevel : int {
  Debug = 0,
  Info = 1,
  Warn = 2,
  Error = 3,
  None = 4,
};

std::optional<LogLevel> parse_log_level(std::string_view value);
const char* log_level_to_string(LogLevel level) noexcept;

class Logger {
public:
  static void init(LogLevel level,
                   const std::optional<std::filesystem::path>& log_file = std::nullopt,
                   std::size_t max_file_bytes = 10ULL * 1024ULL * 1024ULL);
  static void shutdown();

  static void set_level(LogLevel level) noexcept;
  static LogLevel level() noexcept;
  static bool is_enabled(LogLevel level) noexcept;

  static void log(LogLevel level, std::string_view message);
  static void debug(std::string_view message);
  static void info(std::string_view message);
  static void warn(std::string_view message);
  static void error(std::string_view message);
};

}  // namespace syncbot

#endif  // SYNCBOT_LOGGING_LOGGER_HPP
