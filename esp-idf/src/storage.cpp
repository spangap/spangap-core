/**
 * storage — config store (an ACTOR).
 *
 * Config: cJSON tree in RAM, backed by JSON on /state.
 * WRITES are messages: storageSet and friends serialize the change into an op
 * list and hand it to the storage task, which applies it (build patch tree →
 * RFC 7396 deepMerge into cfgRoot → notify subscribers → save timer) — the
 * message boundary is the transaction, so a list applies atomically. Writes are
 * synchronous (the caller blocks until applied, so read-your-writes holds);
 * when the caller IS the storage task, or storage hasn't spawned yet, the write
 * applies directly (the fast path). READS stay direct under cfgMux.
 *
 * storageBegin()/storageEnd() bracket a task-local op accumulator: the writes
 * between them ship as one atomic message. (Read-your-writes INSIDE an open
 * bracket is gone — reads see committed state, not the bracket's pending ops.)
 *
 * Thread safety: a recursive mutex (cfgMux) guards readers vs the single
 * actor-writer on cfgRoot, plus the externals bookkeeping. The subscription
 * table is storage-task-owned (mutated only via SUB/UNSUB ops), so it never
 * races. There is no write lock and no transaction accumulator any more.
 *
 * Browser config DataChannel (`storage:1`, packet-mode over WebRTC):
 * - Device→browser: full dump on connect, then coalesced merge-patches.
 * - Browser→device: nested JSON merge-patches. null = delete subtree.
 * - Secrets (secrets.*) are never sent to browser and browser writes are ignored.
 *
 * Authentication and BUSY/takeover gating live entirely at the /webrtc
 * signaling WS — by the time a DC arrives here the peer is authenticated.
 */
#include "storage.h"
#include "storage_db.h"
#include "fs.h"
#include "log.h"
#include "cli.h"
#include "its.h"
#include "spangap.h"   /* signalFlagIfWaited — flag waiters woken by any writer */
#include "compat.h"
#include "mem.h"

#include <string>
#include <vector>
#include <deque>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <iterator>
#include <atomic>
#include <algorithm>
#include <functional>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <sys/stat.h>
#include "cJSON.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "miniz.h"        /* ROM tdefl/tinfl — gz-compressed storage files */
#include "esp_rom_crc.h"  /* esp_rom_crc32_le == zlib crc32 for the gzip footer */
#include "storage_rotate.h"

/* ---- External storage files ----
 *
 * /state/storage/<mode>/<key.path>.json holds a sub-tree at the given prefix.
 * The first-level subdir under /state/storage/ is the "mode" — only "external"
 * is used today (own file, lives in cfgRoot at runtime, saved to its own file
 * instead of in root.json). New modes (e.g. "flash-only") can be added later
 * by handling more subdirs in scanExternals(). Drop a file in the build tree
 * and it just appears — no compile-time registration. */
struct external_t {
  std::string prefix;          /* dot-path key prefix, e.g. "s.time.zones" */
  std::string path;            /* on-disk file, e.g. "/state/storage/external/s.time.zones.json" */
  bool        dirty = false;   /* sub-tree at prefix changed since last flush */
  bool        pendingDelete = false; /* file should be removed + unregistered on next flush */
};
static std::vector<external_t> externals;
static bool rootDirty = false;        /* root.json needs rewrite */
/* An unreadable root file could not be set aside at load: nothing may be
 * written over it this boot. */
static bool rootWriteBlocked = false;

/* ---- Config tree state ---- */

static cJSON* cfgRoot = nullptr;        /* committed config (the truth) */
static SemaphoreHandle_t cfgMux = nullptr;  /* recursive mutex: readers vs the single
                                             * actor-writer on cfgRoot, plus externals */

#define CFG_LOCK()   xSemaphoreTakeRecursive(cfgMux, portMAX_DELAY)
#define CFG_UNLOCK() xSemaphoreGiveRecursive(cfgMux)

/* ── phase-0 latency instrumentation (temporary; see plans/storage-needs-work) ─
 * Surface the two ways storage can starve the browser DC's 2 s liveness ping:
 * a CFG_LOCK snapshot hold (whole-tree/subtree cJSON_Duplicate) and an actor
 * poll-loop iteration that runs long (a heavy op-apply, patch serialize, or
 * dump pump). Both warns are self-throttling — they fire only past threshold. */
#define CFG_HOLD_WARN_US    50000    /* 50 ms  — a lock-held duplicate/print   */
#define ACTOR_STALL_WARN_US 250000   /* 250 ms — a single poll-loop iteration  */
#define ACTOR_STALL_LOUD_US 500000   /* > 500 ms: warn; 250-500 ms is debug-only */

static bool savePending = false;
static esp_timer_handle_t saveTimer = nullptr;

/* Save-now semaphores handed to the persist worker by the actor; the worker
 * gives each after a flush completes (storageSave waits on its own). */
static std::vector<SemaphoreHandle_t> pendingSaveSems;

/* ---- Task state ---- */

static TaskHandle_t storageHandle = nullptr;
/* Persist worker: owns the blocking fs writes (writeSettingsFile). The storage
 * task runs itsPoll and must NEVER do fs I/O around its poll loop — each
 * proxyOp parks the caller in xSemaphoreTake(pickupSem, portMAX_DELAY) for the
 * whole op, and writeSettingsFile chains one per dirty external + root.json. On
 * the storage task that blocks its inbox drain → "notify drop … → [storage]"
 * floods (worst with many lxmf externals). So saves run here, off the loop. */
static TaskHandle_t saveWorkerHandle = nullptr;
/* Change-notification dispatch worker: owns the BLOCKING remote-subscriber
 * CHANGED sends (itsSendAuxOwnedByTaskHandle → inboxEnqueue waits up to
 * STORAGE_NOTIFY_TIMEOUT_MS for space in a slow subscriber's inbox). Running
 * that on the storage actor let ONE flooded subscriber stall the actor's own
 * op-inbox drain: every task's port-44 config write then backed up (the "owned
 * aux to port 44 … receiver stuck?" burst — self-sustaining once an unreachable
 * RNS link floods a subscriber). The actor now only BUILDS the per-subscriber
 * buffers (it owns the sub table, iterated on-task, so no race) and hands them
 * here; this worker absorbs the inbox/pickup wait off the poll loop. Mirrors the
 * persist worker: the actor never blocks on a subscriber again. */
static TaskHandle_t notifyWorkerHandle = nullptr;
static int dcHandle = -1;               /* single packet-mode DC client */
/* Outgoing coalescing: the keys changed since the last patch the browser took.
 * A change event only records its key here; values are resolved and the JSON
 * built once per loop pass in dcFlushPatch (see the browser-mirror section). */
static std::unordered_set<std::string> dcDirtyKeys;
/* The dirty set outgrew its ceiling while the browser was not draining, so the
 * incremental mirror is no longer a complete account of what changed. Cleared by
 * the re-dump dcFlushPatch triggers once the client has room again. */
static bool dcMirrorLost = false;
/* The structured-DB instance prefixes the single client currently has "open"
 * (set by a {"fetch":...} request), most recently opened first. Record bodies
 * never ride the connect dump (they aren't in cfgRoot); on fetch we ship the
 * instance's records once, then mirror that instance's live changes as ordinary
 * patches.
 *
 * Several stay open at once because the client keeps what it has already been
 * shipped: a conversation it revisits is still in its mirror, complete and live,
 * so it re-renders instantly instead of asking for a resync that empties the
 * subtree and refills it a chunk at a time. Past DC_OPEN_MAX the least recently
 * opened is dropped AND cleared in the client (dcQueueClear), so "not in the
 * mirror" and "not mirrored live" never disagree — the client refetches it the
 * next time it is opened. */
static constexpr size_t DC_OPEN_MAX = 8;
static std::vector<std::string> dcOpenPrefixes;

/* File I/O moved to fs.cpp/h — unified PSRAM-safe API. */

/* ---- Path navigation ---- */

static bool isAllDigits(const char* s, size_t len) {
  if (len == 0) return false;
  for (size_t i = 0; i < len; i++)
    if (s[i] < '0' || s[i] > '9') return false;
  return true;
}

/** Navigate a cJSON tree by dot-path. Returns the node or NULL.
 *
 *  Segment buffer is sized to 96 chars to accommodate SHA-256 hex segments
 *  (64 chars) that lxmf uses for inbound-message keys, e.g.
 *  `s.lxmf.id.0.msgs.<64-hex>.<field>`. The previous 48-byte cap silently
 *  rejected writes with longer segments — storageSet returned without
 *  setting anything, and inbound LXMs never persisted. Outbound keys (mids
 *  like `o_<ts>_<id>`) escaped notice because they're short. Subscriber
 *  change notifications carry keys at full length (variable-size
 *  messages, see notifyChange); this keeps the path parser from being
 *  the binding constraint. */
static cJSON* navigatePath(cJSON* root, const char* dotPath) {
  if (!root || !dotPath || !*dotPath) return nullptr;
  cJSON* node = root;
  const char* p = dotPath;
  while (*p) {
    const char* dot = strchr(p, '.');
    size_t segLen = dot ? (size_t)(dot - p) : strlen(p);
    if (segLen == 0) { p = dot + 1; continue; }
    char seg[96];
    if (segLen >= sizeof(seg)) {
      /* Used to silently fail and burn cycles in callers (lxmf's inbound
       * msg persistence depended on 64-char SHA-256 hex segments). If you
       * see this warn, bump seg[] and the matching leaf[] buffers above. */
      warn("storage: segment too long in key '%s' (%zu B, max %zu)",
           dotPath, segLen, sizeof(seg) - 1);
      return nullptr;
    }
    memcpy(seg, p, segLen);
    seg[segLen] = '\0';

    if (cJSON_IsArray(node) && isAllDigits(seg, segLen))
      node = cJSON_GetArrayItem(node, atoi(seg));
    else
      node = cJSON_GetObjectItem(node, seg);
    if (!node) return nullptr;
    p = dot ? dot + 1 : p + segLen;
  }
  return node;
}

/** Navigate a cJSON tree, creating intermediate objects as needed.
 *  Returns the parent of the leaf and writes the leaf name to outLeaf. */
static cJSON* navigateOrCreate(cJSON* root, const char* dotPath,
                                char* outLeaf, size_t leafLen) {
  if (!root || !dotPath || !*dotPath) return nullptr;
  cJSON* node = root;
  const char* p = dotPath;
  while (*p) {
    const char* dot = strchr(p, '.');
    size_t segLen = dot ? (size_t)(dot - p) : strlen(p);
    if (segLen == 0) { p = dot + 1; continue; }
    char seg[96];  /* see navigatePath: SHA-256 hex segments are 64 chars */
    if (segLen >= sizeof(seg)) {
      warn("storage: segment too long in key '%s' (%zu B, max %zu)",
           dotPath, segLen, sizeof(seg) - 1);
      return nullptr;
    }
    memcpy(seg, p, segLen);
    seg[segLen] = '\0';

    if (!dot) {
      /* Last segment = leaf name */
      safeStrncpy(outLeaf, seg, leafLen);
      return node;
    }

    cJSON* child = cJSON_GetObjectItem(node, seg);
    if (!child) {
      child = cJSON_CreateObject();
      cJSON_AddItemToObject(node, seg, child);
    } else if (!cJSON_IsObject(child) && !cJSON_IsArray(child)) {
      /* Replace leaf with object (path goes deeper) */
      cJSON_DeleteItemFromObject(node, seg);
      child = cJSON_CreateObject();
      cJSON_AddItemToObject(node, seg, child);
    }
    node = child;
    p = dot + 1;
  }
  return nullptr;
}

/** Resolve a key directly in the committed tree. Reads never consult a pending
 *  patch now (writes are applied by the actor, not accumulated in a tx). */
static cJSON* resolveKey(const char* key) {
  return navigatePath(cfgRoot, key);
}

/** Strip trailing dots from a prefix string. */
static std::string stripDots(const char* s) {
  std::string r(s);
  while (!r.empty() && r.back() == '.') r.pop_back();
  return r;
}

/* ---- Deep merge (RFC 7396, with array-element extension) ---- */

static void deepMerge(cJSON* dst, const cJSON* src);
static bool markExternalsDeletedUnder(const char* keyOrPrefix);  /* defined below */
static void startSaveTimer();                                    /* defined below */
static void routePatchDirty(const cJSON* node, char* path, size_t cap, size_t len);
static bool isSecret(const char* key);
static cfg_type_t inferType(const char* val);                    /* defined below */
static void storageDbFlushDirty();                               /* structured-DB flush (defined below) */

/** True if every (named) child of obj has an all-digits name. Empty objects
 *  return false — we don't want to interpret `{}` as "merge nothing into the
 *  array"; that case never happens for a real edit. */
static bool allNumericKeys(const cJSON* obj) {
  if (!cJSON_IsObject(obj) || !obj->child) return false;
  for (const cJSON* it = obj->child; it; it = it->next) {
    if (!it->string) return false;
    if (!isAllDigits(it->string, strlen(it->string))) return false;
  }
  return true;
}

/** Merge a numeric-keyed object patch into an existing array, element-wise.
 *  patch[i]=null removes the element (subsequent indices shift down — same
 *  semantics as object-key delete). patch[i]=object recursively merges into
 *  the existing element if it's an object, otherwise replaces. patch[i] at
 *  an out-of-bounds index extends the array (padding with null if sparse).
 *
 *  This is what makes `set s.net.wifi.nets.3.pass=foo` work: the patch tree
 *  always builds nested objects (numeric segments become object keys), and
 *  without this routine the existing array would be wholesale replaced. */
static void deepMergeIntoArray(cJSON* dstArr, const cJSON* patchObj) {
  /* Apply deletions first, in descending order, so earlier indices stay valid. */
  std::vector<int> deletions;
  for (const cJSON* it = patchObj->child; it; it = it->next) {
    if (cJSON_IsNull(it)) deletions.push_back(atoi(it->string));
  }
  std::sort(deletions.begin(), deletions.end(), std::greater<int>());
  for (int idx : deletions)
    if (idx >= 0 && idx < cJSON_GetArraySize(dstArr))
      cJSON_DeleteItemFromArray(dstArr, idx);

  for (const cJSON* it = patchObj->child; it; it = it->next) {
    if (cJSON_IsNull(it)) continue;
    int idx = atoi(it->string);
    int sz = cJSON_GetArraySize(dstArr);
    cJSON* dstElem = (idx < sz) ? cJSON_GetArrayItem(dstArr, idx) : nullptr;

    if (cJSON_IsObject(it) && dstElem && cJSON_IsObject(dstElem)) {
      deepMerge(dstElem, it);
    } else if (idx < sz) {
      cJSON_ReplaceItemInArray(dstArr, idx, cJSON_Duplicate(it, true));
    } else {
      while (cJSON_GetArraySize(dstArr) < idx)
        cJSON_AddItemToArray(dstArr, cJSON_CreateNull());
      cJSON_AddItemToArray(dstArr, cJSON_Duplicate(it, true));
    }
  }
}

/** Merge src into dst in place. Objects recurse; arrays receive element-wise
 *  patches when src is a numeric-keyed object; everything else replaces.
 *  null deletes. src is not modified. */
static void deepMerge(cJSON* dst, const cJSON* src) {
  const cJSON* item = src->child;
  while (item) {
    const cJSON* next = item->next;
    const char* name = item->string;
    if (!name) { item = next; continue; }  /* skip unnamed (array elems in wrong context) */

    if (cJSON_IsNull(item)) {
      cJSON_DeleteItemFromObject(dst, name);
    } else if (cJSON_IsObject(item)) {
      cJSON* dstChild = cJSON_GetObjectItem(dst, name);
      if (dstChild && cJSON_IsObject(dstChild)) {
        deepMerge(dstChild, item);
      } else if (dstChild && cJSON_IsArray(dstChild) && allNumericKeys(item)) {
        deepMergeIntoArray(dstChild, item);
      } else {
        if (dstChild) cJSON_DeleteItemFromObject(dst, name);
        cJSON_AddItemToObject(dst, name, cJSON_Duplicate(item, true));
      }
    } else {
      /* Array or primitive: replace entirely */
      cJSON* existing = cJSON_DetachItemFromObject(dst, name);
      if (existing) cJSON_Delete(existing);
      cJSON_AddItemToObject(dst, name, cJSON_Duplicate(item, true));
    }
    item = next;
  }
}

/* ---- Tree walk helpers ---- */

/** Walk all leaves, calling cb(dotKey, valStr) for each.
 *  Uses a fixed char buffer to build dot-paths. */
static void walkLeavesImpl(cJSON* node, char* path, size_t pathSize, size_t pathLen,
                           void (*cb)(const char* key, const char* val, void* ctx),
                           void* ctx) {
  int idx = 0;
  cJSON* item;
  cJSON_ArrayForEach(item, node) {
    char idxBuf[12];
    const char* name = item->string;
    if (!name) { snprintf(idxBuf, sizeof(idxBuf), "%d", idx); name = idxBuf; }
    idx++;

    size_t nameLen = strlen(name);
    size_t dotLen = pathLen > 0 ? 1 : 0;
    size_t newLen = pathLen + dotLen + nameLen;
    if (newLen >= pathSize) continue;
    if (dotLen) path[pathLen] = '.';
    memcpy(path + pathLen + dotLen, name, nameLen + 1);

    if (cJSON_IsObject(item) || cJSON_IsArray(item)) {
      walkLeavesImpl(item, path, pathSize, newLen, cb, ctx);
    } else {
      char valBuf[32];
      const char* val = nullptr;
      if (cJSON_IsString(item))
        val = item->valuestring;
      else if (cJSON_IsNumber(item)) {
        snprintf(valBuf, sizeof(valBuf), "%d", item->valueint);
        val = valBuf;
      }
      if (val) cb(path, val, ctx);
    }
    path[pathLen] = '\0';
  }
}

static void walkLeaves(cJSON* node, const char* prefix,
                       void (*cb)(const char* key, const char* val, void* ctx),
                       void* ctx) {
  char pathBuf[128];
  size_t prefixLen = prefix ? strlen(prefix) : 0;
  if (prefixLen >= sizeof(pathBuf)) return;
  if (prefixLen > 0) memcpy(pathBuf, prefix, prefixLen);
  pathBuf[prefixLen] = '\0';
  walkLeavesImpl(node, pathBuf, sizeof(pathBuf), prefixLen, cb, ctx);
}

/** Walk leaves for CLI output (show / storageList), appending "key = val\n"
 *  lines to `out`. The tree is snapshotted into `out` UNDER CFG_LOCK and the
 *  caller emits `out` only after releasing the lock — a blocking transport
 *  write must never run while CFG_LOCK is held. The CLI's own output drains
 *  over a DataChannel whose consumer (the LCD task) itself takes CFG_LOCK on a
 *  timer (status-bar clock, wifi/battery subscriptions); holding the lock
 *  across the back-pressured send therefore deadlocks the drain and wedges both
 *  tasks into a watchdog reboot once the output is large enough to span a tick. */
static void walkTreeCollect(cJSON* node, const char* prefix, std::string& out) {
  walkLeaves(node, prefix, [](const char* key, const char* val, void* ctx) {
    auto* out = (std::string*)ctx;
    char line[192];
    int n = snprintf(line, sizeof(line), "%s = %s\n", key, val);
    if (n > 0) out->append(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
  }, &out);
}

/** Append one "key = val\n" leaf line (string/number values only) to `out`. */
static void appendLeaf(std::string& out, const char* key, cJSON* node) {
  char vb[32];
  const char* v = nullptr;
  if (cJSON_IsString(node)) v = node->valuestring;
  else if (cJSON_IsNumber(node)) { snprintf(vb, sizeof(vb), "%d", node->valueint); v = vb; }
  if (!v) return;
  char line[192];
  int n = snprintf(line, sizeof(line), "%s = %s\n", key, v);
  if (n > 0) out.append(line, (size_t)(n < (int)sizeof(line) ? n : (int)sizeof(line) - 1));
}

/** Emit a collected multi-line buffer to the CLI with NO lock held, one line
 *  per write() so a packet-mode transport (the DC ports) never sees a body over
 *  its per-message cap. */
static void emitLines(const std::string& out, cli_write_fn write) {
  size_t i = 0, n = out.size();
  while (i < n) {
    size_t nl = out.find('\n', i);
    size_t end = (nl == std::string::npos) ? n : nl + 1;
    write(out.data() + i, end - i);
    i = end;
  }
}

/* ---- Settings file read/write ---- */

static bool isSecret(const char* key) {
  return strncmp(key, "secrets.", 8) == 0;
}

/* The fw.* subtree is immutable firmware identity (CONFIG_SPANGAP_FW_*),
 * synthesized into the browser dump (dcBuildDump) straight from ROM — it
 * never lives in cfgRoot, is never persisted, and is read-only: inbound
 * patches and `set fw.* ...` are rejected. */
static bool isFw(const char* key) {
  return strcmp(key, "fw") == 0 || strncmp(key, "fw.", 3) == 0;
}

/* The `storage.db` structured-DB registry (schemas, patterns) is ephemeral,
 * browser-synced (for record decoding) but FIRMWARE-WRITABLE ONLY — a browser
 * patch must not register a store or make storage create files. Gated like
 * fw.*: skipped on inbound merges. */
static bool isStorageDb(const char* key) {
  return strcmp(key, "storage") == 0 || strncmp(key, "storage.", 8) == 0;
}

/** Read entire file into malloc'd buffer (NUL-terminated). Uses fs API.
 *  Optionally reports the byte length (excluding the NUL) via outLen. */
static char* readFileStr(const char* path, size_t* outLen = nullptr) {
  struct stat st;
  if (fs_stat(path, &st) != 0 || st.st_size <= 0) return nullptr;
  int f = fs_open(path, "rb");
  if (f < 0) return nullptr;
  char* buf = (char*)gp_alloc(st.st_size + 1);
  if (!buf) { fs_close(f); return nullptr; }
  fs_read(buf, 1, st.st_size, f);
  buf[st.st_size] = '\0';
  fs_close(f);
  if (outLen) *outLen = (size_t)st.st_size;
  return buf;
}

/* Flush writes go to flash in chunks this size with a tick's sleep between
 * them. Each flash program/erase op disables the PSRAM cache, and a single
 * large fs_write keeps those windows back-to-back for the whole file — every
 * PSRAM-stack task (the storage actor, rnsd, lxmf, the ifaces) is starved for
 * the duration. A multi-hundred-KB conversation external held the actor deaf
 * for 5+ s: every task's sync port-44 write timed out ("owned aux … receiver
 * stuck?") and the browser's 2 s DC liveness tripped. The inter-chunk tick
 * lets PSRAM-stack tasks drain between windows; a 256 KB file costs ~32 extra
 * ticks on the background flush. */
#define STORAGE_FLUSH_CHUNK 8192

/** storage_rotate.h's file-system adaptor over fs_*. write() is the chunked
 *  writer described above, synced before close so a completed .new is on the
 *  medium before any rename depends on it. */
struct StoreFs {
  bool write(const std::string& p, const void* data, size_t len) {
    int f = fs_open(p.c_str(), "w");
    if (f < 0) return false;
    bool ok = true;
    for (size_t off = 0; off < len; ) {
      size_t n = len - off;
      if (n > STORAGE_FLUSH_CHUNK) n = STORAGE_FLUSH_CHUNK;
      if (fs_write((const char*)data + off, 1, n, f) != n) { ok = false; break; }
      off += n;
      if (off < len) vTaskDelay(1);
    }
    if (ok && fs_sync(f) != 0) ok = false;
    fs_close(f);
    return ok;
  }
  bool exists(const std::string& p) { struct stat st; return fs_stat(p.c_str(), &st) == 0; }
  bool rename(const std::string& a, const std::string& b) { return fs_rename(a.c_str(), b.c_str()) == 0; }
  bool remove(const std::string& p) { return fs_remove(p.c_str()) == 0; }
};

/** Atomic write of `data[len]` to `path` via `<path>.new` + rename. With a
 *  `bak` path the replaced generation moves there (storage_rotate.h). */
static bool atomicWriteFile(const char* path, const void* data, size_t len,
                            const char* bak = nullptr) {
  StoreFs sfs;
  return srot::write(sfs, path, bak ? bak : "", data, len);
}

/* ---- gzip storage files (ROM miniz) ----
 *
 * Storage JSON is persisted gzip-compressed under CONFIG_SPANGAP_STORAGE_GZIP:
 * JSON compresses ~5-10×, and the single fs worker + SD/flash write windows
 * are the system's stall source — a smaller file shortens the blocking write
 * far more than deflate costs on the (background) saving task. Without it
 * (no PSRAM to hold the compressor) files are written plain. Reads accept
 * BOTH <base>.gz and plain <base> (hand-placed files, factory seeds, a backup
 * from the other kind of build), .gz first; a write removes the sibling of the
 * other format so a stale copy can't shadow newer data on the next read.
 *
 * The ROM one-shot entry points (tdefl/tinfl *_mem_to_mem/_to_heap) are
 * deliberately avoided: they place an ~11 KB tinfl_decompressor on the caller
 * stack, or MZ_MALLOC state from the ROM heap — wrong on our 8 KB PSRAM-stack
 * tasks. State is gp_alloc'd (PSRAM) instead: ~160 KB tdefl_compressor per
 * save, ~11 KB tinfl_decompressor per load, both transient. */

#define GZ_HDR_LEN   10
#define GZ_FOOT_LEN  8
/* Fast-and-good-enough deflate: greedy parsing, 32 dictionary probes. JSON
 * still compresses ~5× here at roughly twice the speed of the 128-probe
 * default; the save worker pays the CPU, the fs worker saves the I/O. */
#define GZ_TDEFL_FLAGS (32 | TDEFL_GREEDY_PARSING_FLAG)

#if CONFIG_SPANGAP_STORAGE_GZIP
/** Compress `in[inLen]` into a malloc'd gzip stream. NULL on failure. */
static uint8_t* gzDeflate(const void* in, size_t inLen, size_t* outLen) {
  /* Raw-deflate worst case is a hair over input (stored blocks: 5 B/64 KB);
   * inLen/8 + 192 covers it plus header/footer with a wide margin. */
  size_t cap = GZ_HDR_LEN + GZ_FOOT_LEN + inLen + inLen / 8 + 192;
  uint8_t* out = (uint8_t*)gp_alloc(cap);
  if (!out) return nullptr;
  tdefl_compressor* comp = (tdefl_compressor*)gp_alloc(sizeof(tdefl_compressor));
  if (!comp) { free(out); return nullptr; }

  static const uint8_t hdr[GZ_HDR_LEN] =
      { 0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 0xff };  /* deflate, no name, OS=unknown */
  memcpy(out, hdr, GZ_HDR_LEN);

  size_t inSz = inLen, outSz = cap - GZ_HDR_LEN - GZ_FOOT_LEN;
  tdefl_init(comp, nullptr, nullptr, GZ_TDEFL_FLAGS);
  tdefl_status st = tdefl_compress(comp, in, &inSz,
                                   out + GZ_HDR_LEN, &outSz, TDEFL_FINISH);
  free(comp);
  if (st != TDEFL_STATUS_DONE || inSz != inLen) { free(out); return nullptr; }

  uint32_t crc = esp_rom_crc32_le(0, (const uint8_t*)in, inLen);
  uint32_t isz = (uint32_t)inLen;
  memcpy(out + GZ_HDR_LEN + outSz,     &crc, 4);   /* LE target, direct copy */
  memcpy(out + GZ_HDR_LEN + outSz + 4, &isz, 4);
  *outLen = GZ_HDR_LEN + outSz + GZ_FOOT_LEN;
  return out;
}
#endif

/** Inflate a gzip stream into a malloc'd NUL-terminated string. NULL on any
 *  malformation (bad magic, truncation, CRC mismatch, size lie), and NULL
 *  with *oom set when a buffer could not be allocated (no verdict). */
static char* gzInflate(const uint8_t* gz, size_t n, bool* oom = nullptr) {
  if (oom) *oom = false;
  if (n < GZ_HDR_LEN + GZ_FOOT_LEN || gz[0] != 0x1f || gz[1] != 0x8b || gz[2] != 8)
    return nullptr;
  uint8_t flg = gz[3];
  size_t off = GZ_HDR_LEN;
  if (flg & 0x04) {                       /* FEXTRA */
    if (off + 2 > n) return nullptr;
    uint16_t xlen; memcpy(&xlen, gz + off, 2);
    off += 2 + xlen;
  }
  if (flg & 0x08) {                       /* FNAME: NUL-terminated */
    while (off < n && gz[off]) off++;
    off++;
  }
  if (flg & 0x10) {                       /* FCOMMENT */
    while (off < n && gz[off]) off++;
    off++;
  }
  if (flg & 0x02) off += 2;               /* FHCRC */
  if (off + GZ_FOOT_LEN > n) return nullptr;

  uint32_t crc, isz;
  memcpy(&crc, gz + n - 8, 4);
  memcpy(&isz, gz + n - 4, 4);
  /* Sanity bound: storage files are hundreds of KB; a multi-MB ISIZE means
   * corruption — don't let a flipped bit demand a 4 GB allocation. */
  if (isz > 8 * 1024 * 1024) return nullptr;

  char* out = (char*)gp_alloc((size_t)isz + 1);
  if (!out) { if (oom) *oom = true; return nullptr; }
  tinfl_decompressor* inf = (tinfl_decompressor*)gp_alloc(sizeof(tinfl_decompressor));
  if (!inf) { free(out); if (oom) *oom = true; return nullptr; }

  size_t inSz = n - off - GZ_FOOT_LEN, outSz = isz;
  tinfl_init(inf);
  tinfl_status st = tinfl_decompress(inf, gz + off, &inSz,
                                     (mz_uint8*)out, (mz_uint8*)out, &outSz,
                                     TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  free(inf);
  if (st != TINFL_STATUS_DONE || outSz != isz ||
      esp_rom_crc32_le(0, (const uint8_t*)out, outSz) != crc) {
    free(out);
    return nullptr;
  }
  out[outSz] = '\0';
  return out;
}

/** Read a storage JSON file: try `<path>.gz` first, then plain `<path>`.
 *  `path` is always the base .json path — callers never name the .gz. */
static char* readJsonFile(const char* path) {
  std::string gzPath = std::string(path) + ".gz";
  size_t n = 0;
  char* raw = readFileStr(gzPath.c_str(), &n);
  if (raw) {
    char* text = gzInflate((const uint8_t*)raw, n);
    free(raw);
    if (text) return text;
    warn("storage: corrupt %s, trying plain\n", gzPath.c_str());
  }
  return readFileStr(path);
}

/** Write a storage JSON file: gzip to `<path>.gz` (atomic) under
 *  CONFIG_SPANGAP_STORAGE_GZIP, plain `<path>` without it or if compression
 *  fails. On success remove the other-format sibling so a stale copy can't
 *  shadow this write on the next read. */
static bool atomicWriteJsonFile(const char* path, const char* text,
                                const char* bakBase = nullptr) {
  std::string gzPath = std::string(path) + ".gz";
  std::string bakGz  = bakBase ? std::string(bakBase) + ".gz" : std::string();
#if CONFIG_SPANGAP_STORAGE_GZIP
  size_t gzLen = 0;
  uint8_t* gz = gzDeflate(text, strlen(text), &gzLen);
  if (gz) {
    bool ok = atomicWriteFile(gzPath.c_str(), gz, gzLen,
                              bakBase ? bakGz.c_str() : nullptr);
    free(gz);
    if (ok) { fs_remove(path); return true; }
    return false;
  }
  warn("storage: gzip failed, writing %s uncompressed\n", path);
#endif
  if (!atomicWriteFile(path, text, strlen(text), bakBase)) return false;
  if (bakBase) fs_rename(gzPath.c_str(), bakGz.c_str());   /* no-op when absent */
  fs_remove(gzPath.c_str());
  return true;
}

/** Resolve a prefix-or-leaf path inside an object. Returns the parent of the
 *  leaf and writes the leaf name to `outLeaf`. Used to (de)attach an
 *  external sub-tree. Returns nullptr if the path is empty/invalid. */
static cJSON* navigateLeaf(cJSON* root, const char* dotPath,
                           char* outLeaf, size_t leafLen) {
  if (!root || !dotPath || !*dotPath) return nullptr;
  cJSON* node = root;
  const char* p = dotPath;
  for (;;) {
    const char* dot = strchr(p, '.');
    size_t segLen = dot ? (size_t)(dot - p) : strlen(p);
    if (segLen == 0) return nullptr;
    if (segLen >= 96) {
      warn("storage: segment too long in key '%s' (%zu B, max 95)",
           dotPath, segLen);
      return nullptr;
    }
    if (!dot) {
      memcpy(outLeaf, p, segLen);
      outLeaf[segLen] = '\0';
      return node;
    }
    char seg[96];  /* see navigatePath */
    memcpy(seg, p, segLen);
    seg[segLen] = '\0';
    node = cJSON_GetObjectItem(node, seg);
    if (!node) return nullptr;
    p = dot + 1;
  }
}

/** Detach all external sub-trees from cfgRoot, run `fn`, then reattach.
 *  Used so the root.json snapshot omits external blobs without copying
 *  the whole tree first. Caller holds CFG_LOCK. */
static void withExternalsDetached(std::function<void()> fn) {
  struct save_t { cJSON* parent; std::string leaf; cJSON* item; };
  std::vector<save_t> saved;
  for (auto& ext : externals) {
    /* A pendingDelete external is no longer a real external — whatever still
     * lives at its prefix must persist via root.json (this is what lets the
     * lxmf monolith split move contacts/identity into root.json while the
     * conversation subtrees leave through their own — detached — externals).
     * For storageDeleteTree-marked entries the subtree is already gone from
     * cfgRoot, so skipping is a no-op there. */
    if (ext.pendingDelete) continue;
    char leaf[96];  /* see navigatePath */
    cJSON* parent = navigateLeaf(cfgRoot, ext.prefix.c_str(), leaf, sizeof(leaf));
    if (!parent) continue;
    cJSON* item = cJSON_DetachItemFromObject(parent, leaf);
    if (item) saved.push_back({parent, leaf, item});
  }
  fn();
  /* Reattach in reverse order — preserves original child positions
   * if multiple externals share a parent. */
  for (auto it = saved.rbegin(); it != saved.rend(); ++it)
    cJSON_AddItemToObject(it->parent, it->leaf.c_str(), it->item);
}

/** Serialize one external's sub-tree at its prefix to its own file.
 *
 *  Only the cJSON_Duplicate snapshot holds CFG_LOCK; serialization runs
 *  lock-free (the dump-builder shape). Printing a large conversation external
 *  under the lock blocked the actor's storageApplyOps — and with it the
 *  port-44 op drain and the browser ping→pong — for the whole serialize.
 *  Unformatted: nothing on-device reads these files by eye, and the compact
 *  form shrinks the flash write (fewer PSRAM-cache-disable windows). */
/* Slowest single file of the current flush — what turns "the flush took 400ms"
 * into a path you can act on. */
static char     g_flushWorstPath[72];
static uint32_t g_flushWorstMs;
static void flushNoteFile(const char* path, int64_t us) {
  uint32_t ms = (uint32_t)(us / 1000);
  if (ms <= g_flushWorstMs) return;
  g_flushWorstMs = ms;
  snprintf(g_flushWorstPath, sizeof(g_flushWorstPath), "%s", path ? path : "?");
}

static void writeExternalFile(const external_t& ext) {
  int64_t t0 = esp_timer_get_time();
  CFG_LOCK();
  cJSON* node = navigatePath(cfgRoot, ext.prefix.c_str());
  cJSON* snap = node ? cJSON_Duplicate(node, true) : nullptr;
  CFG_UNLOCK();
  int64_t held = esp_timer_get_time() - t0;
  if (held > CFG_HOLD_WARN_US)
    warn("CFG_LOCK hold %lldms: dup external %s\n", held / 1000, ext.prefix.c_str());
  if (!snap) return;
  char* text = cJSON_PrintUnformatted(snap);
  cJSON_Delete(snap);
  if (!text) return;
  {
    int64_t t0 = esp_timer_get_time();
    atomicWriteJsonFile(ext.path.c_str(), text);
    flushNoteFile(ext.path.c_str(), esp_timer_get_time() - t0);
  }
  cJSON_free(text);
}

/* The non-external config tree lives at <stateDir>/storage/root.json,
 * alongside the per-prefix blobs in <stateDir>/storage/external/ — so
 * everything persisted is under storage/. */
#define ROOT_JSON_PATH "/storage/root.json"
/* The previous root.json generation, in a directory of its own so damage to
 * storage/ itself does not take both generations (storage_rotate.h). */
#define ROOT_BAK_DIR   "/storage.bak"
#define ROOT_BAK_PATH  ROOT_BAK_DIR "/root.json"
/* Unreadable root files kept aside per name (<file>.unreadable-1..N). */
#define ROOT_UNREADABLE_KEEP 3

/** Write root.json (cfgRoot minus external sub-trees).
 *  Same lock discipline as writeExternalFile: snapshot under CFG_LOCK,
 *  serialize lock-free, compact form. */
static void writeSettingsFileOnly() {
  if (rootWriteBlocked) {
    static bool said = false;
    if (!said) err("storage: root.json NOT written this boot — an unreadable root "
                   "file could not be set aside and is kept as-is\n");
    said = true;
    return;
  }
  cJSON* out = cJSON_CreateObject();
  if (!out) return;
  int64_t t0 = esp_timer_get_time();
  CFG_LOCK();
  withExternalsDetached([&]() {
    cJSON* s = cJSON_GetObjectItem(cfgRoot, "s");
    cJSON* sec = cJSON_GetObjectItem(cfgRoot, "secrets");
    if (s)   cJSON_AddItemToObject(out, "s",       cJSON_Duplicate(s, true));
    if (sec) cJSON_AddItemToObject(out, "secrets", cJSON_Duplicate(sec, true));
  });
  CFG_UNLOCK();
  int64_t held = esp_timer_get_time() - t0;
  if (held > CFG_HOLD_WARN_US)
    warn("CFG_LOCK hold %lldms: dup root.json\n", held / 1000);
  char* text = cJSON_PrintUnformatted(out);
  cJSON_Delete(out);
  if (!text) return;
  {
    int64_t t0 = esp_timer_get_time();
    atomicWriteJsonFile(fsStatePath(ROOT_JSON_PATH).c_str(), text,
                      fsStatePath(ROOT_BAK_PATH).c_str());
    flushNoteFile(ROOT_JSON_PATH, esp_timer_get_time() - t0);
  }
  cJSON_free(text);
}

/* One-way flush stop (storageStopFlushing). A safe-mode restore or factory
 * reset raises it the moment it commits: the store on disk is about to be
 * replaced or erased, and the in-RAM tree must not be written back on top of
 * the restored files or into a partition mid-wipe. Checked at the single choke
 * point every flush passes through. */
static volatile bool flushStopped = false;

void storageStopFlushing() {
  flushStopped = true;
  info("storage: flushing stopped for the rest of this boot\n");
}

static void writeSettingsFile() {
  if (flushStopped) return;
  /* Order is load-bearing for crash safety: write dirty externals, then
     root.json, and only THEN remove pendingDelete files — data must never be
     deleted before its replacement is durable. The lxmf monolith split leans
     on this: its conversations flush to per-conv files, its remainder to
     root.json (withExternalsDetached skips pendingDelete), and the monolith
     file is removed last; a crash anywhere in between leaves the monolith on
     disk and the split simply re-runs next boot (per-conv files, being the
     deeper prefixes, load after it and win).

     Index-walk re-checking size() each step so a concurrent storageNewTreeFile
     push_back can't invalidate us; fs I/O stays OUTSIDE CFG_LOCK (writeExternalFile
     snapshots under the lock then writes lock-free), matching prior behaviour. */
  /* Clear the pending flag up front (not at the end): a write that dirties state
     while this flush is in flight then re-arms the timer via startSaveTimer, so
     its change flushes next window instead of waiting for an unrelated later
     write to re-arm. */
  savePending = false;
  for (size_t i = 0; ; ) {
    bool doWrite = false;
    external_t work;
    CFG_LOCK();
    if (i >= externals.size()) { CFG_UNLOCK(); break; }
    external_t& ext = externals[i];
    if (ext.dirty && !ext.pendingDelete) {
      ext.dirty = false;
      work.prefix = ext.prefix;
      work.path   = ext.path;
      doWrite = true;
    }
    i++;
    CFG_UNLOCK();
    if (doWrite) writeExternalFile(work);
  }

  if (rootDirty) {
    writeSettingsFileOnly();
    rootDirty = false;
  }

  /* Structured-DB instances: independent per-conversation files, same
   * snapshot-under-lock / write-lock-free discipline as externals. */
  storageDbFlushDirty();

  /* Deletes last (see above). Erase re-checks from index 0 each round since
     the erase shifts the vector. */
  for (;;) {
    external_t work;
    bool doDelete = false;
    CFG_LOCK();
    for (size_t i = 0; i < externals.size(); i++) {
      if (externals[i].pendingDelete) {
        work.path = externals[i].path;
        externals.erase(externals.begin() + i);
        doDelete = true;
        break;
      }
    }
    CFG_UNLOCK();
    if (!doDelete) break;
    fs_remove(work.path.c_str());
    fs_remove((work.path + ".gz").c_str());
  }
  /* savePending was cleared at the top so mid-flush changes re-arm the timer. */
}

static void writePendingBlobs();

/* Persist worker loop: block until poked, then flush. ulTaskNotifyTake(pdTRUE)
 * coalesces any pokes that arrived during a flush into one extra pass. Not an
 * ITS task — blocking on fs I/O here harms nothing. */
/* A flush is the other half of the actor's stall report. The actor can only
 * ever say "I was blocked and it was not my op path"; this says by what.
 *
 * Read the figure as an UPPER BOUND on a freeze, never a measurement of one.
 * Only the flash erase/program windows inside a flush suspend both cores'
 * cache; the rest is LittleFS bookkeeping and VFS overhead running normally on
 * this worker, which blocks nobody. "flush 300ms" does not mean the device
 * stopped for 300 ms, and reading it that way turns routine writes into
 * suspects.
 *
 * Two thresholds, because a flush worth SEEING and a flush worth WORRYING about
 * are different lengths. Below the first a flush cannot account for a reported
 * stall even if every microsecond of it were a freeze, so it is not logged at
 * all; between them it is a fact about a slow write and rides `info`; at or past
 * the second it is long enough to be the answer to somebody's stall report, and
 * only then is it a warning. Routine writes on a busy filesystem cross the first
 * line all the time, and a log that calls each of them a warning trains the
 * reader to skip the one that mattered. */
#define FLUSH_SLOW_MS 250
#define FLUSH_WARN_MS 500

static void saveWorkerFn(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    int64_t flushT0 = esp_timer_get_time();
    g_flushWorstMs = 0; g_flushWorstPath[0] = '\0';
    writePendingBlobs();
    int64_t flushBlobs = esp_timer_get_time();
    writeSettingsFile();
    int64_t flushEnd = esp_timer_get_time();
    const int64_t flushMs = (flushEnd - flushT0) / 1000;
    /* One sentence, two levels — written once so the two can never drift apart
     * and a reader grepping the shape finds every flush that crossed the floor.
     * The log macros take the level from their own name, so the choice is here
     * rather than in a variable. */
#define FLUSH_FMT  "flush %lldms (blobs=%lldms files=%lldms) worst=%s@%ums"
#define FLUSH_ARGS flushMs, (flushBlobs - flushT0) / 1000, \
                   (flushEnd - flushBlobs) / 1000, \
                   g_flushWorstPath[0] ? g_flushWorstPath : "-", \
                   (unsigned)g_flushWorstMs
    if      (flushMs >= FLUSH_WARN_MS) warn(FLUSH_FMT, FLUSH_ARGS);
    else if (flushMs >= FLUSH_SLOW_MS) info(FLUSH_FMT, FLUSH_ARGS);
#undef FLUSH_FMT
#undef FLUSH_ARGS
    /* Release any save-now semaphores queued by SAVE ops while we flushed. */
    CFG_LOCK();
    std::vector<SemaphoreHandle_t> sems = std::move(pendingSaveSems);
    pendingSaveSems.clear();
    CFG_UNLOCK();
    for (auto s : sems) if (s) xSemaphoreGive(s);
  }
}

/* Poke the persist worker. Before storageInit() spawns it this is a no-op by
 * design: early dirt stays marked and storageInit's own kick flushes it once
 * the worker exists. Nothing here may do fs I/O — the save timer fires this
 * from the esp_timer task. */
static void requestSave() {
  if (saveWorkerHandle) xTaskNotifyGive(saveWorkerHandle);
}

/* ---- opaque blob persistence ----
 *
 * Snapshots handed over by storagePersistBlob, written on the persist worker.
 * One pending snapshot per path: a newer one replaces an unwritten older one,
 * which is what makes a debouncing producer safe to leave unthrottled. */
struct blob_job_t { std::string path; void* data; size_t len; };
static std::vector<blob_job_t> pendingBlobs;   /* guarded by CFG_LOCK */

bool storagePersistBlob(const char* path, void* data, size_t len) {
  if (!path || !data) return false;
  CFG_LOCK();
  bool replaced = false;
  for (auto& j : pendingBlobs) {
    if (j.path == path) {
      free(j.data);
      j.data = data;
      j.len  = len;
      replaced = true;
      break;
    }
  }
  if (!replaced) pendingBlobs.push_back({ path, data, len });
  CFG_UNLOCK();
  requestSave();
  return true;
}

static void writePendingBlobs() {
  std::vector<blob_job_t> jobs;
  CFG_LOCK();
  jobs = std::move(pendingBlobs);
  pendingBlobs.clear();
  CFG_UNLOCK();
  for (auto& j : jobs) {
    int64_t t0 = esp_timer_get_time();
    if (!atomicWriteFile(j.path.c_str(), j.data, j.len))
      warn("storage: blob write %s failed\n", j.path.c_str());
    flushNoteFile(j.path.c_str(), esp_timer_get_time() - t0);
    free(j.data);
  }
}

static void saveTimerCb(void* /*arg*/) {
  requestSave();
}

static void startSaveTimer() {
  if (!saveTimer) {
    esp_timer_create_args_t args = {};
    args.callback = saveTimerCb;
    args.name = "storage_save";
    esp_timer_create(&args, &saveTimer);
  }
  /* Arm ONCE: the first unsaved change starts the clock; later changes ride the
     same window and must NOT reset it. Resetting on every write (the old
     behaviour) starves the flush on a busy device — background traffic (rnsd
     link stats, the announce catalogue, lxmf stats, per-message directory
     bumps) writes more often than flash_delay, so the deadline was pushed out
     forever and nothing ever persisted despite ample wall-clock time. Arm-once
     guarantees a flush within flash_delay of the first dirty write while still
     coalescing the whole window into one rewrite. `savePending` is cleared at
     the start of writeSettingsFile, so a change during a flush re-arms. */
  if (savePending) return;
  esp_timer_stop(saveTimer);   /* clear any stale arm left by a direct requestSave; harmless if idle */
  int delaySec = storageGetInt("s.storage.flash_delay", 60);
  if (delaySec < 1) delaySec = 1;
  esp_timer_start_once(saveTimer, (int64_t)delaySec * 1000000);
  savePending = true;
}

/* ---- Config change subscriptions ---- */

/* A full mesh + IP + LCD image registers ~135 subscriptions before the settings
 * UI binds a single row, so the table has to clear that with room for the
 * per-widget binds a settings page adds. One row is ~36 B of static DRAM, which
 * is why a chip without PSRAM keeps a smaller table (SPANGAP_STORAGE_MAX_SUBS). */
#define STORAGE_MAX_SUBS     CONFIG_SPANGAP_STORAGE_MAX_SUBS
/* STORAGE_CHANGE_PORT in storage.h */

struct storage_sub_t {
  TaskHandle_t        task;    /* nullptr for direct rows (and for dead owners) */
  storage_change_cb_t cb;
  std::string         scope;   /* unbounded — lxmf's 64-hex segments fit now */
  bool                direct;  /* run cb inline at dispatch instead of messaging a task */
};

/* The subscription table is OWNED BY THE STORAGE ACTOR: it is only ever mutated
 * on the storage task (via SUB/UNSUB ops) or at boot before the task spawns, so
 * the old unguarded subCount++ race is gone by construction. */
static storage_sub_t subs[STORAGE_MAX_SUBS];
static int           subCount = 0;

/* ========================================================================
 * The storage actor
 *
 * All config WRITES funnel through a serialized op list applied by
 * storageApplyOps on the storage task; READS stay direct under cfgMux. A write
 * either applies directly (FAST PATH, D1: the caller IS the storage task, or
 * storage hasn't spawned yet) or is sent to the storage task as one aux message
 * and the caller blocks until applied (sync write — read-your-writes holds).
 * The message boundary is the transaction: a whole op list applies atomically.
 *
 * Op format (one heap block, freeable with a single free()):
 *   [u8 flags][op]*          flags bit0 = SILENT (suppress subscriptions)
 *   'S' SET     key\0 vtype value      vtype 'I': int32 LE
 *   'D' DELETE  key\0                        'S': u32 len + bytes (string)
 *   'd' DEFAULT key\0 vtype value            'J': u32 len + printed JSON (subtree)
 *   '+' SUB     scope\0 cb(void*)
 *   '#' SUBD    scope\0 cb(void*)      direct: cb runs inline at dispatch
 *   '-' UNSUB   scope\0 cb(void*)      cb NULL = all of sender's subs on scope
 *   'W' SAVE    sem(SemaphoreHandle_t)
 * Keys/scopes are NUL-terminated and unbounded. The whole list is validated
 * before anything is applied; a malformed list is rejected whole.
 * ===================================================================== */

#define STORAGE_OP_PORT 44    /* aux port on the storage task carrying op lists */
#define OP_F_SILENT     0x01

/* ---- op encoding (append to a std::string buffer) ---- */
static inline void opPutStr(std::string& b, const char* s) { b.append(s ? s : ""); b.push_back('\0'); }
static inline void opPutU32(std::string& b, uint32_t v) { b.append((const char*)&v, sizeof(v)); }
static inline void opPutPtr(std::string& b, const void* p) { b.append((const char*)&p, sizeof(p)); }

/* opcode is 'S' (SET) or 'd' (DEFAULT). */
static void opAppendKV(std::string& b, char opcode, const char* key, const char* val) {
  b.push_back(opcode); opPutStr(b, key);
  if (inferType(val) == CFG_INT) {
    b.push_back('I'); int32_t v = atoi(val); b.append((const char*)&v, 4);
  } else {
    uint32_t n = (uint32_t)strlen(val); b.push_back('S'); opPutU32(b, n); b.append(val, n);
  }
}
static void opAppendKVInt(std::string& b, char opcode, const char* key, int val) {
  b.push_back(opcode); opPutStr(b, key); b.push_back('I'); int32_t v = val; b.append((const char*)&v, 4);
}
static void opAppendKVJson(std::string& b, char opcode, const char* key, const char* json, size_t jlen) {
  b.push_back(opcode); opPutStr(b, key); b.push_back('J'); opPutU32(b, (uint32_t)jlen); b.append(json, jlen);
}
static void opAppendDelete(std::string& b, const char* key) { b.push_back('D'); opPutStr(b, key); }

/* ---- per-task bracket accumulator (storageBegin/End sugar, D4) ---- */
struct op_accum_t { TaskHandle_t task; std::string ops; int depth; bool silent; volatile bool active; };
#define STORAGE_MAX_ACCUM 24
static op_accum_t   accums[STORAGE_MAX_ACCUM];
static portMUX_TYPE accumMux = portMUX_INITIALIZER_UNLOCKED;

static op_accum_t* accumFind(TaskHandle_t t) {
  for (int i = 0; i < STORAGE_MAX_ACCUM; i++)
    if (accums[i].active && accums[i].task == t) return &accums[i];
  return nullptr;
}
static op_accum_t* accumFindOrCreate(TaskHandle_t t) {
  op_accum_t* e = accumFind(t);
  if (e) return e;
  portENTER_CRITICAL(&accumMux);
  e = accumFind(t);
  if (!e) for (int i = 0; i < STORAGE_MAX_ACCUM; i++) {
    if (!accums[i].active) { accums[i].task = t; accums[i].depth = 0; accums[i].silent = false;
                             accums[i].active = true; e = &accums[i]; break; }
  }
  portEXIT_CRITICAL(&accumMux);
  return e;
}

/* ---- subscription table mutation (storage-task-owned; under CFG_LOCK) ---- */

/* Vacate row i by swapping the last row down over it, then release what the
 * vacated tail slot holds — a swapped-out std::string keeps its heap buffer
 * otherwise, so the table would hoard one allocation per scope it has ever
 * carried. Row i now holds what was the last row, so a caller scanning forward
 * must re-examine i rather than advance past it. */
static void subDrop(int i) {
  if (i != subCount - 1) subs[i] = subs[subCount - 1];
  subCount--;
  subs[subCount].task   = nullptr;
  subs[subCount].cb     = nullptr;
  subs[subCount].direct = false;
  std::string().swap(subs[subCount].scope);
}

/* Reclaim every row whose owner task is gone (handle nulled by
 * storageOnTaskDeath, which may not free anything itself). Runs on the storage
 * task, so freeing the scope string here is safe. Called before every append,
 * which is what makes a dead owner's slot free capacity instead of a permanent
 * hole: without it a task that subscribes, dies and is respawned — an lcd page
 * task, a per-connection worker, anything subscribing from main_task before
 * app_main returns — burns a slot per generation until the table fills and
 * whichever module inits last silently loses all of its subscriptions. */
static void subReap() {
  for (int i = 0; i < subCount; ) {
    if (!subs[i].task && !subs[i].direct) subDrop(i);   /* direct rows have no owner task */
    else i++;
  }
}

static void subAdd(TaskHandle_t task, storage_change_cb_t cb, const char* scope, bool direct) {
  const char* sc = scope ? scope : "";
  subReap();   /* the table holds live owners only */
  /* Idempotent: re-subscribing the same (task, scope, cb) is a no-op, not a new
   * row. A captureless ON_CHANGE lambda has a stable function pointer per site,
   * so this triple identifies one subscription exactly. Without this, any caller
   * that re-runs a subscribe on a repeating event — a program layer rebuilt
   * after eviction, a handler re-entered on wake — appends a duplicate every
   * time until the table fills and real subscriptions are silently dropped
   * ("subscription table full"). Generalises the hand-rolled !have guard in
   * lcd_settings.cpp so no caller has to remember it. Reaping first is what
   * keeps this exact: a dead row's handle is null, so it can never match a live
   * task — but a respawned task can be handed the freed TCB's address, and the
   * row it would have matched is gone by here. */
  for (int i = 0; i < subCount; i++)
    if (subs[i].task == task && subs[i].cb == cb && subs[i].scope == sc &&
        subs[i].direct == direct) return;
  if (subCount >= STORAGE_MAX_SUBS) {
    /* Name the scope and the count: a dropped subscription is otherwise
     * indistinguishable from a module that never subscribed at all — the
     * feature is simply inert for the rest of the boot. */
    warn("storage: subscription table full (%d/%d) — dropped \"%s\"\n",
         subCount, STORAGE_MAX_SUBS, sc);
    return;
  }
  subs[subCount].task = task; subs[subCount].cb = cb; subs[subCount].scope = sc;
  subs[subCount].direct = direct;
  subCount++;
}
static void subRemove(TaskHandle_t task, storage_change_cb_t cb, const char* scope) {
  for (int i = 0; i < subCount; ) {
    /* Direct rows have no owner task; they are removable only by explicit cb
     * (per-site-unique function pointer), never by a cb=NULL scope sweep —
     * that would nuke other modules' direct watches on the same scope. */
    bool owner = subs[i].direct ? (cb != nullptr) : (subs[i].task == task);
    bool match = owner &&
                 (scope == nullptr || subs[i].scope == scope) &&
                 (cb == nullptr || subs[i].cb == cb);
    if (match) subDrop(i);
    else i++;
  }
}

/* Task-death cleanup. Called from ITS's vTaskPreDeletionHook (the one global
 * task-deletion hook) in a scheduler critical section — so NO locks/alloc/
 * logging, and no concurrent subAdd/subRemove (scheduler suspended). Null the
 * owner handle of any subscription on the dead task so notifyChange stops trying
 * to deliver to a freed TCB: a notify into a dead handle is a UAF, and reading
 * its name for the warn() reads freed memory ("notify drop → [garbage]"). The
 * null handle is the only thing this hook may do: freeing the row's scope string
 * here would allocate inside a critical section. The row is reclaimed by the
 * next subAdd's subReap(), on the storage task where freeing is safe. Canonical
 * case: a module that subscribed from main_task during init, which then
 * self-deletes when app_main returns. */
extern "C" void storageOnTaskDeath(void* tcb) {
  TaskHandle_t dead = (TaskHandle_t)tcb;
  for (int i = 0; i < subCount; i++)
    if (subs[i].task == dead) subs[i].task = nullptr;
}

/* Collect every changed leaf in the patch as {key, printed-value} (deletes →
 * empty value), replacing the inline firePatchSubscriptions walk. */
static void collectChanges(cJSON* node, char* path, size_t pathSize, size_t pathLen,
                           std::vector<std::pair<std::string,std::string>>& out) {
  int idx = 0;
  cJSON* item;
  cJSON_ArrayForEach(item, node) {
    char idxBuf[12];
    const char* name = item->string;
    if (!name) { snprintf(idxBuf, sizeof(idxBuf), "%d", idx); name = idxBuf; }
    idx++;
    size_t nameLen = strlen(name);
    size_t dotLen = pathLen > 0 ? 1 : 0;
    size_t newLen = pathLen + dotLen + nameLen;
    if (newLen >= pathSize) continue;
    if (dotLen) path[pathLen] = '.';
    memcpy(path + pathLen + dotLen, name, nameLen + 1);

    if (cJSON_IsNull(item))        out.emplace_back(path, "");
    else if (cJSON_IsObject(item)) collectChanges(item, path, pathSize, newLen, out);
    else if (cJSON_IsArray(item))  out.emplace_back(path, "");
    else if (cJSON_IsString(item)) out.emplace_back(path, item->valuestring);
    else if (cJSON_IsNumber(item)) { char vb[32]; snprintf(vb, sizeof(vb), "%d", item->valueint); out.emplace_back(path, vb); }

    path[pathLen] = '\0';
  }
}

/* Sanitized, length-capped preview of a value for the serial log. Storage
 * values can be arbitrary attacker-influenced bytes (e.g. a fetched NomadNet
 * page in nomad.page.body) carrying raw control/escape sequences. Echoing
 * those verbatim lets a remote page drive the operator's terminal — a query
 * sequence (cursor/DSR) makes the terminal reply, and that reply lands on the
 * CLI prompt. Fold C0 controls + DEL to '.' (matches nomad's logPage) and cap
 * the length so a multi-KB page can't flood the log. UTF-8 (>=0x80) is kept. */
static std::string logSafe(const char* s, size_t cap = 96) {
  std::string r;
  for (size_t i = 0; s[i] && i < cap; i++) {
    uint8_t c = (uint8_t)s[i];
    r += (c < 0x20 || c == 0x7f) ? '.' : (char)c;
  }
  if (s[r.size()]) r += "…";
  return r;
}

/* Deliver one change to every matching subscriber. The storage task's own subs
 * (the "" browser-sync) are invoked DIRECTLY — no self-send, and since the DC
 * handler re-reads by key the value isn't copied (D6). Remote subscribers get a
 * variable-length CHANGED message {cb, key\0, val\0}, bounded send (D2). */
/* Cross-task notifies carry at most this much of the VALUE. Notifications
 * are change SIGNALS, not value transport: a handler that needs the full
 * value re-reads storage by key (they all do for large values). Without the
 * cap, a big write (a Nomad page body) made the notify exceed subscriber
 * inbox guards and got dropped ("notify drop ... → [lcd]") — and copying
 * kilobytes per subscriber per write is waste even when it fits. Same-task
 * subscribers (the storage task's own, called directly) still see the full
 * value. */
#define STORAGE_NOTIFY_VAL_MAX 512

/* One built CHANGED message awaiting delivery to `task` on STORAGE_CHANGE_PORT.
 * `buf` is a gp_alloc block owned by the queue until the worker sends it (ITS
 * adopts it on a successful send; on failure the worker frees it). */
struct notify_job_t { TaskHandle_t task; uint8_t* buf; size_t n; };
static std::deque<notify_job_t> notifyQueue;
static SemaphoreHandle_t         notifyQueueMux = nullptr;

/* Bound the backlog: a permanently-stuck subscriber drains at ~1 per
 * STORAGE_NOTIFY_TIMEOUT_MS, so a sustained change flood could grow the queue
 * without limit. Past the cap, drop the OLDEST pending notify (free its buffer).
 * A CHANGED message is a signal, not value transport — every handler re-reads by
 * key — so a coalesced drop only costs a redundant re-read, never a lost value. */
#define STORAGE_NOTIFY_QUEUE_MAX 256
static uint32_t notifyDropped = 0;

/* Send one built CHANGED buffer to `task`, blocking up to the notify timeout on
 * its inbox. Frees `buf` on failure (ITS owns it on success). */
static void notifySend(TaskHandle_t task, uint8_t* buf, size_t n) {
  if (!itsSendAuxOwnedByTaskHandle(task, STORAGE_CHANGE_PORT, buf, n,
                                   pdMS_TO_TICKS(CONFIG_SPANGAP_STORAGE_NOTIFY_TIMEOUT_MS))) {
    /* buf layout {cb ptr, key\0, val\0}; recover the key for the log before we
     * free the block (the send did not adopt it). */
    const char* key = (n > sizeof(void*)) ? (const char*)(buf + sizeof(void*)) : "?";
    const char* tn = pcTaskGetName(task);
    warn("notify drop: %s → [%s]\n", logSafe(key).c_str(), tn ? tn : "?");
    free(buf);
  }
}

/* Hand a built CHANGED buffer to the dispatch worker (called on the storage
 * actor). Takes ownership of `buf`. Before the worker spawns (early boot) or if
 * the queue mux is absent, send inline — same blocking behaviour as before. */
static void notifyEnqueue(TaskHandle_t task, uint8_t* buf, size_t n) {
  if (!notifyWorkerHandle || !notifyQueueMux) { notifySend(task, buf, n); return; }
  uint8_t* stale = nullptr;
  xSemaphoreTake(notifyQueueMux, portMAX_DELAY);
  if (notifyQueue.size() >= STORAGE_NOTIFY_QUEUE_MAX) {
    stale = notifyQueue.front().buf; notifyQueue.pop_front(); notifyDropped++;
  }
  notifyQueue.push_back({task, buf, n});
  xSemaphoreGive(notifyQueueMux);
  if (stale) {
    free(stale);
    if (notifyDropped % 64 == 1)
      warn("notify backlog full, dropping oldest (total %u)\n", (unsigned)notifyDropped);
  }
  xTaskNotifyGive(notifyWorkerHandle);
}

/* Dispatch worker loop: drain the queue and do the blocking sends here, off the
 * storage actor's poll loop. ulTaskNotifyTake(pdTRUE) coalesces pokes. */
static void notifyWorkerFn(void*) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    for (;;) {
      notify_job_t job;
      xSemaphoreTake(notifyQueueMux, portMAX_DELAY);
      if (notifyQueue.empty()) { xSemaphoreGive(notifyQueueMux); break; }
      job = notifyQueue.front();
      notifyQueue.pop_front();
      xSemaphoreGive(notifyQueueMux);
      notifySend(job.task, job.buf, job.n);
    }
  }
}

static void notifyChange(const char* key, const char* val) {
  for (int i = 0; i < subCount; i++) {
    if (!subs[i].task && !subs[i].direct) continue;   /* owner died — nulled by storageOnTaskDeath */
    size_t sl = subs[i].scope.size();
    if (sl != 0 && strncmp(key, subs[i].scope.c_str(), sl) != 0) continue;
    if (subs[i].direct || subs[i].task == storageHandle) {
      if (subs[i].cb) subs[i].cb(key, val);
      continue;
    }
    size_t klen = strlen(key), vlen = strlen(val);
    if (vlen > STORAGE_NOTIFY_VAL_MAX) vlen = STORAGE_NOTIFY_VAL_MAX;
    size_t n = sizeof(void*) + klen + 1 + vlen + 1;
    uint8_t* buf = (uint8_t*)gp_alloc(n);
    if (!buf) continue;
    void* cb = (void*)subs[i].cb;
    memcpy(buf, &cb, sizeof(cb));
    memcpy(buf + sizeof(cb), key, klen + 1);
    memcpy(buf + sizeof(cb) + klen + 1, val, vlen);   /* may be truncated */
    buf[sizeof(cb) + klen + 1 + vlen] = '\0';
    /* Hand off to the dispatch worker: the blocking send must not run on the
     * actor (see notifyWorkerHandle). Ownership of buf transfers to the queue. */
    notifyEnqueue(subs[i].task, buf, n);
  }
}

/* ======================================================================
 * Structured-DB routing (storage_db.h; plans/storage-structured-db.md)
 *
 * A registered store claims a dot-path pattern with `$` wildcards
 * ("s.lxmf.id.$.msgs.$"). A key that matches, with a two-segment
 * <record>.<field> tail, is served from the packed record store instead of
 * cfgRoot: reads resolve against it (this task or a reader, under CFG_LOCK),
 * writes are applied in the actor's pass 2, and both synthesize the SAME
 * dot-path change events a cfgRoot write would — so the LCD subscription and
 * (later) the browser keep updating. Message bodies never enter cfgRoot, so
 * they cost nothing in the whole-tree dup/dump/save/mirror paths.
 *
 * All store access is serialized by CFG_LOCK (the same recursive mutex that
 * guards cfgRoot): the resident block only mutates with the lock held, so a
 * reader holding it is safe from the actor's writes and from block relocation.
 * ==================================================================== */

struct sdb_reg {
  std::string              name;
  std::vector<std::string> pat;        /* pattern segments; "$" = wildcard bind */
  std::string              litPrefix;  /* pattern up to the first wildcard + '.'; a
                                        * cheap strncmp reject so ordinary config reads
                                        * never pay the splitDots allocation */
  size_t                   patLen = 0;
  std::string              filePat;    /* relative path pattern w/ $1..; "" = ephemeral */
  const sdb_schema*        schema = nullptr;
  bool                     persist = false;
  storage_db_evict         evict = STORAGE_DB_RELOAD;
  uint32_t                 cap = 0;
  bool                     browserMirror = false;   /* mirror every change to the browser (directory/
                                                      * catalogue), not just while the instance is open */
  std::unordered_map<std::string, sdb_store*> insts;  /* joined-binds -> instance */
};
static std::vector<sdb_reg*> g_sdbRegs;
/* Instance files to unlink, drained on the persist worker — fs I/O must never
 * run on the storage actor's poll loop. */
static std::vector<std::string> g_sdbPendingDeletes;

static std::vector<std::string> splitDots(const char* key) {
  std::vector<std::string> out;
  const char* p = key;
  while (*p) {
    const char* dot = strchr(p, '.');
    if (!dot) { out.emplace_back(p); break; }
    out.emplace_back(p, (size_t)(dot - p));
    p = dot + 1;
  }
  if (*key && key[strlen(key) - 1] == '.') out.emplace_back("");
  return out;
}

/* Substitute $1..$9 in a file pattern with the bound wildcard values. */
static std::string sdbSubst(const std::string& pat, const std::vector<std::string>& binds) {
  std::string out;
  for (size_t i = 0; i < pat.size(); i++) {
    if (pat[i] == '$' && i + 1 < pat.size() && pat[i + 1] >= '1' && pat[i + 1] <= '9') {
      size_t idx = (size_t)(pat[i + 1] - '1');
      if (idx < binds.size()) out += binds[idx];
      i++;
    } else out += pat[i];
  }
  return out;
}

static std::string joinBinds(const std::vector<std::string>& b) {
  std::string k;
  for (size_t i = 0; i < b.size(); i++) { if (i) k += '\x1f'; k += b[i]; }
  return k;
}

struct sdb_match {
  sdb_reg*                 reg = nullptr;
  std::vector<std::string> binds;
  std::vector<std::string> tail;   /* segments after the matched pattern (0=instance,1=record,2=field) */
};

/* Match a full key against the registry. Returns false (no match) fast when
 * there are no registrations or the key is too short / literal segs differ. */
static bool sdbRoute(const char* key, sdb_match& m) {
  if (g_sdbRegs.empty()) return false;
  /* Fast reject before the splitDots allocation: an ordinary config read only
   * pays a couple of strncmp against each store's literal prefix. Compare over
   * min(key, litPrefix) length: a key that IS the bare instance prefix (a
   * zero-wildcard store queried at exactly its pattern, e.g. storageForEach over
   * "lxmf.announces") is one char shorter than litPrefix's trailing dot and must
   * still be a candidate. Over-matching is harmless — the full segment compare
   * below rejects any real mismatch. */
  size_t klen = strlen(key);
  bool cand = false;
  for (auto* r : g_sdbRegs) {
    if (r->litPrefix.empty()) { cand = true; break; }
    size_t n = klen < r->litPrefix.size() ? klen : r->litPrefix.size();
    if (strncmp(key, r->litPrefix.c_str(), n) == 0) { cand = true; break; }
  }
  if (!cand) return false;
  std::vector<std::string> segs = splitDots(key);
  for (auto* r : g_sdbRegs) {
    if (segs.size() < r->patLen) continue;
    bool ok = true;
    std::vector<std::string> binds;
    for (size_t i = 0; i < r->patLen; i++) {
      if (r->pat[i] == "$") binds.push_back(segs[i]);
      else if (r->pat[i] != segs[i]) { ok = false; break; }
    }
    if (!ok) continue;
    m.reg = r;
    m.binds = std::move(binds);
    m.tail.assign(segs.begin() + r->patLen, segs.end());
    return true;
  }
  return false;
}

/* True if a write/read to this key belongs to a store (so cfgRoot / browser JSON
 * mirror must not also handle it). */
static bool sdbRoutes(const char* key) { sdb_match m; return sdbRoute(key, m); }

static void mkdirpParent(const std::string& filePath) {
  size_t slash = filePath.find_last_of('/');
  if (slash != std::string::npos) fs_mkdirp(filePath.substr(0, slash).c_str());
}

/* Find or create the instance for these binds. Caller holds CFG_LOCK. */
static sdb_store* sdbInstance(sdb_reg* r, const std::vector<std::string>& binds) {
  std::string ik = joinBinds(binds);
  auto it = r->insts.find(ik);
  if (it != r->insts.end()) return it->second;
  sdb_store* st = new sdb_store();
  st->schema = r->schema;
  st->cap_records = (r->evict == STORAGE_DB_DROP) ? r->cap : 0;
  if (r->persist) {
    st->path = fsStatePath(("/" + sdbSubst(r->filePat, binds)).c_str());
    mkdirpParent(st->path);
  }
  r->insts[ik] = st;
  return st;
}

/* Resolve + load the instance addressed by a match's binds. Caller holds CFG_LOCK. */
static sdb_store* sdbResolveLoaded(sdb_match& m) {
  sdb_store* st = sdbInstance(m.reg, m.binds);
  if (!st->loaded) sdbLoad(st);
  return st;
}

/* ---- read side (caller holds CFG_LOCK) ---- */

/* Resolve a routed key's value. Returns false if not routed / record or field
 * absent. Caller holds CFG_LOCK. */
static bool sdbGetLocked(const char* key, std::string& out) {
  sdb_match m;
  if (!sdbRoute(key, m)) return false;
  if (m.tail.size() != 2) return false;            /* only a record.field leaf has a value */
  if (!m.reg->schema->find(m.tail[1].c_str())) return false;  /* unknown field (e.g. peer) */
  sdb_store* st = sdbResolveLoaded(m);
  return sdbGetField(st, m.tail[0].c_str(), m.tail[1].c_str(), out);
}

/* Existence of a routed leaf/record. Caller holds CFG_LOCK. */
static bool sdbExistsLocked(const char* key, bool& exists) {
  sdb_match m;
  if (!sdbRoute(key, m)) return false;
  sdb_store* st = sdbResolveLoaded(m);
  if (m.tail.size() == 2) {
    if (!m.reg->schema->find(m.tail[1].c_str())) { exists = false; return true; }
    std::string v; exists = sdbGetField(st, m.tail[0].c_str(), m.tail[1].c_str(), v);
  } else if (m.tail.size() == 1) {
    exists = sdbHasRecord(st, m.tail[0].c_str());
  } else exists = false;
  return true;
}

/* ---- iterate a subtree that spans one or more instances (caller holds CFG_LOCK) ----
 * Handles storageForEach over a store prefix: a full instance prefix (tail 0),
 * or a shorter prefix that leaves the last wildcard unbound (all conversations
 * of an identity). The latter enumerates instances from disk + resident set. */
static void sdbForEachInstance(sdb_store* st, const std::string& fullPrefix,
                               void (*cb)(const char* key, const char* val), std::vector<std::string>& out) {
  struct ctx_t { const std::string* pre; std::vector<std::string>* out; } c{ &fullPrefix, &out };
  sdbForEach(st, [](const char* rec, const char* field, const char* val, void* vp) {
    auto* c = (ctx_t*)vp;
    std::string k = *c->pre + "." + rec + "." + field;
    c->out->push_back(k);
    c->out->push_back(val);
  }, &c);
  (void)cb;
}

/* One instance a store prefix spans: its key in sdb_reg::insts and its dot-path. */
struct sdb_inst_ref { std::string ik; std::string prefix; };

/* The store a prefix routes to, and every instance under it (created if absent,
 * not loaded), or nullptr if no store handles the prefix. Caller holds CFG_LOCK. */
static sdb_reg* sdbInstancesUnderLocked(const char* prefix, std::vector<sdb_inst_ref>& out) {
  if (g_sdbRegs.empty()) return nullptr;
  std::vector<std::string> pre = splitDots(prefix);
  for (auto* r : g_sdbRegs) {
    /* Case A: prefix is at/below a full instance (>= patLen segments). */
    if (pre.size() >= r->patLen) {
      sdb_match m;
      if (!sdbRoute(prefix, m) || m.reg != r) continue;
      sdbInstance(r, m.binds);
      /* the instance's full dot-prefix is the first patLen key segments */
      std::string instPrefix;
      for (size_t i = 0; i < r->patLen; i++) { if (i) instPrefix += '.'; instPrefix += pre[i]; }
      out.push_back({ joinBinds(m.binds), instPrefix });
      return r;
    }
    /* Case B: prefix matches a leading portion, last wildcard unbound —
     * enumerate every instance (disk + resident) consistent with the binds. */
    if (pre.size() < r->patLen) {
      bool ok = true;
      std::vector<std::string> binds;
      for (size_t i = 0; i < pre.size(); i++) {
        if (r->pat[i] == "$") binds.push_back(pre[i]);
        else if (r->pat[i] != pre[i]) { ok = false; break; }
      }
      if (!ok) continue;
      /* Only the simple case is supported: exactly one trailing unbound wildcard
       * that is the file stem (covers "s.lxmf.id.N.msgs" over per-peer files). */
      if (pre.size() != r->patLen - 1 || r->pat[r->patLen - 1] != "$") continue;
      std::set<std::string> stems;   /* the unbound $ values */
      /* resident instances */
      for (auto& kv : r->insts) {
        /* instance key = joinBinds; the last bind is the unbound stem */
        std::vector<std::string> ib;
        size_t s = 0;
        for (size_t i = 0; i <= kv.first.size(); i++)
          if (i == kv.first.size() || kv.first[i] == '\x1f') { ib.emplace_back(kv.first.substr(s, i - s)); s = i + 1; }
        if (ib.size() != binds.size() + 1) continue;
        bool consistent = true;
        for (size_t i = 0; i < binds.size(); i++) if (ib[i] != binds[i]) { consistent = false; break; }
        if (consistent) stems.insert(ib.back());
      }
      /* disk files */
      if (r->persist) {
        std::string dir = fsStatePath(("/" + sdbSubst(r->filePat, binds)).c_str());
        size_t slash = dir.find_last_of('/');
        if (slash != std::string::npos) dir = dir.substr(0, slash);
        int dh = fs_opendir(dir.c_str());
        if (dh >= 0) {
          fs_dirent_t ent;
          while (fs_readdir(dh, &ent)) {
            size_t nl = strlen(ent.name);
            if (nl > 6 && strcmp(ent.name + nl - 6, ".db.gz") == 0)
              stems.insert(std::string(ent.name, nl - 6));
            else if (nl > 3 && strcmp(ent.name + nl - 3, ".db") == 0)   /* plain form */
              stems.insert(std::string(ent.name, nl - 3));
          }
          fs_closedir(dh);
        }
      }
      for (const std::string& stem : stems) {
        std::vector<std::string> ib = binds; ib.push_back(stem);
        sdbInstance(r, ib);
        std::string instPrefix(prefix); instPrefix += '.'; instPrefix += stem;
        out.push_back({ joinBinds(ib), instPrefix });
      }
      return r;
    }
  }
  return nullptr;
}

/* Returns true if the prefix was handled by a store (values collected into
 * `out` as alternating key,val). Caller holds CFG_LOCK. */
static bool sdbForEachUnderLocked(const char* prefix, std::vector<std::string>& out) {
  std::vector<sdb_inst_ref> insts;
  sdb_reg* r = sdbInstancesUnderLocked(prefix, insts);
  if (!r) return false;
  for (auto& i : insts) {
    sdb_store* st = r->insts[i.ik];
    if (!st->loaded) sdbLoad(st);
    sdbForEachInstance(st, i.prefix, nullptr, out);
  }
  return true;
}

/* ---- write side (runs in the actor's pass 2, under CFG_LOCK) ----
 * Apply one routed op to its store and record the synthesized change (for the
 * post-unlock notify fan-out). Returns true if the op was routed (and must not
 * enter the cfgRoot patch). `vs` is the op's value as a string ("" for delete). */
static bool sdbApplyOpLocked(char op, const char* key, const std::string& vs, bool silent,
                             std::vector<std::pair<std::string,std::string>>& changes,
                             bool& routedDirty) {
  sdb_match m;
  if (!sdbRoute(key, m)) return false;

  if (m.tail.size() == 2) {                     /* <record>.<field> */
    const sdb_field* fd = m.reg->schema->find(m.tail[1].c_str());
    if (!fd) return true;                        /* swallow unknown field (e.g. redundant peer) */
    sdb_store* st = sdbResolveLoaded(m);
    const char* rec = m.tail[0].c_str();
    const char* field = m.tail[1].c_str();
    if (op == 'D') { return true; }              /* single-field delete: unused, swallow */
    std::string cur;
    bool have = sdbGetField(st, rec, field, cur);
    if (op == 'd' && have && !cur.empty()) return true;   /* DEFAULT: keep existing */
    if (have && cur == vs) return true;          /* dedup (load-bearing vs notify floods) */
    sdbSetField(st, rec, field, vs.c_str());
    /* Only a persisting store has anything for the save timer to write. A
     * RAM-only store (the announce catalogue) would otherwise arm a flush cycle
     * on every announce, waking the persist worker to find nothing dirty. */
    if (m.reg->persist) routedDirty = true;
    if (!silent) changes.emplace_back(key, vs);
    return true;
  }

  if (m.tail.size() == 1) {                      /* whole record */
    sdb_store* st = sdbResolveLoaded(m);
    if (op == 'D') {
      sdbDeleteRecord(st, m.tail[0].c_str());
      if (m.reg->persist) routedDirty = true;
      if (!silent) changes.emplace_back(key, "");   /* record subtree gone */
    }
    return true;
  }

  /* tail 0: whole instance. A DELETE drops the instance; handled by
   * storageDbDropInstance via markExternals path below, so just swallow SETs. */
  if (op == 'D') {
    sdb_store* st = sdbInstance(m.reg, m.binds);
    if (st->loaded) sdbEvict(st);
    if (!st->path.empty()) g_sdbPendingDeletes.push_back(st->path);  /* unlink on the worker */
    delete st;
    m.reg->insts.erase(joinBinds(m.binds));
    if (m.reg->persist) routedDirty = true;   /* only a file needs the flush */
    if (!silent) changes.emplace_back(key, "");
  }
  return true;
}

/* Flush every dirty resident instance. Snapshot the raw block under CFG_LOCK,
 * then deflate + write lock-free (the writeExternalFile discipline). Runs on the
 * persist worker. */
static void storageDbFlushDirty() {
  struct job_t { std::string path; uint8_t* raw; size_t len; };
  std::vector<job_t> jobs;
  std::vector<std::string> deletes;
  CFG_LOCK();
  for (auto* r : g_sdbRegs) {
    if (!r->persist) continue;
    for (auto& kv : r->insts) {
      sdb_store* st = kv.second;
      if (st->loaded && st->dirty && !st->path.empty()) {
        size_t len = 0;
        uint8_t* raw = sdbSnapshotRaw(st, &len);
        st->dirty = false;
        if (raw) jobs.push_back({ st->path, raw, len });
      }
    }
  }
  deletes = std::move(g_sdbPendingDeletes);
  g_sdbPendingDeletes.clear();
  CFG_UNLOCK();
  for (auto& p : deletes) {   /* both forms: a lingering one would resurrect the store */
    fs_remove(sdbGzPath(p).c_str());
    fs_remove(sdbPlainPath(p).c_str());
  }
  for (auto& j : jobs) {
#if CONFIG_SPANGAP_STORAGE_GZIP
    const std::string target = sdbGzPath(j.path);
    size_t gzLen = 0;
    uint8_t* gz = sdbGzDeflate(j.raw, j.len, &gzLen);
    free(j.raw);
    if (!gz) { warn("storage_db: deflate %s failed\n", j.path.c_str()); continue; }
#else
    const std::string target = sdbPlainPath(j.path);
    size_t gzLen = j.len;
    uint8_t* gz = j.raw;
#endif
    std::string tmp = target + ".new";
    int64_t t0 = esp_timer_get_time();
    if (atomicWriteFile(tmp.c_str(), gz, gzLen)) {
      fs_rename(tmp.c_str(), target.c_str());
#if !CONFIG_SPANGAP_STORAGE_GZIP
      fs_remove(sdbGzPath(j.path).c_str());   /* a read prefers it: it must not linger */
#endif
    }
    flushNoteFile(target.c_str(), esp_timer_get_time() - t0);
    free(gz);
  }
}

/* True if any resident instance needs a flush (arms the boot save kick). */
static bool storageDbAnyDirty() {
  if (!g_sdbPendingDeletes.empty()) return true;
  for (auto* r : g_sdbRegs) {
    if (!r->persist) continue;   /* a RAM-only store is never written */
    for (auto& kv : r->insts)
      if (kv.second->dirty) return true;
  }
  return false;
}

/* The apply pipeline — runs on the storage task (aux handler) and on the D1
 * fast path. `sender` owns any SUB/UNSUB registered by this message. */
/* ---- slow-op forensics ----
 *
 * "30 ops took 5.8 s" names a victim, not a culprit. Each applied batch is
 * timed, and any that runs long enough to matter leaves its first key and its
 * duration in a small ring that the stall warning prints. Costs two timer
 * reads per batch when nothing is slow, and nothing at all is recorded until
 * something crosses the threshold — so the common path pays microseconds and
 * the rare path explains itself instead of needing a second reproduction. */
#define SLOW_OP_US        20000   /* 20 ms: below this a batch is not the story */
#define SLOW_OP_SLOTS     6
struct slow_op_t { char key[40]; uint32_t us; int ops; };
static slow_op_t slowOps[SLOW_OP_SLOTS];
static int       slowOpCount = 0;

static void slowOpsReset() { slowOpCount = 0; }

static void slowOpRecord(const char* key, uint32_t us, int ops) {
  /* Keep the worst offenders, not the first ones: a stall usually has one
     dominant batch and a tail of ordinary ones. */
  int slot = slowOpCount;
  if (slowOpCount >= SLOW_OP_SLOTS) {
    slot = 0;
    for (int i = 1; i < SLOW_OP_SLOTS; i++) if (slowOps[i].us < slowOps[slot].us) slot = i;
    if (slowOps[slot].us >= us) return;
  } else {
    slowOpCount++;
  }
  snprintf(slowOps[slot].key, sizeof(slowOps[slot].key), "%s", key ? key : "?");
  slowOps[slot].us  = us;
  slowOps[slot].ops = ops;
}

/** Format the recorded slow batches as " slow: <key> 1234ms(3op) …" — empty
 *  when nothing crossed the threshold, which is itself the finding: the actor
 *  was blocked by something outside its own op path (a flash write burst
 *  disables the cache for both cores). */
static std::string slowOpsReport() {
  std::string out;
  for (int i = 0; i < slowOpCount; i++) {
    char buf[80];
    snprintf(buf, sizeof(buf), " %.*s=%ums(%dop)",
             (int)sizeof(slowOps[i].key) - 1, slowOps[i].key,
             (unsigned)(slowOps[i].us / 1000), slowOps[i].ops);
    out += buf;
  }
  return out;
}

static void storageApplyOps(const uint8_t* p, size_t len, TaskHandle_t sender) {
  if (len < 1) return;
  int64_t applyT0 = esp_timer_get_time();
  const char* firstKey = nullptr;
  int opCount = 0;
  bool silent = (p[0] & OP_F_SILENT);
  size_t pos = 1;

  struct ParsedOp { char op; std::string key; cJSON* val; void* ptr; };
  std::vector<ParsedOp> ops;
  std::vector<SemaphoreHandle_t> saves;
  bool bad = false;

  /* Pass 1: validate + parse, no side effects on cfgRoot/externals. */
  while (pos < len && !bad) {
    char op = (char)p[pos++];
    if (op == 'S' || op == 'd' || op == 'D') {
      const char* key = (const char*)(p + pos);
      size_t klen = strnlen(key, len - pos);
      if (klen >= len - pos) { bad = true; break; }   /* no NUL within bounds */
      pos += klen + 1;
      ParsedOp po{op, std::string(key, klen), nullptr, nullptr};
      if (!firstKey) firstKey = key;   /* borrowed from the op buffer, alive for this call */
      opCount++;
      if (op != 'D') {
        if (pos >= len) { bad = true; break; }
        char vt = (char)p[pos++];
        if (vt == 'I') {
          if (pos + 4 > len) { bad = true; break; }
          int32_t v; memcpy(&v, p + pos, 4); pos += 4;
          po.val = cJSON_CreateNumber(v);
        } else if (vt == 'S' || vt == 'J') {
          if (pos + 4 > len) { bad = true; break; }
          uint32_t vl; memcpy(&vl, p + pos, 4); pos += 4;
          if (pos + vl > len) { bad = true; break; }
          if (vt == 'S') po.val = cJSON_CreateString(std::string((const char*)(p + pos), vl).c_str());
          else           po.val = cJSON_ParseWithLength((const char*)(p + pos), vl);
          pos += vl;
        } else { bad = true; break; }
      }
      ops.push_back(std::move(po));
    } else if (op == '+' || op == '#' || op == '-') {
      const char* sc = (const char*)(p + pos);
      size_t scl = strnlen(sc, len - pos);
      if (scl >= len - pos) { bad = true; break; }
      pos += scl + 1;
      if (pos + sizeof(void*) > len) { bad = true; break; }
      void* cb; memcpy(&cb, p + pos, sizeof(void*)); pos += sizeof(void*);
      ops.push_back(ParsedOp{op, std::string(sc, scl), nullptr, cb});
    } else if (op == 'W') {
      if (pos + sizeof(void*) > len) { bad = true; break; }
      SemaphoreHandle_t sem; memcpy(&sem, p + pos, sizeof(sem)); pos += sizeof(sem);
      saves.push_back(sem);
    } else { bad = true; break; }
  }

  if (bad) {
    warn("storage: malformed op list (rejected)\n");
    for (auto& o : ops) if (o.val) cJSON_Delete(o.val);
    for (auto s : saves) if (s) xSemaphoreGive(s);   /* don't hang storageSave callers */
    return;
  }

  /* Pass 2: apply under the config mutex. */
  cJSON* patch = cJSON_CreateObject();
  std::vector<std::pair<std::string,std::string>> changes;
  bool routedDirty = false;

  CFG_LOCK();
  for (auto& o : ops) {
    if (o.op == '+' || o.op == '#' || o.op == '-') continue;

    /* Route structured-DB keys to their record store instead of cfgRoot. The
     * store applies the op and appends the synthesized change to `changes`, so
     * the notify fan-out below is identical to a cfgRoot write. */
    if (!g_sdbRegs.empty()) {
      std::string vs;
      if (o.op != 'D' && o.val) {
        if (cJSON_IsString(o.val))      vs = o.val->valuestring;
        else if (cJSON_IsNumber(o.val)) vs = std::to_string(o.val->valueint);
        else { char* j = cJSON_PrintUnformatted(o.val); if (j) { vs = j; cJSON_free(j); } }
      }
      if (sdbApplyOpLocked(o.op, o.key.c_str(), vs, silent, changes, routedDirty)) continue;
    }

    char leaf[96];  /* see navigatePath */
    if (o.op == 'D') {
      cJSON* parent = navigateOrCreate(patch, o.key.c_str(), leaf, sizeof(leaf));
      if (parent) { cJSON_DeleteItemFromObject(parent, leaf); cJSON_AddNullToObject(parent, leaf); }
      markExternalsDeletedUnder(o.key.c_str());
      continue;
    }
    if (!o.val) continue;   /* failed parse/alloc — skip this leaf */
    if (o.op == 'd') {
      cJSON* cur = navigatePath(cfgRoot, o.key.c_str());   /* DEFAULT: skip if present */
      if (cur && !cJSON_IsObject(cur) && !cJSON_IsArray(cur)) continue;
    } else {
      cJSON* cur = navigatePath(cfgRoot, o.key.c_str());   /* SET dedup (load-bearing vs notify floods) */
      if (cur) {
        bool same = (cJSON_IsString(o.val) && cJSON_IsString(cur) && strcmp(cur->valuestring, o.val->valuestring) == 0)
                 || (cJSON_IsNumber(o.val) && cJSON_IsNumber(cur) && cur->valueint == o.val->valueint);
        if (same) continue;
      }
    }
    cJSON* parent = navigateOrCreate(patch, o.key.c_str(), leaf, sizeof(leaf));
    if (parent) {
      cJSON_DeleteItemFromObject(parent, leaf);
      cJSON_AddItemToObject(parent, leaf, o.val);
      o.val = nullptr;   /* ownership moved into the patch */
    }
  }

  deepMerge(cfgRoot, patch);
  if (!silent) { char pb[128] = ""; collectChanges(patch, pb, sizeof(pb), 0, changes); }
  /* A save window opens on the first persistent/DB change after a flush. Capture
   * that transition so `log storage debug` names what dirtied config each cycle
   * — the direct answer to "who writes every N seconds". */
  bool freshWindow = !savePending;
  if (cJSON_GetObjectItem(patch, "s") || cJSON_GetObjectItem(patch, "secrets")) {
    char rb[128] = "";
    routePatchDirty(patch, rb, sizeof(rb), 0);
    startSaveTimer();
  }
  if (routedDirty) startSaveTimer();   /* a structured-DB instance went dirty */
  if (freshWindow && savePending) {
    const char* what = nullptr;
    for (auto& c : changes)
      if (c.first.rfind("s.", 0) == 0 || c.first.rfind("secrets.", 0) == 0) { what = c.first.c_str(); break; }
    dbg("save window armed by %s\n", what ? what : "(structured-db)");
  }
  cJSON_Delete(patch);

  /* SUB/UNSUB: mutate the actor-owned table under the lock (race-free). */
  for (auto& o : ops) {
    if (o.op == '+')      subAdd(sender, (storage_change_cb_t)o.ptr, o.key.c_str(), false);
    else if (o.op == '#') subAdd(nullptr, (storage_change_cb_t)o.ptr, o.key.c_str(), true);
    else if (o.op == '-') subRemove(sender, (storage_change_cb_t)o.ptr, o.key.c_str());
  }
  CFG_UNLOCK();

  for (auto& o : ops) if (o.val) cJSON_Delete(o.val);   /* any skipped/leftover values */

  /* Notify AFTER the unlock (deliberate ordering: callbacks see committed state
   * and direct-called ones may re-lock the recursive mutex). */
  for (auto& ch : changes) notifyChange(ch.first.c_str(), ch.second.c_str());

  /* SAVE: queue the semaphores and poke the persist worker. */
  if (!saves.empty()) {
    CFG_LOCK();
    for (auto s : saves) pendingSaveSems.push_back(s);
    CFG_UNLOCK();
    requestSave();
  }

  int64_t applyUs = esp_timer_get_time() - applyT0;
  if (applyUs >= SLOW_OP_US) slowOpRecord(firstKey, (uint32_t)applyUs, opCount);
}

/* Aux handler on the storage task: one op message arrived. */
static void onStorageOp(TaskHandle_t sender, const void* data, size_t len) {
  storageApplyOps((const uint8_t*)data, len, sender);
}

/* Submit an op buffer (leading flags byte already present). Fast path applies
 * directly; otherwise hand the buffer to the storage task and (for sync) block
 * until applied. */
static void storageSubmit(std::string&& ops, bool sync) {
  TaskHandle_t me = xTaskGetCurrentTaskHandle();
  if (storageHandle == nullptr || me == storageHandle) {
    storageApplyOps((const uint8_t*)ops.data(), ops.size(), me);
    return;
  }
  size_t n = ops.size();
  void* buf = gp_alloc(n);
  if (!buf) { warn("storage: op alloc failed (%u B)\n", (unsigned)n); return; }
  memcpy(buf, ops.data(), n);
  if (!itsSendAuxOwnedByTaskHandle(storageHandle, STORAGE_OP_PORT, buf, n,
                                   pdMS_TO_TICKS(CONFIG_SPANGAP_STORAGE_OP_TIMEOUT_MS),
                                   sync ? ITS_WAIT_PICKUP : ITS_WAIT_DELIVERY)) {
    free(buf);
    warn("storage: op send timed out (storage task stuck?)\n");
  }
}

/* Emit one already-built op: into the calling task's open bracket if it has
 * one, else as a single auto-committed (sync) message. */
static void storageEmitOp(const std::string& op, bool silentSingle) {
  op_accum_t* a = accumFind(xTaskGetCurrentTaskHandle());
  if (a && a->depth > 0) { a->ops.append(op); return; }
  std::string buf;
  buf.push_back(silentSingle ? OP_F_SILENT : 0);
  buf.append(op);
  storageSubmit(std::move(buf), /*sync=*/true);
}

/* Aux handler installed on each subscribing task — unpacks the variable-length
 * CHANGED message {cb, key\0, val\0} and invokes the callback. */
static void storageChangeDispatch(TaskHandle_t /*sender*/, const void* data, size_t len) {
  if (len < sizeof(void*) + 2) return;
  const uint8_t* r = (const uint8_t*)data;
  void* cbp; memcpy(&cbp, r, sizeof(cbp));
  storage_change_cb_t cb = (storage_change_cb_t)cbp;
  const char* key = (const char*)(r + sizeof(cbp));
  size_t rem = len - sizeof(cbp);
  size_t klen = strnlen(key, rem);
  if (klen + 1 >= rem) return;
  const char* val = key + klen + 1;
  if (cb) cb(key, val);
}

void storageSubscribeChanges(const char* scope, storage_change_cb_t cb, bool onStorageTask) {
  /* Register the receive handler on THIS task, then send a SUB op so the actor
   * adds us to its table. Sync, so the subscription is live on return (an
   * immediate NOW_AND_ON_CHANGE read then sees consistent state).
   * onStorageTask rows need no receive handler: the actor calls cb inline. */
  if (!onStorageTask) itsOnAux(STORAGE_CHANGE_PORT, storageChangeDispatch);
  std::string buf;
  buf.push_back(0);
  buf.push_back(onStorageTask ? '#' : '+'); opPutStr(buf, scope); opPutPtr(buf, (void*)cb);
  storageSubmit(std::move(buf), /*sync=*/true);
}

void storageUnsubscribe(const char* scope) {
  if (!scope) return;
  std::string buf;
  buf.push_back(0);
  buf.push_back('-'); opPutStr(buf, scope); opPutPtr(buf, nullptr);  /* cb NULL = all on scope */
  storageSubmit(std::move(buf), /*sync=*/true);
}

void storageUnsubscribeCb(const char* scope, storage_change_cb_t cb) {
  if (!scope) return;
  if (!cb) { storageUnsubscribe(scope); return; }
  std::string buf;
  buf.push_back(0);
  buf.push_back('-'); opPutStr(buf, scope); opPutPtr(buf, (void*)cb);
  storageSubmit(std::move(buf), /*sync=*/true);
}

/* ---- Type inference ---- */

/* Digits (with an optional leading '-') that FIT an int32 are stored as one.
 * The range check is the whole point: an int the value does not fit is not a
 * narrower reading of it but a different number — atoi() saturates, so a 20-digit
 * account id or an epoch-in-milliseconds came back as 2147483647 and the original
 * was gone. Anything that does not fit stays the string it was written as, which
 * is lossless and what every over-range caller wanted. */
static cfg_type_t inferType(const char* val) {
  if (!val || !*val) return CFG_STR;
  const char* p = val;
  bool neg = (*p == '-');
  if (neg) p++;
  if (!*p) return CFG_STR;
  /* Accumulated as the negative range, which is the wider of the two by one and
   * so has no value of its own that overflows on the way in. */
  int32_t acc = 0;
  while (*p) {
    if (*p < '0' || *p > '9') return CFG_STR;
    int d = *p - '0';
    if (acc < (INT32_MIN + d) / 10) return CFG_STR;
    acc = acc * 10 - d;
    p++;
  }
  if (!neg && acc == INT32_MIN) return CFG_STR;   /* 2147483648 has no positive form */
  return CFG_INT;
}

/* ---- Patch routing (the apply pipeline lives in the actor, above) ---- */

/** Walk a patch tree and route dirty flags. If a sub-tree's path equals an
 *  external prefix, mark that external dirty (don't descend further). Any
 *  primitive/array leaf reached under "s." or "secrets." marks rootDirty. */
static void routePatchDirty(const cJSON* node, char* path, size_t cap, size_t len) {
  /* Check whole-prefix match before descending. */
  if (len > 0) {
    for (auto& ext : externals) {
      if (ext.prefix.size() == len && strcmp(ext.prefix.c_str(), path) == 0) {
        ext.dirty = true;
        return;
      }
    }
  }
  if (cJSON_IsObject(node)) {
    for (cJSON* child = node->child; child; child = child->next) {
      const char* name = child->string;
      if (!name) continue;
      size_t nameLen = strlen(name);
      size_t addLen = (len > 0 ? 1 : 0) + nameLen;
      if (len + addLen >= cap) continue;
      if (len > 0) path[len] = '.';
      memcpy(path + len + (len > 0 ? 1 : 0), name, nameLen + 1);
      routePatchDirty(child, path, cap, len + addLen);
      path[len] = '\0';
    }
    return;
  }
  if (len > 0 &&
      (strncmp(path, "s.", 2) == 0 || strncmp(path, "secrets.", 8) == 0))
    rootDirty = true;
}

/* storageBegin/End are sugar over the per-task op accumulator (D4): writes
 * between them collect into one op list, submitted atomically at the outer
 * storageEnd. NOTE: read-your-writes INSIDE an open bracket is gone — reads go
 * straight to cfgRoot, which has not yet seen the bracket's pending writes.
 * Audited callers restructure around this (read before the bracket). */
void storageBegin() {
  op_accum_t* a = accumFindOrCreate(xTaskGetCurrentTaskHandle());
  if (a && a->depth++ == 0) { a->ops.clear(); a->silent = false; }
  /* If the accumulator table is full, a is null: writes simply auto-commit
   * individually (atomicity lost, never data lost). */
}

void storageEnd() {
  op_accum_t* a = accumFind(xTaskGetCurrentTaskHandle());
  if (!a || a->depth <= 0) return;
  if (--a->depth == 0 && !a->ops.empty()) {
    std::string buf;
    buf.push_back(a->silent ? OP_F_SILENT : 0);
    buf.append(a->ops);
    a->ops.clear();
    storageSubmit(std::move(buf), /*sync=*/true);
  }
}

/* Internal: open a SILENT bracket (storageDefaultTree / storageCopyNoNotify). */
static void storageBeginSilent() {
  op_accum_t* a = accumFindOrCreate(xTaskGetCurrentTaskHandle());
  if (a && a->depth++ == 0) { a->ops.clear(); a->silent = true; }
}

/* ---- JSON deep merge (RFC 7396) ---- */

/** Merge src into dst in place. Objects recurse. Arrays/primitives replace. Null deletes. */
static void jsonDeepMerge(cJSON* dst, const cJSON* src) {
  const cJSON* item = src->child;
  while (item) {
    const cJSON* next = item->next;
    const char* name = item->string;
    if (!name) { item = next; continue; }
    if (cJSON_IsNull(item)) {
      cJSON_DeleteItemFromObject(dst, name);
    } else if (cJSON_IsObject(item)) {
      cJSON* dstChild = cJSON_GetObjectItem(dst, name);
      if (dstChild && cJSON_IsObject(dstChild)) {
        jsonDeepMerge(dstChild, item);
      } else {
        if (dstChild) cJSON_DeleteItemFromObject(dst, name);
        cJSON_AddItemToObject(dst, name, cJSON_Duplicate(item, true));
      }
    } else {
      cJSON* existing = cJSON_DetachItemFromObject(dst, name);
      if (existing) cJSON_Delete(existing);
      cJSON_AddItemToObject(dst, name, cJSON_Duplicate(item, true));
    }
    item = next;
  }
}

/* ---- Public Config API ---- */

/** Insert `subtree` into cfgRoot at `dotPath`. Replaces any existing node at
 *  that path. Takes ownership of `subtree`. */
static void attachAtPath(const char* dotPath, cJSON* subtree) {
  if (!subtree) return;
  char leaf[96];  /* see navigatePath */
  cJSON* parent = navigateOrCreate(cfgRoot, dotPath, leaf, sizeof(leaf));
  if (!parent) { cJSON_Delete(subtree); return; }
  cJSON_DeleteItemFromObject(parent, leaf);
  cJSON_AddItemToObject(parent, leaf, subtree);
}

/** Scan /state/storage/MODE/ for .json and .json.gz files; register each as
 *  an external. Filename's stem (sans extension) is the dot-path prefix where
 *  its content lives in cfgRoot; ext.path is always the BASE .json path (the
 *  read/write helpers handle the .gz sibling). Subdir under storage/ is the
 *  "mode" — only "external" today. */
static void scanExternals() {
  externals.clear();
  const char* modes[] = { "external" };
  for (const char* mode : modes) {
    char dirPath[64];
    snprintf(dirPath, sizeof(dirPath), "%s/storage/%s", fsStateDir(), mode);
    int dh = fs_opendir(dirPath);
    if (dh < 0) continue;
    fs_dirent_t ent;
    while (fs_readdir(dh, &ent)) {
      size_t nl = strlen(ent.name);
      size_t stem;
      if (nl > 8 && strcmp(ent.name + nl - 8, ".json.gz") == 0) stem = nl - 8;
      else if (nl > 5 && strcmp(ent.name + nl - 5, ".json") == 0) stem = nl - 5;
      else continue;
      std::string prefix(ent.name, stem);
      /* Both formats may exist for one prefix (e.g. crash between the .gz
       * write and the plain-sibling remove) — register once. */
      bool dup = false;
      for (auto& e : externals) if (e.prefix == prefix) { dup = true; break; }
      if (dup) continue;
      external_t ext;
      ext.prefix = std::move(prefix);
      ext.path   = std::string(dirPath) + "/" + ext.prefix + ".json";
      ext.dirty  = false;
      externals.push_back(std::move(ext));
    }
    fs_closedir(dh);
  }
  /* Shortest prefix first — the LOAD order invariant: a parent external
   * ("s.lxmf") must attach before any deeper one ("s.lxmf.id.0.msgs.<peer>")
   * so the deeper file's newer content overwrites its slice of the parent,
   * not the other way around (attachAtPath replaces the whole node at the
   * prefix). This is what makes the monolith→per-conversation split below
   * crash-safe: if both generations coexist on disk, the split files win.
   * Dirty routing is unaffected — routePatchDirty exact-matches the patch
   * path at each depth, so vector order never changes which external a
   * write dirties. */
  std::sort(externals.begin(), externals.end(),
            [](const external_t& a, const external_t& b) {
              return a.prefix.size() < b.prefix.size();
            });
}

/** Read each external's file and attach its content to cfgRoot. Iterates in
 *  scanExternals' shortest-prefix-first order (see the sort comment there). */
static void loadExternals() {
  for (auto& ext : externals) {
    char* text = readJsonFile(ext.path.c_str());
    if (!text) continue;
    cJSON* node = cJSON_Parse(text);
    free(text);
    if (node) attachAtPath(ext.prefix.c_str(), node);
  }
}

/** One-time split of a legacy monolithic "s.lxmf" external into the
 *  per-conversation externals current lxmf uses ("s.lxmf.id.<n>.msgs.<peer>").
 *  Runs at load, pre-tasks, with cfgRoot fully assembled. Registers a dirty
 *  external per conversation, marks the monolith pendingDelete and rootDirty;
 *  the flush happens on the save worker once storageInit kicks it. */
static void migrateLxmfMonolith() {
  external_t* mono = nullptr;
  for (auto& e : externals)
    if (e.prefix == "s.lxmf") { mono = &e; break; }
  if (!mono) return;

  int registered = 0, skipped = 0;
  cJSON* ids = navigatePath(cfgRoot, "s.lxmf.id");
  if (ids && cJSON_IsObject(ids)) {
    for (cJSON* id = ids->child; id; id = id->next) {
      if (!id->string) continue;
      cJSON* msgs = cJSON_GetObjectItem(id, "msgs");
      if (!msgs || !cJSON_IsObject(msgs)) continue;
      for (cJSON* conv = msgs->child; conv; conv = conv->next) {
        if (!conv->string || !conv->child) continue;   /* skip empty convs */
        char prefix[96];
        int n = snprintf(prefix, sizeof(prefix), "s.lxmf.id.%s.msgs.%s",
                         id->string, conv->string);
        /* The basename must survive fs_dirent_t's name[64] on the rescan
         * next boot — a too-long prefix would be re-registered truncated
         * (i.e. wrong). Leave such a conversation unsplit: with no external
         * covering it, it simply persists into root.json via rootDirty. */
        if (n < 0 || (size_t)n >= sizeof(prefix) || n + 8 >= 64) {
          skipped++;
          continue;
        }
        bool dup = false;
        for (auto& e : externals) if (e.prefix == prefix) { dup = true; break; }
        if (dup) continue;
        external_t ext;
        ext.prefix = prefix;
        ext.path   = std::string(fsStateDir()) + "/storage/external/"
                     + prefix + ".json";
        ext.dirty  = true;
        externals.push_back(std::move(ext));
        registered++;
      }
    }
  }

  /* push_back may reallocate — re-find the monolith instead of trusting the
   * pointer captured before the loop. */
  for (auto& e : externals)
    if (e.prefix == "s.lxmf") { e.pendingDelete = true; e.dirty = false; break; }
  rootDirty = true;
  info("splitting legacy s.lxmf external: %d conversation file(s)%s\n",
       registered,
       skipped ? " (some left in root.json: name too long)" : "");
}

/** Parse one root candidate (gzip detected by its magic). Returns the tree, or
 *  nullptr with *readFail set when the bytes could not even be read or
 *  inflated for lack of memory (no verdict on the file) and clear when they were read and are not a JSON
 *  object (the file is unreadable). */
static cJSON* parseRootFile(const std::string& p, bool* readFail) {
  size_t n = 0;
  char* raw = readFileStr(p.c_str(), &n);
  *readFail = (raw == nullptr);
  if (!raw) return nullptr;
  char* text = raw;
  if (n >= 2 && (uint8_t)raw[0] == 0x1f && (uint8_t)raw[1] == 0x8b) {
    bool oom = false;
    text = gzInflate((const uint8_t*)raw, n, &oom);
    free(raw);
    if (!text) { *readFail = oom; return nullptr; }
  }
  cJSON* j = cJSON_Parse(text);
  free(text);
  if (j && !cJSON_IsObject(j)) { cJSON_Delete(j); j = nullptr; }
  return j;
}

/** Load the root tree from the first readable generation: current, then the
 *  completed in-flight write, then the previous generation (storage_rotate.h).
 *  An unreadable current or previous file is set aside before anything can be
 *  written over it; if that fails, root writes are blocked for this boot. Any
 *  load that is not from the current file is logged as an error. */
static cJSON* loadRootTree() {
  StoreFs sfs;
  const std::string base = fsStatePath(ROOT_JSON_PATH);
  const std::string bak  = fsStatePath(ROOT_BAK_PATH);
  struct cand_t { std::string path; bool isNew; bool current; };
  const cand_t cands[] = {
    { base + ".gz",     false, true  }, { base + ".gz.new", true,  false },
    { base,             false, true  }, { base + ".new",    true,  false },
    { bak + ".gz",      false, false }, { bak,              false, false },
  };
  const int nc = sizeof(cands) / sizeof(cands[0]);
  rootWriteBlocked = false;
  cJSON* tree = nullptr;
  int used = -1;
  bool anyFile = false;
  for (int i = 0; i < nc; i++) {
    const cand_t& c = cands[i];
    if (!sfs.exists(c.path)) continue;
    anyFile = true;
    bool readFail = false;
    tree = parseRootFile(c.path, &readFail);
    if (tree) { used = i; break; }
    if (c.isNew) { warn("storage: %s incomplete, skipped\n", c.path.c_str()); continue; }
    if (readFail) {
      rootWriteBlocked = true;
      err("storage: %s could not be read — root.json will not be written this boot\n",
          c.path.c_str());
    } else if (srot::setAside(sfs, c.path, ROOT_UNREADABLE_KEEP)) {
      err("storage: %s UNREADABLE — kept as %s.unreadable-1\n",
          c.path.c_str(), c.path.c_str());
    } else {
      rootWriteBlocked = true;
      err("storage: %s UNREADABLE and could not be set aside — root.json will "
          "not be written this boot\n", c.path.c_str());
    }
  }
  /* Every .new except the one loaded is superseded (its write never reached
   * the commit rename) or incomplete. A loaded .new is committed below. */
  for (int i = 0; i < nc; i++)
    if (cands[i].isNew && i != used) fs_remove(cands[i].path.c_str());

  if (used >= 0 && !cands[used].current) {
    err("storage: root.json missing or unreadable — loaded %s %s\n",
        cands[used].isNew ? "the completed in-flight write" : "the PREVIOUS generation",
        cands[used].path.c_str());
    /* Commit a loaded .new now (step 3 of the write order): the next root
     * write would otherwise truncate the only copy of this generation. Its
     * current path is free — a current file that existed was set aside, or
     * writes are blocked. */
    if (cands[used].isNew && !rootWriteBlocked) {
      const std::string& np = cands[used].path;
      fs_rename(np.c_str(), np.substr(0, np.size() - 4).c_str());
    }
    rootDirty = true;
  } else if (used < 0 && anyFile) {
    err("storage: no readable root.json, in-flight write or previous generation — "
        "starting from defaults\n");
  } else if (used < 0 && !fs_first_boot()) {
    err("storage: no root.json, in-flight write or previous generation on a used "
        "state store — starting from defaults\n");
  }
  return tree ? tree : cJSON_CreateObject();
}

void storageLoad() {
  if (!cfgMux) cfgMux = xSemaphoreCreateRecursiveMutex();

  /* The config tree (cfgRoot) is large config DATA (not ISR/lock-touched), so it
   * follows the default allocation policy — route cJSON through gp_alloc (mem.h):
   * PSRAM on PSRAM targets, internal on no-PSRAM ones, in one place. Set once. */
  static bool cjsonHooked = false;
  if (!cjsonHooked) {
    cJSON_Hooks h = { gp_alloc, free };
    cJSON_InitHooks(&h);
    cjsonHooked = true;
  }

  if (cfgRoot) cJSON_Delete(cfgRoot);

  /* Ensure <stateDir>/storage/ (and storage/external/) exist before any
   * read/write — a freshly-seeded SD store may only have what factory_state
   * shipped, and atomicWriteFile() does not create parent dirs. */
  fs_mkdirp(fsStatePath("/storage/external").c_str());
  fs_mkdirp(fsStatePath(ROOT_BAK_DIR).c_str());

  /* Load <stateDir>/storage/root.json(.gz) — the single source of truth. */
  cfgRoot = loadRootTree();

  /* External files: scan /state/storage/<mode>/, register, then load each
   * file's contents into cfgRoot at its prefix. Externals overwrite anything
   * at the same path that may have been in root.json. */
  scanExternals();
  loadExternals();

  /* Split a legacy monolithic s.lxmf external into the per-conversation
   * externals current lxmf registers (see ensureConvFile in lxmf.cpp). The
   * monolith predates per-conv registration and would otherwise persist
   * forever: scanExternals resurrects registrations from filenames, so
   * nothing ever retires it, every message write rewrites the whole file,
   * and — worse — once per-conv files appear next to it, the load-order
   * rule above means the shallower monolith loads FIRST specifically so it
   * cannot clobber them. All content is already in cfgRoot at this point;
   * the split is pure bookkeeping (register + mark dirty), flushed by the
   * save kicked in storageInit. Non-msgs lxmf state (contacts, identity)
   * falls through to root.json via rootDirty. Crash-safe: until the flush
   * deletes the monolith file, a reboot just re-runs this split. */
  migrateLxmfMonolith();

  /* First boot only: deep-merge additional_state/settings.json overlay.
   * fs_init() copies plain files from additional_state/; settings.json is
   * handled here because it requires cJSON knowledge. The merged result is
   * written to /state/ by the first storageSave(), so subsequent boots
   * just load the already-merged file. */
  if (fs_first_boot()) {
    char* overlay = readFileStr(FS_FIXED "/additional_state/settings.json");
    if (overlay) {
      cJSON* ov = cJSON_Parse(overlay);
      if (ov) {
        jsonDeepMerge(cfgRoot, ov);
        cJSON_Delete(ov);
      }
      free(overlay);
    }
  }
}

/* ---- read-through providers ----
 *
 * Dispatch happens AHEAD of CFG_LOCK, deliberately. storageGetInt, storageGetStr
 * and storageExists all take the recursive config mutex first and only then
 * consult the structured-DB router; a provider hook placed inside that path
 * would inherit exactly the contention it exists to escape. So this is a branch
 * before the lock, not an addition to sdbRoute.
 *
 * Fixed table, appended only during init: a reader walks it with no lock, so
 * it must never reallocate under one. */
#define STORAGE_MAX_PROVIDERS 4
struct provider_reg_t { const char* prefix; size_t plen; const storage_provider_t* p; };
static provider_reg_t providers[STORAGE_MAX_PROVIDERS];
static int providerCount = 0;

bool storageRegisterProvider(const char* prefix, const storage_provider_t* provider) {
  if (!prefix || !*prefix || !provider || !provider->get) return false;
  if (providerCount >= STORAGE_MAX_PROVIDERS) {
    warn("storage: provider table full, dropping '%s'\n", prefix);
    return false;
  }
  providers[providerCount++] = { prefix, strlen(prefix), provider };
  return true;
}

/* Returns the provider owning `key`, with `key` advanced past its prefix. */
static const storage_provider_t* providerFor(const char*& key) {
  if (!key) return nullptr;
  for (int i = 0; i < providerCount; i++) {
    if (strncmp(key, providers[i].prefix, providers[i].plen) == 0) {
      key += providers[i].plen;
      return providers[i].p;
    }
  }
  return nullptr;
}

bool storageExists(const char* key) {
  const char* pk = key;
  if (const storage_provider_t* pv = providerFor(pk)) {
    if (pv->exists) return pv->exists(pk);
    char tmp[160];
    return pv->get(pk, tmp, sizeof(tmp));
  }
  CFG_LOCK();
  bool exists;
  if (!sdbExistsLocked(key, exists)) {
    cJSON* node = resolveKey(key);
    exists = node && !cJSON_IsObject(node) && !cJSON_IsArray(node);
  }
  CFG_UNLOCK();
  return exists;
}

int storageGetInt(const char* key, int def) {
  const char* pk = key;
  if (const storage_provider_t* pv = providerFor(pk)) {
    char tmp[32];
    return pv->get(pk, tmp, sizeof(tmp)) ? atoi(tmp) : def;
  }
  CFG_LOCK();
  int result = def;
  std::string sv;
  if (sdbGetLocked(key, sv)) {
    result = atoi(sv.c_str());
  } else {
    cJSON* node = resolveKey(key);
    if (node) {
      if (cJSON_IsNumber(node)) result = node->valueint;
      else if (cJSON_IsString(node)) result = atoi(node->valuestring);
    }
  }
  CFG_UNLOCK();
  return result;
}

bool uiTelemetryWanted() {
#if CONFIG_SPANGAP_LCD
  return true;                    /* on-device screen renders the stats regardless */
#else
  return storageGetInt("wifi.sta.up", 0) != 0 || storageGetInt("wifi.ap.up", 0) != 0;
#endif
}

void storageGetStr(const char* key, char* out, size_t outLen, const char* def) {
  if (outLen == 0) return;
  const char* pk = key;
  if (const storage_provider_t* pv = providerFor(pk)) {
    if (!pv->get(pk, out, outLen)) safeStrncpy(out, def, outLen);
    return;
  }
  CFG_LOCK();
  std::string sv;
  if (sdbGetLocked(key, sv)) { safeStrncpy(out, sv.c_str(), outLen); CFG_UNLOCK(); return; }
  cJSON* node = resolveKey(key);
  if (!node) { CFG_UNLOCK(); safeStrncpy(out, def, outLen); return; }
  if (cJSON_IsString(node)) { safeStrncpy(out, node->valuestring, outLen); CFG_UNLOCK(); return; }
  if (cJSON_IsNumber(node)) { snprintf(out, outLen, "%d", node->valueint); CFG_UNLOCK(); return; }
  CFG_UNLOCK();
  safeStrncpy(out, def, outLen);
}

std::string storageGetStr(const char* key, const char* def) {
  const char* pk = key;
  if (const storage_provider_t* pv = providerFor(pk)) {
    char tmp[256];
    return pv->get(pk, tmp, sizeof(tmp)) ? std::string(tmp) : std::string(def ? def : "");
  }
  CFG_LOCK();
  std::string out;
  if (sdbGetLocked(key, out)) { CFG_UNLOCK(); return out; }
  cJSON* node = resolveKey(key);
  if (node && cJSON_IsString(node))      out = node->valuestring;
  else if (node && cJSON_IsNumber(node)) out = std::to_string(node->valueint);
  else                                   out = def ? def : "";
  CFG_UNLOCK();
  return out;
}

void storageSet(const char* key, int val) {
  std::string op;
  opAppendKVInt(op, 'S', key, val);
  storageEmitOp(op, /*silentSingle=*/false);
}

void storageSet(const char* key, const char* val) {
  /* Dedup against the committed value now happens in the actor (load-bearing
   * against notify floods, but moved so it sees the real committed state). */
  std::string op;
  opAppendKV(op, 'S', key, val);
  storageEmitOp(op, /*silentSingle=*/false);
}

/* ---- raw-binary value access (SDB_DATA fields) ---- */

static void hexEncodeStr(const uint8_t* p, size_t n, std::string& out) {
  static const char* H = "0123456789abcdef";
  out.clear(); out.reserve(n * 2);
  for (size_t i = 0; i < n; i++) { out.push_back(H[p[i] >> 4]); out.push_back(H[p[i] & 0xf]); }
}
static size_t hexDecodeBuf(const char* s, uint8_t* out, size_t maxOut) {
  auto nib = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
  };
  size_t n = 0;
  while (s[0] && s[1] && n < maxOut) {
    int hi = nib(s[0]), lo = nib(s[1]);
    if (hi < 0 || lo < 0) break;
    out[n++] = (uint8_t)((hi << 4) | lo);
    s += 2;
  }
  return n;
}

void storageSetData(const char* key, const void* data, size_t len) {
  std::string hex;
  hexEncodeStr((const uint8_t*)data, len, hex);
  storageSet(key, hex.c_str());
}

bool storageGetData(const char* key, void* out, size_t* len) {
  if (!len) return false;
  size_t cap = *len;
  CFG_LOCK();
  sdb_match m;
  if (sdbRoute(key, m)) {
    /* structured DATA field — read raw, no transcode */
    bool ok = false;
    if (m.tail.size() == 2 && m.reg->schema->find(m.tail[1].c_str())) {
      sdb_store* st = sdbResolveLoaded(m);
      *len = cap;
      ok = sdbGetFieldBin(st, m.tail[0].c_str(), m.tail[1].c_str(), out, len);
    } else *len = 0;
    CFG_UNLOCK();
    return ok;
  }
  /* flat key — value is stored hex (JSON can't hold NULs); decode it */
  std::string hex;
  cJSON* node = resolveKey(key);
  if (node && cJSON_IsString(node)) hex = node->valuestring;
  CFG_UNLOCK();
  *len = 0;
  if (hex.empty() || (hex.size() & 1)) return false;
  size_t need = hex.size() / 2;
  if (need > cap) { *len = need; return false; }
  *len = hexDecodeBuf(hex.c_str(), (uint8_t*)out, cap);
  return *len == need;
}

/* Default writes don't fire change subscriptions: by definition the value
 * was absent before, and these are firmware-bundled defaults being seeded
 * once (typically dozens at first boot), not real config changes. Without
 * this, broad subscriptions like net's "s." flood inboxes during install. */
bool storageDefault(const char* key, const char* val) {
  /* DEFAULT op: the actor sets the key only if it is currently unset, and the
   * SILENT flag suppresses notification (defaults are not real changes). The
   * return value is a pre-check (benign TOCTOU on the return only; the
   * conditional itself is resolved race-free inside the actor). */
  bool wasUnset = !storageExists(key);
  std::string op;
  opAppendKV(op, 'd', key, val);
  storageEmitOp(op, /*silentSingle=*/true);
  return wasUnset;
}

bool storageDefault(const char* key, int val) {
  char buf[16];
  snprintf(buf, sizeof(buf), "%d", val);
  return storageDefault(key, buf);
}

/** Internal: does any node exist at this path (any type, including arrays)? */
static bool pathPresent(const char* key) {
  CFG_LOCK();
  cJSON* node = navigatePath(cfgRoot, key);
  CFG_UNLOCK();
  return node != nullptr;
}

static bool defaultTreeImpl(const char* fullKey, const cJSON* node, bool atRoot) {
  if (!node || cJSON_IsNull(node)) return false;

  if (cJSON_IsObject(node)) {
    bool wrote = false;
    for (cJSON* item = node->child; item; item = item->next) {
      if (!item->string) continue;
      char childKey[128];
      if (atRoot)
        safeStrncpy(childKey, item->string, sizeof(childKey));
      else
        snprintf(childKey, sizeof(childKey), "%s.%s", fullKey, item->string);
      wrote |= defaultTreeImpl(childKey, item, false);
    }
    return wrote;
  }

  if (atRoot) return false;  /* a non-object at the bare prefix has no key to set */

  if (cJSON_IsArray(node)) {
    if (pathPresent(fullKey)) return false;
    storageSetTree(fullKey, cJSON_Duplicate(node, true));
    return true;
  }
  if (cJSON_IsString(node))
    return storageDefault(fullKey, node->valuestring);
  if (cJSON_IsNumber(node))
    return storageDefault(fullKey, node->valueint);
  return false;
}

bool storageDefaultTree(const char* prefix, const cJSON* json) {
  if (!json) return false;
  bool prefixEmpty = (!prefix || !*prefix);
  storageBeginSilent();
  bool wrote = defaultTreeImpl(prefixEmpty ? "" : prefix, json, prefixEmpty);
  storageEnd();
  return wrote;
}

bool storageDefaultTree(const char* prefix, const char* jsonStr) {
  if (!jsonStr) return false;
  cJSON* j = cJSON_Parse(jsonStr);
  if (!j) return false;
  bool ret = storageDefaultTree(prefix, j);
  cJSON_Delete(j);
  return ret;
}

void storageUnset(const char* key) {
  /* Unified with storageDeleteTree (D12): one DELETE op, which the actor turns
   * into a null-in-patch (whole subtree removed) plus markExternalsDeletedUnder. */
  std::string op;
  opAppendDelete(op, key);
  storageEmitOp(op, /*silentSingle=*/false);
}

void storageSetTree(const char* key, cJSON* val) {
  if (!val) return;
  /* Serialize the subtree into the op as a 'J' value, then delete the caller's
   * tree (ownership contract unchanged for callers). */
  char* json = cJSON_PrintUnformatted(val);
  cJSON_Delete(val);
  if (!json) return;
  std::string op;
  opAppendKVJson(op, 'S', key, json, strlen(json));
  cJSON_free(json);
  storageEmitOp(op, /*silentSingle=*/false);
}

/** Flag every external file at or below `keyOrPrefix` for deletion (the
 *  external IS the key, or lives under it). The actual fs_remove + unregister
 *  happens on the next writeSettingsFile flush, keeping all external file I/O
 *  on the saving task. NOT the reverse direction: when the key is a sub-key
 *  *under* an external (e.g. deleting one message), no external matches here
 *  and routePatchDirty just marks that file dirty for rewrite. Caller holds
 *  CFG_LOCK. Returns true if any external was flagged. */
static bool markExternalsDeletedUnder(const char* keyOrPrefix) {
  std::string arg = stripDots(keyOrPrefix);
  if (arg.empty()) return false;
  std::string argDot = arg + ".";   /* trailing dot: id.0 must not match id.01 */
  bool any = false;
  for (auto& ext : externals) {
    bool match = (ext.prefix == arg) ||
                 (ext.prefix.size() >= argDot.size() &&
                  ext.prefix.compare(0, argDot.size(), argDot) == 0);
    if (match) { ext.pendingDelete = true; any = true; }
  }
  return any;
}

void storageDeleteTree(const char* keyOrPrefix) {
  if (!keyOrPrefix || !*keyOrPrefix) return;
  /* Unified with storageUnset on one DELETE op (D12): the actor adds a null to
   * the patch (RFC 7396 whole-subtree removal via deepMerge) AND calls
   * markExternalsDeletedUnder so an owning external file is dropped on the next
   * flush. Routes through the coalesced, back-pressure-retried browser patch. */
  std::string op;
  opAppendDelete(op, keyOrPrefix);
  storageEmitOp(op, /*silentSingle=*/false);
}

void storageSave() {
  /* Force a flush now and block until it completes. A SAVE op carries a
   * semaphore the persist worker gives once writeSettingsFile returns (D:
   * never call from the storage task — it must not wait on its own actor). */
  if (xTaskGetCurrentTaskHandle() == storageHandle) {
    warn("storage: storageSave from the storage task is unsupported\n");
    return;
  }
  /* No persist worker yet: storageInit() spawns it, and the early spangapInit()
   * foundations run before that. Flush inline on the caller — a SAVE op would
   * queue a semaphore nobody can ever give and time out after 30 s. */
  if (!saveWorkerHandle) { writeSettingsFile(); return; }
  SemaphoreHandle_t sem = xSemaphoreCreateBinary();
  if (!sem) return;
  std::string buf;
  buf.push_back(0);
  buf.push_back('W'); opPutPtr(buf, sem);
  storageSubmit(std::move(buf), /*sync=*/false);  /* delivery only; we wait on sem */
  if (xSemaphoreTake(sem, pdMS_TO_TICKS(30000)) != pdTRUE)
    warn("storage: save timed out\n");
  vSemaphoreDelete(sem);
}

void storageNewTreeFile(const char* prefix) {
  std::string p = stripDots(prefix);
  if (p.empty()) return;
  /* The basename must survive fs_dirent_t's name[64] on the next boot's
   * rescan — a longer name would be re-registered truncated (wrong prefix).
   * Refuse; the subtree just persists into root.json instead. */
  if (p.size() + 8 /* ".json.gz" */ >= 64) {
    warn("storage: external prefix too long for dirent (%u B): %s\n",
         (unsigned)p.size(), p.c_str());
    return;
  }

  CFG_LOCK();
  /* Idempotent. If a just-deleted prefix is being re-created before the flush
     processed its pendingDelete, cancel that delete and reuse the entry. */
  for (auto& ext : externals) {
    if (ext.prefix == p) {
      ext.pendingDelete = false;
      CFG_UNLOCK();
      return;
    }
  }
  external_t ext;
  ext.prefix = p;
  ext.path   = std::string(fsStateDir()) + "/storage/external/" + p + ".json";
  externals.push_back(std::move(ext));
  CFG_UNLOCK();

  /* No fs I/O here: the physical file is created on the next flush by
     writeExternalFile (on the saving task) as soon as a key under `p` marks it
     dirty — which the caller does immediately after this returns. Registration
     alone routes those writes to the file, so we keep blocking fs I/O off the
     caller's itsPoll loop. A reboot before the first flush simply loses the
     (also-unsaved) registration, re-created on the conversation's next write —
     no orphaned file, no new data-loss window beyond the existing save delay. */
}

/* ---- Structured record store registration ---- */

void storageStructuredDB(const char* name, const char* keyPattern,
                         const sdb_schema* schema, const storage_db_opts& opts) {
  if (!name || !keyPattern || !schema) return;

  CFG_LOCK();
  for (auto* r : g_sdbRegs) if (r->name == name) { CFG_UNLOCK(); return; }  /* idempotent */
  sdb_reg* r  = new sdb_reg();
  r->name     = name;
  r->pat      = splitDots(keyPattern);
  r->patLen   = r->pat.size();
  for (auto& seg : r->pat) {                 /* literal prefix up to the first wildcard */
    if (seg == "$") break;
    if (!r->litPrefix.empty()) r->litPrefix += '.';
    r->litPrefix += seg;
  }
  if (!r->litPrefix.empty()) r->litPrefix += '.';
  r->filePat  = opts.persist ? opts.persist : "";
  r->schema   = schema;
  r->persist  = opts.persist != nullptr;
  r->browserMirror = opts.browserMirror;
  r->evict    = opts.evict;
  r->cap      = opts.cap;
  g_sdbRegs.push_back(r);
  CFG_UNLOCK();

  /* Publish the declaration into the ephemeral, browser-synced, firmware-only
   * `storage.db.<name>` registry so the browser can decode the raw record
   * files it is shipped. Rebuilt from code each boot (never persisted). */
  cJSON* d = cJSON_CreateObject();
  cJSON_AddStringToObject(d, "pattern", keyPattern);
  if (opts.persist) cJSON_AddStringToObject(d, "file", opts.persist);
  cJSON_AddNumberToObject(d, "persist",    opts.persist ? 1 : 0);
  cJSON_AddNumberToObject(d, "schema_id",  schema->schema_id);
  cJSON_AddNumberToObject(d, "schema_ver", schema->schema_ver);
  cJSON_AddNumberToObject(d, "hdr_size",   schema->hdr_size);
  cJSON* farr = cJSON_CreateArray();
  for (auto& f : schema->fields) {
    cJSON* fo = cJSON_CreateObject();
    cJSON_AddStringToObject(fo, "name", f.name.c_str());
    cJSON_AddNumberToObject(fo, "kind", f.kind);
    cJSON_AddNumberToObject(fo, "off",  f.off);
    cJSON_AddNumberToObject(fo, "width", f.width);
    cJSON_AddItemToArray(farr, fo);
  }
  cJSON_AddItemToObject(d, "fields", farr);
  std::string rk = std::string("storage.db.") + name;
  storageSetTree(rk.c_str(), d);   /* ephemeral (bare prefix), synced, takes ownership */
}

/* ---- one-way migration: cfgRoot subtrees -> record stores ---- */

/* Walk cfgRoot following a store's key pattern; at each instance subtree pack
 * every record's schema fields into the store and record the (parent,leaf) to
 * detach afterwards. Caller holds CFG_LOCK. */
static void migrateWalk(cJSON* node, sdb_reg* r, size_t depth,
                        std::vector<std::string>& binds,
                        std::vector<std::pair<cJSON*, std::string>>& detach,
                        int& packed) {
  if (!node) return;
  if (depth == r->patLen) {
    /* `node` is the instance subtree: an object of <record> children. */
    sdb_store* st = sdbInstance(r, binds);
    if (!st->loaded) sdbLoad(st);
    bool any = false;
    for (cJSON* rec = node->child; rec; rec = rec->next) {
      if (!rec->string || !cJSON_IsObject(rec)) continue;
      for (cJSON* fld = rec->child; fld; fld = fld->next) {
        if (!fld->string) continue;
        if (!r->schema->find(fld->string)) continue;   /* skip redundant fields (e.g. peer) */
        std::string v;
        if (cJSON_IsString(fld))      v = fld->valuestring;
        else if (cJSON_IsNumber(fld)) v = std::to_string(fld->valueint);
        else continue;
        sdbSetField(st, rec->string, fld->string, v.c_str());
        any = true;
      }
    }
    if (any) packed++;
    return;
  }
  const std::string& pseg = r->pat[depth];
  if (pseg == "$") {
    for (cJSON* c = node->child; c; c = c->next) {
      if (!c->string) continue;
      binds.push_back(c->string);
      if (depth + 1 == r->patLen) detach.emplace_back(node, c->string);
      migrateWalk(c, r, depth + 1, binds, detach, packed);
      binds.pop_back();
    }
  } else {
    cJSON* c = cJSON_GetObjectItem(node, pseg.c_str());
    if (c) {
      if (depth + 1 == r->patLen) detach.emplace_back(node, pseg);
      migrateWalk(c, r, depth + 1, binds, detach, packed);
    }
  }
}

void storageDbMigrate() {
  std::string oldDir = fsStatePath("/storage/external.old");
  std::string curDir = fsStatePath("/storage/external");
  struct stat st;

  CFG_LOCK();
  if (fs_stat(oldDir.c_str(), &st) == 0) { CFG_UNLOCK(); return; }   /* already migrated */

  int packed = 0;
  std::vector<std::pair<cJSON*, std::string>> detach;
  for (auto* r : g_sdbRegs) {
    if (!r->persist) continue;
    std::vector<std::string> binds;
    migrateWalk(cfgRoot, r, 0, binds, detach, packed);
  }
  /* Detach the migrated subtrees from cfgRoot so they can't re-mirror or fall
   * back into root.json. */
  for (auto& d : detach) cJSON_DeleteItemFromObject(d.first, d.second.c_str());

  /* Collapse every legacy external back into root.json: their message data now
   * lives in the stores; anything else they held (contacts, identity) is still
   * in cfgRoot and, with the externals forgotten, persists via root.json. This
   * is what makes renaming the whole external/ dir safe. */
  externals.clear();
  rootDirty = true;
  CFG_UNLOCK();

  /* Durable before we touch the old data: flush the new stores + root.json. */
  storageSave();

  /* Done-marker + recovery backup. Keep external.old (don't delete); a crash
   * before this rename simply re-runs the migration next boot. */
  fs_rename(curDir.c_str(), oldDir.c_str());
  info("storage_db: migrated %d conversation(s) to record stores\n", packed);
}

void storageDbMigrateStore(const char* name) {
  if (!name || !*name) return;
  std::string marker = fsStatePath((std::string("/storage/migrated-") + name).c_str());
  struct stat st;

  CFG_LOCK();
  if (fs_stat(marker.c_str(), &st) == 0) { CFG_UNLOCK(); return; }   /* already done */

  sdb_reg* reg = nullptr;
  for (auto* r : g_sdbRegs) if (r->name == name) { reg = r; break; }
  if (!reg || !reg->persist) { CFG_UNLOCK(); return; }   /* unknown or RAM-only */

  int packed = 0;
  std::vector<std::pair<cJSON*, std::string>> detach;
  std::vector<std::string> binds;
  migrateWalk(cfgRoot, reg, 0, binds, detach, packed);
  /* Detach the packed subtree so it can't re-mirror or fall back into root.json. */
  for (auto& d : detach) cJSON_DeleteItemFromObject(d.first, d.second.c_str());
  rootDirty = true;
  CFG_UNLOCK();

  /* Durable before we mark done: flush the new store(s) + the shrunk root.json. */
  storageSave();

  /* Per-store done-marker (touch an empty file). A crash before this re-runs. */
  int f = fs_open(marker.c_str(), "w");
  if (f >= 0) fs_close(f);
  info("storage_db: migrated store '%s' (%d instance(s))\n", name, packed);
}

bool storageDbDropInstance(const char* instancePrefix) {
  if (!instancePrefix || !*instancePrefix) return false;
  CFG_LOCK();
  bool routes = sdbRoutes(instancePrefix);
  CFG_UNLOCK();
  if (!routes) return false;
  /* A DELETE op routes through sdbApplyOpLocked (tail 0 → drop the instance,
   * remove its file, synthesize the subtree-gone notification). */
  storageDeleteTree(instancePrefix);
  return true;
}

cfg_type_t storageGetType(const char* key) {
  CFG_LOCK();
  cJSON* node = resolveKey(key);
  cfg_type_t t = (node && cJSON_IsNumber(node)) ? CFG_INT : CFG_STR;
  CFG_UNLOCK();
  return t;
}

/* ---- Bulk operations ---- */

/** Walk src subtree, append a SET op for each leaf at the corresponding dst
 *  path. Reads cfgRoot for the onlyIfExists guard, so the caller holds the
 *  lock; the ops are submitted after the lock is released. */
static void walkAndCopyOps(std::string& buf, cJSON* node, const std::string& srcPre,
                           const std::string& dstPre, bool onlyIfExists) {
  int idx = 0;
  cJSON* item;
  cJSON_ArrayForEach(item, node) {
    char idxBuf[12];
    const char* name = item->string;
    if (!name) { snprintf(idxBuf, sizeof(idxBuf), "%d", idx); name = idxBuf; }
    idx++;
    std::string srcKey = srcPre + "." + name;
    std::string dstKey = dstPre + "." + name;
    if (cJSON_IsObject(item) || cJSON_IsArray(item)) {
      walkAndCopyOps(buf, item, srcKey, dstKey, onlyIfExists);
    } else {
      if (onlyIfExists && !navigatePath(cfgRoot, dstKey.c_str())) continue;
      if (cJSON_IsNumber(item))      opAppendKVInt(buf, 'S', dstKey.c_str(), item->valueint);
      else if (cJSON_IsString(item)) opAppendKV(buf, 'S', dstKey.c_str(), item->valuestring);
    }
  }
}

/* Read the source under the lock and compose SET ops into one message; submit
 * after the lock is released (the actor would deadlock taking it again). Loses
 * source-stability during the copy — callers are init-time, acceptable. */
void storageCopy(const char* srcPrefix, const char* dstPrefix, bool onlyIfTargetKeyExists) {
  std::string src = stripDots(srcPrefix);
  std::string dst = stripDots(dstPrefix);
  std::string buf;
  buf.push_back(0);   /* notify */

  CFG_LOCK();
  cJSON* srcNode = navigatePath(cfgRoot, src.c_str());
  if (srcNode) {
    if (!cJSON_IsObject(srcNode) && !cJSON_IsArray(srcNode)) {
      if (!(onlyIfTargetKeyExists && !navigatePath(cfgRoot, dst.c_str()))) {
        if (cJSON_IsNumber(srcNode))      opAppendKVInt(buf, 'S', dst.c_str(), srcNode->valueint);
        else if (cJSON_IsString(srcNode)) opAppendKV(buf, 'S', dst.c_str(), srcNode->valuestring);
      }
    } else {
      walkAndCopyOps(buf, srcNode, src, dst, onlyIfTargetKeyExists);
    }
  }
  CFG_UNLOCK();

  if (buf.size() > 1) storageSubmit(std::move(buf), /*sync=*/true);
}

void storageCopyNoNotify(const char* srcPrefix, const char* dstPrefix, bool onlyIfTargetKeyExists) {
  std::string src = stripDots(srcPrefix);
  std::string dst = stripDots(dstPrefix);
  if (onlyIfTargetKeyExists) return;   /* unchanged: never copies in this mode */

  /* Serialize the whole source subtree under the lock and emit it as one SILENT
   * SET 'J' op — the actor's deepMerge places/merges it at dst exactly as the
   * old direct merge did, but through the actor (no foreign-task write). */
  CFG_LOCK();
  cJSON* srcNode = navigatePath(cfgRoot, src.c_str());
  char* json = srcNode ? cJSON_PrintUnformatted(srcNode) : nullptr;
  CFG_UNLOCK();
  if (!json) return;
  std::string buf;
  buf.push_back(OP_F_SILENT);
  opAppendKVJson(buf, 'S', dst.c_str(), json, strlen(json));
  cJSON_free(json);
  storageSubmit(std::move(buf), /*sync=*/true);
}

int storageArrayCount(const char* prefix) {
  std::string pre = stripDots(prefix);
  CFG_LOCK();
  cJSON* node = navigatePath(cfgRoot, pre.c_str());
  if (!node) { CFG_UNLOCK(); return 0; }
  int count;
  if (cJSON_IsArray(node)) {
    count = cJSON_GetArraySize(node);
  } else {
    count = 0;
    char key[12];
    for (;;) {
      snprintf(key, sizeof(key), "%d", count);
      if (!cJSON_GetObjectItem(node, key)) break;
      count++;
    }
  }
  CFG_UNLOCK();
  return count;
}

void storageForEach(const char* prefix, void (*cb)(const char* key, const char* val)) {
  {
    const char* pk = prefix;
    if (const storage_provider_t* pv = providerFor(pk)) {
      if (pv->forEach) pv->forEach(pk, cb);
      return;
    }
  }
  std::string pre = stripDots(prefix);
  /* A prefix that lands in a record store iterates its instance(s) instead of
   * cfgRoot — collect under the lock, then invoke cb after releasing it (a cb
   * that re-enters storage would re-take the recursive lock; keep parity with
   * the collect-then-emit CLI discipline). */
  std::vector<std::string> routed;
  CFG_LOCK();
  if (sdbForEachUnderLocked(pre.c_str(), routed)) {
    CFG_UNLOCK();
    for (size_t i = 0; i + 1 < routed.size(); i += 2) cb(routed[i].c_str(), routed[i + 1].c_str());
    return;
  }
  cJSON* node = pre.empty() ? cfgRoot : navigatePath(cfgRoot, pre.c_str());
  if (!node) { CFG_UNLOCK(); return; }
  if (cJSON_IsObject(node) || cJSON_IsArray(node)) {
    walkLeaves(node, pre.c_str(), [](const char* key, const char* val, void* ctx) {
      auto cb = (void (*)(const char*, const char*))ctx;
      cb(key, val);
    }, (void*)cb);
  } else {
    char valBuf[32];
    const char* val;
    if (cJSON_IsString(node)) val = node->valuestring;
    else if (cJSON_IsNumber(node)) { snprintf(valBuf, sizeof(valBuf), "%d", node->valueint); val = valBuf; }
    else { CFG_UNLOCK(); return; }
    cb(pre.c_str(), val);
  }
  CFG_UNLOCK();
}

/* The walk collects into the calling task's own list; cb runs once the lock is
 * released. */
static thread_local std::vector<std::pair<std::string, std::string>>* s_unlockedRows = nullptr;

void storageForEachUnlocked(const char* prefix, void (*cb)(const char* key, const char* val)) {
  if (!cb) return;
  std::vector<std::pair<std::string, std::string>> rows;
  auto* outer = s_unlockedRows;
  s_unlockedRows = &rows;
  storageForEach(prefix, [](const char* key, const char* val) {
    s_unlockedRows->emplace_back(key ? key : "", val ? val : "");
  });
  s_unlockedRows = outer;
  for (auto& r : rows) cb(r.first.c_str(), r.second.c_str());
}

void storageList(cli_write_fn write) {
  std::string out;
  CFG_LOCK();
  bool empty = (!cfgRoot || !cfgRoot->child);
  if (!empty) walkTreeCollect(cfgRoot, "", out);
  CFG_UNLOCK();
  if (empty) { write("(empty)\n", 8); return; }
  emitLines(out, write);   /* write outside CFG_LOCK — see walkTreeCollect */
}

/* ---- CLI commands ---- */

/* Shared tail for `set`/`reset`: reject the read-only fw.* namespace, write the
 * value, then re-apply log levels when a logging key changed. */
static void setConfigVar(const char* key, const char* val) {
    if (isFw(key)) { cliPrintf("err: fw.* is read-only firmware identity (compile-time)\n"); return; }
    storageSet(key, val);
    if (strncmp(key, "s.log", 5) == 0)
        logApplyLevels();
}

static void cmdSet(const char* a) {
    if (strcmp(a, "help") == 0) { cliPrintf("%-*s set config variable (bare `set <key>` sets 1)\n", CLI_HELP_COL, "set <key>[=<value>]"); return; }
    if (cliWantsHelp(a)) {
        cliPrintf("usage: set <key>[=<value>]  (or: set <key> <value>)\n");
        cliPrintf("  the key ends at the first space or '='; the value is the rest of the\n");
        cliPrintf("  line and may hold '=' or spaces (set k=v, set k = v, set k v)\n");
        cliPrintf("  bare `set <key>` sets 1; fw.* is read-only\n");
        return;
    }
    while (*a == ' ') a++;
    /* The key runs up to the first separator — a space or an '='. The T-Deck
     * keyboard has no '=' key, so a space is an equally valid separator; either
     * character ends the key, and either may carry spaces on either side. The
     * value is everything after, so it may itself contain '=' or spaces:
     *   set k=v   set k = v   set k v   set k =v   →  key "k", value "v"
     * A bare `set <key>` with no separator is shorthand for `set <key>=1`. */
    const char* p = a;
    while (*p && *p != ' ' && *p != '=') p++;
    /* Generous full-key buffer (change notifies carry keys at any length): a
     * record-store key, whose path carries a 64-hex identifier segment plus a
     * field name, must not be rejected here. */
    char key[128];
    size_t klen = p - a;
    if (klen == 0 || klen >= sizeof(key)) { cliPrintf("usage: set <key>[=<value>]  (or: set <key> <value>)\n"); return; }
    memcpy(key, a, klen); key[klen] = '\0';
    const char* val = "1";   /* bare `set <key>` → 1 */
    if (*p) {
        while (*p == ' ') p++;              /* spaces before the separator */
        if (*p == '=') { p++; while (*p == ' ') p++; }   /* the '=', then spaces after */
        val = p;
    }
    setConfigVar(key, val);
}

static void cmdReset(const char* a) {
    if (strcmp(a, "help") == 0) { cliPrintf("%-*s set config variable to 0; factory: wipe state\n", CLI_HELP_COL, "reset <key>|factory"); return; }
    if (cliWantsHelp(a)) {
        cliPrintf("usage: reset <key> | reset factory [flash|sd|both]\n");
        cliPrintf("  %-23s %s\n", "<key>", "set config variable to 0 (set <key>=0)");
        cliPrintf("  %-23s %s\n", "factory [flash|sd|both]", "wipe user state and reboot (default flash);");
        cliPrintf("  %-23s %s\n", "", "`reset factory -h` for details");
        return;
    }
    while (*a == ' ') a++;
    const char* p = a;
    while (*p && *p != ' ' && *p != '=') p++;   /* key is a single token */
    char key[128];
    size_t klen = p - a;
    if (klen == 0 || klen >= sizeof(key)) { cliPrintf("usage: reset <key>\n"); return; }
    memcpy(key, a, klen); key[klen] = '\0';
    setConfigVar(key, "0");
}

static void cmdUnset(const char* a) {
    if (cliWantsHelp(a)) { cliPrintf("%-*s delete config variable\n", CLI_HELP_COL, "unset <key>"); return; }
    if (!*a) { cliPrintf("usage: unset <key>\n"); return; }
    storageDeleteTree(a);
}

static void cmdShow(const char* a) {
    if (strcmp(a, "help") == 0) { cliPrintf("%-*s show config variables\n", CLI_HELP_COL, "show [<prefix>]"); return; }
    if (cliWantsHelp(a)) {
        cliPrintf("usage: show [<prefix>]\n");
        cliPrintf("  bare `show` lists every variable; <prefix> is an exact key or subtree,\n");
        cliPrintf("  else its last dotted segment matches as a prefix (show s.net.ho)\n");
        return;
    }
    auto write = [](const char* d, size_t l) { cliPrintf("%.*s", (int)l, d); };

    if (!*a) {
        storageList(write);
        return;
    }

    /* Collect all matched output into `out` UNDER the lock, then emit it after
     * releasing the lock. The blocking transport write must not run while
     * CFG_LOCK is held (see walkTreeCollect). */
    std::string out;
    bool found = false;
    bool prefixTooLong = false;

    CFG_LOCK();
    /* Try exact path first */
    cJSON* node = navigatePath(cfgRoot, a);
    if (node) {
        if (cJSON_IsObject(node) || cJSON_IsArray(node)) walkTreeCollect(node, a, out);
        else                                             appendLeaf(out, a, node);
        found = true;   /* an exact path is a match even if it prints nothing */
    } else if (const char* lastDot = strrchr(a, '.')) {
        /* Partial last-segment match. parentPath matches storage's full-key
         * capacity — was 64, too small for paths with 64-char SHA-256 hex
         * segments. */
        char parentPath[128];
        size_t parentLen = lastDot - a;
        if (parentLen >= sizeof(parentPath)) {
            prefixTooLong = true;
        } else {
            memcpy(parentPath, a, parentLen);
            parentPath[parentLen] = '\0';
            cJSON* parent = navigatePath(cfgRoot, parentPath);
            if (parent && cJSON_IsObject(parent)) {
                const char* partial = lastDot + 1;
                size_t partialLen = strlen(partial);
                cJSON* item;
                cJSON_ArrayForEach(item, parent) {
                    if (item->string && strncmp(item->string, partial, partialLen) == 0) {
                        /* parentPath up to 127 chars + '.' + item->string. cJSON
                         * string keys are bounded by what we've stored (≤ 95
                         * per the navigatePath limit), so 256 is comfortable. */
                        char key[256];
                        snprintf(key, sizeof(key), "%s.%s", parentPath, item->string);
                        if (cJSON_IsObject(item) || cJSON_IsArray(item)) walkTreeCollect(item, key, out);
                        else                                             appendLeaf(out, key, item);
                        found = true;
                    }
                }
            }
        }
    } else {
        /* No dot — match against root children */
        size_t len = strlen(a);
        cJSON* item;
        cJSON_ArrayForEach(item, cfgRoot) {
            if (item->string && strncmp(item->string, a, len) == 0) {
                if (cJSON_IsObject(item) || cJSON_IsArray(item)) walkTreeCollect(item, item->string, out);
                else                                             appendLeaf(out, item->string, item);
                found = true;
            }
        }
    }
    CFG_UNLOCK();

    if (prefixTooLong) { cliPrintf("(prefix too long)\n"); return; }
    emitLines(out, write);
    if (!found) cliPrintf("(no matches)\n");
}

static void cmdSave(const char* a) {
    if (cliWantsHelp(a)) { cliPrintf("%-*s write settings to flash now\n", CLI_HELP_COL, "save"); return; }
    storageSave();
}

void storageRegisterCmds() {
    cliRegisterCmd("set", cmdSet);
    cliRegisterCmd("reset", cmdReset);
    cliRegisterCmd("unset", cmdUnset);
    cliRegisterCmd("show", cmdShow);
    cliRegisterCmd("save", cmdSave);
}

/* ---- Config DataChannel handling (single-session via WebRTC router) ---- */

/* One packet per JSON message. The webrtc router (webrtc_task.cpp) holds
 * the single-session constraint; by the time a DC reaches us, the peer
 * is authenticated. We carry the single client handle, coalesce changes
 * into one patch tree, and flush it as one packet per main-loop pass. */

/* Streamed full dump. The saved-announce stores (rnsd, lxmf) push cfgRoot far
 * past any single ITS packet, so the dump is split into multiple JSON messages,
 * each under DC_DUMP_MAX. The browser deep-merges every message it receives, so
 * each chunk need only carry its subtree at the right place — structure is
 * mirrored as nested objects (NOT dotted paths: announce keys are opaque
 * dest-hashes that may contain '.'). A {"__dump":"b"}/{"__dump":"e"} pair
 * brackets the stream so the browser can defer its post-dump pending-set
 * re-flush until full state has landed. Every piece the build or the sender
 * fails to deliver is counted (dcDumpLost), and the end marker carries a
 * non-zero count as {"__dump":"e","lost":N} so the browser can say the page is
 * incomplete. */

/* A conservative body budget for one streamed chunk. The server→client window
 * is far larger (fromCap/maxMsg at itsServerPortOpen below), and a single leaf
 * over this — a Nomad page — rides its own oversized chunk up to that guard;
 * what this bounds is how much the chunker packs together, leaving room for
 * the packet header plus the path wrapper a deep subtree (e.g.
 * s.<...>.<64-char-hash>) adds around its payload, since the per-unit size
 * below is an estimate and not the exact printed length. */
static constexpr size_t DC_DUMP_MAX   = 14000;
static_assert(DC_DUMP_MAX + 2048 <= CONFIG_SPANGAP_STORAGE_DC_MSG_MAX,
              "a dump chunk and its wrapper must fit the storage DC message guard");
static constexpr int    DC_DUMP_DEPTH = 32;     /* cfgRoot nests ~9 deep */

/* The full dump is pre-serialized into chunks (dcBuildDump) and streamed from
 * the storage task loop (dcPumpDump), paced to DC buffer space. It must NOT run
 * inside the connect callback or block on a send: the connect ack is withheld
 * until storageItsConnect returns (its.cpp gives the ackSem only after
 * onConnect), and the browser can't drain the stream until that ack lands — so
 * a blocking in-callback dump deadlocks the ack (client gives up after 3 s) and
 * freezes the inbox drain into a notify-drop storm. Streaming from the loop
 * keeps the ack instant and the inbox draining while back-pressure paces the
 * chunks. */
static std::vector<std::string> dcDumpQueue;        /* pending dump chunks, in order */
static size_t                   dcDumpPos     = 0;  /* next queue index to send */
static bool                     dcDumpPending = false;  /* build queued on next pump */
static uint32_t                 dcDumpLost    = 0;
static constexpr const char*    DC_DUMP_BEGIN = "{\"__dump\":\"b\"}";
static constexpr const char*    DC_DUMP_END   = "{\"__dump\":\"e\"}";

/* Printed length of a node's value (0 on alloc failure). */
static size_t dcNodePrintLen(cJSON* node) {
    char* s = cJSON_PrintUnformatted(node);
    if (!s) return 0;
    size_t n = strlen(s);
    cJSON_free(s);
    return n;
}

static cJSON* dcGetOrCreateObject(cJSON* parent, const char* name) {
    cJSON* o = cJSON_GetObjectItem(parent, name);
    if (o && cJSON_IsObject(o)) return o;
    o = cJSON_CreateObject();
    if (!o) return nullptr;
    if (!cJSON_AddItemToObject(parent, name, o)) { cJSON_Delete(o); return nullptr; }
    return o;
}

/* Where a running dump build emits its chunks: the off-actor builder's staging
 * vector. Only one dump build ever runs at a time (s_dumpBuilding guards). */
static std::vector<std::string>* s_dumpOut = nullptr;
static uint32_t                  s_dumpLost = 0;

/* Serialize the accumulated batch as one chunk, append it to *s_dumpOut, and
 * reset *batch to empty. No network I/O — dcPumpDump streams the queue out from
 * the task loop. */
static void dcDumpEmit(cJSON** batch, size_t* batchLen) {
    if (*batch && (*batch)->child) {
        char* text = cJSON_PrintUnformatted(*batch);
        if (text) {
            s_dumpOut->emplace_back(text);
            cJSON_free(text);
        } else {
            s_dumpLost++;
        }
        cJSON_Delete(*batch);
        *batch = cJSON_CreateObject();
    }
    *batchLen = 0;
}

/* Place a copy of `node` into `batch` at stack[0..depth) + name, creating the
 * mirror objects along the way. */
static bool dcBatchAdd(cJSON* batch, const char* const* stack, int depth,
                       const char* name, cJSON* node) {
    if (!batch) return false;
    cJSON* cur = batch;
    for (int i = 0; i < depth; i++) {
        cur = dcGetOrCreateObject(cur, stack[i]);
        if (!cur) return false;
    }
    cJSON* dup = cJSON_Duplicate(node, true);
    if (!dup) return false;
    if (!cJSON_AddItemToObject(cur, name, dup)) { cJSON_Delete(dup); return false; }
    return true;
}

/* Greedily pack subtrees into <=DC_DUMP_MAX chunks, recursing into objects too
 * big to fit as a unit. */
static void dcStreamNode(cJSON** batch, size_t* batchLen,
                         const char** stack, int depth,
                         const char* name, cJSON* node) {
    size_t m   = dcNodePrintLen(node);
    size_t est = m + strlen(name) + 8;          /* "name":{} + slack */

    if (cJSON_IsObject(node) && node->child && est > DC_DUMP_MAX
        && depth < DC_DUMP_DEPTH) {
        stack[depth] = name;
        for (cJSON* c = node->child; c; c = c->next)
            dcStreamNode(batch, batchLen, stack, depth + 1, c->string, c);
        return;
    }

    if (*batchLen && *batchLen + est > DC_DUMP_MAX)
        dcDumpEmit(batch, batchLen);

    if (!*batch) *batch = cJSON_CreateObject();
    if (!dcBatchAdd(*batch, stack, depth, name, node)) { s_dumpLost++; return; }
    *batchLen += est;

    /* A single unit at/over budget can't share a chunk — emit it now so the
     * next unit starts clean. dcPumpDump skips (with a warn) any chunk that
     * genuinely won't fit the DC buffer. */
    if (*batchLen >= DC_DUMP_MAX)
        dcDumpEmit(batch, batchLen);
}

/* Build the full dump into dcDumpQueue: a {"__dump":"b"} sentinel, the config
 * tree packed into <=DC_DUMP_MAX chunks, then {"__dump":"e"}. Pure RAM/CPU (no
 * network I/O); dcPumpDump streams the queue out paced to buffer space. What
 * could not be copied or printed is counted in s_dumpLost; a failed clone of
 * the tree yields the end marker alone, every top-level subtree counted lost. */
static void dcBuildDumpInto(std::vector<std::string>& out) {
    int64_t t0 = esp_timer_get_time();
    s_dumpOut = &out;
    s_dumpLost = 0;
    CFG_LOCK();
    cJSON* clone = cJSON_Duplicate(cfgRoot, true);
    uint32_t roots = clone ? 0 : (uint32_t)cJSON_GetArraySize(cfgRoot);
    CFG_UNLOCK();
    int64_t held = esp_timer_get_time() - t0;
    if (held > CFG_HOLD_WARN_US)
        warn("CFG_LOCK hold %lldms: dup full dump\n", held / 1000);
    if (!clone) {
        warn("storage: no memory to clone the tree for a dump\n");
        s_dumpLost = roots ? roots : 1;
        out.emplace_back(DC_DUMP_END);
        s_dumpOut = nullptr;
        return;
    }

    /* Remove secrets from the dump */
    cJSON* secrets = cJSON_DetachItemFromObject(clone, "secrets");
    if (secrets) cJSON_Delete(secrets);

    /* Synthesize the read-only fw.* identity subtree straight from the ROM
       string constants — never resident in cfgRoot, so it costs no steady-state
       RAM and can never be persisted or patched. The browser receives it in the
       initial dump alongside s.* and binds fw.name / fw.banner as plain text. */
    cJSON* fw = cJSON_CreateObject();
    if (fw) {
        cJSON_AddStringToObject(fw, "stub",   CONFIG_SPANGAP_FW_STUB);
        cJSON_AddStringToObject(fw, "name",   CONFIG_SPANGAP_FW_NAME);
        cJSON_AddStringToObject(fw, "banner", CONFIG_SPANGAP_FW_BANNER);
        cJSON_AddItemToObject(clone, "fw", fw);
    } else {
        s_dumpLost++;
    }

    /* Bracket the stream so the browser knows when the snapshot is complete. */
    out.emplace_back(DC_DUMP_BEGIN);

    cJSON* batch = cJSON_CreateObject();
    size_t batchLen = 0;
    const char* stack[DC_DUMP_DEPTH];
    for (cJSON* c = clone->child; c; c = c->next)
        dcStreamNode(&batch, &batchLen, stack, 0, c->string, c);
    dcDumpEmit(&batch, &batchLen);
    cJSON_Delete(batch);
    cJSON_Delete(clone);

    out.emplace_back(DC_DUMP_END);
    s_dumpOut = nullptr;
}

/* ---- Off-actor dump builder ----
 * dcBuildDumpInto is ~1 s of cJSON_Duplicate + serialization on a config tree
 * bloated by saved announces / Nomad pages. Run inline on the storage actor it
 * makes the actor deaf for that second — no ping→pong, no port-44 drain — which
 * trips the browser's 2 s liveness mid-connect and flaps the session in a
 * connect→dump→abort loop. So the build runs on a one-shot worker task instead:
 * only the cJSON_Duplicate holds CFG_LOCK (~half the time, and actor waits on
 * the lock are bounded well under the liveness window); serialization runs
 * lock-free. The actor adopts the finished queue on its next pass. A generation
 * counter discards a build whose session died mid-build. */
static std::vector<std::string> s_dumpStaging;
static std::atomic<bool>     s_dumpBuilding{false};
static std::atomic<bool>     s_dumpDone{false};
static std::atomic<uint32_t> s_dumpGen{0};       /* bumped on connect/disconnect */
static uint32_t              s_dumpBuildGen = 0; /* gen the running build captured */

static void dumpBuilderFn(void*) {
    dcBuildDumpInto(s_dumpStaging);
    s_dumpDone.store(true, std::memory_order_release);
    xTaskNotifyGive(storageHandle);              /* wake the actor's itsPoll */
    killSelf();
}

/* ---- browser mirror ----
 *
 * A change event does one thing here: record the KEY. Resolving its value and
 * folding it into a JSON tree happens in dcFlushPatch, once per loop pass.
 *
 * That split is load-bearing, not tidiness. dcAccumulateChange runs inline on
 * the actor for every changed key (the "" subscription is owned by the storage
 * task, so notifyChange calls it directly), which puts it in the middle of the
 * op-apply drain. Building the patch tree there cost a CFG_LOCK, an sdbRoute
 * (with its splitDots allocations) and a navigateOrCreate walk PER CHANGE — and
 * cJSON object lookup is a linear scan of the child list, so the walk grew with
 * the number of distinct keys already pending. Under a TCP announce firehose
 * (seven keys per announce, hundreds of announces between flushes) that is
 * quadratic, and it is paid on the actor's hot path even while the browser is
 * back-pressured and nothing can be sent. Now the hot path is one hash insert,
 * the tree is built once per flush from distinct keys, and a stuck browser
 * costs nothing but set inserts. Values resolved late are the CURRENT values,
 * which is what a coalesced merge patch is supposed to carry anyway. */

/* Ceiling on the dirty set while the browser takes nothing. Past it the delta
 * stream has failed and the mirror resyncs from a snapshot instead (see
 * dcQueueReload) — bounded RAM, instead of an unbounded set nobody is draining. */
static constexpr size_t DC_DIRTY_MAX = 4096;

/** Note a changed key for the browser mirror. Hot path: keep it O(1). */
static void dcAccumulateChange(const char* key, const char* val) {
    (void)val;
    if (dcHandle < 0) return;
    if (isSecret(key)) return;
    if (dcMirrorLost) return;
    if (dcDirtyKeys.size() >= DC_DIRTY_MAX) {
        warn("storage: mirror backlog %u keys, will re-dump\n", (unsigned)dcDirtyKeys.size());
        dcDirtyKeys.clear();
        dcMirrorLost = true;
        return;
    }
    dcDirtyKeys.insert(key);
}

/* Queue one message nulling `prefix` in the client's mirror: the merge form of
 * "this subtree is gone". Rides dcDumpQueue so it stays ordered against the
 * chunks around it. Runs on the storage task. */
static void dcQueueClear(const char* prefix) {
    char leaf[96];
    cJSON* clear = cJSON_CreateObject();
    cJSON* parent = clear ? navigateOrCreate(clear, prefix, leaf, sizeof(leaf)) : nullptr;
    if (parent) {
        cJSON_AddNullToObject(parent, leaf);
        char* t = cJSON_PrintUnformatted(clear);
        if (t) { dcDumpQueue.emplace_back(t); cJSON_free(t); }
    }
    cJSON_Delete(clear);
}

/* Queue a full reload of `prefix`: one message clearing the subtree, then its
 * current contents packed into DC_DUMP_MAX chunks.
 *
 * This is a resync, not an optimisation — a snapshot is never fewer bytes than a
 * patch carrying only what changed, so it belongs where the delta stream has
 * failed rather than anywhere a batch merely looks big. Two places qualify: a
 * client asking for an instance it has not mirrored before, and a backlog that
 * overran DC_DIRTY_MAX with nobody draining it. It is also the only form that
 * can express an eviction — the ephemeral cap drops the oldest records silently
 * and a merge patch has no way to say "these are gone" — so a resync is what
 * clears destinations the device has already forgotten. The client sees the
 * subtree briefly empty between the clear and the first chunk, which is why a
 * client that already holds an instance must not ask for it again.
 *
 * Chunks ride dcDumpQueue, so they stream paced to buffer space and patches are
 * held behind them (dcDumpInProgress) — the snapshot can never be overtaken by
 * an older leaf write.
 *
 * A store can be far bigger than the heap can hold twice over (a busy mesh fills
 * the announce catalogue to its cap), so a reload is never materialized: it is a
 * cursor into the store (sdbWalk), and dcReloadStep packs one chunk from it only
 * once the previous chunk has gone out. Queued reloads run one at a time, in
 * order. Runs on the storage task. */
struct dc_reload_t {
    std::string               prefix;
    sdb_reg*                  reg = nullptr;
    std::vector<sdb_inst_ref> insts;
    size_t                    next = 0;        /* insts[next] is being walked */
    bool                      begun = false;   /* clear sent */
    bool                      walking = false; /* insts[next]'s walk started */
    size_t                    leaves = 0, chunks = 0;
};
static std::deque<dc_reload_t> dcReloads;

static void dcQueueReload(const char* prefix) {
    for (auto& rl : dcReloads)
        if (rl.prefix == prefix) return;
    dc_reload_t rl;
    rl.prefix = prefix;
    CFG_LOCK();
    rl.reg = sdbInstancesUnderLocked(prefix, rl.insts);
    CFG_UNLOCK();
    if (!rl.reg) return;
    dcReloads.push_back(std::move(rl));
}

/* Drop a queued or running reload of exactly `prefix`. */
static void dcReloadCancel(const char* prefix) {
    for (auto it = dcReloads.begin(); it != dcReloads.end(); ++it)
        if (it->prefix == prefix) { dcReloads.erase(it); return; }
}

struct dc_pack_t { cJSON* batch; const std::string* pre; size_t est; size_t leaves; };

static bool dcPackLeaf(const char* rec, const char* field, const char* val, void* vp) {
    auto* c = (dc_pack_t*)vp;
    std::string k = *c->pre + "." + rec + "." + field;
    char leaf[96];
    cJSON* p = navigateOrCreate(c->batch, k.c_str(), leaf, sizeof(leaf));
    if (p) {
        cJSON_DeleteItemFromObject(p, leaf);
        cJSON_AddStringToObject(p, leaf, val);
        c->leaves++;
    }
    c->est += k.size() + strlen(val) + 8;
    return c->est < DC_DUMP_MAX;
}

/* Advance the front reload by one chunk into dcDumpQueue. Returns false when
 * there was nothing left to pack. Records arrive in arena order, so a chunk's
 * objects stay shallow and navigateOrCreate's scans stay short. The budget is an
 * over-estimate (it counts each full path, while the tree shares prefixes),
 * which only makes chunks smaller than the cap. */
static bool dcReloadStep() {
    while (!dcReloads.empty()) {
        dc_reload_t& rl = dcReloads.front();
        if (!rl.begun) {
            /* Everything pending under the prefix is superseded by the snapshot. */
            size_t plen = rl.prefix.size();
            for (auto it = dcDirtyKeys.begin(); it != dcDirtyKeys.end(); ) {
                bool under = it->size() >= plen && it->compare(0, plen, rl.prefix) == 0 &&
                             (it->size() == plen || (*it)[plen] == '.');
                it = under ? dcDirtyKeys.erase(it) : std::next(it);
            }
            dcQueueClear(rl.prefix.c_str());
            rl.begun = true;
        }
        if (rl.next >= rl.insts.size()) {
            verb("storage: reload %s (%u leaves, %u chunks)\n",
                 rl.prefix.c_str(), (unsigned)rl.leaves, (unsigned)rl.chunks);
            dcReloads.pop_front();
            continue;
        }
        dc_pack_t pk{ cJSON_CreateObject(), &rl.insts[rl.next].prefix, 0, 0 };
        if (!pk.batch) return false;
        bool done = true;
        CFG_LOCK();
        auto it = rl.reg->insts.find(rl.insts[rl.next].ik);
        if (it != rl.reg->insts.end()) {           /* else dropped since queued */
            sdb_store* st = it->second;
            if (!st->loaded) sdbLoad(st);
            /* A store evicted or replaced mid-walk has lost its cursor: start it over. */
            if (!rl.walking || !st->walk_off) { sdbWalkStart(st); rl.walking = true; }
            done = sdbWalk(st, dcPackLeaf, &pk);
        }
        CFG_UNLOCK();
        if (done) { rl.next++; rl.walking = false; }
        rl.leaves += pk.leaves;
        bool packed = false;
        if (pk.batch->child) {
            char* t = cJSON_PrintUnformatted(pk.batch);
            if (t) { dcDumpQueue.emplace_back(t); cJSON_free(t); rl.chunks++; packed = true; }
        }
        cJSON_Delete(pk.batch);
        if (packed) return true;
    }
    return false;
}

/* Queue a reload of every store subtree the client mirrors: each resident
 * instance of a browserMirror store, plus every conversation body it has open.
 *
 * Pair this with any mid-session re-dump. Records live outside cfgRoot, so a
 * dump does not carry them, and the browser only issues its {"fetch"} requests
 * when the stream transitions to synced — which a re-dump on an already-synced
 * session never does. Without this the config tree resyncs and the directory,
 * catalogue and open conversations silently do not. */
static void dcReloadMirroredStores() {
    std::vector<std::string> prefixes;
    CFG_LOCK();
    for (auto* r : g_sdbRegs) {
        if (!r->browserMirror) continue;
        for (auto& kv : r->insts) {
            /* Rebuild the instance's dot-path: pattern literals, with each
             * wildcard filled from the joined binds this instance is keyed by. */
            const std::string& ik = kv.first;
            std::string pre;
            size_t pos = 0;
            for (size_t i = 0; i < r->patLen; i++) {
                if (i) pre += '.';
                if (r->pat[i] != "$") { pre += r->pat[i]; continue; }
                size_t sep = ik.find('\x1f', pos);
                pre += ik.substr(pos, sep == std::string::npos ? std::string::npos : sep - pos);
                pos = (sep == std::string::npos) ? ik.size() : sep + 1;
            }
            prefixes.push_back(pre);
        }
    }
    CFG_UNLOCK();
    for (auto& p : dcOpenPrefixes) prefixes.push_back(p);
    for (auto& p : prefixes) dcQueueReload(p.c_str());
}

/* Mark `prefix` the most recently opened instance. Past DC_OPEN_MAX the oldest
 * is closed and cleared in the client, so the client's mirror and what we keep
 * mirroring stay the same set. Runs on the storage task. */
static void dcOpenAdd(const char* prefix) {
    for (auto it = dcOpenPrefixes.begin(); it != dcOpenPrefixes.end(); ++it)
        if (*it == prefix) { dcOpenPrefixes.erase(it); break; }
    dcOpenPrefixes.insert(dcOpenPrefixes.begin(), prefix);
    while (dcOpenPrefixes.size() > DC_OPEN_MAX) {
        dcReloadCancel(dcOpenPrefixes.back().c_str());
        dcQueueClear(dcOpenPrefixes.back().c_str());
        dcOpenPrefixes.pop_back();
    }
}

/* Is `key` a leaf under one of the open instances? Caller holds CFG_LOCK. */
static bool dcKeyIsOpen(const char* key) {
    for (auto& p : dcOpenPrefixes)
        if (strncmp(key, p.c_str(), p.size()) == 0 && key[p.size()] == '.') return true;
    return false;
}

/* Ship a structured-DB instance's records to the browser, placed at the
 * instance's dot-path so the browser merges them into its mirror exactly where
 * its message-reading code already looks. Called on {"fetch":...}. Runs on the
 * storage task. */
static void dcShipStorePrefix(const char* prefix) {
    sdb_match sm;
    CFG_LOCK();
    bool routed = sdbRoute(prefix, sm);
    bool mirror = routed && sm.reg->browserMirror;
    CFG_UNLOCK();
    if (!routed) return;
    /* Track open instances only for on-demand bodies (conversations). A
     * browser-mirrored store is fetched once and then kept live by the change
     * mirror, so it must not take a slot in the open set here. */
    if (!mirror) dcOpenAdd(prefix);
    dcQueueReload(prefix);
}

/* Resolve one dirty key to the node the browser should receive. Returns false
 * if the key must not be mirrored at all — a store body whose instance the
 * client does not have open. `*out` is a fresh node the caller owns; a cJSON
 * null for a key that no longer exists (storageUnset / storageDeleteTree ran
 * before the flush), so the browser reliably drops the subtree instead of
 * lingering on a stale copy. Caller holds CFG_LOCK. */
static bool dcResolveKey(const char* key, cJSON** out) {
    sdb_match sm;
    if (sdbRoute(key, sm)) {
        /* Structured-DB bodies aren't in cfgRoot. A body (message conversation)
         * mirrors only while its instance is open; a browser-mirrored store
         * (contacts directory, announce catalogue) mirrors every change, exactly
         * as the equivalent cfgRoot subtree used to. */
        if (!dcKeyIsOpen(key) && !sm.reg->browserMirror) return false;
        std::string sv;
        *out = sdbGetLocked(key, sv) ? cJSON_CreateString(sv.c_str()) : cJSON_CreateNull();
        return true;
    }
    cJSON* node = navigatePath(cfgRoot, key);
    if (!node) { *out = cJSON_CreateNull(); return true; }
    bool deep = cJSON_IsObject(node) || cJSON_IsArray(node);
    *out = cJSON_Duplicate(node, deep);
    return true;
}

/** Build the dirty set into one merge patch and send it as one DC packet. The
 *  set is cleared only once the bytes are gone, so back-pressure costs a rebuild
 *  next pass and never a lost change.
 *
 *  The per-patch ceiling is the packet link's per-message size guard
 *  (itsSendBufSize == the port's maxMsg), so a 15-32 KB Nomad page rides one
 *  message. A patch over that guard means a single value too large to carry;
 *  the mirror resyncs rather than leave the client silently stale. */
static void dcFlushPatch() {
    if (dcHandle < 0) return;
    if (dcDirtyKeys.empty() && !dcMirrorLost) return;

    /* Cheap gate BEFORE building: if the DC send link has no room right now (a
       slow or mid-teardown browser has back-pressured us up to the byte window),
       pay for neither the tree build nor the cJSON_PrintUnformatted — which can
       be a 128 KB Nomad page — on every 10 ms loop pass. A stuck browser would
       otherwise pin the storage actor in repeated large prints, starving the
       STORAGE_OP_PORT drain and the ping→pong reply enough to trip the browser's
       2 s liveness check (flap) and back up every task's config write. The dirty
       set keeps coalescing meanwhile; we retry once the browser drains or
       reconnects (a reconnect re-dumps anyway). itsSpacesAvailable==0 means no
       descriptor slot or the window is exhausted; a live browser draining
       normally always reports the full maxMsg here. */
    if (itsSpacesAvailable(dcHandle) == 0) return;

    /* The client has room again but we stopped tracking changes — nothing short
     * of a fresh snapshot is honest about the current state. */
    if (dcMirrorLost) {
        dcMirrorLost = false;
        dcDirtyKeys.clear();
        dcDumpPending = true;
        dcReloadMirroredStores();
        return;
    }

    cJSON* patch = cJSON_CreateObject();
    if (!patch) return;
    char kleaf[96];   /* see navigatePath */
    CFG_LOCK();
    for (auto& k : dcDirtyKeys) {
        cJSON* val = nullptr;
        if (!dcResolveKey(k.c_str(), &val)) continue;
        cJSON* parent = navigateOrCreate(patch, k.c_str(), kleaf, sizeof(kleaf));
        if (!parent) { cJSON_Delete(val); continue; }
        cJSON_DeleteItemFromObject(parent, kleaf);
        cJSON_AddItemToObject(parent, kleaf, val);
    }
    CFG_UNLOCK();

    if (!patch->child) { cJSON_Delete(patch); dcDirtyKeys.clear(); return; }

    char* text = cJSON_PrintUnformatted(patch);
    if (!text) { cJSON_Delete(patch); return; }
    size_t len = strlen(text);

    size_t dcPatchMax = itsSendBufSize(dcHandle);   /* the port's maxMsg guard */

    /* Patch outgrew the per-message guard (a single value that large — the
       instance-reload collapse above already handles breadth). Drop it and
       resync from a fresh dump rather than leave the client silently stale. */
    if (len > dcPatchMax) {
        warn("storage: patch %u > %u, re-dumping\n", (unsigned)len, (unsigned)dcPatchMax);
        cJSON_free(text);
        cJSON_Delete(patch);
        dcDirtyKeys.clear();
        dcDumpPending = true;
        dcReloadMirroredStores();
        return;
    }

    /* Non-blocking packet send: require the whole body + 4-byte packet
       header to fit. The dirty set is only cleared once the bytes are gone, so
       back-pressure costs a rebuild next pass and never a lost change. */
    if (itsSpacesAvailable(dcHandle) < len) {
        cJSON_free(text);
        cJSON_Delete(patch);
        return;
    }
    size_t sent = itsSend(dcHandle, text, len, 0);
    cJSON_free(text);
    cJSON_Delete(patch);
    if (sent == len) dcDirtyKeys.clear();
}

/** True while a full dump is queued or mid-stream. Patches are held until it
 *  drains (see the task loop) so a post-snapshot change can't be overwritten by
 *  an older dump chunk that lands after it. */
static bool dcDumpInProgress() {
    return dcDumpPending || dcDumpPos < dcDumpQueue.size() || !dcReloads.empty();
}

/** Stream the pre-built dump from the task loop, paced to buffer space. Builds
 *  the queue lazily on the first pump after a connect, then sends as many
 *  chunks as fit right now and yields — the browser drains the buffer between
 *  passes and the inbox keeps draining, so neither the dump nor the
 *  notification fan-in starves the other. Never blocks. */
static void dcPumpDump() {
    if (dcHandle < 0) return;
    if (dcDumpPending && !s_dumpBuilding.load(std::memory_order_acquire)) {
        /* Kick the off-actor build. Core 0 (it has headroom; core 1 carries the
         * UI + actors); the stack is sized for cJSON_Duplicate's recursion. */
        s_dumpStaging.clear();
        dcDumpLost = 0;
        s_dumpDone.store(false, std::memory_order_relaxed);
        s_dumpBuildGen = s_dumpGen.load(std::memory_order_relaxed);
        s_dumpBuilding.store(true, std::memory_order_release);
        if (!spawnTask(dumpBuilderFn, "storage_dump", CONFIG_SPANGAP_STACK_STORAGE_DUMP,
                       nullptr, 1, 0, STACK_PSRAM)) {
            s_dumpBuilding.store(false, std::memory_order_release);
            warn("storage: no memory to start the dump builder\n");
            CFG_LOCK();
            uint32_t roots = (uint32_t)cJSON_GetArraySize(cfgRoot);
            CFG_UNLOCK();
            dcDumpLost += roots ? roots : 1;
            dcDumpQueue.emplace_back(DC_DUMP_END);
            dcDumpPending = false;
        }
    }
    if (s_dumpBuilding.load(std::memory_order_acquire) &&
        s_dumpDone.load(std::memory_order_acquire)) {
        if (s_dumpBuildGen == s_dumpGen.load(std::memory_order_relaxed) && dcHandle >= 0) {
            /* Adopt behind anything already queued — a reload can be enqueued
             * while a dump is still building (a {"fetch"} on a fresh session),
             * and assigning over the queue would swallow it. The two carry
             * disjoint key spaces (cfgRoot vs a store instance), so which lands
             * first does not matter; that neither is truncated does. */
            if (dcDumpQueue.empty()) {
                dcDumpQueue = std::move(s_dumpStaging);
                dcDumpPos = 0;
            } else {
                dcDumpQueue.insert(dcDumpQueue.end(),
                                   std::make_move_iterator(s_dumpStaging.begin()),
                                   std::make_move_iterator(s_dumpStaging.end()));
            }
            dcDumpLost += s_dumpLost;
            dcDumpPending = false;
        }                                             /* else: stale build — discard */
        s_dumpStaging.clear();
        s_dumpStaging.shrink_to_fit();
        s_dumpBuilding.store(false, std::memory_order_release);
    }

    /* The next reload chunk is packed only once everything before it has gone,
     * so a reload holds one chunk of RAM however big its store is. */
    if (dcDumpPos >= dcDumpQueue.size()) {
        dcDumpQueue.clear();
        dcDumpPos = 0;
        dcReloadStep();
    }

    size_t cap = itsSendBufSize(dcHandle);
    while (dcDumpPos < dcDumpQueue.size()) {
        const std::string& queued = dcDumpQueue[dcDumpPos];
        bool end = (queued == DC_DUMP_END);
        std::string lostEnd;
        if (end && dcDumpLost)
            lostEnd = "{\"__dump\":\"e\",\"lost\":" + std::to_string(dcDumpLost) + "}";
        const std::string& chunk = lostEnd.empty() ? queued : lostEnd;
        if (cap && chunk.size() + 4 > cap) {
            /* Larger than the whole DC buffer — can never be enqueued (a single
               leaf value > ~16 KB). Skip it rather than wedge the stream
               forever; the subtree it carried is lost for this client. */
            warn("storage: dump chunk %u exceeds DC buffer %u, skipping\n",
                 (unsigned)chunk.size(), (unsigned)cap);
            dcDumpLost++;
            dcDumpPos++;
            continue;
        }
        if (itsSpacesAvailable(dcHandle) < chunk.size()) break;   /* drain & retry next pass */
        if (itsSend(dcHandle, chunk.data(), chunk.size(), 0) != chunk.size()) break;
        if (end && dcDumpLost) {
            warn("storage: dump to the browser is missing %u pieces\n", (unsigned)dcDumpLost);
            dcDumpLost = 0;
        }
        dcDumpPos++;
    }

    if (dcDumpPos >= dcDumpQueue.size() && !dcDumpQueue.empty()) {
        dcDumpQueue.clear();
        dcDumpQueue.shrink_to_fit();   /* return the dump's RAM promptly */
        dcDumpPos = 0;
    }
}

/** Process incoming JSON from browser. Null = silent delete, values = storageSet. */
static void mergeIncomingPatch(cJSON* obj, const std::string& prefix) {
  cJSON* item;
  cJSON_ArrayForEach(item, obj) {
    std::string key = prefix.empty() ? item->string : prefix + "." + item->string;
    if (isSecret(key.c_str())) continue;
    if (isFw(key.c_str())) continue;   /* read-only firmware identity */
    if (isStorageDb(key.c_str())) continue;   /* read-only structured-DB registry */
    if (cJSON_IsNull(item)) {
      /* Browser-initiated silent delete: a SILENT DELETE op (no subscription
       * callbacks). Runs on the storage task, so this fast-paths straight into
       * storageApplyOps — externals + null-merge + save-timer all handled there. */
      std::string b;
      b.push_back(OP_F_SILENT);
      opAppendDelete(b, key.c_str());
      storageSubmit(std::move(b), /*sync=*/true);
    } else if (cJSON_IsObject(item)) {
      mergeIncomingPatch(item, key);
    } else if (cJSON_IsArray(item)) {
      storageSetTree(key.c_str(), cJSON_Duplicate(item, true));
    } else if (cJSON_IsNumber(item)) {
      storageSet(key.c_str(), item->valueint);
    } else if (cJSON_IsString(item)) {
      storageSet(key.c_str(), item->valuestring);
    }
  }
}

static void dcHandleMessage(int handle, const char* text, size_t len) {
    if (len == 10 && memcmp(text, "{\"ping\":1}", 10) == 0) {
        itsSend(handle, "{\"pong\":1}", 10, 0);
        return;
    }
    if (len == 10 && memcmp(text, "{\"save\":1}", 10) == 0) {
        requestSave();   /* off the storage task — never fs I/O on the poll loop */
        return;
    }
    /* The borrowed packet block carries no NUL terminator — parse by length. */
    cJSON* root = cJSON_ParseWithLength(text, len);
    if (!root) return;
    /* {"fetch":"<store-prefix>"} — the client opened a conversation: ship that
     * instance's records once, and mark it open so its live changes mirror. An
     * empty/absent fetch closes every open instance (stops mirroring bodies). */
    cJSON* fetch = cJSON_GetObjectItem(root, "fetch");
    if (fetch && cJSON_IsString(fetch)) {
        if (*fetch->valuestring) dcShipStorePrefix(fetch->valuestring);
        else                     dcOpenPrefixes.clear();
        cJSON_Delete(root);
        return;
    }
    mergeIncomingPatch(root, "");
    cJSON_Delete(root);
}

static void dcPollConfig() {
    if (dcHandle < 0) return;
    /* Zero-copy receive: take ownership of each inbound JSON body (no copy, no
       static buffer, no size cap — a >8 KB browser patch now applies), parse it
       by length, then free. */
    void* p = nullptr;
    size_t n = 0;
    while (itsRecvRef(dcHandle, &p, &n, 0)) {
        dcHandleMessage(dcHandle, (const char*)p, n);
        free(p);
    }
}

/* ---- ITS server callbacks ---- */

static int storageItsConnect(int handle, const void* data, size_t len) {
    (void)data; (void)len;
    /* webrtc router already enforces single-session + auth. Just accept. */
    if (dcHandle >= 0) {
        /* Shouldn't happen — router enforces one DC per label, and label
           mapping here is one-to-one. Defensive: reject. */
        warn("storage: unexpected second DC, rejecting\n");
        return -1;
    }
    dcHandle = handle;
    s_dumpGen.fetch_add(1, std::memory_order_relaxed);   /* new session — stale builds discard */
    /* Defer the dump to the task loop so we ack the connect immediately. The
       ack is only sent once this callback returns (its.cpp), and the browser
       can't drain the dump stream until it's acked — so building/streaming here
       would blow the client's 3 s connect timeout and freeze the inbox drain. */
    dcDumpPending = true;
    return 0;
}

static void storageItsDisconnect(int ref) {
    (void)ref;
    dcHandle = -1;
    dcOpenPrefixes.clear();
    s_dumpGen.fetch_add(1, std::memory_order_relaxed);   /* orphan any in-flight build */
    dcDumpPending = false;
    dcDumpQueue.clear();
    dcDumpQueue.shrink_to_fit();
    dcDumpPos = 0;
    dcDumpLost = 0;
    dcReloads.clear();
    dcDirtyKeys.clear();
    dcDirtyKeys.rehash(0);   /* return the backlog's RAM, not just its contents */
    dcMirrorLost = false;
}

/* ---- Task function ---- */

static void storageTaskFn(void* arg) {
    /* Re-home the config tree onto this task. storageLoad() parsed cfgRoot on
     * main_task (which self-deletes → the tree shows under (deleted) in `top`).
     * A deep-copy here re-attributes the long-lived tree to `storage`. Pure
     * memory (no fs I/O), so it can't wedge itsPoll the way running storageLoad
     * on this task would. Measured cost: ~300 B stack, depth 9, ~1.4k nodes —
     * far under this task's headroom, despite the dcFlushPatch caveat. */
    {
        CFG_LOCK();
        cJSON* dup = cJSON_Duplicate(cfgRoot, true);
        cJSON* old = nullptr;
        if (dup) { old = cfgRoot; cfgRoot = dup; }
        CFG_UNLOCK();
        if (old) cJSON_Delete(old);
    }

    /* The storage actor's inbox carries op messages (STORAGE_OP_PORT) and the
     * change self-sends from the "" browser-sync sub. Foreign writers block on
     * sync delivery, so the inbox can't truly overflow, but a generous depth
     * keeps a ~1 Hz multi-producer stats burst flowing without back-pressure.
     * Slots are pointers now (~4 B). */
    /* Inbox guard (Kconfig, default 192 KB): foreign-task op lists (a big
     * storageSetTree/storageCopy subtree serialized as one message) AND the
     * largest single published value must fit — Nomad page bodies run up to
     * NOMAD_MAX_PAGE_PUBLISH (128 KB). Browser patches never travel here
     * (they run on this task and fast-path). */
    itsServerInit(CONFIG_SPANGAP_STORAGE_OP_MSG_MAX, CONFIG_SPANGAP_STORAGE_NOTIFY_INBOX);
    itsOnAux(STORAGE_OP_PORT, onStorageOp);   /* receive config write op lists */
    /* Packet link (ITS_PACKET): each DC message is one heap-borrowed JSON body
     * (dump chunk, patch, ping). The full dump streams as multiple chunks
     * (dcBuildDump/dcPumpDump), so no window has to hold the whole tree. toCap
     * = browser→device patch window; fromCap = device→browser dump/patch window
     * (lazy — idle ≈ 0, not a permanent reservation). maxMsg is the
     * per-message size guard; with PSRAM it is the browser ceiling (SDP
     * a=max-message-size), so a single large config patch (e.g. a big Nomad
     * page) rides one message. The webrtc router reassembles inbound SCTP
     * fragments into one packet and sizes its receive buffer from this guard,
     * so on a chip without PSRAM it stays small. */
    itsServerPortOpen(STORAGE_CONFIG_PORT, ITS_PACKET, 1,
                      CONFIG_SPANGAP_STORAGE_DC_TO_WINDOW,
                      CONFIG_SPANGAP_STORAGE_DC_FROM_WINDOW,
                      /*depth=*/0, /*maxMsg=*/CONFIG_SPANGAP_STORAGE_DC_MSG_MAX);
    itsServerOnConnect(STORAGE_CONFIG_PORT, storageItsConnect);
    itsServerOnDisconnect(STORAGE_CONFIG_PORT, storageItsDisconnect);

    /* Subscribe to all config changes for DC coalescing, and to wake anything
     * blocked in waitForFlag() on a key that was just written by a party with
     * no signalFlag() to call — a browser patch, a CLI `set`. */
    storageSubscribeChanges("", ON_CHANGE {
        dcAccumulateChange(key, val);
        signalFlagIfWaited(key);
    });

    info("ready\n");

    for (;;) {
        int64_t it0 = esp_timer_get_time();
        bool dc_active = (dcHandle >= 0);   /* gate the stall warn on entry state:
                                               a fresh connect unblocks a MAX-delay
                                               poll and would read as a false stall */
        TickType_t timeout = dc_active ? pdMS_TO_TICKS(10) : portMAX_DELAY;
        int drained = 0;
        slowOpsReset();
        while (itsPoll(timeout)) { timeout = 0; drained++; }
        int64_t t_poll = esp_timer_get_time();
        dcPollConfig();
        int64_t t_cfg = esp_timer_get_time();
        dcPumpDump();
        int64_t t_dump = esp_timer_get_time();
        /* Hold patches until the dump drains: a chunk carries the snapshot
           value, a patch the newer one, so the patch must land after its
           chunk. dcAccumulateChange keeps coalescing meanwhile. */
        if (!dcDumpInProgress()) dcFlushPatch();
        int64_t t_end = esp_timer_get_time();
        /* Sub-500ms stalls are routine (a flash/SD write burst disables the cache
         * for both cores) and only noise at warn — log them at debug and keep warn
         * for the ones long enough to actually hurt. */
        if (dc_active && (t_end - it0) > ACTOR_STALL_WARN_US) {
            if ((t_end - it0) > ACTOR_STALL_LOUD_US)
                warn("actor stall %lldms: applyPoll=%lld(ops=%d) cfgPoll=%lld dump=%lld patch=%lld%s\n",
                     (t_end - it0) / 1000, (t_poll - it0) / 1000, drained,
                     (t_cfg - t_poll) / 1000, (t_dump - t_cfg) / 1000,
                     (t_end - t_dump) / 1000, slowOpsReport().c_str());
            else
                dbg("actor stall %lldms: applyPoll=%lld(ops=%d) cfgPoll=%lld dump=%lld patch=%lld\n",
                    (t_end - it0) / 1000, (t_poll - it0) / 1000, drained,
                    (t_cfg - t_poll) / 1000, (t_dump - t_cfg) / 1000,
                    (t_end - t_dump) / 1000);
        }
    }
}

/* Module config version. Bump when adding/changing defaults. See duckdns.cpp. */
#define STORAGE_VERSION 1

void storageInit() {
    int v = storageGetInt("s.storage.version", 0);
    if (v < STORAGE_VERSION) {
        storageBegin();
        storageDefault("s.storage.flash_delay", 60);
        storageSet("s.storage.version", STORAGE_VERSION);
        storageEnd();
    }

    /* All three storage tasks run on CORE 0, off the LCD's core (the UI task is
     * prio-1 core-1). Same priority means same-core storage work — the save
     * worker's gzip deflate above all, but also the actor's op-apply and the
     * notify sends — time-slices with LVGL rendering and stalls the UI for the
     * duration (~0.5 s while a busy conversation flushes). On core 0 (with rnsd
     * prio-2 / lxmf / wifi) the LCD keeps core 1 to itself; the only remaining
     * coupling is the brief CFG_LOCK a UI read takes, which is cross-core. */

    /* persist worker: owns the blocking fs writes + gzip so the storage task's
     * poll loop never stalls on them. Spawn before the storage task so it's ready
     * for the first save poke (the save timer can only fire 60s+ after boot). */
    saveWorkerHandle = spawnTask(saveWorkerFn, "storage_save", CONFIG_SPANGAP_STACK_STORAGE_SAVE, nullptr, 1, 0);

    /* notify worker: owns the blocking remote-subscriber CHANGED sends so a
     * flooded subscriber can't stall the storage actor's op-inbox drain. Spawn
     * before the storage task so its first subscribe/change dispatches here. */
    notifyQueueMux = xSemaphoreCreateMutex();
    notifyWorkerHandle = spawnTask(notifyWorkerFn, "storage_ntfy", CONFIG_SPANGAP_STACK_STORAGE_NTFY, nullptr, 1, 0);

    /* storage task: PSRAM stack (config WS + ITS, no direct file I/O) */
    storageHandle = spawnTask(storageTaskFn, "storage", CONFIG_SPANGAP_STACK_STORAGE, nullptr, 1, 0);

    /* Flush any dirt storageLoad left behind (the lxmf monolith split marks
     * externals dirty + pendingDelete + rootDirty). Normal boots have none —
     * this is a no-op then. Without the kick, migration state would sit
     * unflushed until the first ordinary write arms the save timer, and a
     * reboot before that would just re-run the split (harmless, but the
     * monolith would never actually retire). */
    bool pending;
    CFG_LOCK();
    pending = rootDirty;
    for (auto& e : externals) pending = pending || e.dirty || e.pendingDelete;
    pending = pending || storageDbAnyDirty();
    CFG_UNLOCK();
    if (pending) requestSave();
}
