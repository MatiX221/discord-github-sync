#include "storage/DatabaseFactory.hpp"

#include <algorithm>
#include <cctype>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include "config/AppConfig.hpp"
#include "logging/Logger.hpp"
#include "storage/ISyncDatabase.hpp"
#include "storage/MongoSyncDatabase.hpp"
#include "storage/MySqlSyncDatabase.hpp"
#include "storage/PostgresSyncDatabase.hpp"
#include "storage/SqliteSyncDatabase.hpp"

namespace syncbot {

namespace {

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

bool starts_with_icase(std::string_view sv, std::string_view prefix) {
  if (sv.size() < prefix.size()) {
    return false;
  }
  return to_lower_ascii(sv.substr(0, prefix.size())) == to_lower_ascii(prefix);
}

std::string infer_driver_from_uri(std::string_view uri) {
  if (starts_with_icase(uri, "postgres://") || starts_with_icase(uri, "postgresql://")) {
    return "postgres";
  }
  if (starts_with_icase(uri, "mysql://") || starts_with_icase(uri, "mariadb://")) {
    return "mysql";
  }
  if (starts_with_icase(uri, "mongodb://") || starts_with_icase(uri, "mongodb+srv://")) {
    return "mongodb";
  }
  return "sqlite";
}

std::string strip_sqlite_scheme(std::string_view uri) {
  if (starts_with_icase(uri, "sqlite://")) {
    return std::string(uri.substr(9));
  }
  return std::string(uri);
}

}  // namespace

std::unique_ptr<ISyncDatabase> DatabaseFactory::create(const AppConfig& config) {
  std::string driver = to_lower_ascii(config.db_driver);
  if (driver.empty() || driver == "auto") {
    driver = infer_driver_from_uri(config.db_uri);
  }
  Logger::info("[db] Initializing storage backend (driver=" + driver + ")");

  std::unique_ptr<ISyncDatabase> db;
  if (driver == "sqlite" || driver == "sqlite3") {
    db = std::make_unique<SqliteSyncDatabase>(strip_sqlite_scheme(config.db_uri));
  } else if (driver == "postgres" || driver == "postgresql") {
    db = std::make_unique<PostgresSyncDatabase>(config.db_uri);
  } else if (driver == "mysql" || driver == "mariadb") {
    db = std::make_unique<MySqlSyncDatabase>(config.db_uri);
  } else if (driver == "mongodb" || driver == "mongo") {
    db = std::make_unique<MongoSyncDatabase>(config.db_uri);
  } else {
    throw std::runtime_error("Unsupported database driver: '" + config.db_driver + "'");
  }

  db->initialize();
  Logger::info("[db] Storage backend ready (driver=" + driver + ")");
  return db;
}

}  // namespace syncbot
