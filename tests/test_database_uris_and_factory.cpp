#include <cassert>
#include <iostream>
#include <stdexcept>
#include <string>

#include "config/AppConfig.hpp"
#include "storage/DatabaseFactory.hpp"
#include "storage/MongoSyncDatabase.hpp"
#include "storage/MySqlSyncDatabase.hpp"
#include "storage/PostgresSyncDatabase.hpp"

namespace {

template <typename Fn>
void expect_throws(Fn&& fn, const char* label) {
  bool threw = false;
  try {
    fn();
  } catch (const std::exception&) {
    threw = true;
  }
  if (!threw) {
    std::cerr << "Expected exception for: " << label << "\n";
    assert(false);
  }
}

void test_mysql_uri_parsing() {
  {
    const auto cfg = syncbot::parse_mysql_uri(
        "mysql://sync%40bot:p%40ss%3A123@db.internal:3307/syncdb?ssl-mode=verify_identity&ssl-ca=/"
        "data/ca.pem&connect-timeout=15");
    assert(cfg.user == "sync@bot");
    assert(cfg.password == "p@ss:123");
    assert(cfg.host == "db.internal");
    assert(cfg.port == 3307);
    assert(cfg.database == "syncdb");
    assert(cfg.ssl_mode == "verify_identity");
    assert(cfg.ssl_ca == "/data/ca.pem");
    assert(cfg.connect_timeout_sec == 15);
  }

  {
    const auto cfg = syncbot::parse_mysql_uri("mariadb://[::1]/github_sync");
    assert(cfg.host == "::1");
    assert(cfg.port == 3306);
    assert(cfg.database == "github_sync");
    assert(cfg.user.empty());
    assert(cfg.password.empty());
  }

  expect_throws([]() { syncbot::parse_mysql_uri("postgres://user:pass@localhost:5432/db"); },
                "mysql wrong scheme");
  expect_throws([]() { syncbot::parse_mysql_uri("mysql://localhost:3306/"); }, "mysql empty db");
  expect_throws([]() { syncbot::parse_mysql_uri("mysql://localhost:99999/syncdb"); },
                "mysql port out of range");
}

void test_postgres_uri_parsing() {
  {
    const auto cfg = syncbot::parse_postgres_uri("postgres://user:secret@db.local/syncbot");
    assert(cfg.host == "db.local");
    assert(cfg.port == 5432);
    assert(cfg.user == "user");
    assert(cfg.password == "secret");
    assert(cfg.database == "syncbot");
    assert(cfg.connect_timeout_sec == 10);
    assert(cfg.normalized_uri == "postgres://user:secret@db.local/syncbot?connect_timeout=10");
  }

  {
    const auto cfg = syncbot::parse_postgres_uri(
        "postgresql://admin:p%40ss@[2001:db8::1]:5433/"
        "prod_db?sslmode=verify-full&connect_timeout=7");
    assert(cfg.host == "2001:db8::1");
    assert(cfg.port == 5433);
    assert(cfg.user == "admin");
    assert(cfg.password == "p@ss");
    assert(cfg.database == "prod_db");
    assert(cfg.ssl_mode == "verify-full");
    assert(cfg.connect_timeout_sec == 7);
    assert(cfg.normalized_uri ==
           "postgresql://admin:p%40ss@[2001:db8::1]:5433/"
           "prod_db?sslmode=verify-full&connect_timeout=7");
  }

  {
    const auto cfg =
        syncbot::parse_postgres_uri("POSTGRESQL://host.internal:5432/appdb?sslmode=require");
    assert(cfg.host == "host.internal");
    assert(cfg.database == "appdb");
    assert(cfg.ssl_mode == "require");
    assert(cfg.normalized_uri ==
           "postgresql://host.internal:5432/appdb?sslmode=require&connect_timeout=10");
  }

  expect_throws([]() { syncbot::parse_postgres_uri(""); }, "empty postgres URI");
  expect_throws([]() { syncbot::parse_postgres_uri("mysql://host/db"); }, "wrong postgres scheme");
  expect_throws([]() { syncbot::parse_postgres_uri("postgres://host:5432"); },
                "missing postgres db");
  expect_throws([]() { syncbot::parse_postgres_uri("postgres://host:5432/"); },
                "empty postgres db");
  expect_throws([]() { syncbot::parse_postgres_uri("postgres:///db"); }, "missing postgres host");
  expect_throws([]() { syncbot::parse_postgres_uri("postgres://host:70000/db"); },
                "postgres port out of range");
  expect_throws([]() { syncbot::parse_postgres_uri("postgres://[::1/db"); }, "malformed IPv6 host");
}

void test_mongo_uri_parsing() {
  {
    const auto cfg = syncbot::parse_mongo_uri(
        "mongodb://syncbot:pass%231@mongo.local:27017/ghsync?authSource=admin");
    assert(cfg.database == "ghsync");
    assert(cfg.uri == "mongodb://syncbot:pass%231@mongo.local:27017/ghsync?authSource=admin");
  }

  {
    const auto cfg =
        syncbot::parse_mongo_uri("mongodb+srv://app:pass@cluster0.example.net/prod_sync");
    assert(cfg.database == "prod_sync");
  }

  {
    const auto cfg = syncbot::parse_mongo_uri("mongodb://127.0.0.1:27017");
    assert(cfg.database == "syncbot");
  }

  expect_throws([]() { syncbot::parse_mongo_uri(""); }, "empty mongo URI");
  expect_throws([]() { syncbot::parse_mongo_uri("postgres://host/db"); }, "wrong mongo scheme");
  expect_throws([]() { syncbot::parse_mongo_uri("mongodb://"); }, "empty mongo host");
}

void test_factory_dispatch() {
  syncbot::AppConfig sqlite_cfg;
  sqlite_cfg.db_driver = "auto";
  sqlite_cfg.db_uri = ":memory:";
  auto db = syncbot::DatabaseFactory::create(sqlite_cfg);
  assert(db != nullptr);
  assert(db->pending_job_count() == 0);
  db->shutdown();

  syncbot::AppConfig bad_pg;
  bad_pg.db_driver = "auto";
  bad_pg.db_uri = "postgresql://host_missing_db";
  expect_throws([&]() { syncbot::DatabaseFactory::create(bad_pg); },
                "factory malformed postgres URI");

  syncbot::AppConfig bad_mongo;
  bad_mongo.db_driver = "mongodb";
  bad_mongo.db_uri = "postgresql://wrong/scheme";
  expect_throws([&]() { syncbot::DatabaseFactory::create(bad_mongo); },
                "factory mismatched mongo URI");

  syncbot::AppConfig unknown_driver;
  unknown_driver.db_driver = "cockroachdb";
  unknown_driver.db_uri = "postgres://host/db";
  expect_throws([&]() { syncbot::DatabaseFactory::create(unknown_driver); },
                "factory unsupported driver");
}

}  // namespace

int main() {
  test_mysql_uri_parsing();
  test_postgres_uri_parsing();
  test_mongo_uri_parsing();
  test_factory_dispatch();
  std::cout << "test_database_uris_and_factory: ALL PASSED\n";
  return 0;
}
