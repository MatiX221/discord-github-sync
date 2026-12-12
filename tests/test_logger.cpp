#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "logging/Logger.hpp"

namespace fs = std::filesystem;

namespace {

std::string read_all(const fs::path& p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

void test_level_parsing() {
  assert(syncbot::parse_log_level("debug") == syncbot::LogLevel::Debug);
  assert(syncbot::parse_log_level("INFO") == syncbot::LogLevel::Info);
  assert(syncbot::parse_log_level("Warn") == syncbot::LogLevel::Warn);
  assert(syncbot::parse_log_level("warning") == syncbot::LogLevel::Warn);
  assert(syncbot::parse_log_level("error") == syncbot::LogLevel::Error);
  assert(syncbot::parse_log_level("ERR") == syncbot::LogLevel::Error);
  assert(syncbot::parse_log_level("none") == syncbot::LogLevel::None);
  assert(syncbot::parse_log_level("OFF") == syncbot::LogLevel::None);
  assert(!syncbot::parse_log_level("trace").has_value());
  assert(!syncbot::parse_log_level("").has_value());
}

void test_level_filtering_and_file_append() {
  const fs::path dir = fs::temp_directory_path() / "syncbot_logger_unit_test";
  fs::remove_all(dir);
  fs::create_directories(dir);
  const fs::path log_path = dir / "app.log";

  syncbot::Logger::init(syncbot::LogLevel::Warn, log_path, 1024 * 1024);
  syncbot::Logger::debug("msg-debug-ignored");
  syncbot::Logger::info("msg-info-ignored");
  syncbot::Logger::warn("msg-warn-kept");
  syncbot::Logger::error("msg-error-kept");

  syncbot::Logger::set_level(syncbot::LogLevel::None);
  syncbot::Logger::error("msg-none-ignored");

  syncbot::Logger::set_level(syncbot::LogLevel::Debug);
  syncbot::Logger::debug("msg-debug-kept");
  syncbot::Logger::shutdown();

  const std::string contents = read_all(log_path);
  assert(contents.find("msg-debug-ignored") == std::string::npos);
  assert(contents.find("msg-info-ignored") == std::string::npos);
  assert(contents.find("msg-none-ignored") == std::string::npos);
  assert(contents.find("[WARN] msg-warn-kept") != std::string::npos);
  assert(contents.find("[ERROR] msg-error-kept") != std::string::npos);
  assert(contents.find("[DEBUG] msg-debug-kept") != std::string::npos);

  fs::remove_all(dir);
}

void test_single_file_top_trimming() {
  const fs::path dir = fs::temp_directory_path() / "syncbot_logger_trim_test";
  fs::remove_all(dir);
  fs::create_directories(dir);
  const fs::path log_path = dir / "sync.log";

  constexpr std::size_t kMaxBytes = 250;
  syncbot::Logger::init(syncbot::LogLevel::Info, log_path, kMaxBytes);
  for (int i = 0; i < 15; ++i) {
    syncbot::Logger::info("entry-" + std::to_string(i) + "-payload-abcdefghij");
  }
  syncbot::Logger::shutdown();

  // Only a single file must exist in the log directory.
  int file_count = 0;
  for (const auto& entry : fs::directory_iterator(dir)) {
    ++file_count;
    assert(entry.path().filename() == "sync.log");
  }
  assert(file_count == 1);

  assert(fs::file_size(log_path) <= kMaxBytes);
  const std::string contents = read_all(log_path);
  assert(!contents.empty());
  assert(contents.front() == '[');
  assert(contents.find("entry-0-") == std::string::npos);
  assert(contents.find("entry-14-") != std::string::npos);

  fs::remove_all(dir);
}

void test_unwritable_file_fallback_and_threads() {
  const fs::path dir = fs::temp_directory_path() / "syncbot_logger_fallback_test";
  fs::remove_all(dir);
  fs::create_directories(dir);
  const fs::path blocker = dir / "regular_file";
  {
    std::ofstream out(blocker);
    out << "not a directory";
  }

  // Parent is a regular file, so create_directories/open must fail gracefully to console-only.
  syncbot::Logger::init(syncbot::LogLevel::Info, blocker / "sync.log", 1024);
  syncbot::Logger::info("console fallback works");

  const fs::path threaded_log = dir / "threaded.log";
  syncbot::Logger::init(syncbot::LogLevel::Info, threaded_log, 1024 * 1024);
  std::vector<std::thread> workers;
  for (int t = 0; t < 4; ++t) {
    workers.emplace_back([t]() {
      for (int i = 0; i < 20; ++i) {
        syncbot::Logger::info("t" + std::to_string(t) + "-m" + std::to_string(i));
      }
    });
  }
  for (auto& w : workers) {
    w.join();
  }
  syncbot::Logger::shutdown();

  const std::string contents = read_all(threaded_log);
  int line_count = 0;
  std::istringstream iss(contents);
  std::string line;
  while (std::getline(iss, line)) {
    assert(line.rfind("[", 0) == 0);
    ++line_count;
  }
  assert(line_count == 80);

  fs::remove_all(dir);
}

}  // namespace

int main() {
  test_level_parsing();
  test_level_filtering_and_file_append();
  test_single_file_top_trimming();
  test_unwritable_file_fallback_and_threads();
  std::cout << "test_logger: ALL PASSED\n";
  return 0;
}
