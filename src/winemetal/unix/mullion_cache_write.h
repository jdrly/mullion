#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <sqlite3.h>

// runs the store's prepared set, or its delete when it has no value. SQLite borrows both blobs (SQLITE_STATIC) and a
// reset leaves them bound, so the bindings are cleared before this returns, whatever failed: the caller releases them
static inline int
WMTCacheWrite(sqlite3_stmt *stmt, const void *key, size_t key_length, bool has_value, const void *value, size_t length) {
  int rc = sqlite3_bind_blob64(stmt, 1, key, key_length, SQLITE_STATIC);
  // a null pointer would bind NULL, which an empty value is not
  if (rc == SQLITE_OK && has_value)
    rc = sqlite3_bind_blob64(stmt, 2, length ? value : "", length, SQLITE_STATIC);
  if (rc == SQLITE_OK) {
    rc = sqlite3_step(stmt);
    int reset = sqlite3_reset(stmt);
    if (rc == SQLITE_DONE)
      rc = reset;
  }
  sqlite3_clear_bindings(stmt);
  return rc;
}
