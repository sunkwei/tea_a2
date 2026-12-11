// Copyright (c) 2026 sunkwei
// SPDX-License-Identifier: GPL-3.0-or-later
// mqtt_accounts.h -- the MQTT accounts in the broker's account book.
//
// The book is one sqlite file (a2_broker.db) that holds the TURN accounts,
// the MQTT accounts and the usage tables. The MQTT accounts answer one
// question: "who may log in". A password is never kept in the clear:
//
//   hash_pass   32 hex characters, the md5 of the password
//   pass        the password in the clear; empty once the hash is there
//
// A book written by an older broker has only `pass`. The broker hashes
// what it finds when it starts (migrate_plaintext), and an account that
// logs in with a clear password is hashed the first time it is used.
//
// The book version lives in PRAGMA user_version. A book that no current
// broker has prepared yet (version 0) may still be served by an older
// broker, and an older broker reads an empty `pass` as "the password is
// empty" - which would let anybody in. The tools here refuse to touch
// such a book.
#pragma once

#include <cstddef>
#include <ctime>
#include <string>
#include <vector>

#include <mbedtls/md5.h>
#include <sqlite3.h>

namespace tea_tunnel {
namespace mqtt_accounts {

/// The book version this build writes.
const int kBookVersion = 1;

/// The md5 of `data`, as 32 lowercase hex characters.
///
/// The digest is over the bytes as they are: no salt, no newline, no
/// trimming. A password typed into `a2_broker ch_pass` and the same
/// password sent by a client are the same bytes, so they hash the same.
inline std::string md5_hex(const std::string& data) {
  unsigned char digest[16];
  std::string out;
  if (mbedtls_md5(reinterpret_cast<const unsigned char*>(data.data()), data.size(), digest) != 0) {
    return out;
  }
  static const char kHex[] = "0123456789abcdef";
  out.reserve(32);
  for (size_t i = 0; i < sizeof(digest); ++i) {
    out.push_back(kHex[(digest[i] >> 4) & 0x0f]);
    out.push_back(kHex[digest[i] & 0x0f]);
  }
  return out;
}

/// Is this a hash we wrote? 32 hex characters, in either case.
inline bool is_hash(const std::string& text) {
  if (text.size() != 32) return false;
  for (size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    const bool hex = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    if (!hex) return false;
  }
  return true;
}

/// The hash in lower case: a book may hold an upper case hash from a
/// hand-written entry.
inline std::string to_lower(const std::string& text) {
  std::string out = text;
  for (size_t i = 0; i < out.size(); ++i) {
    if (out[i] >= 'A' && out[i] <= 'F') out[i] = static_cast<char>(out[i] - 'A' + 'a');
  }
  return out;
}

/// Now, as UTC (the broker writes timestamps in UTC everywhere).
inline std::string iso_now() {
  const std::time_t now = std::time(nullptr);
  std::tm parts;
#ifdef _WIN32
  gmtime_s(&parts, &now);
#else
  gmtime_r(&now, &parts);
#endif
  char text[32] = {0};
  std::strftime(text, sizeof(text), "%Y-%m-%dT%H:%M:%SZ", &parts);
  return text;
}

/// The accounts table, as a fresh book has it.
inline const char* accounts_ddl() {
  return "CREATE TABLE IF NOT EXISTS mqtt_accounts ("
         " id INTEGER PRIMARY KEY,"
         " user TEXT NOT NULL UNIQUE,"
         " pass TEXT NOT NULL,"
         " hash_pass TEXT,"
         " role TEXT NOT NULL,"
         " device_name TEXT,"
         " enabled INTEGER NOT NULL DEFAULT 1,"
         " note TEXT,"
         " created_at TEXT);"
         "CREATE INDEX IF NOT EXISTS idx_mqtt_accounts_user ON mqtt_accounts(user);";
}

/// Is there a table with this name?
inline bool table_exists(sqlite3* db, const char* name) {
  sqlite3_stmt* statement = nullptr;
  bool found = false;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name = ?", -1,
                         &statement, nullptr) == SQLITE_OK) {
    sqlite3_bind_text(statement, 1, name, -1, SQLITE_TRANSIENT);
    found = (sqlite3_step(statement) == SQLITE_ROW);
    sqlite3_finalize(statement);
  }
  return found;
}

/// Does the table have the hash column? A book that could not be written
/// (read-only) does not.
inline bool has_hash_column(sqlite3* db) {
  sqlite3_stmt* statement = nullptr;
  bool found = false;
  if (sqlite3_prepare_v2(db, "PRAGMA table_info(mqtt_accounts)", -1, &statement, nullptr) ==
      SQLITE_OK) {
    while (sqlite3_step(statement) == SQLITE_ROW) {
      const char* name = reinterpret_cast<const char*>(sqlite3_column_text(statement, 1));
      if (name && std::string(name) == "hash_pass") {
        found = true;
        break;
      }
    }
    sqlite3_finalize(statement);
  }
  return found;
}

/// Create the accounts table if it is missing.
inline bool ensure_accounts_table(sqlite3* db, std::string* error) {
  char* message = nullptr;
  if (sqlite3_exec(db, accounts_ddl(), nullptr, nullptr, &message) != SQLITE_OK) {
    if (error) *error = message ? message : "unknown";
    if (message) sqlite3_free(message);
    return false;
  }
  return true;
}

/// Add the hash column to a table that does not have it yet.
inline bool ensure_hash_column(sqlite3* db, std::string* error) {
  if (has_hash_column(db)) return true;
  char* why = nullptr;
  if (sqlite3_exec(db, "ALTER TABLE mqtt_accounts ADD COLUMN hash_pass TEXT", nullptr, nullptr,
                   &why) != SQLITE_OK) {
    if (error) *error = why ? why : "unknown";
    if (why) sqlite3_free(why);
    return false;
  }
  return true;
}

/// Record the book version: this build prepared it.
inline bool set_book_version(sqlite3* db, std::string* error) {
  char* message = nullptr;
  const std::string sql = "PRAGMA user_version = " + std::to_string(kBookVersion) + ";";
  if (sqlite3_exec(db, sql.c_str(), nullptr, nullptr, &message) != SQLITE_OK) {
    if (error) *error = message ? message : "unknown";
    if (message) sqlite3_free(message);
    return false;
  }
  return true;
}

/// The version the book was prepared with (0: nobody prepared it yet).
inline int book_version(sqlite3* db) {
  sqlite3_stmt* statement = nullptr;
  int version = 0;
  if (sqlite3_prepare_v2(db, "PRAGMA user_version", -1, &statement, nullptr) == SQLITE_OK) {
    if (sqlite3_step(statement) == SQLITE_ROW) version = sqlite3_column_int(statement, 0);
    sqlite3_finalize(statement);
  }
  return version;
}

/// What the migration did.
struct Migration {
  int hashed = 0;          // rows that had a clear password and got a hash
  int conflicts = 0;       // rows that had both; the hash won
  int invalid = 0;         // rows whose stored hash was not a hash
  int without_password = 0;  // rows with neither: they cannot log in
  std::vector<std::string> notes;  // one line per account worth naming
};

/// Hash every clear password in the book.
///
/// A row that has a hash keeps it (the hash wins over a clear password
/// that is still lying around). A row whose hash is not a hash is treated
/// as having no hash: it is replaced by the hash of the clear password it
/// still has, or left alone when there is none. Every write is
/// conditional on the row still being what we read, so a password that
/// changes while we work is not overwritten.
///
/// Nothing is written when there is nothing to write: a book that is
/// already hashed is only read, so it can be read on a book that cannot
/// be written.
inline bool migrate_plaintext(sqlite3* db, Migration* report, std::string* error) {
  report->hashed = 0;
  report->conflicts = 0;
  report->invalid = 0;
  report->without_password = 0;
  report->notes.clear();

  struct Row {
    std::string user;
    std::string pass;
    std::string hash;
  };
  std::vector<Row> rows;
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT user, pass, COALESCE(hash_pass, '') FROM mqtt_accounts", -1,
                         &statement, nullptr) != SQLITE_OK) {
    if (error) *error = "cannot read the accounts";
    return false;
  }
  while (sqlite3_step(statement) == SQLITE_ROW) {
    const char* user = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
    const char* pass = reinterpret_cast<const char*>(sqlite3_column_text(statement, 1));
    const char* hash = reinterpret_cast<const char*>(sqlite3_column_text(statement, 2));
    Row row;
    row.user = user ? user : "";
    row.pass = pass ? pass : "";
    row.hash = hash ? hash : "";
    rows.push_back(row);
  }
  sqlite3_finalize(statement);

  // What has to be done, worked out before anything is written.
  enum Action { kSetHash, kDropPass, kRepairHash };
  struct Plan {
    Action action;
    std::string user;
    std::string pass;
    std::string hash;
  };
  std::vector<Plan> plan;
  for (size_t i = 0; i < rows.size(); ++i) {
    const Row& row = rows[i];
    if (is_hash(row.hash)) {
      if (row.pass.empty()) continue;  // already migrated
      // Both a hash and a clear password: the hash is the truth.
      Plan item;
      item.action = kDropPass;
      item.user = row.user;
      item.pass = row.pass;
      plan.push_back(item);
      report->conflicts += 1;
      report->notes.push_back("account \"" + row.user +
                              "\": it has both a hash and a clear password - the hash wins, the "
                              "clear password is dropped (use \"a2_broker ch_pass\" to set a "
                              "new one)");
      continue;
    }

    if (!row.hash.empty()) {
      report->invalid += 1;
      if (row.pass.empty()) {
        report->notes.push_back("account \"" + row.user +
                                "\": its stored hash is not a hash and it has no password - it "
                                "cannot log in");
        continue;
      }
      // Not a hash: replace it with the hash of the password we have.
      Plan item;
      item.action = kRepairHash;
      item.user = row.user;
      item.pass = row.pass;
      item.hash = row.hash;
      plan.push_back(item);
      report->hashed += 1;
      report->notes.push_back("account \"" + row.user +
                              "\": its stored hash was not a hash - it was replaced by the hash "
                              "of the password it had");
      continue;
    }

    if (row.pass.empty()) {
      report->without_password += 1;
      continue;
    }

    Plan item;
    item.action = kSetHash;
    item.user = row.user;
    item.pass = row.pass;
    plan.push_back(item);
    report->hashed += 1;
  }

  // Nothing to do: the book is already as it should be. No write, no
  // transaction - a book that cannot be written is read just fine.
  if (plan.empty()) return true;

  if (sqlite3_exec(db, "BEGIN IMMEDIATE", nullptr, nullptr, nullptr) != SQLITE_OK) {
    // A book that cannot be written says so here - the reason is worth
    // having, it is the difference between a locked book and a read-only one.
    if (error) *error = sqlite3_errmsg(db);
    return false;
  }

  sqlite3_stmt* set_hash = nullptr;
  sqlite3_stmt* drop_pass = nullptr;
  sqlite3_stmt* repair_hash = nullptr;
  bool ok = true;
  std::string problem;

  for (size_t i = 0; i < plan.size() && ok; ++i) {
    const Plan& item = plan[i];
    if (item.action == kDropPass) {
      if (!drop_pass) {
        if (sqlite3_prepare_v2(db, "UPDATE mqtt_accounts SET pass = '' WHERE user = ? AND pass = ?",
                               -1, &drop_pass, nullptr) != SQLITE_OK) {
          ok = false;
          problem = "cannot prepare the update";
          break;
        }
      }
      sqlite3_reset(drop_pass);
      sqlite3_bind_text(drop_pass, 1, item.user.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(drop_pass, 2, item.pass.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(drop_pass) != SQLITE_DONE) {
        ok = false;
        problem = "cannot clear the password";
        break;
      }
      continue;
    }
    if (item.action == kRepairHash) {
      if (!repair_hash) {
        if (sqlite3_prepare_v2(
                db,
                "UPDATE mqtt_accounts SET hash_pass = ?, pass = '' WHERE user = ? AND hash_pass = ? "
                "AND pass = ?",
                -1, &repair_hash, nullptr) != SQLITE_OK) {
          ok = false;
          problem = "cannot prepare the update";
          break;
        }
      }
      const std::string digest = md5_hex(item.pass);
      sqlite3_reset(repair_hash);
      sqlite3_bind_text(repair_hash, 1, digest.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(repair_hash, 2, item.user.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(repair_hash, 3, item.hash.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_text(repair_hash, 4, item.pass.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(repair_hash) != SQLITE_DONE) {
        ok = false;
        problem = "cannot replace the hash";
        break;
      }
      continue;
    }
    if (!set_hash) {
      if (sqlite3_prepare_v2(
              db,
              "UPDATE mqtt_accounts SET hash_pass = ?, pass = '' WHERE user = ? AND (hash_pass IS "
              "NULL OR hash_pass = '') AND pass = ?",
              -1, &set_hash, nullptr) != SQLITE_OK) {
        ok = false;
        problem = "cannot prepare the update";
        break;
      }
    }
    const std::string digest = md5_hex(item.pass);
    sqlite3_reset(set_hash);
    sqlite3_bind_text(set_hash, 1, digest.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(set_hash, 2, item.user.c_str(), -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(set_hash, 3, item.pass.c_str(), -1, SQLITE_TRANSIENT);
    if (sqlite3_step(set_hash) != SQLITE_DONE) {
      ok = false;
      problem = "cannot write the hash";
      break;
    }
  }

  if (set_hash) sqlite3_finalize(set_hash);
  if (drop_pass) sqlite3_finalize(drop_pass);
  if (repair_hash) sqlite3_finalize(repair_hash);

  if (!ok) {
    sqlite3_exec(db, "ROLLBACK", nullptr, nullptr, nullptr);
    if (error) *error = problem;
    return false;
  }
  if (sqlite3_exec(db, "COMMIT", nullptr, nullptr, nullptr) != SQLITE_OK) {
    if (error) *error = "cannot commit";
    return false;
  }
  return true;
}

/// Does the account exist?
inline bool account_exists(sqlite3* db, const std::string& user) {
  sqlite3_stmt* statement = nullptr;
  bool found = false;
  if (sqlite3_prepare_v2(db, "SELECT 1 FROM mqtt_accounts WHERE user = ?", -1, &statement,
                         nullptr) == SQLITE_OK) {
    sqlite3_bind_text(statement, 1, user.c_str(), -1, SQLITE_TRANSIENT);
    found = (sqlite3_step(statement) == SQLITE_ROW);
    sqlite3_finalize(statement);
  }
  return found;
}

/// Replace a clear password by its hash, now that it has been used.
///
/// The write only happens when the row still holds the password that was
/// matched, so a password that changed in the meantime is not overwritten.
inline bool backfill_password(sqlite3* db, const std::string& user, const std::string& password,
                               std::string* error) {
  sqlite3_stmt* statement = nullptr;
  const char* sql =
      "UPDATE mqtt_accounts SET hash_pass = ?, pass = '' WHERE user = ? AND pass = ?";
  if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK) {
    if (error) *error = "cannot prepare the update";
    return false;
  }
  const std::string digest = md5_hex(password);
  sqlite3_bind_text(statement, 1, digest.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(statement, 2, user.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(statement, 3, password.c_str(), -1, SQLITE_TRANSIENT);
  const int rc = sqlite3_step(statement);
  sqlite3_finalize(statement);
  if (rc != SQLITE_DONE) {
    if (error) *error = sqlite3_errmsg(db);
    return false;
  }
  return true;
}

/// Make sure the book records this build's version.
///
/// The version is only written when it is not there yet: a book that
/// cannot be written is then left alone instead of failing a write it
/// does not need.
inline bool ensure_book_version(sqlite3* db, std::string* error) {
  if (book_version(db) >= kBookVersion) return true;
  return set_book_version(db, error);
}

/// Set the password of an account: the hash goes in, the clear password
/// goes out. The account has to exist.
inline bool set_password(sqlite3* db, const std::string& user, const std::string& password,
                         std::string* error) {
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(db, "UPDATE mqtt_accounts SET hash_pass = ?, pass = '' WHERE user = ?", -1,
                         &statement, nullptr) != SQLITE_OK) {
    if (error) *error = "cannot prepare the update";
    return false;
  }
  const std::string digest = md5_hex(password);
  sqlite3_bind_text(statement, 1, digest.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(statement, 2, user.c_str(), -1, SQLITE_TRANSIENT);
  const int rc = sqlite3_step(statement);
  sqlite3_finalize(statement);
  if (rc != SQLITE_DONE) {
    if (error) *error = sqlite3_errmsg(db);
    return false;
  }
  return true;
}

/// Create an account. The password is stored as its hash only.
inline bool add_account(sqlite3* db, const std::string& user, const std::string& password,
                        const std::string& role, std::string* error) {
  sqlite3_stmt* statement = nullptr;
  const char* sql =
      "INSERT INTO mqtt_accounts(user, pass, hash_pass, role, enabled, created_at) "
      "VALUES(?, '', ?, ?, 1, ?)";
  if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) != SQLITE_OK) {
    if (error) *error = "cannot prepare the insert";
    return false;
  }
  const std::string digest = md5_hex(password);
  const std::string now = iso_now();
  sqlite3_bind_text(statement, 1, user.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(statement, 2, digest.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(statement, 3, role.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(statement, 4, now.c_str(), -1, SQLITE_TRANSIENT);
  const int rc = sqlite3_step(statement);
  sqlite3_finalize(statement);
  if (rc != SQLITE_DONE) {
    if (error) *error = sqlite3_errmsg(db);
    return false;
  }
  return true;
}

/// The zone a device belongs to when it names no operator account (or names
/// one that does not exist): the operator account every deployment has.
/// The broker and the account tools read it from here, so the tools can say
/// what a zone loses when its operator account goes away.
const char* const kDefaultZone = "zonekey";

/// One account, as the listing shows it. The password itself is never part
/// of it: only where it is kept.
struct AccountRow {
  std::string user;
  std::string role;
  bool enabled = false;
  std::string password;    // "md5", "clear" or "none"
  std::string created_at;
};

/// Does the table have a column with this name?
inline bool column_exists(sqlite3* db, const char* table, const char* column) {
  sqlite3_stmt* statement = nullptr;
  const std::string sql = std::string("PRAGMA table_info(") + table + ")";
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK) return false;
  bool found = false;
  while (sqlite3_step(statement) == SQLITE_ROW) {
    const char* name = reinterpret_cast<const char*>(sqlite3_column_text(statement, 1));
    if (name && std::string(name) == column) {
      found = true;
      break;
    }
  }
  sqlite3_finalize(statement);
  return found;
}

/// The accounts in the book, ordered by role and user. An empty `role` lists
/// every account. The password is never returned, only how it is kept.
inline bool list_accounts(sqlite3* db, const std::string& role, std::vector<AccountRow>* out,
                          std::string* error) {
  out->clear();
  const std::string sql =
      std::string("SELECT user, role, enabled, COALESCE(created_at, ''), ") +
      (has_hash_column(db) ? "COALESCE(hash_pass, ''), " : "'', ") + "pass FROM mqtt_accounts" +
      (role.empty() ? "" : " WHERE role = ?") + " ORDER BY role, user";
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) != SQLITE_OK) {
    if (error) *error = sqlite3_errmsg(db);
    return false;
  }
  if (!role.empty()) sqlite3_bind_text(statement, 1, role.c_str(), -1, SQLITE_TRANSIENT);
  int rc = sqlite3_step(statement);
  while (rc == SQLITE_ROW) {
    AccountRow row;
    const char* user = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
    const char* role_text = reinterpret_cast<const char*>(sqlite3_column_text(statement, 1));
    const char* created = reinterpret_cast<const char*>(sqlite3_column_text(statement, 3));
    const char* hash = reinterpret_cast<const char*>(sqlite3_column_text(statement, 4));
    const char* clear = reinterpret_cast<const char*>(sqlite3_column_text(statement, 5));
    row.user = user ? user : "";
    row.role = role_text ? role_text : "";
    row.enabled = sqlite3_column_int(statement, 2) != 0;
    row.created_at = created ? created : "";
    if (hash && is_hash(hash)) row.password = "md5";
    else if (clear && *clear) row.password = "clear";
    else row.password = "none";
    out->push_back(row);
    rc = sqlite3_step(statement);
  }
  sqlite3_finalize(statement);
  if (rc != SQLITE_DONE) {
    if (error) *error = sqlite3_errmsg(db);
    return false;
  }
  return true;
}

/// The role and the state of an account. False when there is no such
/// account.
inline bool account_info(sqlite3* db, const std::string& user, std::string* role, bool* enabled) {
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT role, enabled FROM mqtt_accounts WHERE user = ?", -1,
                         &statement, nullptr) != SQLITE_OK) {
    return false;
  }
  sqlite3_bind_text(statement, 1, user.c_str(), -1, SQLITE_TRANSIENT);
  bool found = false;
  if (sqlite3_step(statement) == SQLITE_ROW) {
    const char* text = reinterpret_cast<const char*>(sqlite3_column_text(statement, 0));
    if (role) *role = text ? text : "";
    if (enabled) *enabled = sqlite3_column_int(statement, 1) != 0;
    found = true;
  }
  sqlite3_finalize(statement);
  return found;
}

/// Remove an account. The device registrations that used it stay (they
/// carry the zone); they simply cannot log in any more.
inline bool remove_account(sqlite3* db, const std::string& user, std::string* error) {
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(db, "DELETE FROM mqtt_accounts WHERE user = ?", -1, &statement,
                         nullptr) != SQLITE_OK) {
    if (error) *error = "cannot prepare the delete";
    return false;
  }
  sqlite3_bind_text(statement, 1, user.c_str(), -1, SQLITE_TRANSIENT);
  const int rc = sqlite3_step(statement);
  sqlite3_finalize(statement);
  if (rc != SQLITE_DONE) {
    if (error) *error = sqlite3_errmsg(db);
    return false;
  }
  return true;
}

/// How many operator accounts other than this one are switched on.
inline int count_other_operators(sqlite3* db, const std::string& user) {
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT COUNT(*) FROM mqtt_accounts WHERE role = 'operator' "
                         "AND enabled <> 0 AND user <> ?",
                         -1, &statement, nullptr) != SQLITE_OK) {
    return 0;
  }
  sqlite3_bind_text(statement, 1, user.c_str(), -1, SQLITE_TRANSIENT);
  int count = 0;
  if (sqlite3_step(statement) == SQLITE_ROW) count = sqlite3_column_int(statement, 0);
  sqlite3_finalize(statement);
  return count;
}

/// How many device registrations used this account to log in. 0 when the
/// MQTT side never ran here (the table is not in the book).
inline int count_devices_of_account(sqlite3* db, const std::string& user) {
  if (!table_exists(db, "mqtt_devices") || !column_exists(db, "mqtt_devices", "account")) return 0;
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(db, "SELECT COUNT(*) FROM mqtt_devices WHERE account = ?", -1, &statement,
                         nullptr) != SQLITE_OK) {
    return 0;
  }
  sqlite3_bind_text(statement, 1, user.c_str(), -1, SQLITE_TRANSIENT);
  int count = 0;
  if (sqlite3_step(statement) == SQLITE_ROW) count = sqlite3_column_int(statement, 0);
  sqlite3_finalize(statement);
  return count;
}

/// How many devices are in the zone of this operator account. A device that
/// named no operator is in the default zone.
inline int count_devices_in_zone(sqlite3* db, const std::string& zone) {
  if (!table_exists(db, "mqtt_devices") || !column_exists(db, "mqtt_devices", "oper_name")) {
    return 0;
  }
  sqlite3_stmt* statement = nullptr;
  if (sqlite3_prepare_v2(db,
                         "SELECT COUNT(*) FROM mqtt_devices WHERE COALESCE(oper_name, '') = ?1 "
                         "OR (COALESCE(oper_name, '') = '' AND ?1 = ?2)",
                         -1, &statement, nullptr) != SQLITE_OK) {
    return 0;
  }
  sqlite3_bind_text(statement, 1, zone.c_str(), -1, SQLITE_TRANSIENT);
  sqlite3_bind_text(statement, 2, kDefaultZone, -1, SQLITE_STATIC);
  int count = 0;
  if (sqlite3_step(statement) == SQLITE_ROW) count = sqlite3_column_int(statement, 0);
  sqlite3_finalize(statement);
  return count;
}

}  // namespace mqtt_accounts
}  // namespace tea_tunnel
