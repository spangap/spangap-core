/**
 * storage — config store.
 *
 * Config: cJSON tree in RAM, backed by JSON on /state. Storage is an ACTOR:
 * writes (storageSet and friends) are op-list messages applied by the storage
 * task — build a patch tree, RFC 7396 deepMerge into cfgRoot, notify
 * subscribers, trigger the save timer, all atomically per message. Writes are
 * synchronous (read-your-writes holds); when the caller is the storage task or
 * storage hasn't spawned yet, the write applies directly. Reads are direct
 * under a recursive mutex (readers vs the single actor-writer).
 *
 * storageBegin()/storageEnd() bracket a task-local op accumulator (one atomic
 * message at the outer End). NOTE: reads INSIDE an open bracket see committed
 * state, not the bracket's own pending writes — read before the bracket.
 *
 * Keys starting with "s." are persisted to <stateDir>/storage/root.json
 * (or a per-prefix blob under <stateDir>/storage/external/ if registered).
 * Keys starting with "secrets." are persisted but never sent to the browser.
 * All other keys are ephemeral (in-memory only, lost on reboot).
 *
 * Browser config DataChannel (`storage:1`, packet-mode):
 * - Device→browser: full nested JSON dump on connect, then coalesced merge-patches.
 * - Browser→device: nested JSON merge-patches. null = delete subtree (silent).
 * - A dump is a snapshot, but the browser applies it as a MERGE: it re-states
 *   what exists and says nothing about what doesn't, so a key deleted — or
 *   merely no longer written — while the link was down is never retracted by
 *   the dump that follows. Any root a publisher writes only while a viewer is
 *   watching is declared snapshot-authoritative on the browser side, which
 *   drops the subtree as the dump begins and lets the dump refill it.
 *
 * File I/O: use fs.h (unified PSRAM-safe API).
 */
#ifndef SPANGAP_STORAGE_H
#define SPANGAP_STORAGE_H

#include <stdint.h>
#include <stddef.h>
#include <sys/stat.h>
#include <string>
#include <cJSON.h>

/** Storage task's ITS server port for the config DataChannel (`storage:1`).
 *  Packet-mode: each browser→device message is one JSON merge-patch,
 *  each device→browser message is one dump or coalesced patch. */
static constexpr uint16_t STORAGE_CONFIG_PORT = 1;

/** Storage task's ITS aux ports. */
static constexpr uint16_t STORAGE_OP_PORT     = 44;  /* config write op lists → the actor */
static constexpr uint16_t STORAGE_SAVE_PORT   = 43;  /* reserved (was save-now; saves now run on the storage_save worker) */
static constexpr uint16_t STORAGE_CHANGE_PORT = 42;  /* change dispatch on subscriber tasks */

/* ---- Config types ---- */

enum cfg_type_t : uint8_t {
  CFG_INT = 'I',
  CFG_STR = 'S',
};

/* ---- Config API ---- */

/** Create storage task. Call after webInit(). */
void storageInit();

/** Load config: factory defaults from /fixed, then user overrides from /state. */
void storageLoad();

bool   storageExists(const char* key);
int    storageGetInt(const char* key, int def = 0);

/** Whether published UI telemetry (interface stat keys, etc.) has a plausible
 *  reader. A browser pulls these over the web DataChannel, which needs WiFi; an
 *  LCD build reads them for its on-screen panes regardless. On a headless,
 *  WiFi-down node (battery/solar) nothing consumes them, so periodic publishers
 *  can skip the churn. Cheap (RAM-tier reads); call it, don't cache it. */
bool   uiTelemetryWanted();
void   storageGetStr(const char* key, char* out, size_t outLen, const char* def = "");
/** std::string overload — no fixed buffer, no truncation. */
std::string storageGetStr(const char* key, const char* def = "");
void   storageSet(const char* key, int val);
void   storageSet(const char* key, const char* val);
inline void storageSet(const char* key, const std::string& val) { storageSet(key, val.c_str()); }

/* Raw-binary value access, for SDB_DATA fields (and hex-backed flat keys).
 * storageGetData reads with no hex transcode when the key routes to a structured
 * DATA field; `*len` is the buffer capacity in, byte count out (see
 * sdbGetFieldBin). storageSetData carries the bytes as hex through the normal
 * write pipeline (where a string form is needed for dedup/notify/mirror anyway);
 * the store decodes back to raw. */
void   storageSetData(const char* key, const void* data, size_t len);
bool   storageGetData(const char* key, void* out, size_t* len);

/** Set a key only if it does not currently exist. Returns true if written.
 *  Use from module init() to seed config defaults that the module owns. */
bool   storageDefault(const char* key, int val);
bool   storageDefault(const char* key, const char* val);

/** Walk a JSON tree under `prefix` and install only-missing primitive leaves
 *  (each acts like storageDefault). Arrays in the JSON install wholesale only
 *  if the path is absent — never element-wise (would clash with user data).
 *  Existing keys are preserved. nulls in the JSON are skipped.
 *
 *  Wraps the whole walk in storageBegin/End so subscriptions and the WS push
 *  see one coalesced commit. Use to install a module's whole config block:
 *
 *    storageDefaultTree("s.detect", R"({
 *      "motion": {"fps":-2, "pct":5},
 *      "audio":  {"level":500},
 *      "stop_after": 10
 *    })");
 *
 *  The cJSON* form does not take ownership of `json`. Returns true if any
 *  leaf was written. */
bool   storageDefaultTree(const char* prefix, const cJSON* json);
bool   storageDefaultTree(const char* prefix, const char* jsonStr);
/** Set an arbitrary cJSON node (array, object, etc.) at a dot-notation key.
 *  Takes ownership of val — caller must not free it.
 *
 *  **`val` must be a tree this caller built and nothing else holds.** It is
 *  serialized and then `cJSON_Delete`d here, so passing a BORROWED node — one
 *  still attached to another tree, or one the caller frees too — frees a node
 *  its owner still points at. The damage surfaces far away, as a double free
 *  inside whatever deletes that owner later. Pass a fresh node, or
 *  `cJSON_Duplicate` first.
 *
 *  Uses patch/commit: fires subscriptions and WS broadcast. */
void   storageSetTree(const char* key, cJSON* val);
/** Delete a single key via patch/commit. Fires storageSubscribeChanges with val="". */
void   storageUnset(const char* key);
/** Delete a key/subtree directly. Fires storageSubscribeChanges with val="",
 *  the same as storageUnset, and sends a null to the browser mirror.
 *  If the key (or an ancestor of it) names a registered external file
 *  (see storageNewTreeFile), that file is removed and unregistered on the
 *  next flush — so deleting a contact/identity also drops its own .json. */
void   storageDeleteTree(const char* keyOrPrefix);
/** Force an immediate flush of every dirty file and block until it lands.
 *  Before storageInit() has spawned the persist worker (i.e. from the early
 *  spangapInit() foundations) there is nobody to hand the work to, so the
 *  flush runs inline on the caller — same durability, no blocking wait on a
 *  task that does not exist yet. Never call it from the storage task itself. */
void   storageSave();

/** Stop persisting, permanently — the on-disk store is about to be replaced or
 *  destroyed and the in-RAM tree must not land on top of it. One-way: nothing
 *  clears it but a reboot. Every later flush (timer, storageSave, the
 *  storageInit kick) returns without touching the filesystem.
 *
 *  Called by a safe-mode restore or factory reset the moment it commits. It
 *  needs no enforcement in the fs worker and no caller exemption table because
 *  in safe mode nothing else is writing to the state store — see
 *  spangapSafeMode(). */
void   storageStopFlushing();

/** Register a dedicated on-disk file for the subtree at `prefix`, so writes
 *  under it persist to <stateDir>/storage/external/<prefix>.json instead of
 *  bloating root.json (the same mechanism timezones use). Call before writing
 *  the first key under `prefix` — e.g. at contact creation, so a chatty
 *  conversation only rewrites its own small file. Idempotent. The file is
 *  removed + unregistered automatically when `prefix` (or an ancestor) is
 *  passed to storageDeleteTree. Does not evict — the subtree still lives in
 *  cfgRoot and still syncs to the browser. */
void   storageNewTreeFile(const char* prefix);

/* ---- Structured record stores (storage_db.h) ----
 *
 * Move a large homogeneous collection out of the cJSON tree into packed
 * fixed-schema record files, keyed by a dot-path pattern. Callers keep using
 * storageSet/storageGetStr/storageForEach/storageDeleteTree on the same key
 * strings — storage transparently routes matching keys to the record store and
 * synthesizes the same change notifications a cfgRoot write would. See
 * plans/storage-structured-db.md. */

struct sdb_schema;   /* defined in storage_db.h; the owner builds and keeps it alive */

enum storage_db_evict : uint8_t {
  STORAGE_DB_RELOAD,   /* durable: evict idle instances, reload from file on access */
  STORAGE_DB_DROP,     /* ephemeral: hard cap, drop oldest past it (persist off) */
};

struct storage_db_opts {
  const char*       persist = nullptr;  /* file pattern under stateDir with $1.. binds
                                         * (e.g. "lxmf/msgs/$1/$2.db.gz"); null => RAM-only */
  storage_db_evict  evict   = STORAGE_DB_RELOAD;
  uint32_t          cap     = 0;        /* STORAGE_DB_DROP: max live records per instance */
  bool              browserMirror = false;  /* true: a small always-needed collection (a directory
                                             * or catalogue). The browser fetches it once, then the
                                             * device mirrors every change to it — like a cfgRoot
                                             * subtree did. false (default): a body only mirrored
                                             * while its instance is the open one (dcOpenPrefix). */
};

/** Register a structured record store. `keyPattern` is a dot-path with `$`
 *  wildcards that bind per instance (e.g. "s.lxmf.id.$.msgs.$"); the two path
 *  segments after the matched pattern are the record key and the field name.
 *  `schema` must outlive the registration (use a static). Firmware-only:
 *  browsers cannot register stores. Idempotent on `name`. */
void storageStructuredDB(const char* name, const char* keyPattern,
                         const sdb_schema* schema, const storage_db_opts& opts);

/** Delete one whole store instance (its file + resident block), e.g. a whole
 *  conversation. `keyOrPrefix` names the instance prefix (pattern with binds,
 *  no record/field tail). Fires coalesced directory-side notifications via the
 *  caller. No-op if the key doesn't name a structured-DB instance. */
bool storageDbDropInstance(const char* instancePrefix);

/** One-way migration of existing cfgRoot data into the registered record
 *  stores, run once (guarded by <stateDir>/storage/external.old). Packs every
 *  matching subtree into its store, detaches it from cfgRoot, collapses the
 *  legacy externals into root.json, and renames storage/external ->
 *  storage/external.old as a durable done-marker + recovery backup. Subsumes
 *  the legacy monolith split. Call once, from an owner's init, after that
 *  owner has registered its stores (so the schemas exist). Idempotent /
 *  crash-safe: a crash before the rename re-runs it next boot. */
void storageDbMigrate();

/** Migrate ONE registered store's cfgRoot subtree into it, independent of the
 *  global storageDbMigrate() done-marker. For stores added AFTER the initial
 *  monolith split already ran (its `external.old` marker is present), so the
 *  global migrate would early-return and strand their existing cfgRoot data.
 *  Guarded by its own <stateDir>/storage/migrated-<name> marker; packs the
 *  matching subtree, detaches it from cfgRoot, saves, then writes the marker.
 *  No-op for an unregistered or RAM-only (non-persist) store. Idempotent /
 *  crash-safe: a crash before the marker re-runs it next boot. */
void storageDbMigrateStore(const char* name);

/** Begin a transaction. All storageSet/Unset calls accumulate in a patch tree.
 *  storageEnd() commits atomically: one merge, one WS message, subscriptions
 *  fire once per key (final state only). Nestable. */
void   storageBegin();
void   storageEnd();

/** Copy all keys matching srcPrefix to dstPrefix.
 *  e.g., storageCopy("s.camera.", "camera.") copies s.camera.img.quality → camera.img.quality.
 *  If onlyIfTargetKeyExists, only overwrites keys that already exist at the destination.
 *  Uses begin/end internally for atomic commit. */
void   storageCopy(const char* srcPrefix, const char* dstPrefix, bool onlyIfTargetKeyExists = false);

/** Same as storageCopy but merges directly into cfgRoot without firing
 *  subscriptions or WS output. */
void   storageCopyNoNotify(const char* srcPrefix, const char* dstPrefix, bool onlyIfTargetKeyExists = false);
cfg_type_t storageGetType(const char* key);

/** Count consecutive numbered entries (0, 1, 2, ...) under a path.
 *  Works with both JSON arrays and objects with numeric keys.
 *  Prefix should end with dot, e.g., "s.web.map." → checks .0, .1, ... */
int    storageArrayCount(const char* prefix);

/** Call cb for every leaf under prefix. cb runs under the storage lock, so it
 *  may read storage but must not write it — no storageSet/Unset/DeleteTree, no
 *  storageEnd: a write waits on the storage task, which needs this lock to
 *  apply it, and every task touching storage stalls until the write times out.
 *  Collect in cb, write after the walk returns. */
void   storageForEach(const char* prefix, void (*cb)(const char* key, const char* val));
/** storageForEach with cb called after the lock is released, over a copy of the
 *  leaves taken under it: for a cb that writes storage, prints to the CLI, or
 *  waits on another task. Costs the copy, so use storageForEach for a cb that
 *  only reads. */
void   storageForEachUnlocked(const char* prefix, void (*cb)(const char* key, const char* val));

/* ---- read-through providers ----
 *
 * A key namespace answered by a module instead of by the config tree. Use it
 * when a module owns a structure too large, too volatile, or too
 * lock-sensitive to mirror into storage: the reader asks for one key and the
 * module answers it, instead of the module publishing everything ahead of
 * time against the chance that someone asks.
 *
 * Provider namespaces live outside cfgRoot entirely, so they are never saved
 * and never appear in a dump — a provider pages, it does not mirror.
 *
 * Contract on the provider: safe to call from any task, never blocks, never
 * allocates on behalf of the caller. Keys reach it with the registered prefix
 * already removed. */
typedef struct {
    bool (*get)    (const char* key, char* out, size_t outLen);
    bool (*exists) (const char* key);
    void (*forEach)(const char* prefix, void (*cb)(const char*, const char*));
} storage_provider_t;

/** Claim `prefix` (e.g. "rnsd.dir.") for `provider`. `provider` must have
 *  static storage duration. Call once, during init. Returns false if the table
 *  is full or an argument is missing. */
bool storageRegisterProvider(const char* prefix, const storage_provider_t* provider);

/** Hand a raw snapshot to the persist worker, which writes it to `path`
 *  atomically (`<path>.new` + rename) and frees the buffer.
 *
 *  This exists for the task boundary, not for convenience: a flash write stalls
 *  its task for as long as the program windows take, and the tasks that own
 *  large in-RAM structures worth snapshotting (transport, radio) cannot afford
 *  that. Snapshot on your own task — where the structure is consistent by
 *  construction — then hand the bytes here.
 *
 *  `data` must come from gp_alloc/malloc; ownership transfers on success, and
 *  the caller must not touch it afterwards. A second snapshot for the same path
 *  supersedes an unwritten earlier one, so a debouncing caller cannot queue a
 *  backlog. Parent directories are not created. Returns false (and does not
 *  take ownership) only on a null argument. */
bool   storagePersistBlob(const char* path, void* data, size_t len);

/** Output function type for CLI output routing. */
typedef void (*cli_write_fn)(const char* data, size_t len);

void storageList(cli_write_fn write);
void storageRegisterCmds();

/* ---- Config change subscriptions ---- */

/** Callback for config changes. key is the full dot-notation key, val is the new value. */
typedef void (*storage_change_cb_t)(const char* key, const char* val);

/** Subscribe to config changes matching a scope prefix.
 *  Callback fires on the calling task's own stack (via itsPoll).
 *  Scope is prefix-matched: "s.camera.img" matches "s.camera.img.quality", etc.
 *  Empty scope "" matches all changes.
 *  Call from the task that should receive the callback (during init) — NOT
 *  from a task that dies after boot (app_main / an onInit): its subscriptions
 *  are reaped with it and never fire.
 *
 *  onStorageTask=true hosts the callback on the storage machinery instead: it
 *  runs inline at change dispatch, on the storage task (or on the writing task
 *  before storage spawns). This is how a module WITHOUT a long-lived task
 *  reacts to config changes — subscribe from onInit and forget. Contract:
 *  - be quick, never block, and take no lock another task may hold across a
 *    blocking storage write (that deadlocks the actor);
 *  - reads and writes of storage are fine — same-task writes apply inline, so
 *    a subscription cycle recurses: don't build one;
 *  - the callback sees the full value (no cross-task truncation);
 *  - removal works only via storageUnsubscribeCb with the exact cb. */
void storageSubscribeChanges(const char* scope, storage_change_cb_t cb, bool onStorageTask = false);

/** Remove all subscriptions on `scope` registered by the calling task.
 *  Exact-string scope match; pair with storageSubscribeChanges.
 *  A task may hold several subscriptions on one scope — one per module that
 *  watches it — and this drops every one of them, including a module's own
 *  live watch that the caller knows nothing about. Only use it where the
 *  calling task is the scope's sole watcher; otherwise unsubscribe the exact
 *  callback with storageUnsubscribeCb(). */
void storageUnsubscribe(const char* scope);

/** Remove only the subscription on `scope` registered by the calling task with
 *  this exact callback, leaving every other watcher of the scope alone.
 *  Exact-string scope match; pair with storageSubscribeChanges. */
void storageUnsubscribeCb(const char* scope, storage_change_cb_t cb);

/** Convenience: lambda-friendly callback type */
#define ON_CHANGE [](const char* key, const char* val)

/** Subscribe AND apply the current value once, in a single statement:
 *  subscribes like storageSubscribeChanges, then immediately invokes the
 *  body on the calling task with the scope's current value (or "" if unset
 *  / scope is a prefix — handlers normally re-read by `key`). Folds the
 *  boot-apply and the live subscription into one call, which matters because
 *  silent defaults (storageDefault*) don't fire change subscriptions. `key`
 *  and `val` are in scope in the body, same as ON_CHANGE. `scope` is
 *  evaluated more than once — pass a literal. */
#define NOW_AND_ON_CHANGE(scope, ...) do { \
    storage_change_cb_t _naoc = [](const char* key, const char* val) __VA_ARGS__; \
    storageSubscribeChanges((scope), _naoc); \
    _naoc((scope), storageGetStr(scope).c_str()); \
  } while (0)

/** NOW_AND_ON_CHANGE with the subscription hosted on the storage task
 *  (storageSubscribeChanges onStorageTask=true, same contract): the "now"
 *  invocation still runs on the calling task, later changes fire inline at
 *  dispatch. This is the form to use from an onInit — the plain macro's
 *  subscription would die with app_main and never fire again. */
#define NOW_AND_ON_CHANGE_DIRECT(scope, ...) do { \
    storage_change_cb_t _naoc = [](const char* key, const char* val) __VA_ARGS__; \
    storageSubscribeChanges((scope), _naoc, /*onStorageTask=*/true); \
    _naoc((scope), storageGetStr(scope).c_str()); \
  } while (0)

#endif
