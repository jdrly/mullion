#pragma once
// the database of D3D11 pipeline recipes (d3d11_pipeline_replay.hpp), recipes_d3d11.db in the shader cache's folder.
// only SQLite here, so the host test builds it without a Mac. a store is used by one thread at a time (cache.c)
#include <errno.h>
#include <sqlite3.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// what the tables hold and mean. unlike the shader store's, the file's name has no version: a recipe outlives
// converters and macOS versions
enum { kRecipeStoreSchema = 1 };

// the tables, in the order of a batch's rows: what a recipe names comes before it
enum { kRecipeShaders, kRecipeLayouts, kRecipeBlends, kRecipeRecipes, kRecipeTables };

// a row in a batch, followed by its `size` bytes. the key is the SHA-256 that names the bytes
struct recipe_row {
  uint32_t table;
  uint32_t size;
  uint8_t key[32];
};

struct recipe_store {
  char *path;
  sqlite3 *db;  // NULL until something is read or written
  bool refused; // it couldn't be opened, which isn't tried again
  sqlite3_stmt *insert[kRecipeTables];
  int64_t session; // this process's number in the sessions table, 0 until its first recipe
};

static const char *const kRecipeTableNames[kRecipeTables] = {"shaders", "layouts", "blends", "recipes"};

static bool
recipe_store_exec(struct recipe_store *store, const char *sql) {
  return sqlite3_exec(store->db, sql, NULL, NULL, NULL) == SQLITE_OK;
}

static int64_t
recipe_store_number(struct recipe_store *store, const char *sql) {
  sqlite3_stmt *stmt = NULL;
  int64_t number = -1;
  if (sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
    number = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return number;
}

// the store at `path`, whose file the first batch makes: a process that has nothing to store leaves none
static void
recipe_store_init(struct recipe_store *store, const char *path) {
  memset(store, 0, sizeof(*store));
  store->path = strdup(path);
}

static void
recipe_store_disconnect(struct recipe_store *store) {
  for (int i = 0; i < kRecipeTables; i++) {
    sqlite3_finalize(store->insert[i]);
    store->insert[i] = NULL;
  }
  sqlite3_close(store->db);
  store->db = NULL;
}

static void
recipe_store_close(struct recipe_store *store) {
  recipe_store_disconnect(store);
  free(store->path);
  memset(store, 0, sizeof(*store));
}

// where SQLite can't switch a file to WAL mode, it gives the mode the file stays in, and no error. and it has no
// process that finds another one switching wait, whatever the busy timeout: this does, for 2 seconds
static bool
recipe_store_wal(struct recipe_store *store) {
  int rc = SQLITE_BUSY;
  bool wal = false;
  for (int i = 0; rc == SQLITE_BUSY && i < 200; i++) {
    sqlite3_stmt *stmt = NULL;
    if (i)
      sqlite3_sleep(10);
    rc = sqlite3_prepare_v2(store->db, "PRAGMA journal_mode=WAL;", -1, &stmt, NULL);
    if (rc == SQLITE_OK)
      rc = sqlite3_step(stmt);
    wal = rc == SQLITE_ROW && !sqlite3_stricmp((const char *)sqlite3_column_text(stmt, 0), "wal");
    sqlite3_finalize(stmt);
  }
  return wal;
}

// false when the file can't be opened, is no database, has no WAL mode, or is of a newer schema, which is left as it is
static bool
recipe_store_open(struct recipe_store *store) {
  if (store->db || store->refused)
    return !store->refused;
  int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_NOMUTEX;
  if (sqlite3_open_v2(store->path, &store->db, flags, NULL) != SQLITE_OK) {
    recipe_store_disconnect(store);
    store->refused = true;
    return false;
  }
  bool ok = recipe_store_wal(store);
  // another process of the game can be writing
  sqlite3_busy_timeout(store->db, 2000);
  // the lock before the version is read: of two processes that find no tables, one makes them
  ok = ok && recipe_store_exec(store, "PRAGMA synchronous=NORMAL; BEGIN IMMEDIATE;");
  int64_t schema = ok ? recipe_store_number(store, "PRAGMA user_version;") : -1;
  if (schema == 0)
    ok = recipe_store_exec(
        store, "CREATE TABLE sessions(id INTEGER PRIMARY KEY AUTOINCREMENT, started INTEGER NOT NULL);"
               "CREATE TABLE shaders(key BLOB PRIMARY KEY, record BLOB NOT NULL) WITHOUT ROWID;"
               "CREATE TABLE layouts(key BLOB PRIMARY KEY, record BLOB NOT NULL) WITHOUT ROWID;"
               "CREATE TABLE blends(key BLOB PRIMARY KEY, record BLOB NOT NULL) WITHOUT ROWID;"
               "CREATE TABLE recipes(key BLOB PRIMARY KEY, record BLOB NOT NULL, sessions_used INTEGER NOT NULL,"
               " last_session INTEGER NOT NULL, first_use_ms INTEGER NOT NULL) WITHOUT ROWID;"
               "PRAGMA user_version=1;");
  else
    ok = ok && schema == kRecipeStoreSchema;
  ok = recipe_store_exec(store, ok ? "COMMIT;" : "ROLLBACK;") && ok;
  for (int i = 0; ok && i < kRecipeTables; i++) {
    char sql[512];
    if (i == kRecipeRecipes)
      // the samplers a recipe was last drawn with replace the earlier ones; first_use_ms keeps the earliest
      sqlite3_snprintf(sizeof(sql), sql,
                       "INSERT INTO recipes VALUES(?1, ?2, 1, ?3, ?4) ON CONFLICT(key) DO UPDATE SET"
                       " record = excluded.record,"
                       " sessions_used = sessions_used + (last_session <> excluded.last_session),"
                       " last_session = excluded.last_session,"
                       " first_use_ms = min(first_use_ms, excluded.first_use_ms);");
    else
      sqlite3_snprintf(sizeof(sql), sql, "INSERT OR IGNORE INTO %s VALUES(?1, ?2);", kRecipeTableNames[i]);
    ok = sqlite3_prepare_v2(store->db, sql, -1, &store->insert[i], NULL) == SQLITE_OK;
  }
  if (!ok)
    recipe_store_disconnect(store);
  store->refused = !ok;
  return ok;
}

static bool
recipe_store_insert(struct recipe_store *store, const struct recipe_row *row, const void *bytes, int64_t use_ms) {
  sqlite3_stmt *stmt = store->insert[row->table];
  sqlite3_bind_blob(stmt, 1, row->key, sizeof(row->key), SQLITE_STATIC);
  sqlite3_bind_blob64(stmt, 2, bytes, row->size, SQLITE_STATIC);
  if (row->table == kRecipeRecipes) {
    sqlite3_bind_int64(stmt, 3, store->session);
    sqlite3_bind_int64(stmt, 4, use_ms);
  }
  bool ok = sqlite3_step(stmt) == SQLITE_DONE;
  sqlite3_reset(stmt);
  sqlite3_clear_bindings(stmt);
  return ok;
}

// stores a batch whole or not at all. its recipes were first drawn `use_ms` after the process asked for the store
static bool
recipe_store_merge(struct recipe_store *store, const void *batch, size_t size, int64_t use_ms) {
  if (!recipe_store_open(store) || !recipe_store_exec(store, "BEGIN IMMEDIATE;"))
    return false;
  int64_t session = store->session;
  if (!session && recipe_store_exec(store, "INSERT INTO sessions(started) VALUES(strftime('%s', 'now'));"))
    store->session = sqlite3_last_insert_rowid(store->db);
  bool ok = store->session != 0;
  const char *at = (const char *)batch, *end = at + size;
  while (ok && at != end) {
    struct recipe_row row;
    ok = (size_t)(end - at) >= sizeof(row);
    if (!ok)
      break;
    memcpy(&row, at, sizeof(row));
    at += sizeof(row);
    ok = row.table < kRecipeTables && row.size <= (size_t)(end - at) && recipe_store_insert(store, &row, at, use_ms);
    at += ok ? row.size : 0;
  }
  if (ok && recipe_store_exec(store, "COMMIT;"))
    return true;
  recipe_store_exec(store, "ROLLBACK;");
  store->session = session;
  return false;
}

// gives every row to `append`, as a batch has them: the recipes used in the most sessions first, then the latest used,
// then those a session needs first. of one moment, whatever another process writes meanwhile. no row where there is no
// file, which it doesn't make
static bool
recipe_store_load(struct recipe_store *store, void (*append)(void *context, const void *bytes, size_t size),
                  void *context) {
  if (!store->db && access(store->path, F_OK) && errno == ENOENT)
    return true;
  if (!recipe_store_open(store) || !recipe_store_exec(store, "BEGIN;"))
    return false;
  bool ok = true;
  for (uint32_t i = 0; ok && i < kRecipeTables; i++) {
    char sql[256];
    sqlite3_snprintf(sizeof(sql), sql, "SELECT key, record FROM %s%s;", kRecipeTableNames[i],
                     i == kRecipeRecipes ? " ORDER BY sessions_used DESC, last_session DESC, first_use_ms, key" : "");
    sqlite3_stmt *stmt = NULL;
    int rc = sqlite3_prepare_v2(store->db, sql, -1, &stmt, NULL);
    while (rc == SQLITE_OK || rc == SQLITE_ROW) {
      rc = sqlite3_step(stmt);
      struct recipe_row row = {i, 0, {0}};
      if (rc != SQLITE_ROW || sqlite3_column_bytes(stmt, 0) != sizeof(row.key))
        continue;
      memcpy(row.key, sqlite3_column_blob(stmt, 0), sizeof(row.key));
      const void *record = sqlite3_column_blob(stmt, 1);
      row.size = (uint32_t)sqlite3_column_bytes(stmt, 1);
      append(context, &row, sizeof(row));
      if (row.size)
        append(context, record, row.size);
    }
    ok = rc == SQLITE_DONE;
    sqlite3_finalize(stmt);
  }
  recipe_store_exec(store, "COMMIT;");
  return ok;
}

// removes a store no process has open, with its -wal, -shm and -lock files, and leaves one that is open, or can't be
// asked. every connection to a store in WAL mode holds a shared lock on it, and SQLite leaves that mode only when it
// is the last one
static bool
remove_unused_store(const char *path) {
  sqlite3 *db = NULL;
  sqlite3_stmt *stmt = NULL;
  bool unused = sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_NOMUTEX, NULL) == SQLITE_OK &&
                sqlite3_prepare_v2(db, "PRAGMA journal_mode=DELETE;", -1, &stmt, NULL) == SQLITE_OK &&
                sqlite3_step(stmt) == SQLITE_ROW &&
                !sqlite3_stricmp((const char *)sqlite3_column_text(stmt, 0), "delete");
  sqlite3_finalize(stmt);
  sqlite3_close(db);
  if (!unused || unlink(path))
    return false;
  char *lock = sqlite3_mprintf("%s-lock", path);
  if (lock)
    unlink(lock);
  sqlite3_free(lock);
  return true;
}
