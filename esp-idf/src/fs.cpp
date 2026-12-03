/**
 * fs — Unified file I/O, PSRAM-safe.
 *
 * Transparently proxies flash file ops to a DRAM-stack worker task when the
 * caller has a PSRAM stack.  SD card paths and DRAM-stack callers go direct.
 *
 * Also owns LittleFS mounts and first-boot factory copy.
 */
#include "fs.h"
#include "its.h"
#include "compat.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cinttypes>
#include <string>
#include <dirent.h>
#include <errno.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"             /* nvs_open/_get_u32 — the state-wipe breadcrumb */
#include "esp_partition.h"
#include "esp_random.h"      /* esp_fill_random — the factory-reset overwrite */
/* The flash chip and everything mounted on it: the two image filesystems, the
 * OTA partition table, the raw flash API and the SD card. On the host `fixed`
 * is a link the board planted and `state` an ordinary directory, so none of
 * this has a counterpart there. */
#if !CONFIG_IDF_TARGET_LINUX
#include "esp_memory_utils.h"   /* esp_ptr_internal */
#include "esp_littlefs.h"
#include "spanfs.h"
#include "esp_ota_ops.h"
#include "esp_flash.h"
#include "esp_rom_spiflash.h"
#include "esp_vfs_fat.h"
#include "ff.h"
#include "sdmmc_cmd.h"
#include "driver/sdmmc_host.h"
/* An unset Kconfig int is an undefined macro, which #if reads as 0 — a valid
 * LDO channel — so the symbol's existence is asked first. */
#if defined(CONFIG_SPANGAP_SDCARD_LDO_CHAN) && CONFIG_SPANGAP_SDCARD_LDO_CHAN >= 0
#define FS_SD_LDO 1
#include "sd_pwr_ctrl_by_on_chip_ldo.h"
#endif
#if CONFIG_SPANGAP_SDCARD_BUS_SPI
#include "driver/sdspi_host.h"
#include "driver/spi_master.h"
#include "spi_helper.h"
#endif
#endif

/* ---- Handle table ---- */

#define MAX_FILE_SLOTS 12
#define MAX_DIR_SLOTS  4

static struct {
    FILE* fp;
    bool  active;
    bool  flash;      /* path was on a flash-backed filesystem at open time */
    bool  sd;         /* path is on the SD card → sub-sector aligned write staging */
} fileSlots[MAX_FILE_SLOTS];

static struct {
    DIR* dir;
    bool active;
} dirSlots[MAX_DIR_SLOTS];

static bool firstBoot = false;

/* ---- OTA-aware mount table (label resolved at fs_init) ---- */

static char fixedLabel[12] = "fixed_a";   /* default: app0 → fixed_a */

#if !CONFIG_IDF_TARGET_LINUX
/* /fixed is a read-only spanfs image mmap'd in place (not LittleFS). The handle
 * stays open for the process lifetime; the mapping backs every /fixed read. */
static spanfs_t* s_fixed = nullptr;
#endif

const fs_mount_t FS_MOUNTS[] = {
    { FS_FIXED, fixedLabel, true,  true, false },
    { FS_STATE, "state",    false, true, true  },
};
const int FS_MOUNT_COUNT = (int)(sizeof(FS_MOUNTS) / sizeof(FS_MOUNTS[0]));

const char* fs_active_fixed_label()   { return fixedLabel; }
const char* fs_inactive_fixed_label() {
    return strcmp(fixedLabel, "fixed_a") == 0 ? "fixed_b" : "fixed_a";
}
const char* fs_inactive_app_label() {
#if CONFIG_IDF_TARGET_LINUX
    /* Nothing runs from a partition here, so neither app slot is the one in
     * use; the first is as good an answer as the question allows. */
    return "app1";
#else
    const esp_partition_t* run = esp_ota_get_running_partition();
    if (run && run->subtype == ESP_PARTITION_SUBTYPE_APP_OTA_1) return "app0";
    return "app1";
#endif
}

static int allocSlot() {
    for (int i = 0; i < MAX_FILE_SLOTS; i++)
        if (!fileSlots[i].active) { fileSlots[i].active = true; return i; }
    return -1;
}

bool fs_first_boot() { return firstBoot; }

/* ---- Flash / proxy detection ---- */

static TaskHandle_t fsWorkerHandle = nullptr;

__attribute__((unused)) static bool isFlashPath(const char* path) {
    for (int i = 0; i < FS_MOUNT_COUNT; i++) {
        auto& m = FS_MOUNTS[i];
        if (m.needsDramStack && strncmp(path, m.path, strlen(m.path)) == 0)
            return true;
    }
    return false;
}

__attribute__((unused)) static bool callerOnPsram() {
#if CONFIG_IDF_TARGET_LINUX
    return false;      /* one address space, and no cache to disable */
#else
    int local;
    return !esp_ptr_internal(&local);
#endif
}

/* Route ALL fs access through the worker once it's up.
 * This serializes SD access (sdmmc needs internal DMA buffers; concurrent
 * rec/log/CLI hits ESP_ERR_NO_MEM) and is also PSRAM-stack safe.
 * The isFlashPath / callerOnPsram plumbing is kept but unused — flip back
 * to `isFlashPath(path) && callerOnPsram()` to restore the old routing. */
static bool needsProxy(const char*) {
    return fsWorkerHandle != nullptr;
}

static volatile bool sdReady = false;
bool sdAvailable() { return sdReady; }

/* Where the active state store lives this boot. There is NO path rewriting:
 * "/state" is *always* the on-flash partition (always mounted), and
 * "/sdcard/state" is always the SD directory. This single string just says
 * which one is active — set once at fs_init() and never changed. Every
 * consumer of the state store builds its paths from fsStateDir(); nothing
 * hard-codes FS_STATE for that purpose. Static and unambiguous: the path
 * you see is the path that's used. */
static char s_stateDir[24] = FS_STATE;          /* "/state" | "/sdcard/state" */
const char* fsStateDir() { return s_stateDir; }

/* Convenience: fsStateDir() + sub (sub must start with '/'). */
std::string fsStatePath(const char* sub) {
    return std::string(s_stateDir) + sub;
}

/* Derived, non-authoritative: the active state store is the SD one. Kept
 * for callers that need the predicate (e.g. the `reset factory` guard);
 * the string above is the single source of truth. */
bool fsStateOnSd() { return strcmp(s_stateDir, FS_STATE) != 0; }

/* Register the on-flash `state` LittleFS partition at /state (format on
 * mount failure, matching the FS_MOUNTS table entry). It is ALWAYS mounted,
 * regardless of where the active state store is. Shared by fs_init() and
 * fsFormatFlash(). */
/* Record an emergency wipe where it can outlive the thing being wiped. NVS is
 * its own partition, so a node that came up empty because its state store was
 * reformatted can be told apart from one that is genuinely new — the question
 * an operator cannot otherwise answer, since both look identical afterwards.
 * Counts rather than overwrites: a node wiped repeatedly has a different
 * problem from one wiped once. */
static void noteStateWipe(esp_err_t why) {
    uint32_t n = 0;
    nvs_handle_t h;
    if (nvs_open("spangap", NVS_READWRITE, &h) == ESP_OK) {
        nvs_get_u32(h, "state_wipes", &n);       /* absent → stays 0 */
        n++;
        nvs_set_u32(h, "state_wipes", n);
        nvs_set_u32(h, "state_wipe_err", (uint32_t)why);
        nvs_commit(h);
        nvs_close(h);
    }
    /* No trailing \n: pre-logInit(), the native ESP-IDF logger appends its own. */
    err("state store REFORMATTED after mount failure (%s) — every setting stored "
        "on it is gone. This node has now been wiped %u time(s)",
        esp_err_to_name(why), (unsigned)n);
}

/* Register the on-flash `state` partition, formatting only as a last resort.
 * The format is a factory reset: it is how a node loses every setting it has,
 * and it must never happen quietly. So the mount is tried WITHOUT the fallback
 * first and the fallback is entered deliberately, loudly, and on the record —
 * rather than handing esp_littlefs a format_if_mount_failed flag and learning
 * about the wipe from a device that is suddenly on its own AP. */
#if !CONFIG_IDF_TARGET_LINUX
static esp_err_t mountStateLittlefs() {
    esp_vfs_littlefs_conf_t conf = {};
    conf.base_path = FS_STATE;
    conf.partition_label = "state";
    conf.format_if_mount_failed = false;
    esp_err_t e = esp_vfs_littlefs_register(&conf);
    if (e == ESP_OK) return e;

    noteStateWipe(e);
    conf.format_if_mount_failed = true;
    return esp_vfs_littlefs_register(&conf);
}
#endif

static bool needsProxyHandle(int f) {
    if (f < 0 || f >= MAX_FILE_SLOTS || !fileSlots[f].active) return false;
    return fsWorkerHandle != nullptr;
}


/* ---- Worker task (DRAM stack) ---- */

static constexpr uint16_t FS_OP_PORT = 1;

struct fs_op_t {
    enum Op { OPEN, READ, WRITE, TELL, SEEK, FLUSH, SYNC, TRUNCATE, CLOSE,
              STAT, RENAME, REMOVE, MKDIR,
              OPENDIR, READDIR, CLOSEDIR, LISTDIR,
              FILE_INFO, LFS_INFO } op;
    const char* path;
    const char* path2;      /* rename: dest; open: mode */
    int     slot;
    void*   buf;
    size_t  size;
    size_t  nmemb;
    long    offset;
    int     whence;
    struct stat* st;
    bool    flag;           /* file_info: tryGz */
    int     result;
};

/* Human-readable fs_op_t::Op for the worker timing logs. */
static const char* fsOpName(int op) {
    switch (op) {
        case fs_op_t::OPEN:      return "open";
        case fs_op_t::READ:      return "read";
        case fs_op_t::WRITE:     return "write";
        case fs_op_t::TELL:      return "tell";
        case fs_op_t::SEEK:      return "seek";
        case fs_op_t::FLUSH:     return "flush";
        case fs_op_t::SYNC:      return "sync";
        case fs_op_t::TRUNCATE:  return "truncate";
        case fs_op_t::CLOSE:     return "close";
        case fs_op_t::STAT:      return "stat";
        case fs_op_t::RENAME:    return "rename";
        case fs_op_t::REMOVE:    return "remove";
        case fs_op_t::MKDIR:     return "mkdir";
        case fs_op_t::OPENDIR:   return "opendir";
        case fs_op_t::READDIR:   return "readdir";
        case fs_op_t::CLOSEDIR:  return "closedir";
        case fs_op_t::LISTDIR:   return "listdir";
        case fs_op_t::FILE_INFO: return "file_info";
        case fs_op_t::LFS_INFO:  return "lfs_info";
        default: {
            static char b[24];
            snprintf(b, sizeof(b), "unknown(%d)", op);
            return b;
        }
    }
}

static SemaphoreHandle_t fsReady = nullptr;

/* ---- SD write staging ----
 * Writes to the SD card must reach FatFs's disk_write from a 4-byte-aligned,
 * at-most-one-sector buffer. Otherwise sdmmc_cmd falls back to a per-write
 * MALLOC_CAP_DMA bounce buffer, which fails with ESP_ERR_NO_MEM (0x101) when
 * the internal DMA pool is tight (LCD framebuffers + WiFi). The bus-level fix
 * (SOC_SDMMC_PSRAM_DMA_CAPABLE for SD-on-SPI, see CMakeLists) covers aligned
 * PSRAM sources, but FatFs still hands an *unaligned* pointer to disk_write
 * when a flush spans multiple sectors starting mid-sector (e.g. an append).
 * Two parts close that gap, for SD files only — LittleFS (flash) writes never
 * touch sdmmc:
 *   - fsTuneSdFile(): pin the FILE to a one-sector fully-buffered stdio buffer,
 *     so every flush is exactly one sector and never a multi-sector run whose
 *     mid-buffer offset would be unaligned.
 *   - fsSdFwrite(): write in sub-sector chunks so a single large fwrite can't
 *     trip newlib's "bypass the buffer, write the caller's buffer straight
 *     through" optimisation (which would re-introduce the unaligned PSRAM
 *     source FatFs choked on). */
#define FS_SD_SECTOR_BYTES 512
static inline bool fsIsSdPath(const char* p) {
    return p && strncmp(p, FS_SDCARD "/", sizeof(FS_SDCARD)) == 0;
}
static void fsTuneSdFile(FILE* fp, const char* path) {
    if (fp && fsIsSdPath(path)) setvbuf(fp, nullptr, _IOFBF, FS_SD_SECTOR_BYTES);
}
static size_t fsSdFwrite(const void* buf, size_t size, size_t nmemb, FILE* fp, bool sd) {
    if (!sd || size == 0) return fwrite(buf, size, nmemb, fp);
    const size_t total = size * nmemb;
    const uint8_t* p   = (const uint8_t*)buf;
    size_t done = 0;
    while (done < total) {
        size_t n = total - done;
        if (n >= FS_SD_SECTOR_BYTES) n = FS_SD_SECTOR_BYTES / 2;  /* stay < buffer */
        size_t w = fwrite(p + done, 1, n, fp);
        done += w;
        if (w < n) break;                                        /* short write */
    }
    return done / size;
}

/* The task whose request the worker is currently executing, for the tripwire
 * below: a bad request is the SENDER's bug, and the worker's own backtrace
 * names only the worker. Null on the direct (no-worker) path. */
static TaskHandle_t s_opSender = nullptr;

/* Which pointers an op actually dereferences. Ops keyed by an open slot
 * (read/write/seek/close/readdir/…) carry no path at all and legitimately pass
 * NULL, so the tripwire below can only judge a pointer against the op. */
static bool opUsesPath(int op) {
    switch (op) {
    case fs_op_t::OPEN:    case fs_op_t::STAT:     case fs_op_t::RENAME:
    case fs_op_t::REMOVE:  case fs_op_t::MKDIR:    case fs_op_t::OPENDIR:
    case fs_op_t::FILE_INFO: case fs_op_t::LFS_INFO: case fs_op_t::LISTDIR:
        return true;
    default:
        return false;
    }
}
/* open: the mode string. rename: the destination. */
static bool opUsesPath2(int op) {
    return op == fs_op_t::OPEN || op == fs_op_t::RENAME;
}

static void handleOp(fs_op_t* req) {
    /* Tripwire, not a fix: a caller once handed a path pointer of 0x24 (a
     * small integer where a pointer belongs — the shape of an unchecked
     * failed alloc upstream) and the worker took the whole device down inside
     * the VFS. A pointer below the memory map is refused with a loud log
     * naming the op, so the culprit shows itself instead of a corpse.
     *
     * NULL counts as bogus wherever the op dereferences the pointer. It used
     * to pass, on the reasoning that pathless ops carry NULL legitimately —
     * but that let an all-zero request through as OPEN (enumerator 0) with a
     * null path AND a null mode, and newlib dereferences the mode before it
     * ever looks at the path: LoadProhibited at 0x0, inside fopen, with the
     * request that caused it unrecorded. The request pointer is logged too,
     * since a zeroed struct and a wild pointer are different bugs. */
    const bool badPath  = opUsesPath((int)req->op)  &&
                          (uintptr_t)req->path  < 0x3C000000;
    const bool badPath2 = opUsesPath2((int)req->op) &&
                          (uintptr_t)req->path2 < 0x3C000000;
    /* A pathless op still must not carry a small non-null integer where a
     * pointer belongs — that is the original 0x24 case, and it means the
     * request itself is not what the caller thinks. */
    const bool badSpare = !opUsesPath((int)req->op) && (uintptr_t)req->path != 0 &&
                          (uintptr_t)req->path < 0x3C000000;
    if (badPath || badPath2 || badSpare) {
        err("fs op %s from [%s]: bogus request %p (path %p, path2 %p) — refusing",
            fsOpName((int)req->op),
            s_opSender ? pcTaskGetName(s_opSender) : "direct",
            (const void*)req, (const void*)req->path, (const void*)req->path2);
        req->result = -1;
        return;
    }
    /* No path rewriting: "/state" and "/sdcard/state" are both real, always-
     * mounted locations. Callers already pass whichever one is active. */
    switch (req->op) {
    case fs_op_t::OPEN: {
        FILE* fp = fopen(req->path, req->path2);
        if (!fp) { req->result = -1; break; }
        fsTuneSdFile(fp, req->path);
        fileSlots[req->slot].fp = fp;
        fileSlots[req->slot].sd = fsIsSdPath(req->path);
        req->result = req->slot;
        break;
    }
    case fs_op_t::READ: {
        auto& s = fileSlots[req->slot];
        req->result = (s.fp) ? (int)fread(req->buf, req->size, req->nmemb, s.fp) : 0;
        break;
    }
    case fs_op_t::WRITE: {
        auto& s = fileSlots[req->slot];
        req->result = (s.fp) ? (int)fsSdFwrite(req->buf, req->size, req->nmemb, s.fp, s.sd) : 0;
        break;
    }
    case fs_op_t::TELL: {
        auto& s = fileSlots[req->slot];
        req->result = (s.fp) ? (int)ftell(s.fp) : -1;
        break;
    }
    case fs_op_t::SEEK: {
        auto& s = fileSlots[req->slot];
        req->result = (s.fp) ? fseek(s.fp, req->offset, req->whence) : -1;
        break;
    }
    case fs_op_t::FLUSH: {
        auto& s = fileSlots[req->slot];
        req->result = (s.fp) ? fflush(s.fp) : -1;
        break;
    }
    case fs_op_t::SYNC: {
        auto& s = fileSlots[req->slot];
        if (s.fp) { fflush(s.fp); req->result = fsync(fileno(s.fp)); }
        else req->result = -1;
        break;
    }
    case fs_op_t::TRUNCATE: {
        auto& s = fileSlots[req->slot];
        if (s.fp) { fflush(s.fp); req->result = ftruncate(fileno(s.fp), (off_t)req->offset); }
        else req->result = -1;
        break;
    }
    case fs_op_t::CLOSE: {
        auto& s = fileSlots[req->slot];
        if (s.fp) { fclose(s.fp); s.fp = nullptr; }
        s.active = false;
        req->result = 0;
        break;
    }
    case fs_op_t::STAT:
        /* "/" isn't a real VFS mount — synthesize a directory entry so cd /,
         * stat checks, etc. work. */
        if (req->path && (strcmp(req->path, "/") == 0 || req->path[0] == '\0')) {
            memset(req->st, 0, sizeof(*req->st));
            req->st->st_mode = S_IFDIR | 0755;
            req->result = 0;
            break;
        }
        req->result = stat(req->path, req->st);
        break;
    case fs_op_t::RENAME:
        req->result = rename(req->path, req->path2);
        if (req->result != 0) {
            /* FATFS f_rename does NOT overwrite an existing destination
             * (returns FR_EXIST); LittleFS/POSIX rename does. Make rename
             * overwrite-correct everywhere (atomicWriteJson, mv, ...): if
             * the destination already exists, drop it and retry. Brief
             * window where dest is absent — unavoidable on FAT, but the
             * source still exists so no data is lost. No-op on LittleFS
             * (the first rename already succeeded). */
            struct stat st;
            if (stat(req->path2, &st) == 0) {
                remove(req->path2);
                req->result = rename(req->path, req->path2);
            }
        }
        break;
    case fs_op_t::REMOVE:
        req->result = remove(req->path);
        break;
    case fs_op_t::MKDIR:
        req->result = mkdir(req->path, 0755);
        break;
    case fs_op_t::OPENDIR: {
        DIR* d = opendir(req->path);
        if (!d) { req->result = -1; break; }
        dirSlots[req->slot].dir = d;
        req->result = req->slot;
        break;
    }
    case fs_op_t::READDIR: {
        auto& s = dirSlots[req->slot];
        auto* out = (fs_dirent_t*)req->buf;
        struct dirent* ent = s.dir ? readdir(s.dir) : nullptr;
        if (!ent) { req->result = 0; break; }
        safeStrncpy(out->name, ent->d_name, sizeof(out->name));
        out->d_type = ent->d_type;
        req->result = 1;
        break;
    }
    case fs_op_t::CLOSEDIR: {
        auto& s = dirSlots[req->slot];
        if (s.dir) { closedir(s.dir); s.dir = nullptr; }
        s.active = false;
        req->result = 0;
        break;
    }
    case fs_op_t::FILE_INFO: {
        auto* out = (fs_file_info_t*)req->buf;
        struct stat st;
        char gzPath[256];
        bool found = false;
        if (req->flag) {
            snprintf(gzPath, sizeof(gzPath), "%.250s.gz", req->path);
            if (stat(gzPath, &st) == 0) { out->gzipped = true; found = true; }
        }
        if (!found) {
            if (stat(req->path, &st) != 0) { req->result = -1; break; }
            out->gzipped = false;
        }
        out->size  = (size_t)st.st_size;
        out->mtime = st.st_mtime;
        req->result = 0;
        break;
    }
    case fs_op_t::LFS_INFO: {
        /* path carries the partition label; size/nmemb return total/used. */
        size_t t = 0, u = 0;
#if CONFIG_IDF_TARGET_LINUX
        req->result = -1;      /* the store is a host directory, not an image */
#else
        req->result = esp_littlefs_info(req->path, &t, &u);
#endif
        req->size  = t;
        req->nmemb = u;
        break;
    }
    case fs_op_t::LISTDIR: {
        auto* out = (fs_listing_t*)req->buf;
        int max = (int)req->nmemb;
        /* "/" isn't a real VFS mount — synthesize the mount points. */
        if (req->path && (strcmp(req->path, "/") == 0 || req->path[0] == '\0')) {
            int count = 0;
            const char* names[] = { "fixed", "state", "sdcard" };
            const char* paths[] = { FS_FIXED, FS_STATE, FS_SDCARD };
            for (size_t i = 0; i < sizeof(names) / sizeof(names[0]) && count < max; i++) {
                if (strcmp(names[i], "sdcard") == 0 && !sdReady) continue;
                struct stat st;
                safeStrncpy(out[count].name, names[i], sizeof(out[count].name));
                out[count].size  = 0;
                out[count].mtime = (stat(paths[i], &st) == 0) ? st.st_mtime : 0;
                out[count].isDir = true;
                count++;
            }
            req->result = count;
            break;
        }
        DIR* d = opendir(req->path);
        if (!d) { req->result = -1; break; }
        int count = 0;
        struct dirent* ent;
        char fp[256];
        while ((ent = readdir(d)) && count < max) {
            snprintf(fp, sizeof(fp), "%.180s/%.64s", req->path, ent->d_name);
            struct stat st;
            if (stat(fp, &st) != 0) continue;
            safeStrncpy(out[count].name, ent->d_name, sizeof(out[count].name));
            out[count].size  = (uint32_t)st.st_size;
            out[count].mtime = st.st_mtime;
            out[count].isDir = S_ISDIR(st.st_mode);
            count++;
        }
        closedir(d);
        req->result = count;
        break;
    }
    }
}

static volatile uint32_t fsOpCount = 0;
static volatile int fsCurrentOp = -1;
static volatile int fsCurrentSlot = -1;

static void onFsOp(TaskHandle_t sender, const void* data, size_t len) {
    static uint32_t lastOpExitUs = 0;
    if (len < sizeof(fs_op_t*)) return;
    fs_op_t* op;
    memcpy(&op, data, sizeof(op));
    s_opSender = sender;
    uint32_t t0 = (uint32_t)esp_timer_get_time();
    /* Time gap since previous op exited — exposes whether fs worker is being
     * starved between picking up messages. */
    uint32_t idleMs = lastOpExitUs ? (t0 - lastOpExitUs) / 1000 : 0;
    if (idleMs > 200) {
        verb("fs worker: idle %ums before op=%s\n",
             (unsigned)idleMs, fsOpName((int)op->op));
    }
    fsCurrentOp = (int)op->op;
    fsCurrentSlot = op->slot;
    handleOp(op);
    s_opSender = nullptr;
    fsCurrentOp = -1;
    fsCurrentSlot = -1;
    fsOpCount = fsOpCount + 1;  /* C++20 deprecates ++ on volatile */
    uint32_t t1 = (uint32_t)esp_timer_get_time();
    uint32_t took = (t1 - t0) / 1000;
    if (took > 200) {
        ESP_LOGD("fs", "op=%s slot=%d took %ums",
                 fsOpName((int)op->op), op->slot, (unsigned)took);
    }
    lastOpExitUs = t1;
}

static int proxyOp(fs_op_t& req) {
    fs_op_t* ptr = &req;
    uint32_t t0 = (uint32_t)esp_timer_get_time();
    /* The worker dereferences `req` (on this stack) and its buffers, so this
     * wait must never time out: a finite timeout here is a use-after-return. */
    if (!itsSendAuxByTaskHandle(fsWorkerHandle, FS_OP_PORT, &ptr, sizeof(ptr),
                                portMAX_DELAY, ITS_WAIT_PICKUP))
        return -1;
    uint32_t took = ((uint32_t)esp_timer_get_time() - t0) / 1000;
    if (took > 200) {
        verb("fs proxy: op=%s slot=%d wait %ums\n",
             fsOpName((int)req.op), req.slot, (unsigned)took);
    }
    return req.result;
}

/* ---- Streaming write server (ITS-stream backed) ---- */

static constexpr uint16_t FS_STREAM_PORT = 2;
#define FS_STREAM_MAX_HANDLES 2
#define FS_STREAM_BUF_SIZE    CONFIG_SPANGAP_FS_STREAM_BUF

struct fs_stream_open_t {
    char     path[80];
    char     mode[8];
    uint32_t triggerLevel;
};

static struct {
    FILE* fp;
    int   handle;
    bool  sd;
} fsStreamSlots[FS_STREAM_MAX_HANDLES];

static int fsStreamSlotFor(int handle) {
    for (int i = 0; i < FS_STREAM_MAX_HANDLES; i++)
        if (fsStreamSlots[i].fp && fsStreamSlots[i].handle == handle) return i;
    return -1;
}

static int fsStreamOnConnect(int handle, const void* data, size_t len) {
    if (len < sizeof(fs_stream_open_t)) return -1;
    fs_stream_open_t req;
    memcpy(&req, data, sizeof(req));
    int slot = -1;
    for (int i = 0; i < FS_STREAM_MAX_HANDLES; i++)
        if (!fsStreamSlots[i].fp) { slot = i; break; }
    if (slot < 0) return -1;
    FILE* fp = fopen(req.path, req.mode);
    if (!fp) return -1;
    fsTuneSdFile(fp, req.path);
    fsStreamSlots[slot].fp = fp;
    fsStreamSlots[slot].handle = handle;
    fsStreamSlots[slot].sd = fsIsSdPath(req.path);
    if (req.triggerLevel > 1) itsSetTriggerLevel(handle, req.triggerLevel);
    return slot;
}

static void fsStreamDrain(int slot) {
    FILE* fp = fsStreamSlots[slot].fp;
    int   h  = fsStreamSlots[slot].handle;
    bool  sd = fsStreamSlots[slot].sd;
    static char drainBuf[2048];
    for (;;) {
        size_t n = itsRecv(h, drainBuf, sizeof(drainBuf), 0);
        if (n == 0) break;
        fsSdFwrite(drainBuf, 1, n, fp, sd);
    }
}

static void fsStreamOnRecv(int handle, size_t /*bytesAvail*/) {
    int slot = fsStreamSlotFor(handle);
    if (slot < 0) return;
    fsStreamDrain(slot);
}

static void fsStreamOnDisconnect(int ref) {
    if (ref < 0 || ref >= FS_STREAM_MAX_HANDLES) return;
    auto& s = fsStreamSlots[ref];
    if (!s.fp) return;
    fsStreamDrain(ref);
    fflush(s.fp);
    fsync(fileno(s.fp));
    fclose(s.fp);
    s.fp = nullptr;
    s.handle = -1;
}

static TaskHandle_t fsStreamsHandle = nullptr;

static constexpr uint16_t FS_STREAM_SYNC_PORT = 4;

struct fs_stream_sync_msg_t { int handle; };

static void fsStreamSyncHandler(TaskHandle_t, const void* data, size_t len) {
    if (len < sizeof(fs_stream_sync_msg_t)) return;
    fs_stream_sync_msg_t req;
    memcpy(&req, data, sizeof(req));
    int slot = fsStreamSlotFor(req.handle);
    if (slot < 0) return;
    fsStreamDrain(slot);
    fflush(fsStreamSlots[slot].fp);
    fsync(fileno(fsStreamSlots[slot].fp));
}

int fs_stream_sync(int handle) {
    if (!fsStreamsHandle) return -1;
    fs_stream_sync_msg_t req = { handle };
    bool ok = itsSendAuxByTaskHandle(fsStreamsHandle, FS_STREAM_SYNC_PORT,
                                     &req, sizeof(req), pdMS_TO_TICKS(2000),
                                     ITS_WAIT_PICKUP);
    return ok ? 0 : -1;
}

int fs_open_stream(const char* path, const char* mode,
                   size_t bufMinSize, size_t triggerLevel) {
    if (bufMinSize > FS_STREAM_BUF_SIZE) return -1;
    fs_stream_open_t req = {};
    safeStrncpy(req.path, path, sizeof(req.path));
    safeStrncpy(req.mode, mode, sizeof(req.mode));
    req.triggerLevel = triggerLevel;
    return itsConnectByTaskHandle(fsStreamsHandle, FS_STREAM_PORT,
                                  &req, sizeof(req), pdMS_TO_TICKS(2000));
}

/* ---- Streaming read server ----
 * Pumped inline from the fs worker's main loop (see fsWorkerFn). FAT/SDMMC
 * serializes anyway, so a separate pump task would buy nothing. Each active
 * slot's server→client buffer is topped up with fread chunks between
 * itsPoll calls; client pulls via itsRecv. At EOF we stop topping up —
 * queued bytes keep draining until the client calls itsDisconnect. */

static constexpr uint16_t FS_READ_PORT = 3;
#define FS_READ_MAX_HANDLES 2
#define FS_READ_BUF_SIZE    CONFIG_SPANGAP_FS_READ_BUF

struct fs_read_open_t {
    char     path[80];
    uint32_t freeNotify;    /* server arms itsSetFreeNotify with this */
    uint32_t _reserved;
};

static struct {
    FILE* fp;
    int   handle;
    bool  eof;
} fsReadSlots[FS_READ_MAX_HANDLES];

static int fsReadOnConnect(int handle, const void* data, size_t len) {
    if (len < sizeof(fs_read_open_t)) return -1;
    fs_read_open_t req;
    memcpy(&req, data, sizeof(req));
    int slot = -1;
    for (int i = 0; i < FS_READ_MAX_HANDLES; i++)
        if (!fsReadSlots[i].fp) { slot = i; break; }
    if (slot < 0) return -1;
    FILE* fp = fopen(req.path, "rb");
    if (!fp) return -1;
    auto& s = fsReadSlots[slot];
    s.fp = fp;
    s.handle = handle;
    s.eof = false;
    /* Client-side triggerLevel is owned by the client (it's a recv-side
     * concept). We set our sender-side freeNotify per the client's
     * request so the pump loop wakes through itsPoll instead of polling. */
    if (req.freeNotify > 0) itsSetFreeNotify(handle, req.freeNotify);
    return slot;
}

static void fsReadOnDisconnect(int ref) {
    if (ref < 0 || ref >= FS_READ_MAX_HANDLES) return;
    auto& s = fsReadSlots[ref];
    if (!s.fp) return;
    fclose(s.fp);
    s.fp = nullptr;
    s.handle = -1;
}

/* Top up all active read slots. For slots that can't accept a useful chunk,
 * re-arm itsSetFreeNotify so the next receiver consume past the low-water
 * mark wakes us via itsPoll. */
#define FS_READ_LOW_WATER 4096

static void fsReadPumpOnce() {
    static char buf[4096];
    for (int i = 0; i < FS_READ_MAX_HANDLES; i++) {
        auto& s = fsReadSlots[i];
        if (!s.fp || s.eof) continue;
        size_t space = itsSpacesAvailable(s.handle);
        if (space < FS_READ_LOW_WATER) {
            itsSetFreeNotify(s.handle, FS_READ_LOW_WATER);
            continue;
        }
        size_t toRead = space < sizeof(buf) ? space : sizeof(buf);
        size_t n = fread(buf, 1, toRead, s.fp);
        if (n == 0) { s.eof = true; continue; }
        itsSend(s.handle, buf, n, 0);
    }
}

int fs_open_stream_read(const char* path, size_t bufMinSize,
                        size_t triggerLevel, size_t freeNotify) {
    if (bufMinSize > FS_READ_BUF_SIZE) return -1;
    fs_read_open_t req = {};
    safeStrncpy(req.path, path, sizeof(req.path));
    req.freeNotify = (uint32_t)freeNotify;
    int h = itsConnectByTaskHandle(fsStreamsHandle, FS_READ_PORT,
                                   &req, sizeof(req), pdMS_TO_TICKS(2000));
    /* triggerLevel is a recv-side concept: owned by the client, set here
     * on the client's own recv-direction pool entry. */
    if (h >= 0 && triggerLevel > 1) itsSetTriggerLevel(h, triggerLevel);
    return h;
}

static void fsWorkerFn(void*) {
    itsServerInit();
    itsOnAux(FS_OP_PORT, onFsOp);
    xSemaphoreGive(fsReady);
    /* Op delivery is an ITS aux notify, so park until one arrives — no idle tick.
     * fsOpCount/fsCurrentOp are still maintained by onFsOp for on-demand reads. */
    for (;;) {
        itsPoll(portMAX_DELAY);
    }
}

static SemaphoreHandle_t fsStreamsReady = nullptr;

static void fsStreamsFn(void*) {
    itsServerInit();
    itsServerPortOpen(FS_STREAM_PORT, false, FS_STREAM_MAX_HANDLES,
                      FS_STREAM_BUF_SIZE, 0);
    itsServerOnConnect(FS_STREAM_PORT, fsStreamOnConnect);
    itsServerOnRecv(FS_STREAM_PORT, fsStreamOnRecv);
    itsServerOnDisconnect(FS_STREAM_PORT, fsStreamOnDisconnect);
    itsServerPortOpen(FS_READ_PORT, false, FS_READ_MAX_HANDLES,
                      0, FS_READ_BUF_SIZE);
    itsServerOnConnect(FS_READ_PORT, fsReadOnConnect);
    itsServerOnDisconnect(FS_READ_PORT, fsReadOnDisconnect);
    itsOnAux(FS_STREAM_SYNC_PORT, fsStreamSyncHandler);
    xSemaphoreGive(fsStreamsReady);
    for (;;) {
        fsReadPumpOnce();
        itsPoll(portMAX_DELAY);
    }
}

/* ---- Filesystem mounting ---- */

static bool copyFile(const char* src, const char* dst) {
    FILE* in = fopen(src, "rb");
    if (!in) return false;
    FILE* out = fopen(dst, "wb");
    if (!out) { fclose(in); return false; }
    char buf[256];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), in)) > 0)
        fwrite(buf, 1, n, out);
    fclose(in);
    fclose(out);
    return true;
}

/** Recursively copy a directory tree. mkdir's intermediate dirs in dst as needed.
 *  settings.json at the top level is skipped — storageLoad merges it. */
static void copyTree(const char* src, const char* dst, bool topLevel) {
    DIR* dir = opendir(src);
    if (!dir) return;
    mkdir(dst, 0777);
    struct dirent* ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (ent->d_name[0] == '.') continue;
        char srcChild[512], dstChild[512];
        snprintf(srcChild, sizeof(srcChild), "%s/%s", src, ent->d_name);
        snprintf(dstChild, sizeof(dstChild), "%s/%s", dst, ent->d_name);
        if (ent->d_type == DT_DIR) {
            copyTree(srcChild, dstChild, false);
        } else if (ent->d_type == DT_REG) {
            if (topLevel && strcmp(ent->d_name, "settings.json") == 0) continue;
            if (copyFile(srcChild, dstChild))
                printf("copied %s\n", srcChild + strlen(FS_FIXED) + 1);
            else
                printf("failed to copy %s\n", srcChild);
        }
    }
    closedir(dir);
}

/** Apply /fixed/additional_state/ overlay on top of /state/.
 *  Files (and subdirs) are copied recursively. settings.json is skipped at the
 *  top level — the JSON merge happens in storageLoad(). */
static void applyAdditionalState() {
    if (opendir(FS_FIXED "/additional_state") == nullptr) return;
    printf("applying additional_state overlay\n");
    copyTree(FS_FIXED "/additional_state", fsStateDir(), true);
}

void fs_factory_reset() {
    DIR* probe = opendir(FS_FIXED "/factory_state");
    if (!probe) { printf("factory_state dir not found\n"); return; }
    closedir(probe);
    copyTree(FS_FIXED "/factory_state", fsStateDir(), false);
}

/* ---- Optional SD card mount (FAT on SDMMC slot) ----
 * Mount logic lives here so /sdcard plumbing (sdAvailable(), IDF log silencing,
 * FATFS type detection) is shared. Pin numbers and bus width come from
 * Kconfig — see fs.h's fs_mount_sd() for the CONFIG_SPANGAP_SDCARD_* knobs. */

#if CONFIG_SPANGAP_SDCARD
static sdmmc_card_t* sdCard = nullptr;
#endif
/* sdReady + sdAvailable() defined earlier so the fs worker (LISTDIR root case)
 * can gate the synthetic /sdcard entry on whether the card mounted. */

#if CONFIG_SPANGAP_SDCARD && CONFIG_SPANGAP_SDCARD_BUS_SPI
/* SD shares the SPI bus with the LCD and (on the T-Deck) the LoRa radio. The
 * IDF's own per-device bus lock isn't enough: esp_lcd releases it the moment it
 * queues its async colour DMA, so an SD transaction can start mid-DMA and trip
 * `spi_ll_get_running_cmd(hw) == 0` in spi_hal_setup_trans. Take the same outer
 * spiHelperBusLock the LCD and LoRa HAL hold, per SD command, so every bus user
 * is serialized. Lock order is always spiHelperBusLock -> IDF bus lock. */
static esp_err_t sdspiLockedDoTransaction(int slot, sdmmc_command_t* cmdinfo) {
    spiHelperBusLock();
    esp_err_t r = sdspi_host_do_transaction(slot, cmdinfo);
    spiHelperBusUnlock();
    return r;
}
#endif

bool fs_mount_sd(void) {
#if !CONFIG_SPANGAP_SDCARD
    return false;
#else
    if (sdReady) return true;  /* one-shot — subsequent calls are no-ops */

    esp_vfs_fat_sdmmc_mount_config_t mount_config = {};
    mount_config.format_if_mount_failed = false;
    mount_config.max_files = CONFIG_SPANGAP_SDCARD_MAX_FILES;
    mount_config.allocation_unit_size = CONFIG_SPANGAP_SDCARD_ALLOC_KB * 1024;

    /* Silence IDF's sdmmc/vfs chatter — empty slot or slow first probe both
     * splatter "send_op_cond" / "init failed" lines. We collapse to one warn
     * after both attempts fail. */
    esp_log_level_set("sdmmc_common",  ESP_LOG_NONE);
    esp_log_level_set("sdmmc_sd",      ESP_LOG_NONE);
    esp_log_level_set("vfs_fat_sdmmc", ESP_LOG_NONE);

    esp_err_t ret;

#if CONFIG_SPANGAP_SDCARD_BUS_SDMMC
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    /* Only the width bits are this board's to choose. The rest of the default
     * flags stay — DEINIT_ARG above all, which makes a failed mount release its
     * own slot rather than the whole controller. The controller has two slots,
     * and on a chip whose Wi-Fi is a co-processor on the other one, releasing
     * the controller would take the network down with an empty card slot. */
    host.flags &= ~(SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_4BIT | SDMMC_HOST_FLAG_8BIT);
#if CONFIG_SPANGAP_SDCARD_4BIT
    host.flags |= SDMMC_HOST_FLAG_4BIT;
#else
    host.flags |= SDMMC_HOST_FLAG_1BIT;
#endif
    host.slot = CONFIG_SPANGAP_SDCARD_SDMMC_SLOT;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;
#if FS_SD_LDO
    /* The slot's pins are powered by one of the chip's own LDOs rather than by
     * the board's 3.3 V rail, and the SD driver switches that supply as part of
     * bringing the card up. Created once: the handle holds the LDO channel for
     * the life of the device. */
    static sd_pwr_ctrl_handle_t s_sdPwr = nullptr;
    if (!s_sdPwr) {
        sd_pwr_ctrl_ldo_config_t ldo = {};
        ldo.ldo_chan_id = CONFIG_SPANGAP_SDCARD_LDO_CHAN;
        if (sd_pwr_ctrl_new_on_chip_ldo(&ldo, &s_sdPwr) != ESP_OK) {
            warn("SD: LDO %d for the card's pins would not start", CONFIG_SPANGAP_SDCARD_LDO_CHAN);
            s_sdPwr = nullptr;
        }
    }
    host.pwr_ctrl_handle = s_sdPwr;
#endif

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
#if CONFIG_SPANGAP_SDCARD_4BIT
    slot.width = 4;
#else
    slot.width = 1;
#endif
    slot.clk = (gpio_num_t)CONFIG_SPANGAP_SDCARD_PIN_CLK;
    slot.cmd = (gpio_num_t)CONFIG_SPANGAP_SDCARD_PIN_CMD;
    slot.d0  = (gpio_num_t)CONFIG_SPANGAP_SDCARD_PIN_D0;
#if CONFIG_SPANGAP_SDCARD_4BIT
    slot.d1 = (gpio_num_t)CONFIG_SPANGAP_SDCARD_PIN_D1;
    slot.d2 = (gpio_num_t)CONFIG_SPANGAP_SDCARD_PIN_D2;
    slot.d3 = (gpio_num_t)CONFIG_SPANGAP_SDCARD_PIN_D3;
#endif
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    ret = esp_vfs_fat_sdmmc_mount(FS_SDCARD, &host, &slot, &mount_config, &sdCard);

#elif CONFIG_SPANGAP_SDCARD_BUS_SPI
    /* Bring up the shared SPI bus (idempotent — LoRa, display etc.
     * may have got here first). */
    spi_bus_config_t bus = {};
    bus.sclk_io_num     = CONFIG_SPANGAP_SDCARD_SPI_PIN_SCK;
    bus.mosi_io_num     = CONFIG_SPANGAP_SDCARD_SPI_PIN_MOSI;
    bus.miso_io_num     = CONFIG_SPANGAP_SDCARD_SPI_PIN_MISO;
    bus.quadwp_io_num   = -1;
    bus.quadhd_io_num   = -1;
    /* Not the card's need — the BUS's ceiling, and first caller wins it for
     * everyone. A display sharing this bus repaints in transfers capped by
     * whatever went up first, so the SD states the shared maximum too. */
    bus.max_transfer_sz = SPANGAP_SPI_MAX_TRANSFER;
    /* Kconfig SPANGAP_SDCARD_SPI_HOST is the peripheral *name* (2 = SPI2/FSPI,
     * 3 = SPI3/HSPI), matching how board headers spell BOARD_*_SPI_HOST. The
     * IDF spi_host_device_t enum is offset by one (SPI1_HOST=0, SPI2_HOST=1,
     * SPI3_HOST=2), so map by name rather than casting the raw int — a straight
     * cast put the SD on SPI3 while a board's shared bus lived on SPI2. */
    static_assert(CONFIG_SPANGAP_SDCARD_SPI_HOST == 2 ||
                  CONFIG_SPANGAP_SDCARD_SPI_HOST == 3,
                  "SPANGAP_SDCARD_SPI_HOST must be 2 (SPI2) or 3 (SPI3)");
#if SOC_SPI_PERIPH_NUM > 2
    spi_host_device_t host_id =
        (CONFIG_SPANGAP_SDCARD_SPI_HOST == 2) ? SPI2_HOST : SPI3_HOST;
#else
    spi_host_device_t host_id = SPI2_HOST;   /* Kconfig limits the host to SPI2 */
#endif
    esp_err_t br = spiHelperInitBus(host_id, &bus);
    if (br != ESP_OK) {
        warn("SD: SPI bus init failed: %s", esp_err_to_name(br));
        esp_log_level_set("sdmmc_common",  ESP_LOG_WARN);
        esp_log_level_set("sdmmc_sd",      ESP_LOG_WARN);
        esp_log_level_set("vfs_fat_sdmmc", ESP_LOG_WARN);
        return false;
    }

    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = host_id;
    host.max_freq_khz = CONFIG_SPANGAP_SDCARD_SPI_FREQ_KHZ;
    /* Serialize SD transactions against the LCD/LoRa on the shared bus. */
    host.do_transaction = &sdspiLockedDoTransaction;

    sdspi_device_config_t dev = SDSPI_DEVICE_CONFIG_DEFAULT();
    dev.host_id = host_id;
    dev.gpio_cs = (gpio_num_t)CONFIG_SPANGAP_SDCARD_SPI_PIN_CS;

    ret = esp_vfs_fat_sdspi_mount(FS_SDCARD, &host, &dev, &mount_config, &sdCard);
#else
#error "SPANGAP_SDCARD enabled but no bus type selected (SDMMC or SPI)"
#endif

    /* Restore IDF log defaults — real I/O errors should be visible from now on. */
    esp_log_level_set("sdmmc_common",  ESP_LOG_WARN);
    esp_log_level_set("sdmmc_sd",      ESP_LOG_WARN);
    esp_log_level_set("vfs_fat_sdmmc", ESP_LOG_WARN);

    if (ret != ESP_OK) {
        warn("no SD card mounted at " FS_SDCARD " (mount rc=%s)",
             esp_err_to_name(ret));
        return false;
    }

    /* Detect filesystem type for the info line. */
    FATFS* ffs;
    DWORD free_clust;
    const char* fsName = "FAT?";
    if (f_getfree("0:", &free_clust, &ffs) == FR_OK) {
        switch (ffs->fs_type) {
            case FS_FAT16: fsName = "FAT16"; break;
            case FS_FAT32: fsName = "FAT32"; break;
#if FF_FS_EXFAT
            case FS_EXFAT: fsName = "exFAT"; break;
#endif
        }
    }
    info("SD: %s %llu MB %s", sdCard->cid.name,
         ((uint64_t)sdCard->csd.capacity) * sdCard->csd.sector_size / (1024 * 1024), fsName);
    sdReady = true;
    return true;
#endif  /* CONFIG_SPANGAP_SDCARD */
}

static void clearTree(const char* dir);   /* defined with the safe-mode ops below */

/* Unmount, reformat, and remount the on-flash `state` partition. /state is
 * always mounted (even when the active state store is the SD one), so this
 * always unmounts and remounts it. Must run on a DRAM stack —
 * esp_littlefs_format disables the PSRAM cache during SPI-flash writes.
 * Disruptive: callers either reboot right after (factory reset) or accept
 * that /state is briefly empty. */
void fsFormatFlash(void) {
#if CONFIG_IDF_TARGET_LINUX
    /* There is no image to reformat: the store is a directory, and emptying
     * it is what a format means here. */
    clearTree(FS_STATE);
#else
    esp_vfs_littlefs_unregister("state");
    esp_littlefs_format("state");
    if (mountStateLittlefs() != ESP_OK)
        printf("remount " FS_STATE " after format failed\n");
#endif
}

/* Reformat the SD card in place (FAT). The card stays mounted at /sdcard.
 * Returns false if no card is mounted or SD support is compiled out. */
bool fsFormatSd(int allocKb) {
#if !CONFIG_SPANGAP_SDCARD
    (void)allocKb;
    return false;
#else
    if (!sdReady || !sdCard) return false;
    if (allocKb <= 0) allocKb = CONFIG_SPANGAP_SDCARD_ALLOC_KB;
    /* Format with the chosen cluster size (small, to limit per-tile waste) —
     * esp_vfs_fat_sdcard_format() alone uses an IDF default, so pass a cfg. */
    esp_vfs_fat_mount_config_t fmt = {};
    fmt.max_files = CONFIG_SPANGAP_SDCARD_MAX_FILES;
    fmt.allocation_unit_size = (size_t)allocKb * 1024;
    esp_err_t e = esp_vfs_fat_sdcard_format_cfg(FS_SDCARD, sdCard, &fmt);
    if (e != ESP_OK) { printf("SD format failed: %s\n", esp_err_to_name(e)); return false; }
    return true;
#endif
}

/* SD capacity / usage (FAT), for the `mount` status table. */
bool fsSdInfo(uint64_t* totalBytes, uint64_t* usedBytes) {
#if !CONFIG_SPANGAP_SDCARD
    (void)totalBytes; (void)usedBytes;
    return false;
#else
    if (!sdReady) return false;
    uint64_t total = 0, freeBytes = 0;
    if (esp_vfs_fat_info(FS_SDCARD, &total, &freeBytes) != ESP_OK) return false;
    if (totalBytes) *totalBytes = total;
    if (usedBytes)  *usedBytes  = total - freeBytes;
    return true;
#endif
}

/* ---- Safe-mode state-store operations ----
 *
 * A restore's crash-safety artifact and the two destructive operations. All of
 * them run on a DRAM stack and only from a safe-mode boot, where nothing else
 * holds a file under the state store — that is the whole reason safe mode
 * exists, and it is why none of this needs a lock, a seal, or a caller
 * exemption table. */

/* Written right after the store is emptied, removed only once the archive's
 * checksum verifies. Its presence on the next boot means "a restore started
 * here and did not finish". A dotfile, so the first-boot emptiness probe below
 * still reads a store containing only this as empty. */
#define RESTORE_MARKER "/.restore-active"

void fsSetRestoreMarker(bool active) {
    /* Through the fs_ API, not fopen: the caller is the restore task, which is
     * PSRAM-stacked, and /state is flash. */
    std::string path = fsStatePath(RESTORE_MARKER);
    if (!active) { fs_remove(path.c_str()); return; }
    int f = fs_open(path.c_str(), "wb");
    if (f < 0) { err("could not write %s\n", path.c_str()); return; }
    static const char note[] = "restore in progress\n";
    fs_write(note, 1, sizeof(note) - 1, f);
    fs_close(f);
}

/** Recursively delete a directory's contents; the directory itself stays. */
static void clearTree(const char* dir) {
    DIR* d = opendir(dir);
    if (!d) return;
    struct dirent* ent;
    while ((ent = readdir(d)) != nullptr) {
        if (strcmp(ent->d_name, ".") == 0 || strcmp(ent->d_name, "..") == 0) continue;
        char child[512];
        snprintf(child, sizeof(child), "%s/%s", dir, ent->d_name);
        if (ent->d_type == DT_DIR) {
            clearTree(child);
            rmdir(child);
        } else {
            unlink(child);
        }
    }
    closedir(d);
}

bool fsClearSdState(void) {
    if (!sdReady) return false;
    clearTree(FS_SDCARD "/state");
    mkdir(FS_SDCARD "/state", 0777);   /* keep the store's identity for next boot */
    return true;
}

/* fsFormatFlash() must run on a DRAM stack (esp_littlefs_format disables the
 * PSRAM cache during its SPI-flash writes), and one of this function's callers
 * is the PSRAM-stacked restore task. Own the discipline here rather than
 * publishing it as a caller obligation — there is exactly one way to get it
 * wrong and it is a crash. */
struct FormatCtx { SemaphoreHandle_t done; bool ok; };

static void formatStateWorker(void* arg) {
    auto* c = (FormatCtx*)arg;
    fsFormatFlash();
    struct stat st;
    c->ok = stat(FS_STATE, &st) == 0;
    xSemaphoreGive(c->done);
    killSelf();
}

bool fsFormatStateStore(void) {
    if (fsStateOnSd()) return fsClearSdState();
    FormatCtx c{ xSemaphoreCreateBinary(), false };
    if (!c.done) return false;
    if (!spawnTask(formatStateWorker, "sfmt", 3072, &c, 1, 0, STACK_DRAM)) {
        vSemaphoreDelete(c.done);
        return false;
    }
    xSemaphoreTake(c.done, portMAX_DELAY);
    vSemaphoreDelete(c.done);
    return c.ok;
}

/* Choose the active state store for this boot and seed it on first boot.
 * Call ONCE from spangapInit(), AFTER fs_mount_sd() and BEFORE storageLoad():
 *   - if the SD mounted and /sdcard/state is a directory, that becomes the
 *     active store; otherwise it stays the on-flash /state;
 *   - if the chosen store is empty (fresh flash, or a freshly `mkdir`'d
 *     /sdcard/state), copy factory defaults + additional_state into it.
 * /state (flash) is always mounted regardless; this never rewrites paths. */
void fsSelectStateStore(void) {
    struct stat st;
    if (sdAvailable() && stat(FS_SDCARD "/state", &st) == 0 && S_ISDIR(st.st_mode))
        safeStrncpy(s_stateDir, FS_SDCARD "/state", sizeof(s_stateDir));

    /* Flash 'state' partition size (kB) for the banner. */
    const esp_partition_t* sp = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "state");
    uint32_t stateKb = sp ? sp->size / 1024 : 0;

    /* No trailing \n: pre-logInit(), the native ESP-IDF logger appends its own. */
    if (fsStateOnSd()) {
        info("spangap 'state' dir on SD-card found, active user state store is %s",
             fsStateDir());
        info("spangap (partition 'state' (%" PRIu32 " kB) in flash is mounted at %s "
             "but not used by system.)", stateKb, FS_STATE);
    } else {
        info("spangap active user state store is partition 'state' (%" PRIu32
             " kB) in flash, mounted at %s", stateKb, FS_STATE);
    }

    /* A restore that started and did not finish left its marker behind, so what
     * is in the store now is a partial expansion of somebody's archive: some
     * files from it, none of the ones that had not arrived yet, and no way to
     * tell which is which. Treat it as suspect — empty the store and let the
     * first-boot path below repopulate it from the factory seeds. This is what
     * makes every restore failure land in a clean factory store rather than a
     * plausible-looking corrupt one. */
    {
        struct stat ms;
        if (stat(fsStatePath(RESTORE_MARKER).c_str(), &ms) == 0) {
            warn("restore did not complete — clearing %s and starting from "
                 "factory defaults", fsStateDir());
            fsFormatStateStore();
        }
    }

    /* First boot: the active store has no non-dot entries. We can't probe a
     * specific file (settings.json may legitimately not exist now that all
     * defaults self-install), so check for any real entry. */
    DIR* d = opendir(fsStateDir());
    bool empty = true;
    if (d) {
        struct dirent* ent;
        while ((ent = readdir(d)) != nullptr) {
            if (ent->d_name[0] == '.') continue;
            empty = false;
            break;
        }
        closedir(d);
    }
    if (empty) {
        printf("first boot: copying factory defaults to %s\n", fsStateDir());
        firstBoot = true;
        fs_factory_reset();
        applyAdditionalState();
    }
}

/* Grow flash to the real chip size and register the `state` partition.
 *
 * The flashed image is a size-agnostic FLOOR image: its on-flash partition table
 * (nvs/otadata/updater/app/fixed + a trailing `reserved` region) is topped out at
 * the builder's declared MAXIMUM FIRMWARE SIZE (CONFIG_SPANGAP_MAX_FIRMWARE_KB) —
 * the "floor". `state` is deliberately absent from that table. We (1) take the
 * floor as the top of the on-flash table, (2) read the REAL physical size via
 * SFDP, (3) raise the driver's size to it (g_rom_flashchip + esp_flash_default_
 * chip), and (4) register `state` as everything ABOVE THE FLOOR with
 * esp_partition_register_external — purely in-memory, recreated identically every
 * boot, so the LittleFS data persists on flash while the table never has to be
 * rewritten.
 *
 * state's start IS the floor and nothing else: a deterministic beginning (= the
 * max firmware size) with size = phys - floor, so a bigger chip yields a bigger
 * state automatically. The floor is byte-granular and read from the table, not
 * baked as a constant; it is >= the shipped firmware by construction (the build
 * fails if app+fixed overflow it), so there is no underwater case to handle. If
 * the builder changes the floor between releases, the table top moves, state's
 * start moves with it, its old LittleFS superblock is no longer found, and the
 * first mount reformats it (format_if_mount_failed) — a clean factory reset the
 * builder is expected to have warned users about. */
/* Flash geometry as it came out of the mount, captured here and published as
 * ephemeral sys.flash.* by fsPublishFlashInfo() below.
 *
 * Captured rather than recomputed: the floor is derived by walking the on-flash
 * partition table BEFORE `state` is registered. `state` is external, in-memory,
 * and never written to that table, so anything that walks it the same way
 * afterwards sweeps `state` up and gets the chip top instead of the firmware
 * floor. */
static uint32_t flashPhys = 0, flashFloor = 0;
static uint32_t flashStateStart = 0, flashStateSize = 0;
/* True when the board named `state` in its own on-flash table rather than
 * leaving it to be computed above the floor. The distinction is only visible
 * here, before the runtime registration makes the two look alike — and a
 * factory reset needs it to know whether there is filler to fold in. */
static bool flashStatePinned = false;

static void statePartitionEnsure() {
#if CONFIG_IDF_TARGET_LINUX
    /* The store is a directory in the station's own directory. There is no
     * flash chip to size and no runtime partition to register, so the geometry
     * keys stay at zero and report exactly that. */
    return;
#else
    /* A board can pin `state` in its own table; then there is nothing to
     * register. The geometry is computed on that path too — the same questions
     * are asked of such a board, and returning early before computing it would
     * leave those boards with no keys at all. */
    const esp_partition_t* pinned = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "state");

    /* The floor = the top of the on-flash partition table. The `reserved` region
     * (emitted by gen-partitions) carries the table up to the builder's max
     * firmware size, so state begins there and fills the rest of the real chip.
     * Reading the floor from the table — rather than a baked constant — is what
     * keeps it byte-granular and self-describing. */
    uint32_t floor = 0;
    esp_partition_iterator_t it = esp_partition_find(
        ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
    for (; it != nullptr; it = esp_partition_next(it)) {
        const esp_partition_t* p = esp_partition_get(it);
        /* A pinned `state` is the runtime data region, not firmware — counting
         * it would yield the chip top rather than the floor. */
        if (strcmp(p->label, "state") == 0) continue;
        uint32_t pend = p->address + p->size;
        if (pend > floor) floor = pend;
    }
    esp_partition_iterator_release(it);
    if (floor == 0) floor = g_rom_flashchip.chip_size;   /* no table? use header */

    uint32_t phys = 0;
    if (esp_flash_get_physical_size(nullptr, &phys) != ESP_OK || phys == 0)
        phys = floor;     /* SFDP unknown → assume floor → no room above it */

    flashFloor = floor;
    flashPhys  = phys;

    if (pinned) {
        flashStatePinned = true;
        flashStateStart  = pinned->address;
        flashStateSize   = pinned->size;
        return;
    }

    /* Unlock the upper region for the partition/flash layer. */
    esp_flash_default_chip->size = phys;
    g_rom_flashchip.chip_size = phys;

    const uint32_t ALIGN = 0x1000;               /* LittleFS 4K */
    uint32_t start = (floor + ALIGN - 1) & ~(ALIGN - 1);
    flashStateStart = start;
    if (start >= phys) {
        /* flashStateSize stays 0 — the honest report that no /state exists. */
        warn("state: flash %#" PRIx32 " not above firmware floor %#" PRIx32
             " — no state partition", phys, floor);
        return;
    }
    uint32_t size = phys - start;

    const esp_partition_t* out = nullptr;
    esp_err_t e = esp_partition_register_external(
        esp_flash_default_chip, start, size, "state",
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, &out);
    if (e != ESP_OK) {
        err("state: register_external failed: %s", esp_err_to_name(e));
    } else {
        flashStateSize = size;
        info("state: flash %#" PRIx32 ", floor %#" PRIx32 ", /state at %#" PRIx32
             " size %#" PRIx32, phys, floor, start, size);
    }
#endif
}

void fsFlashGeometry(uint32_t* size, uint32_t* floor,
                     uint32_t* stateStart, uint32_t* stateSize) {
    if (size)       *size       = flashPhys;
    if (floor)      *floor      = flashFloor;
    if (stateStart) *stateStart = flashStateStart;
    if (stateSize)  *stateSize  = flashStateSize;
}

void fsStateWipes(uint32_t* count, uint32_t* lastErr) {
    uint32_t n = 0, e = 0;
    nvs_handle_t h;
    if (nvs_open("spangap", NVS_READONLY, &h) == ESP_OK) {
        nvs_get_u32(h, "state_wipes", &n);
        nvs_get_u32(h, "state_wipe_err", &e);
        nvs_close(h);
    }
    if (count)   *count = n;
    if (lastErr) *lastErr = e;
}

void fsFactoryWipeExtent(uint32_t* start, uint32_t* size) {
    uint32_t s = 0, n = 0;
    if (flashStatePinned) {
        /* The board named `state` in its own table: no filler, no ambiguity —
         * that partition and nothing else. */
        s = flashStateStart;
        n = flashStateSize;
    } else {
        /* The end of the last FIRMWARE partition. `reserved` is skipped along
         * with the runtime `state`: it is inert filler this firmware placed
         * below its own state floor, and it is precisely where a predecessor
         * with a lower floor may have left a live store that reflashing did
         * not touch. Anchoring above it would leave that one behind. */
        uint32_t top = 0;
        esp_partition_iterator_t it = esp_partition_find(
            ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, nullptr);
        for (; it != nullptr; it = esp_partition_next(it)) {
            const esp_partition_t* p = esp_partition_get(it);
            if (strcmp(p->label, "state") == 0) continue;
            if (strcmp(p->label, "reserved") == 0) continue;
            uint32_t pend = p->address + p->size;
            if (pend > top) top = pend;
        }
        esp_partition_iterator_release(it);
        /* Never round the start down — that would clobber the firmware table.
         * Rounding a (never yet seen) unaligned top up costs at most one sector
         * of data left behind, which is the only safe direction. */
        const uint32_t SECTOR = 4096;
        top = (top + SECTOR - 1) & ~(SECTOR - 1);
        if (top && flashPhys > top) { s = top; n = flashPhys - top; }
    }
    if (start) *start = s;
    if (size)  *size  = n;
}

bool fsWipeFlashState(void (*progress)(uint32_t done, uint32_t total)) {
#if CONFIG_IDF_TARGET_LINUX
    /* Overwriting the medium is a flash-chip operation. The store is a
     * directory, and emptying it is the whole of what can be done to it. */
    (void)progress;
    clearTree(FS_STATE);
    return true;
#else
    uint32_t start = 0, total = 0;
    fsFactoryWipeExtent(&start, &total);
    if (!total) {
        warn("factory reset: no flash region above the firmware to wipe\n");
        return false;
    }

    /* The source of the random bytes must be INTERNAL DRAM: a flash program
     * disables the PSRAM cache, so reading the source out of PSRAM mid-write
     * faults. Bigger buffers mean fewer, longer erase/program windows; take
     * what we can get. */
    const uint32_t SECTOR = 4096;
    uint32_t bufLen = 64 * 1024;
    uint8_t* buf = nullptr;
    while (bufLen >= SECTOR &&
           !(buf = (uint8_t*)heap_caps_malloc(bufLen, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)))
        bufLen /= 4;
    if (!buf) {
        err("factory reset: no DRAM for the wipe buffer\n");
        return false;
    }

    /* LittleFS must not be reading a filesystem being erased under it. */
    esp_vfs_littlefs_unregister("state");

    info("factory reset: wiping %#" PRIx32 "..%#" PRIx32 " (%" PRIu32 " kB)\n",
           start, start + total, total / 1024);

    uint32_t off = start, end = start + total;
    bool ok = true;
    while (off < end) {
        /* Walk LOW TO HIGH: block 0's superblock is destroyed first, so an
         * interrupted wipe leaves a store that cannot mount — which the next
         * boot turns into a clean empty one via format_if_mount_failed. That
         * is why factory reset needs no marker and no recovery path. */
        uint32_t chunk = bufLen - (off % bufLen);
        if (chunk > end - off) chunk = end - off;
        chunk &= ~(SECTOR - 1);
        if (!chunk) break;

        esp_err_t e = esp_flash_erase_region(nullptr, off, chunk);
        if (e == ESP_OK) {
            esp_fill_random(buf, chunk);
            e = esp_flash_write(nullptr, buf, off, chunk);
        }
        if (e != ESP_OK) {
            err("factory reset: flash op failed at %#" PRIx32 ": %s\n",
                   off, esp_err_to_name(e));
            ok = false;
            break;
        }
        off += chunk;
        if (progress) progress(off - start, total);
        vTaskDelay(1);   /* feed the task watchdog; let the network task breathe */
    }

    heap_caps_free(buf);
    info("factory reset: %s (%" PRIu32 " kB written)\n",
           ok ? "done" : "FAILED", (off - start) / 1024);
    /* /state is deliberately left unmounted — the caller reboots, and the next
     * boot places a fresh store wherever this firmware computes it belongs. */
    return ok;
#endif
}

void fs_init() {
    /* NVS flash — ESP-IDF internals only (WiFi cal, PHY data) */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    /* Single read-only `fixed` partition now (no A/B). Then grow flash to the
     * real chip size and register the runtime `state` partition — both must
     * happen before the mount loop below brings `state` up. */
    safeStrncpy(fixedLabel, "fixed", sizeof(fixedLabel));
    statePartitionEnsure();

#if CONFIG_IDF_TARGET_LINUX
    /* Both roots are already there: `fixed` is the link the board planted to
     * the build's merged data tree, and `state` is an ordinary directory it
     * made. Nothing to mount. */
    fs_mkdirp(FS_STATE);
#else
    /* /fixed: read-only spanfs image, mmap'd in place. Reads are plain cache
     * fills from the mapping (no SPI-flash-driver traffic, no cache-disable
     * hazard) — safe from any task, PSRAM stack included. Mounted by label, so
     * the retired A/B plumbing is untouched: fixedLabel is "fixed" here. */
    {
        esp_err_t e = spanfs_open_partition(fixedLabel, &s_fixed);
        if (e == ESP_OK)
            e = spanfs_vfs_register(s_fixed, FS_FIXED);
        if (e != ESP_OK)
            printf("mount %s (spanfs) failed: %s\n", FS_FIXED, esp_err_to_name(e));
    }

    /* /state: writable LittleFS, always mounted, regardless of where the
     * active state store ends up. */
    if (mountStateLittlefs() != ESP_OK)
        printf("mount %s failed\n", FS_STATE);
#endif

    /* SD probe + active-state-store selection + first-boot factory copy do
     * NOT happen here. They run in fsSelectStateStore(), called from
     * spangapInit() AFTER fs_mount_sd() — mounting the SD that early (before
     * the bus/card is reliably ready) failed and poisoned the later retry.
     * fs_init() only brings up LittleFS + the workers. */

    /* Start DRAM-stack workers:
     *   fs      — POSIX aux ops (fopen/fread/fwrite-by-handle, stat, …)
     *   fs_strm — streaming write drain + streaming read pump
     * Split so a long streaming read doesn't delay a quick random-access op.
     * FAT/SDMMC still serializes, but FreeRTOS scheduling lets the aux task
     * run between chunks. */
    fsReady = xSemaphoreCreateBinary();
    fsWorkerHandle = spawnTask(fsWorkerFn, "fs", CONFIG_SPANGAP_STACK_FS, nullptr, 1, 1, STACK_DRAM);
    xSemaphoreTake(fsReady, portMAX_DELAY);
    vSemaphoreDelete(fsReady);
    fsReady = nullptr;

    fsStreamsReady = xSemaphoreCreateBinary();
    fsStreamsHandle = spawnTask(fsStreamsFn, "fs_strm", CONFIG_SPANGAP_STACK_FS_STRM, nullptr, 1, 1, STACK_DRAM);
    xSemaphoreTake(fsStreamsReady, portMAX_DELAY);
    vSemaphoreDelete(fsStreamsReady);
    fsStreamsReady = nullptr;

    /* SD card mount is optional and project-specific (board pins). Call
     * fs_mount_sd() from main.cpp / project init if the board has SDMMC. */
}

/* ---- Public API: handle-based ---- */

int fs_open(const char* path, const char* mode) {
    int slot = allocSlot();
    if (slot < 0) return -1;
    fileSlots[slot].flash = isFlashPath(path);

    /* Always go through the fs worker once it's up — matches the rest of fs_*
     * and keeps FatFS/SDMMC access strictly single-threaded. Only the pre-boot
     * settings.json read (done before the worker exists) uses direct fopen. */
    if (fsWorkerHandle != nullptr) {
        fs_op_t req = {};
        req.op = fs_op_t::OPEN;
        req.path = path;
        req.path2 = mode;
        req.slot = slot;
        if (proxyOp(req) < 0) { fileSlots[slot].active = false; return -1; }
    } else {
        FILE* fp = fopen(path, mode);
        if (!fp) { fileSlots[slot].active = false; return -1; }
        fileSlots[slot].fp = fp;
    }
    return slot;
}

size_t fs_read(void* buf, size_t size, size_t nmemb, int f) {
    if (f < 0 || f >= MAX_FILE_SLOTS || !fileSlots[f].active) return 0;
    if (needsProxyHandle(f)) {
        fs_op_t req = {};
        req.op = fs_op_t::READ;
        req.slot = f;
        req.buf = buf;
        req.size = size;
        req.nmemb = nmemb;
        int r = proxyOp(req);
        return r > 0 ? (size_t)r : 0;
    }
    uint32_t t0 = (uint32_t)(esp_timer_get_time() / 1000);
    size_t n = fileSlots[f].fp ? fread(buf, size, nmemb, fileSlots[f].fp) : 0;
    uint32_t took = (uint32_t)(esp_timer_get_time() / 1000) - t0;
    if (took > 500) {
        verb("fs_read %ums (%u×%u)\n",
             (unsigned)took, (unsigned)size, (unsigned)nmemb);
    }
    return n;
}

size_t fs_write(const void* buf, size_t size, size_t nmemb, int f) {
    if (f < 0 || f >= MAX_FILE_SLOTS || !fileSlots[f].active) return 0;
    if (needsProxyHandle(f)) {
        fs_op_t req = {};
        req.op = fs_op_t::WRITE;
        req.slot = f;
        req.buf = (void*)buf;
        req.size = size;
        req.nmemb = nmemb;
        int r = proxyOp(req);
        return r > 0 ? (size_t)r : 0;
    }
    uint32_t t0 = (uint32_t)(esp_timer_get_time() / 1000);
    uint32_t tick0 = xTaskGetTickCount();
    size_t n = fileSlots[f].fp ? fwrite(buf, size, nmemb, fileSlots[f].fp) : 0;
    uint32_t took = (uint32_t)(esp_timer_get_time() / 1000) - t0;
    uint32_t tookTicks = (xTaskGetTickCount() - tick0) * portTICK_PERIOD_MS;
    if (took > 500) {
        verb("fs_write %ums (ticks=%ums, %u×%u)\n",
             (unsigned)took, (unsigned)tookTicks,
             (unsigned)size, (unsigned)nmemb);
    }
    return n;
}

long fs_tell(int f) {
    if (f < 0 || f >= MAX_FILE_SLOTS || !fileSlots[f].active) return -1;
    if (needsProxyHandle(f)) {
        fs_op_t req = {};
        req.op = fs_op_t::TELL;
        req.slot = f;
        return (long)proxyOp(req);
    }
    /* DIAG: raw microsecond timestamps at entry and exit, always printed when
     * slow. Lets caller correlate gap between its own marker and this. */
    uint32_t tEntryUs = (uint32_t)esp_timer_get_time();
    long r = fileSlots[f].fp ? ftell(fileSlots[f].fp) : -1;
    uint32_t tExitUs = (uint32_t)esp_timer_get_time();
    if (tExitUs - tEntryUs > 200000) {
        verb("fs_tell: entry=%uus exit=%uus dt=%ums\n",
             (unsigned)tEntryUs, (unsigned)tExitUs,
             (unsigned)((tExitUs - tEntryUs) / 1000));
    }
    return r;
}

int fs_seek(int f, long offset, int whence) {
    if (f < 0 || f >= MAX_FILE_SLOTS || !fileSlots[f].active) return -1;
    if (needsProxyHandle(f)) {
        fs_op_t req = {};
        req.op = fs_op_t::SEEK;
        req.slot = f;
        req.offset = offset;
        req.whence = whence;
        return proxyOp(req);
    }
    uint32_t t0 = (uint32_t)(esp_timer_get_time() / 1000);
    int r = fileSlots[f].fp ? fseek(fileSlots[f].fp, offset, whence) : -1;
    uint32_t took = (uint32_t)(esp_timer_get_time() / 1000) - t0;
    if (took > 500) {
        verb("fs_seek %ums (offset=%ld whence=%d)\n",
             (unsigned)took, offset, whence);
    }
    return r;
}

int fs_flush(int f) {
    if (f < 0 || f >= MAX_FILE_SLOTS || !fileSlots[f].active) return -1;
    if (needsProxyHandle(f)) {
        fs_op_t req = {};
        req.op = fs_op_t::FLUSH;
        req.slot = f;
        return proxyOp(req);
    }
    return fileSlots[f].fp ? fflush(fileSlots[f].fp) : -1;
}

int fs_sync(int f) {
    if (f < 0 || f >= MAX_FILE_SLOTS || !fileSlots[f].active) return -1;
    if (needsProxyHandle(f)) {
        fs_op_t req = {};
        req.op = fs_op_t::SYNC;
        req.slot = f;
        return proxyOp(req);
    }
    if (!fileSlots[f].fp) return -1;
    fflush(fileSlots[f].fp);
    return fsync(fileno(fileSlots[f].fp));
}

int fs_truncate(int f, long length) {
    if (f < 0 || f >= MAX_FILE_SLOTS || !fileSlots[f].active) return -1;
    if (needsProxyHandle(f)) {
        fs_op_t req = {};
        req.op = fs_op_t::TRUNCATE;
        req.slot = f;
        req.offset = length;
        return proxyOp(req);
    }
    if (!fileSlots[f].fp) return -1;
    fflush(fileSlots[f].fp);
    return ftruncate(fileno(fileSlots[f].fp), (off_t)length);
}

void fs_close(int f) {
    if (f < 0 || f >= MAX_FILE_SLOTS || !fileSlots[f].active) return;
    if (needsProxyHandle(f)) {
        fs_op_t req = {};
        req.op = fs_op_t::CLOSE;
        req.slot = f;
        proxyOp(req);
        return;
    }
    if (fileSlots[f].fp) { fclose(fileSlots[f].fp); fileSlots[f].fp = nullptr; }
    fileSlots[f].active = false;
}

/* ---- Public API: path operations ---- */

int fs_stat(const char* path, struct stat* st) {
    if (needsProxy(path)) {
        fs_op_t req = {};
        req.op = fs_op_t::STAT;
        req.path = path;
        req.st = st;
        return proxyOp(req);
    }
    return stat(path, st);
}

esp_err_t fsLittlefsInfo(const char* label, size_t* total, size_t* used) {
#if CONFIG_IDF_TARGET_LINUX
    /* Neither root is an image: a host directory has no size of its own to
     * report and no ceiling to report it against. */
    (void)label; (void)total; (void)used;
    return ESP_ERR_NOT_SUPPORTED;
#else
    /* /fixed is spanfs now, not LittleFS: report from the mmap'd header
     * (total == used == the byte-exact image size). A pure memory read, so no
     * worker proxy is needed. */
    if (label && strcmp(label, "fixed") == 0) {
        if (!s_fixed) return ESP_ERR_INVALID_STATE;
        size_t sz = spanfs_image_size(s_fixed);
        if (total) *total = sz;
        if (used)  *used  = sz;
        return ESP_OK;
    }
    if (needsProxy(nullptr)) {
        fs_op_t req = {};
        req.op = fs_op_t::LFS_INFO;
        req.path = label;
        esp_err_t e = (esp_err_t)proxyOp(req);
        if (total) *total = req.size;
        if (used)  *used  = req.nmemb;
        return e;
    }
    return esp_littlefs_info(label, total, used);
#endif
}

int fs_rename(const char* from, const char* to) {
    if (needsProxy(from)) {
        fs_op_t req = {};
        req.op = fs_op_t::RENAME;
        req.path = from;
        req.path2 = to;
        return proxyOp(req);
    }
    return rename(from, to);
}

int fs_remove(const char* path) {
    if (needsProxy(path)) {
        fs_op_t req = {};
        req.op = fs_op_t::REMOVE;
        req.path = path;
        return proxyOp(req);
    }
    return remove(path);
}

int fs_mkdir(const char* path) {
    if (needsProxy(path)) {
        fs_op_t req = {};
        req.op = fs_op_t::MKDIR;
        req.path = path;
        return proxyOp(req);
    }
    return mkdir(path, 0755);
}

void fs_mkdirp(const char* path) {
    char tmp[128];
    safeStrncpy(tmp, path, sizeof(tmp));
    for (char* p = tmp + 1; *p; p++) {
        if (*p == '/') { *p = '\0'; fs_mkdir(tmp); *p = '/'; }
    }
    fs_mkdir(tmp);
}

/* ---- Directory iteration ---- */

static int allocDirSlot() {
    for (int i = 0; i < MAX_DIR_SLOTS; i++)
        if (!dirSlots[i].active) { dirSlots[i].active = true; return i; }
    return -1;
}

int fs_opendir(const char* path) {
    int slot = allocDirSlot();
    if (slot < 0) return -1;
    if (needsProxy(path)) {
        fs_op_t req = {};
        req.op = fs_op_t::OPENDIR;
        req.path = path;
        req.slot = slot;
        if (proxyOp(req) < 0) { dirSlots[slot].active = false; return -1; }
    } else {
        DIR* d = opendir(path);
        if (!d) { dirSlots[slot].active = false; return -1; }
        dirSlots[slot].dir = d;
    }
    return slot;
}

bool fs_readdir(int d, fs_dirent_t* out) {
    if (d < 0 || d >= MAX_DIR_SLOTS || !dirSlots[d].active || !out) return false;
    if (fsWorkerHandle != nullptr) {
        fs_op_t req = {};
        req.op = fs_op_t::READDIR;
        req.slot = d;
        req.buf = out;
        return proxyOp(req) == 1;
    }
    struct dirent* ent = dirSlots[d].dir ? readdir(dirSlots[d].dir) : nullptr;
    if (!ent) return false;
    safeStrncpy(out->name, ent->d_name, sizeof(out->name));
    out->d_type = ent->d_type;
    return true;
}

void fs_closedir(int d) {
    if (d < 0 || d >= MAX_DIR_SLOTS || !dirSlots[d].active) return;
    if (fsWorkerHandle != nullptr) {
        fs_op_t req = {};
        req.op = fs_op_t::CLOSEDIR;
        req.slot = d;
        proxyOp(req);
        return;
    }
    if (dirSlots[d].dir) { closedir(dirSlots[d].dir); dirSlots[d].dir = nullptr; }
    dirSlots[d].active = false;
}

int fs_file_info(const char* path, bool tryGz, fs_file_info_t* out) {
    if (!out) return -1;
    if (fsWorkerHandle != nullptr) {
        fs_op_t req = {};
        req.op = fs_op_t::FILE_INFO;
        req.path = path;
        req.buf = out;
        req.flag = tryGz;
        return proxyOp(req);
    }
    struct stat st;
    if (tryGz) {
        char gz[256]; snprintf(gz, sizeof(gz), "%.250s.gz", path);
        if (stat(gz, &st) == 0) {
            out->gzipped = true; out->size = (size_t)st.st_size; out->mtime = st.st_mtime;
            return 0;
        }
    }
    if (stat(path, &st) != 0) return -1;
    out->gzipped = false; out->size = (size_t)st.st_size; out->mtime = st.st_mtime;
    return 0;
}

int fs_listdir(const char* path, fs_listing_t* out, int max) {
    if (!out || max <= 0) return -1;
    if (fsWorkerHandle != nullptr) {
        fs_op_t req = {};
        req.op = fs_op_t::LISTDIR;
        req.path = path;
        req.buf = out;
        req.nmemb = max;
        return proxyOp(req);
    }
    DIR* d = opendir(path);
    if (!d) return -1;
    int count = 0;
    struct dirent* ent;
    char fp[256];
    while ((ent = readdir(d)) && count < max) {
        snprintf(fp, sizeof(fp), "%.180s/%.64s", path, ent->d_name);
        struct stat st;
        if (stat(fp, &st) != 0) continue;
        safeStrncpy(out[count].name, ent->d_name, sizeof(out[count].name));
        out[count].size  = (uint32_t)st.st_size;
        out[count].mtime = st.st_mtime;
        out[count].isDir = S_ISDIR(st.st_mode);
        count++;
    }
    closedir(d);
    return count;
}
