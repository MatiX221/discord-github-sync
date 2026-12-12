#include "logging/Logger.hpp"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace syncbot {

namespace {

std::atomic<LogLevel> g_min_level{LogLevel::Info};
std::mutex g_log_mtx;
std::optional<std::filesystem::path> g_log_file_path;
std::ofstream g_log_stream;
std::size_t g_max_file_bytes = 0;
std::size_t g_current_file_bytes = 0;

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv);
  for (char& ch : out) {
    ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  }
  return out;
}

std::string format_timestamp_now() {
  const auto now = std::chrono::system_clock::now();
  const std::time_t t = std::chrono::system_clock::to_time_t(now);
  std::tm local_tm{};
#ifdef _WIN32
  localtime_s(&local_tm, &t);
#else
  localtime_r(&t, &local_tm);
#endif
  char buf[32]{};
  if (std::strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &local_tm) == 0) {
    return "1970-01-01 00:00:00";
  }
  return std::string(buf);
}

std::string format_line(LogLevel level, std::string_view message) {
  std::string line;
  line.reserve(message.size() + 34);
  line.push_back('[');
  line += format_timestamp_now();
  line += "] [";
  line += log_level_to_string(level);
  line += "] ";
  line.append(message);
  if (line.empty() || line.back() != '\n') {
    line.push_back('\n');
  }
  return line;
}

void write_console(LogLevel level, const std::string& line) {
  std::ostream& out = (level >= LogLevel::Warn) ? std::cerr : std::cout;
  out << line;
  out.flush();
}

void close_stream_locked() {
  if (g_log_stream.is_open()) {
    g_log_stream.flush();
    g_log_stream.close();
  }
  g_current_file_bytes = 0;
}

void open_stream_locked(const std::filesystem::path& path) {
  close_stream_locked();
  g_log_file_path.reset();

  std::error_code ec;
  const auto parent = path.parent_path();
  if (!parent.empty()) {
    std::filesystem::create_directories(parent, ec);
    if (ec) {
      write_console(LogLevel::Warn,
                    format_line(LogLevel::Warn,
                                "Failed to create log directory for '" + path.string() +
                                    "': " + ec.message() + "; falling back to console-only logging."));
      return;
    }
  }

  g_log_stream.open(path, std::ios::binary | std::ios::app);
  if (!g_log_stream.is_open()) {
    write_console(LogLevel::Warn,
                  format_line(LogLevel::Warn,
                              "Failed to open log file '" + path.string() +
                                  "'; falling back to console-only logging."));
    return;
  }

  g_log_file_path = path;
  const auto sz = std::filesystem::file_size(path, ec);
  g_current_file_bytes = ec ? 0 : static_cast<std::size_t>(sz);
}

void trim_log_file_from_top_locked(std::size_t incoming_bytes) {
  if (!g_log_file_path.has_value()) {
    return;
  }

  const std::filesystem::path path = *g_log_file_path;
  g_log_stream.flush();
  g_log_stream.close();

  std::string retained;
  if (g_max_file_bytes > incoming_bytes) {
    const std::size_t target_keep =
        std::min((g_max_file_bytes * 3) / 4, g_max_file_bytes - incoming_bytes);
    if (target_keep > 0) {
      std::ifstream in(path, std::ios::binary | std::ios::ate);
      if (in.is_open()) {
        const auto pos = in.tellg();
        if (pos > 0) {
          const auto total = static_cast<std::size_t>(pos);
          std::string buf(total, '\0');
          in.seekg(0, std::ios::beg);
          if (in.read(buf.data(), static_cast<std::streamsize>(total))) {
            std::size_t cut = (total > target_keep) ? (total - target_keep) : 0;
            if (cut > 0) {
              const auto nl = buf.find('\n', cut);
              cut = (nl == std::string::npos) ? total : (nl + 1);
            }
            retained.assign(buf, cut, total - cut);
          }
        }
      }
    }
  }

  g_log_stream.open(path, std::ios::binary | std::ios::trunc);
  if (!g_log_stream.is_open()) {
    g_log_file_path.reset();
    g_current_file_bytes = 0;
    write_console(LogLevel::Warn,
                  format_line(LogLevel::Warn,
                              "Failed to reopen log file '" + path.string() +
                                  "' after trimming; falling back to console-only logging."));
    return;
  }

  if (!retained.empty()) {
    g_log_stream.write(retained.data(), static_cast<std::streamsize>(retained.size()));
    g_log_stream.flush();
    g_current_file_bytes = retained.size();
  } else {
    g_current_file_bytes = 0;
  }
}

void write_file_locked(const std::string& line) {
  if (!g_log_file_path.has_value() || !g_log_stream.is_open()) {
    return;
  }
  if (g_max_file_bytes > 0 && g_current_file_bytes + line.size() > g_max_file_bytes) {
    trim_log_file_from_top_locked(line.size());
    if (!g_log_stream.is_open()) {
      return;
    }
  }
  g_log_stream.write(line.data(), static_cast<std::streamsize>(line.size()));
  g_log_stream.flush();
  g_current_file_bytes += line.size();
}

}  // namespace

std::optional<LogLevel> parse_log_level(std::string_view value) {
  const std::string lower = to_lower_ascii(value);
  if (lower == "debug") {
    return LogLevel::Debug;
  }
  if (lower == "info") {
    return LogLevel::Info;
  }
  if (lower == "warn" || lower == "warning") {
    return LogLevel::Warn;
  }
  if (lower == "error" || lower == "err") {
    return LogLevel::Error;
  }
  if (lower == "none" || lower == "off") {
    return LogLevel::None;
  }
  return std::nullopt;
}

const char* log_level_to_string(LogLevel level) noexcept {
  switch (level) {
    case LogLevel::Debug:
      return "DEBUG";
    case LogLevel::Info:
      return "INFO";
    case LogLevel::Warn:
      return "WARN";
    case LogLevel::Error:
      return "ERROR";
    case LogLevel::None:
      return "NONE";
  }
  return "INFO";
}

void Logger::init(LogLevel level,
                  const std::optional<std::filesystem::path>& log_file,
                  std::size_t max_file_bytes) {
  std::lock_guard<std::mutex> lock(g_log_mtx);
  g_min_level.store(level, std::memory_order_relaxed);
  g_max_file_bytes = max_file_bytes;
  if (log_file.has_value() && !log_file->empty()) {
    open_stream_locked(*log_file);
  } else {
    close_stream_locked();
    g_log_file_path.reset();
  }
}

void Logger::shutdown() {
  std::lock_guard<std::mutex> lock(g_log_mtx);
  close_stream_locked();
  g_log_file_path.reset();
}

void Logger::set_level(LogLevel level) noexcept {
  g_min_level.store(level, std::memory_order_relaxed);
}

LogLevel Logger::level() noexcept {
  return g_min_level.load(std::memory_order_relaxed);
}

bool Logger::is_enabled(LogLevel level) noexcept {
  if (level == LogLevel::None) {
    return false;
  }
  const LogLevel current = g_min_level.load(std::memory_order_relaxed);
  return current != LogLevel::None && static_cast<int>(level) >= static_cast<int>(current);
}

void Logger::log(LogLevel level, std::string_view message) {
  if (!is_enabled(level)) {
    return;
  }
  const std::string line = format_line(level, message);
  std::lock_guard<std::mutex> lock(g_log_mtx);
  write_console(level, line);
  write_file_locked(line);
}

void Logger::debug(std::string_view message) {
  log(LogLevel::Debug, message);
}

void Logger::info(std::string_view message) {
  log(LogLevel::Info, message);
}

void Logger::warn(std::string_view message) {
  log(LogLevel::Warn, message);
}

void Logger::error(std::string_view message) {
  log(LogLevel::Error, message);
}

}  // namespace syncbot
