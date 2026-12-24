// contract: a write to the shader store takes effect or says why not, an empty value is stored as one, and once the
// write returns SQLite borrows neither the key nor the value, also when a bind or the step failed
// (mullion_cache_write.h)
#include "unix/mullion_cache_write.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  printf("failed: line %d: %s\n", __LINE__, #what), exit(1)

static sqlite3 *db;
static sqlite3_stmt *set, *removal, *lookup;

static void
open_store(const char *path) {
  EXPECT(sqlite3_open(path, &db) == SQLITE_OK);
  EXPECT(sqlite3_exec(db, "CREATE TABLE IF NOT EXISTS cache (key BLOB PRIMARY KEY, value BLOB NOT NULL);", 0, 0, 0) ==
         SQLITE_OK);
  EXPECT(sqlite3_prepare_v2(db, "INSERT OR REPLACE INTO cache (key, value) VALUES (?, ?);", -1, &set, 0) == SQLITE_OK);
  EXPECT(sqlite3_prepare_v2(db, "DELETE FROM cache WHERE key = ?;", -1, &removal, 0) == SQLITE_OK);
  EXPECT(sqlite3_prepare_v2(db, "SELECT value FROM cache WHERE key = ?;", -1, &lookup, 0) == SQLITE_OK);
}

static void
close_store(void) {
  sqlite3_finalize(set), sqlite3_finalize(removal), sqlite3_finalize(lookup);
  EXPECT(sqlite3_close(db) == SQLITE_OK);
}

// a borrowed blob would show in the statement's SQL with its parameters filled in, where a cleared one is NULL
static int
borrows(sqlite3_stmt *stmt) {
  // the SQL is under the same limit as the blobs, which main lowers
  int limit = sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 100000);
  char *sql = sqlite3_expanded_sql(stmt);
  sqlite3_limit(db, SQLITE_LIMIT_LENGTH, limit);
  EXPECT(sql);
  int borrowed = strstr(sql, "x'") != NULL;
  sqlite3_free(sql);
  return borrowed;
}

// from memory that is overwritten and freed right after, as the bridge's is
static int
write_store(const char *key, const char *value) {
  sqlite3_stmt *stmt = value ? set : removal;
  size_t length = value ? strlen(value) : 0;
  char *own_key = strdup(key), *own_value = length ? strdup(value) : NULL;
  int rc = WMTCacheWrite(stmt, own_key, strlen(key), value != NULL, own_value, length);
  EXPECT(!borrows(stmt) && !sqlite3_stmt_busy(stmt));
  memset(own_key, '!', strlen(key));
  free(own_key), free(own_value);
  return rc;
}

static int
holds(const char *key, const char *value) {
  sqlite3_bind_blob(lookup, 1, key, strlen(key), SQLITE_STATIC);
  int found = sqlite3_step(lookup) == SQLITE_ROW, size = found ? sqlite3_column_bytes(lookup, 0) : 0;
  int right = value ? found && sqlite3_column_type(lookup, 0) == SQLITE_BLOB && size == (int)strlen(value) &&
                          !memcmp(size ? sqlite3_column_blob(lookup, 0) : "", value, size)
                    : !found;
  sqlite3_reset(lookup);
  sqlite3_clear_bindings(lookup);
  return right;
}

int
main(void) {
  char path[] = "/tmp/mullion_cache_write.XXXXXX";
  int file = mkstemp(path);
  EXPECT(file >= 0);
  close(file);
  open_store(path);
  EXPECT(write_store("a", "one") == SQLITE_OK && holds("a", "one"));
  EXPECT(write_store("a", "another") == SQLITE_OK && holds("a", "another"));
  EXPECT(write_store("b", "") == SQLITE_OK && holds("b", ""));
  EXPECT(write_store("c", "three") == SQLITE_OK && write_store("c", NULL) == SQLITE_OK && holds("c", NULL));
  EXPECT(write_store("never stored", NULL) == SQLITE_OK);

  // the key's bind fails, then the value's, then the step
  int most = sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 40);
  char big[64];
  memset(big, 'x', 50), big[50] = 0;
  EXPECT(write_store(big, "d") == SQLITE_TOOBIG);
  EXPECT(write_store("d", big) == SQLITE_TOOBIG);
  sqlite3_limit(db, SQLITE_LIMIT_LENGTH, most);
  EXPECT(holds("d", NULL) && write_store("d", "four") == SQLITE_OK && holds("d", "four"));
  sqlite3_exec(db, "PRAGMA query_only=1;", 0, 0, 0);
  EXPECT(write_store("e", "five") == SQLITE_READONLY && write_store("a", NULL) == SQLITE_READONLY);
  sqlite3_exec(db, "PRAGMA query_only=0;", 0, 0, 0);
  EXPECT(holds("e", NULL) && write_store("e", "five") == SQLITE_OK && holds("e", "five"));

  close_store();
  open_store(path);
  EXPECT(holds("a", "another") && holds("b", "") && holds("c", NULL) && holds("d", "four") && holds("e", "five"));
  close_store();
  unlink(path);
  printf("passed\n");
}
