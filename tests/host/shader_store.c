// contract: the bridge's shader store (src/winemetal/unix/cache.c), which converted shaders are kept in between
// runs. a lookup returns the bytes last stored under its key, or nothing, from any number of threads at once; writes
// are queued and take effect in the order they were asked for, a removal among them; a lookup finds a write that is
// still queued as if it had run, and the store's own contents once it has, or has failed; and a process that ends in
// order has stored everything it queued, so the next process finds it. what one version of the converter stored is
// a file of its own, and a process that opens the store at one version removes the files of older versions, with those
// of a store from before versions had their own, and keeps newer versions' and everything else. the pipeline archive's
// files (d3d12_device.cpp, WMTRemoveOtherVersions) go the same way: those of older converter versions, and those named
// before versions, go, and this version's, newer versions', another Metal version's and the store's stay.
// a write lets SQLite borrow its key and value only until it ends, stored or failed.
// Metal's own cache is another: it goes to the folder asked for (WMTSetMetalShaderCachePath) unless Metal has chosen
// one, which the call then reports and leaves alone.
// the keys and sizes differ per entry and every byte of a value follows from its key, so a lookup that returns
// another entry's bytes, or part of its own, is told from a right one.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <pthread.h>
#include <spawn.h>
#include <sqlite3.h>
#include <stdatomic.h>
#include <sys/file.h>
#include <sys/wait.h>
#define WINEMETAL_API
#include "winemetal_thunks.h"

int _CacheReader_alloc_init(void *obj);
int _CacheReader_get(void *obj);
int _CacheWriter_alloc_init(void *obj);
int _CacheWriter_set(void *obj);
int _WMTRemoveOtherVersions(void *obj);
int _WMTSetMetalShaderCachePath(void *obj);
extern char **environ;

// Metal's, which these stand in for: it takes a folder until the process makes a device
static NSString *metal_folder;
static bool metal_started;
void
MTLSetShaderCachePath(NSString *path) {
  if (!metal_started)
    metal_folder = [path copy];
}
NSString *
MTLGetShaderCachePath(void) {
  return metal_folder;
}

// SQLite's, which the writer's calls go through: what its set and its delete statement still borrow (SQLITE_STATIC),
// and one call that fails instead. one thread at a time writes, and main looks only when it has nothing to write
static struct {
  sqlite3_stmt *stmt;
  unsigned borrowed;
} writes[2];
static int failing_bind;
static bool failing_step;

static unsigned *
borrowed_by(sqlite3_stmt *stmt) {
  int i = writes[0].stmt && writes[0].stmt != stmt;
  writes[i].stmt = stmt;
  return &writes[i].borrowed;
}

int
sqlite3_bind_blob64(sqlite3_stmt *stmt, int index, const void *bytes, sqlite3_uint64 size, void (*release)(void *)) {
  int (*bind)(sqlite3_stmt *, int, const void *, sqlite3_uint64, void (*)(void *)) =
      dlsym(RTLD_NEXT, "sqlite3_bind_blob64");
  if (sqlite3_stmt_readonly(stmt))
    return bind(stmt, index, bytes, size, release);
  if (failing_bind == index) {
    failing_bind = 0;
    return SQLITE_NOMEM;
  }
  int rc = bind(stmt, index, bytes, size, release);
  if (rc == SQLITE_OK && release == SQLITE_STATIC)
    *borrowed_by(stmt) |= 1u << index;
  return rc;
}

int
sqlite3_clear_bindings(sqlite3_stmt *stmt) {
  int (*clear)(sqlite3_stmt *) = dlsym(RTLD_NEXT, "sqlite3_clear_bindings");
  if (!sqlite3_stmt_readonly(stmt))
    *borrowed_by(stmt) = 0;
  return clear(stmt);
}

int
sqlite3_step(sqlite3_stmt *stmt) {
  int (*step)(sqlite3_stmt *) = dlsym(RTLD_NEXT, "sqlite3_step");
  if (failing_step && !sqlite3_stmt_readonly(stmt)) {
    failing_step = false;
    return SQLITE_FULL;
  }
  return step(stmt);
}

enum { kThreads = 12, kEach = 200, kQueued = 1000 };
static obj_handle_t reader, writer;
static atomic_int wrong;
// the test's own connection to the store, which sees only what is written
static sqlite3 *database;

static void
put(uint64_t key, dispatch_data_t value) {
  struct unixcall_cache_set params = {writer, {(void *)&key}, sizeof(key), (obj_handle_t)value};
  _CacheWriter_set(&params);
}

static dispatch_data_t
get(uint64_t key) {
  struct unixcall_cache_get params = {reader, {(void *)&key}, sizeof(key), 0};
  _CacheReader_get(&params);
  return (dispatch_data_t)params.ret_data;
}

// from a few bytes to several of the store's pages
static size_t
size_of(uint64_t key) {
  return 16 + (key * 2654435761u) % 20000;
}

static uint8_t
byte_of(uint64_t key, size_t at, uint8_t version) {
  return (uint8_t)(key * 31 + at * 7 + version);
}

static void
store(uint64_t key, uint8_t version) {
  size_t size = size_of(key);
  uint8_t *bytes = malloc(size);
  for (size_t i = 0; i < size; i++)
    bytes[i] = byte_of(key, i, version);
  dispatch_data_t value = dispatch_data_create(bytes, size, NULL, DISPATCH_DATA_DESTRUCTOR_FREE);
  put(key, value);
  dispatch_release(value);
}

static bool
holds(uint64_t key, uint8_t version) {
  dispatch_data_t value = get(key);
  if (!value)
    return false;
  const void *bytes;
  size_t size;
  dispatch_data_t flat = dispatch_data_create_map(value, &bytes, &size);
  bool right = size == size_of(key);
  for (size_t i = 0; right && i < size; i++)
    right = ((const uint8_t *)bytes)[i] == byte_of(key, i, version);
  dispatch_release(flat);
  dispatch_release(value);
  return right;
}

// whether a statement that takes the key finds a row of the store, or changes one
static bool
in_store(const char *sql, uint64_t key) {
  // as the bridge makes it: the length before the bytes
  uint64_t stored_key[] = {sizeof(key), key};
  sqlite3_stmt *statement = NULL;
  int rc = sqlite3_prepare_v2(database, sql, -1, &statement, NULL);
  if (rc == SQLITE_OK) {
    sqlite3_bind_blob(statement, 1, stored_key, sizeof(stored_key), SQLITE_STATIC);
    rc = sqlite3_step(statement);
  }
  if (rc != SQLITE_ROW && rc != SQLITE_DONE)
    printf("failed: %s: %s\n", sql, sqlite3_errmsg(database));
  sqlite3_finalize(statement);
  return rc == SQLITE_ROW || (rc == SQLITE_DONE && sqlite3_changes(database) > 0 && strncmp(sql, "SELECT", 6));
}

static bool
written(uint64_t key) {
  return in_store("SELECT 1 FROM cache_1 WHERE key = ?;", key);
}

// writes are queued: the last one asked for is stored last
static bool
stored_after(uint64_t key, uint8_t version) {
  for (int i = 0; i < 60000; i++) {
    if (written(key))
      return holds(key, version);
    usleep(500);
  }
  return false;
}

// stores it, or fails to, and returns once the value's memory is given back: whether a write still borrowed any then
static bool
borrowed_past_write(uint64_t key) {
  dispatch_semaphore_t released = dispatch_semaphore_create(0);
  static uint8_t bytes[64];
  dispatch_data_t value = dispatch_data_create(bytes, sizeof(bytes), NULL, ^{
    dispatch_semaphore_signal(released);
  });
  put(key, value);
  dispatch_release(value);
  dispatch_semaphore_wait(released, DISPATCH_TIME_FOREVER);
  dispatch_release(released);
  return writes[0].borrowed || writes[1].borrowed;
}

static bool
is_stored(uint64_t key) {
  dispatch_data_t value = get(key);
  if (value)
    dispatch_release(value);
  return value != NULL;
}

static void
want(bool right, const char *what) {
  if (right)
    return;
  printf("wrong: %s\n", what);
  wrong++;
}

// lookups beside writes that are queued: a writer locks the store's lock file for each write, so holding it holds them
static bool
queued_writes(const char *lock_path, NSString *path) {
  int lock = open(lock_path, O_RDWR);
  if (lock < 0 || flock(lock, LOCK_EX))
    return false;
  store(9021, 1);
  want(holds(9021, 1), "a lookup misses a queued write");
  store(9021, 2);
  want(holds(9021, 2), "a lookup finds another queued write than the key's last one");
  put(9001, NULL);
  want(!get(9001), "a lookup finds what a queued write removes");
  // Direct3D 11 and Direct3D 12 each open the store
  obj_handle_t first = reader;
  struct unixcall_cache_alloc_init params = {{(void *)path.UTF8String}, 1, 0};
  _CacheReader_alloc_init(&params);
  reader = params.ret_cache;
  want(reader && holds(9021, 2), "another reader of the store misses a queued write");
  [(id)reader release];
  reader = first;
  want(!written(9021) && written(9001), "a write ran while the lock was held");
  // two writes of one key, with others between them
  store(9022, 1);
  for (uint64_t i = 0; i < kQueued; i++)
    store((uint64_t)2 << 40 | i, 0);
  store(9022, 2);
  store(9023, 0);
  close(lock);
  for (int i = 0; i < 60000 && !written(9022); i++)
    usleep(100);
  want(holds(9022, 2), "a key's earlier write hides its later one, which is still queued");
  if (!stored_after(9023, 0))
    return false;
  want(holds(9021, 2) && !get(9001) && holds(9022, 2), "the writes that were held are not in the store");
  // what is written is looked up in the store, which another process may have changed since
  want(in_store("UPDATE cache_1 SET value = x'00' WHERE key = ?;", 9021) && !holds(9021, 2),
       "a lookup finds a write that has run without the store");
  // a write that fails, which waits for another connection's transaction no longer than its timeout
  if (sqlite3_exec(database, "BEGIN IMMEDIATE;", NULL, NULL, NULL) != SQLITE_OK)
    return false;
  store(9024, 0);
  dispatch_data_t failed;
  for (int i = 0; (failed = get(9024)) && i < 60000; i++) {
    dispatch_release(failed);
    usleep(500);
  }
  want(!failed, "a lookup finds a write that has failed");
  return sqlite3_exec(database, "ROLLBACK;", NULL, NULL, NULL) == SQLITE_OK && !written(9024);
}

static void *
storing_thread(void *thread) {
  uint64_t base = (uint64_t)thread << 32;
  for (uint64_t i = 0; i < kEach; i++) {
    store(base | i, 0);
    // beside lookups of what may not be stored yet
    dispatch_data_t value = get(base | (i / 2));
    if (value)
      dispatch_release(value);
  }
  return NULL;
}

static void *
looking_thread(void *thread) {
  uint64_t base = (uint64_t)thread << 32;
  for (uint64_t i = 0; i < kEach; i++)
    if (!holds(base | i, 0)) {
      printf("wrong: entry %llu of thread %llu is not what was stored\n", i, base >> 32);
      atomic_fetch_add(&wrong, 1);
    }
  return NULL;
}

int
main(int argc, char **argv) {
  char made[] = "/tmp/mullion_shader_store.XXXXXX";
  const char *directory = argc > 2 ? argv[2] : mkdtemp(made);
  if (!directory)
    return printf("failed: no temporary directory\n"), 1;
  NSString *path = [NSString stringWithFormat:@"%s/shaders_test.db", directory];
  bool other = argc > 1 && !strcmp(argv[1], "other");
  struct unixcall_cache_alloc_init params = {{(void *)path.UTF8String}, other ? 2 : 1, 0};
  if (argc == 1) {
    // The existing table lets a writer open in rollback mode if it ignores the failed switch to WAL.
    NSString *database = [NSString stringWithFormat:@"%s/shaders_test.v1.db", directory];
    sqlite3 *locked = NULL;
    if (sqlite3_open(database.fileSystemRepresentation, &locked) != SQLITE_OK ||
        sqlite3_exec(locked, "PRAGMA journal_mode=DELETE; CREATE TABLE cache_1(key BLOB PRIMARY KEY, value BLOB NOT NULL);"
                             "BEGIN; SELECT * FROM cache_1;", NULL, NULL, NULL) != SQLITE_OK)
      return printf("failed: setting up a reader in rollback mode: %s\n", sqlite3_errmsg(locked)), 1;
    _CacheWriter_alloc_init(&params);
    sqlite3_close(locked);
    if (params.ret_cache)
      return printf("wrong: a writer opened while another reader prevented WAL mode\n"), 1;
  }
  _CacheWriter_alloc_init(&params);
  writer = params.ret_cache;
  params.ret_cache = 0;
  _CacheReader_alloc_init(&params);
  reader = params.ret_cache;
  if (!writer || !reader)
    return printf("failed: the store did not open\n"), 1;
  // the process of another version, which stores one entry and ends
  if (other) {
    store(1, 0);
    return 0;
  }
  const uint64_t queued = (uint64_t)1 << 40;
  // the process that only queues, and ends
  if (argc > 1 && !strcmp(argv[1], "queue")) {
    for (uint64_t i = 0; i < kQueued; i++)
      store(queued | i, 3);
    return 0;
  }

  NSString *file = [NSString stringWithFormat:@"%s/shaders_test.v1.db", directory];
  if (sqlite3_open(file.fileSystemRepresentation, &database) != SQLITE_OK ||
      sqlite3_busy_timeout(database, 60000) != SQLITE_OK)
    return printf("failed: no connection to the store: %s\n", sqlite3_errmsg(database)), 1;
  pthread_t threads[kThreads];
  for (uintptr_t t = 0; t < kThreads; t++)
    pthread_create(&threads[t], NULL, storing_thread, (void *)(t + 1));
  for (int t = 0; t < kThreads; t++)
    pthread_join(threads[t], NULL);
  // set, removed, set again stays; set, removed is gone
  store(9001, 1);
  put(9001, NULL);
  store(9001, 2);
  store(9002, 1);
  put(9002, NULL);
  store(9003, 0);
  if (!stored_after(9003, 0))
    return printf("failed: the queued writes were not stored\n"), 1;
  if (!holds(9001, 2)) {
    printf("wrong: an entry set, removed and set again is not the last one set\n");
    wrong++;
  }
  if (get(9002)) {
    printf("wrong: an entry set and then removed is still stored\n");
    wrong++;
  }
  // a removal, an empty value, then a write that ends, and ones that fail at the key, at the value and at the store
  put(9003, NULL);
  put(9004, dispatch_data_empty);
  if (borrowed_past_write(9005) || !is_stored(9005)) {
    printf("wrong: a write is not stored, or it or a removal borrows its key or value past its end\n");
    wrong++;
  }
  dispatch_data_t empty = get(9004);
  if (!empty || dispatch_data_get_size(empty)) {
    printf("wrong: an empty value is not stored as one\n");
    wrong++;
  }
  for (int at = 1; at <= 3; at++) {
    failing_bind = at < 3 ? at : 0;
    failing_step = at == 3;
    if (borrowed_past_write(9005 + at) || is_stored(9005 + at)) {
      printf("wrong: a write that fails at step %d is stored, or borrows its key or value past its end\n", at);
      wrong++;
    }
    if (borrowed_past_write(9010 + at) || !is_stored(9010 + at)) {
      printf("wrong: the write after one that failed at step %d is not stored, or borrows past its end\n", at);
      wrong++;
    }
  }
  for (uintptr_t t = 0; t < kThreads; t++)
    pthread_create(&threads[t], NULL, looking_thread, (void *)(t + 1));
  for (int t = 0; t < kThreads; t++)
    pthread_join(threads[t], NULL);

  if (!queued_writes([file stringByAppendingString:@"-lock"].fileSystemRepresentation, path))
    return printf("failed: the queued writes could not be held or did not end\n"), 1;
  // the store is removed by the process of another version
  sqlite3_close(database);

  char *arguments[] = {argv[0], "queue", (char *)directory, NULL};
  pid_t child;
  int status = -1;
  if (posix_spawn(&child, argv[0], NULL, NULL, arguments, environ) || waitpid(child, &status, 0) != child || status)
    return printf("failed: the queueing process ended with %d\n", status), 1;
  unsigned missing = 0;
  for (uint64_t i = 0; i < kQueued; i++)
    missing += !holds(queued | i, 3);
  if (missing) {
    printf("wrong: %u of %d entries a process queued before it ended are not stored\n", missing, kQueued);
    wrong++;
  }
  // files as an earlier store left them, and two that are not the store's
  NSFileManager *files = [NSFileManager defaultManager];
  NSString *folder = [NSString stringWithUTF8String:directory];
  NSArray<NSString *> *left = @[@"shaders_test.db", @"shaders_test.db-wal", @"shaders_test.v0.db"];
  NSArray<NSString *> *unrelated = @[@"shaders_tests.db", @"pipelines_400_0.metallib"];
  for (NSString *name in [left arrayByAddingObjectsFromArray:unrelated])
    [files createFileAtPath:[folder stringByAppendingPathComponent:name] contents:[NSData data] attributes:nil];
  char *another[] = {argv[0], "other", (char *)directory, NULL};
  if (posix_spawn(&child, argv[0], NULL, NULL, another, environ) || waitpid(child, &status, 0) != child || status)
    return printf("failed: the process of another version ended with %d\n", status), 1;
  NSArray<NSString *> *now = [files contentsOfDirectoryAtPath:folder error:nil];
  if (![now containsObject:@"shaders_test.v2.db"]) {
    printf("wrong: the other version's store is not a file of its own\n");
    wrong++;
  }
  for (NSString *name in now)
    if ([name hasPrefix:@"shaders_test.v1."] || [left containsObject:name]) {
      printf("wrong: %s is still there after another version opened the store\n", name.UTF8String);
      wrong++;
    }
  for (NSString *name in unrelated)
    if (![now containsObject:name]) {
      printf("wrong: %s, which is not the store's, was removed\n", name.UTF8String);
      wrong++;
    }
  // the archive's files of Metal version 400 at converter version 2, a newer converter version whose number starts as
  // 2 does (kept so an older runtime sharing the cache does not delete a newer one's), and another Metal version's,
  // beside those it removes: an older version's, a shard written halfway, and shards from before versions
  NSArray<NSString *> *archived = @[@"pipelines_400_v2_0.metallib", @"pipelines_400_v2_1.metallib",
                                    @"pipelines_400_v2_2.metallib.new", @"pipelines_400_v21_0.metallib",
                                    @"pipelines_320_v1_0.metallib"],
                      *stale = @[@"pipelines_400_v1_0.metallib", @"pipelines_400_v1_1.metallib.new",
                                 @"pipelines_400_0.metallib", @"pipelines_400_7.metallib"];
  for (NSString *name in [archived arrayByAddingObjectsFromArray:stale])
    [files createFileAtPath:[folder stringByAppendingPathComponent:name] contents:[NSData data] attributes:nil];
  NSArray<NSString *> *before = [files contentsOfDirectoryAtPath:folder error:nil];
  struct unixcall_remove_other_versions removal = {
      {[folder stringByAppendingPathComponent:@"pipelines_400_"].UTF8String},
      {[folder stringByAppendingPathComponent:@"pipelines_400_v2_"].UTF8String}};
  _WMTRemoveOtherVersions(&removal);
  now = [files contentsOfDirectoryAtPath:folder error:nil];
  for (NSString *name in before)
    if ([now containsObject:name] == [stale containsObject:name]) {
      printf("wrong: %s was %s\n", name.UTF8String, [stale containsObject:name] ? "kept" : "removed");
      wrong++;
    }
  // Metal's folder, asked for before and after Metal has one: what an ended process left goes from the first only
  NSString *taken = [folder stringByAppendingPathComponent:@"taken"];
  NSString *late = [folder stringByAppendingPathComponent:@"late"];
  for (NSString *cache in @[taken, late]) {
    NSString *archiver = [cache stringByAppendingPathComponent:@"gpuarchiver-000001"];
    [files createDirectoryAtPath:archiver withIntermediateDirectories:YES attributes:nil error:nil];
    struct unixcall_setmetalcachepath cache_path = {{cache.UTF8String}, 2};
    _WMTSetMetalShaderCachePath(&cache_path);
    bool first = cache == taken;
    if (cache_path.ret_success != first || ![metal_folder isEqualToString:taken]) {
      printf("wrong: Metal's folder was reported %s\n", first ? "refused" : "taken after Metal had one");
      wrong++;
    }
    for (int i = 0; first && i < 10000 && [files fileExistsAtPath:archiver]; i++)
      usleep(1000);
    if ([files fileExistsAtPath:archiver] == first) {
      printf("wrong: an ended process's folder was %s\n", first ? "kept" : "removed from a folder Metal does not use");
      wrong++;
    }
    metal_started = true;
  }
  [files removeItemAtPath:folder error:nil];
  printf(wrong ? "failed: %d wrong\n" : "passed\n", atomic_load(&wrong));
  return wrong != 0;
}
