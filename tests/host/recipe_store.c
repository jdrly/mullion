// contract: a D3D11 recipe batch is stored whole or not at all, by any number of processes beside each other; the
// recipes come back after what they name, those used in the most sessions first; a process without one to store makes
// no file; a store of a newer schema, a file that is no database and a store that can't have a write-ahead log ("If
// the journal mode could not be changed, the original journal mode is returned", SQLite's PRAGMA journal_mode) are
// refused, and the first two left as they are; and an outdated shader store is removed only once no process has it
// open (mullion_recipes.h)
#include "../../src/winemetal/unix/mullion_recipes.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>

#define EXPECT(what)                                                                                                   \
  if (!(what))                                                                                                         \
  printf("failed: line %d: %s\n", __LINE__, #what), exit(1)

struct bytes {
  char data[1 << 20];
  size_t size;
};
static struct bytes batch, loaded;

static void
append(void *context, const void *bytes, size_t size) {
  struct bytes *to = context;
  EXPECT(to->size + size <= sizeof(to->data));
  memcpy(to->data + to->size, bytes, size);
  to->size += size;
}

// a row whose key and bytes are made of its name
static void
add(uint32_t table, const char *name, const char *record) {
  struct recipe_row row = {table, (uint32_t)strlen(record), {0}};
  memcpy(row.key, name, strlen(name));
  append(&batch, &row, sizeof(row));
  append(&batch, record, row.size);
}

static bool
merge(struct recipe_store *store, int64_t use_ms) {
  bool ok = recipe_store_merge(store, batch.data, batch.size, use_ms);
  batch.size = 0;
  return ok;
}

// the store's rows as "table:name=record " each
static const char *
contents(struct recipe_store *store) {
  static char text[1 << 16];
  size_t length = 0;
  loaded.size = 0;
  EXPECT(recipe_store_load(store, append, &loaded));
  for (size_t at = 0; at < loaded.size;) {
    struct recipe_row row;
    memcpy(&row, loaded.data + at, sizeof(row));
    at += sizeof(row);
    length += snprintf(text + length, sizeof(text) - length, "%u:%.32s=%.*s ", row.table, (const char *)row.key,
                       (int)row.size, loaded.data + at);
    at += row.size;
  }
  text[length] = 0;
  return text;
}

static bool
exists(const char *path, const char *suffix) {
  char file[512];
  snprintf(file, sizeof(file), "%s%s", path, suffix);
  return !access(file, F_OK);
}

static void
sessions(const char *path) {
  struct recipe_store store;
  recipe_store_init(&store, path);
  add(kRecipeShaders, "vs", "V");
  add(kRecipeRecipes, "late", "vs1");
  EXPECT(merge(&store, 900));
  add(kRecipeShaders, "vs", "V");
  add(kRecipeRecipes, "early", "vs2");
  EXPECT(merge(&store, 100));
  EXPECT(!strcmp(contents(&store), "0:vs=V 3:early=vs2 3:late=vs1 "));
  // again in the same session is no second session, and the samplers are the last draw's
  add(kRecipeRecipes, "late", "vs3");
  EXPECT(merge(&store, 950));
  EXPECT(!strcmp(contents(&store), "0:vs=V 3:early=vs2 3:late=vs3 "));
  recipe_store_close(&store);

  recipe_store_init(&store, path);
  add(kRecipeRecipes, "new", "vs4");
  EXPECT(merge(&store, 1));
  EXPECT(!strcmp(contents(&store), "0:vs=V 3:new=vs4 3:early=vs2 3:late=vs3 "));
  add(kRecipeRecipes, "late", "vs3");
  EXPECT(merge(&store, 2000));
  EXPECT(!strcmp(contents(&store), "0:vs=V 3:late=vs3 3:new=vs4 3:early=vs2 "));

  // a batch that is cut short, or has a table there is none of, leaves nothing
  add(kRecipeShaders, "cut", "C");
  batch.size--;
  EXPECT(!merge(&store, 1));
  add(kRecipeShaders, "cut", "C");
  add(kRecipeTables, "none", "N");
  EXPECT(!merge(&store, 1));
  add(kRecipeShaders, "cut", "C");
  batch.size += 7;
  EXPECT(!merge(&store, 1));
  EXPECT(!strcmp(contents(&store), "0:vs=V 3:late=vs3 3:new=vs4 3:early=vs2 "));
  add(kRecipeShaders, "ps", "P");
  EXPECT(merge(&store, 1));
  EXPECT(!strcmp(contents(&store), "0:ps=P 0:vs=V 3:late=vs3 3:new=vs4 3:early=vs2 "));
  recipe_store_close(&store);
}

// a process that only asks finds what there is, and leaves no file where there is none
static void
only_asked(const char *path) {
  struct recipe_store store, other;
  recipe_store_init(&store, path);
  recipe_store_close(&store);
  recipe_store_init(&store, path);
  EXPECT(!strcmp(contents(&store), "") && !strcmp(contents(&store), ""));
  EXPECT(!exists(path, "") && !exists(path, "-journal") && !exists(path, "-wal") && !exists(path, "-shm"));

  recipe_store_init(&other, path);
  add(kRecipeShaders, "vs", "V");
  EXPECT(merge(&other, 1) && exists(path, ""));
  EXPECT(!strcmp(contents(&store), "0:vs=V "));
  // its own first batch, after it asked
  add(kRecipeShaders, "ps", "P");
  EXPECT(merge(&store, 1));
  EXPECT(!strcmp(contents(&other), "0:ps=P 0:vs=V "));
  recipe_store_close(&other);
  recipe_store_close(&store);
  recipe_store_init(&store, path);
  EXPECT(!strcmp(contents(&store), "0:ps=P 0:vs=V "));
  recipe_store_close(&store);
  // none has it open any more
  EXPECT(remove_unused_store(path));
}

static void
logged_ahead(const char *path, const char *elsewhere) {
  struct recipe_store store;
  recipe_store_init(&store, path);
  add(kRecipeShaders, "vs", "V");
  EXPECT(merge(&store, 1) && exists(path, "-wal"));
  recipe_store_close(&store);
  // the file keeps the mode: its header's read and write versions are 2 (SQLite's file format, 1.3.3)
  unsigned char header[20] = {0};
  FILE *file = fopen(path, "r");
  EXPECT(fread(header, 1, sizeof(header), file) == sizeof(header) && header[18] == 2 && header[19] == 2);
  fclose(file);

  // as on a volume without shared memory: SQLite keeps its rollback journal there, and says so without an error
  sqlite3_vfs *usual = sqlite3_vfs_find(NULL), *unshared = sqlite3_vfs_find("unix-dotfile");
  EXPECT(usual && unshared && !sqlite3_vfs_register(unshared, 1));
  recipe_store_init(&store, elsewhere);
  add(kRecipeShaders, "vs", "V");
  EXPECT(!merge(&store, 1) && !store.db);
  EXPECT(!sqlite3_vfs_register(usual, 1));
  // which isn't tried again
  add(kRecipeShaders, "vs", "V");
  EXPECT(!merge(&store, 1) && !recipe_store_load(&store, append, &loaded));
  recipe_store_close(&store);
}

static void
processes(const char *path) {
  enum { kProcesses = 4, kBatches = 50 };
  // they make it at the same moment: each waits until none can write to the pipe any more
  int go[2];
  EXPECT(!pipe(go));
  for (int p = 0; p < kProcesses; p++)
    if (!fork()) {
      char byte;
      close(go[1]);
      EXPECT(!read(go[0], &byte, 1));
      struct recipe_store store;
      recipe_store_init(&store, path);
      for (int i = 0; i < kBatches; i++) {
        char name[32];
        snprintf(name, sizeof(name), "%d of %d", i, p);
        add(kRecipeShaders, "shared", "S");
        add(kRecipeRecipes, name, "own");
        add(kRecipeRecipes, "shared", "all");
        EXPECT(merge(&store, i));
      }
      recipe_store_close(&store);
      exit(0);
    }
  close(go[0]);
  close(go[1]);
  for (int p = 0; p < kProcesses; p++) {
    int status;
    EXPECT(wait(&status) > 0 && WIFEXITED(status) && !WEXITSTATUS(status));
  }
  struct recipe_store store;
  recipe_store_init(&store, path);
  EXPECT(recipe_store_open(&store));
  EXPECT(recipe_store_number(&store, "SELECT count(*) FROM recipes;") == kProcesses * kBatches + 1);
  EXPECT(recipe_store_number(&store, "SELECT count(*) FROM sessions;") == kProcesses);
  EXPECT(recipe_store_number(&store, "SELECT sessions_used >= 4 FROM recipes WHERE record = CAST('all' AS BLOB);") == 1);
  recipe_store_close(&store);
}

static void
refused(const char *path) {
  struct recipe_store store;
  recipe_store_init(&store, path);
  add(kRecipeShaders, "vs", "V");
  EXPECT(merge(&store, 1));
  EXPECT(recipe_store_exec(&store, "PRAGMA user_version=2;"));
  recipe_store_close(&store);
  recipe_store_init(&store, path);
  EXPECT(!recipe_store_load(&store, append, &loaded) && !store.db);
  recipe_store_close(&store);
  sqlite3 *db;
  EXPECT(sqlite3_open(path, &db) == SQLITE_OK);
  struct recipe_store newer = {.db = db};
  EXPECT(recipe_store_number(&newer, "PRAGMA user_version;") == 2);
  EXPECT(recipe_store_number(&newer, "SELECT count(*) FROM shaders;") == 1);
  sqlite3_close(db);

  FILE *file = fopen(path, "w");
  for (int i = 0; i < 4096; i++)
    fputc('x', file);
  fclose(file);
  recipe_store_init(&store, path);
  add(kRecipeShaders, "vs", "V");
  EXPECT(!merge(&store, 1) && !store.db && exists(path, ""));
  recipe_store_close(&store);
  EXPECT(!remove_unused_store(path) && exists(path, ""));
  recipe_store_init(&store, "/nonexistent/recipes.db");
  add(kRecipeShaders, "vs", "V");
  EXPECT(!merge(&store, 1) && !remove_unused_store("/nonexistent/shaders.db"));
  recipe_store_close(&store);
}

static void
removal(const char *path) {
  int ready[2], go[2];
  EXPECT(!pipe(ready) && !pipe(go));
  char lock[512], byte = 0;
  snprintf(lock, sizeof(lock), "%s-lock", path);
  fclose(fopen(lock, "w"));
  // another process has it open, and only that: it reads or writes nothing at the time
  pid_t process = fork();
  if (!process) {
    struct recipe_store store;
    recipe_store_init(&store, path);
    add(kRecipeShaders, "vs", "V");
    EXPECT(merge(&store, 1));
    EXPECT(write(ready[1], &byte, 1) == 1 && read(go[0], &byte, 1) == 1);
    // what it does after the attempt still works
    add(kRecipeShaders, "ps", "P");
    EXPECT(merge(&store, 1));
    EXPECT(!strcmp(contents(&store), "0:ps=P 0:vs=V "));
    recipe_store_close(&store);
    exit(0);
  }
  EXPECT(read(ready[0], &byte, 1) == 1);
  EXPECT(!remove_unused_store(path) && exists(path, "") && exists(path, "-lock"));
  EXPECT(write(go[1], &byte, 1) == 1);
  int status;
  EXPECT(waitpid(process, &status, 0) == process && WIFEXITED(status) && !WEXITSTATUS(status));
  EXPECT(remove_unused_store(path));
  EXPECT(!exists(path, "") && !exists(path, "-wal") && !exists(path, "-shm") && !exists(path, "-lock"));
}

int
main(void) {
  enum { kPaths = 7 };
  char folder[] = "/tmp/recipe_store.XXXXXX", path[kPaths][64];
  EXPECT(mkdtemp(folder));
  for (int i = 0; i < kPaths; i++)
    snprintf(path[i], sizeof(path[i]), "%s/%d.db", folder, i);
  sessions(path[0]);
  processes(path[1]);
  refused(path[2]);
  removal(path[3]);
  only_asked(path[4]);
  logged_ahead(path[5], path[6]);
  for (int i = 0; i < kPaths; i++)
    unlink(path[i]);
  EXPECT(!rmdir(folder));
  printf("passed\n");
}
