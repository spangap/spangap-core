/**
 * storage_db — packed fixed-schema record stores, outside the cJSON config tree.
 *
 * The config store (storage.cpp) is a cJSON DOM: right for the small,
 * heterogeneous config/state tree, wrong as the database for large homogeneous
 * collections (LXMF message history, announce catalogues, nomad page bodies).
 * Those move here: packed records in a contiguous PSRAM arena with a per-store
 * key->offset index, not a graph of tiny per-node cJSON allocations.
 *
 * This module is the STORE PRIMITIVE only — value-agnostic, addressing-agnostic,
 * and it never talks to the browser or the notify bus. storage.cpp owns the
 * routing (which dot-path keys map to which store), the change-event synthesis,
 * and the registry (storage.db) that carries schemas to the browser. Keeping the
 * two apart is what lets the same records back a durable+paged collection
 * (messages) and an ephemeral+capped one (announces) with two knobs.
 *
 * Representation. The RAM block is [file header 16 B][record][record]...; the
 * on-disk file is the same, gzip-wrapped, with a self-describing field
 * descriptor spliced in between the header and the records (format_ver 2):
 *
 *   RAM:  [file header 16 B] [record] [record] ...
 *   disk: gz([file header 16 B] [u16 desc_len][descriptor] [record] [record] ...)
 *
 *   file header: 'SGDB' magic, u16 format_ver, u16 schema_id, u16 schema_ver,
 *                u16 hdr_size, u32 record_count
 *   descriptor:  u16 field_count, then per field:
 *                u8 kind, u16 off, u16 width, u8 name_len, name bytes.
 *                Written from the LIVE schema on every flush, so a file always
 *                describes its own layout; the loader diffs it against the
 *                current schema and auto-migrates on mismatch (storage_db.cpp).
 *   record:      [u32 rec_len][u8 flags][fixed fields...] [key][text fields...]
 *                fixed fields are overwritten IN PLACE (the mutable ones);
 *                the key and text fields are length-prefixed and immutable once
 *                written (a changed text field rebuilds the record).
 *
 * The load-bearing rule (see plans/storage-structured-db.md): fields that change
 * are fixed-width so they mutate in place with no reindex/realloc; variable text
 * is immutable. A tombstone bit marks a deleted record; the next flush drops
 * tombstoned records (the flush IS the compaction) and rebuilds the index.
 */
#pragma once

#include <stdint.h>
#include <stddef.h>
#include <string>
#include <vector>
#include <unordered_map>

/* ---- Schema description ---- */

enum sdb_kind : uint8_t {
  SDB_U8     = 1,  /* fixed 1 B, mutable in place (small counters / flags) */
  SDB_U32    = 2,  /* fixed 4 B, mutable in place (timestamps) */
  SDB_FIXSTR = 3,  /* fixed N B NUL-padded string, mutable in place (enum-like
                    * strings: stage/method/dir, plus the coarse last_error) */
  SDB_TEXT   = 4,  /* variable length, length-prefixed, IMMUTABLE once written
                    * (title/content) */
  SDB_DATA   = 5,  /* fixed N B raw binary, mutable in place (hashes/keys). The
                    * string API renders it as 2N hex chars and accepts 2N hex on
                    * write; all-zero reads back as "" (the unset sentinel). Unlike
                    * SDB_FIXSTR the full N bytes are payload — no reserved NUL. */
};

/* One field in a record schema. `name` must contain no '.' (the routing layer
 * splits a key tail on '.' into <record>.<field>). */
struct sdb_field {
  std::string name;
  sdb_kind    kind;
  uint16_t    off;    /* SDB_U8/U32/FIXSTR/DATA: byte offset within the fixed header.
                       * SDB_TEXT: the field's order index among text fields. */
  uint16_t    width;  /* SDB_FIXSTR: total slot bytes (incl. the NUL room).
                       * SDB_DATA: the raw byte count N (all payload). */
};

/* Built-in header layout, present in every schema regardless of fields:
 *   [0] u32 rec_len   — total record bytes (header + key + text); lets the
 *                       loader walk records to rebuild the index and skip tombstones
 *   [4] u8  flags     — bit0 = deleted (tombstone; RAM-only, never persisted)
 * User fixed fields are declared at offsets >= SDB_HDR_BUILTIN. */
static constexpr uint16_t SDB_REC_LEN_OFF  = 0;
static constexpr uint16_t SDB_FLAGS_OFF    = 4;
static constexpr uint8_t  SDB_FLAG_DELETED = 0x01;
static constexpr uint16_t SDB_HDR_BUILTIN  = 8;   /* rec_len(4)+flags(1)+pad(3) */

struct sdb_schema {
  uint16_t schema_id  = 0;
  uint16_t schema_ver = 0;
  uint16_t hdr_size   = SDB_HDR_BUILTIN;  /* fixed header total; >= SDB_HDR_BUILTIN */
  std::vector<sdb_field> fields;

  /* Builder helpers — append a field and grow hdr_size for fixed kinds.
   *
   * Adding or removing a field needs NO migration code: the loader's generic
   * auto-migrator (sdbLoad) drops fields gone from the schema, defaults fields
   * new to it, and converts a field whose kind/width changed through the value's
   * string form. A RENAME reads as delete+add and silently loses the field's
   * data — do renames as an explicit bespoke pass BEFORE the store registers, or
   * don't rename. */
  sdb_schema& u8(const char* name);
  sdb_schema& u32(const char* name);
  sdb_schema& fixstr(const char* name, uint16_t width);
  sdb_schema& data(const char* name, uint16_t nbytes);
  sdb_schema& text(const char* name);

  const sdb_field* find(const char* name) const;
  uint16_t textCount() const;
};

/* ---- Store instance ---- */

struct sdb_store {
  const sdb_schema* schema = nullptr;
  std::string path;              /* on-disk path (.db.gz; sdbPlainPath for the plain form);
                                  * empty => RAM-only (ephemeral) */
  uint32_t    cap_records = 0;   /* 0 = unbounded; else DROP oldest past this (ephemeral cap) */

  uint8_t* block = nullptr;      /* gp_alloc arena: [file hdr][records...] */
  size_t   used  = 0;            /* bytes in use (>= SDB file-header size once inited) */
  size_t   cap   = 0;            /* allocated capacity of `block` */
  bool     loaded = false;       /* file decompressed into RAM (or RAM-only inited) */
  bool     dirty  = false;       /* needs flush */
  bool     grow_failed = false;  /* last arena grow hit OOM; gates one warning per episode */
  size_t   walk_off = 0;         /* sdbWalk cursor (a record offset; 0 = none). Compaction
                                  * re-points it, so it survives between walk steps. */

  std::unordered_map<std::string, uint32_t> index;  /* record key -> byte offset in block */
};

/* ---- Instance lifecycle ---- */

/* Prepare an empty resident block (file header written, no records). Idempotent:
 * a no-op if already loaded. RAM-only stores call this instead of a load. */
void sdbInitEmpty(sdb_store* s);

/* Load `s->path` into RAM (gunzip + validate header + rebuild index). On a
 * missing file, inits empty. On a corrupt/incompatible file, inits empty and
 * returns false. Safe to call repeatedly (no-op if already loaded). */
bool sdbLoad(sdb_store* s);

/* Read a record file's header — schema_id / schema_ver / hdr_size — WITHOUT
 * validating it against any schema (for migration probing: decide which decoder a
 * file needs). Returns false if the file is missing or not a valid SGDB gzip. Any
 * out-pointer may be null. Inflates only the file's leading window, so it is
 * cheap enough to peek every file on a per-boot sweep. */
bool sdbPeekHeader(const char* path, uint16_t* schema_id,
                   uint16_t* schema_ver, uint16_t* hdr_size);

/* Register a retired schema so the auto-migrator can decode format_ver-1 files
 * (which carry no embedded descriptor) written under it. Keyed by (schema_id,
 * hdr_size) — the only layout signal a v1 file exposes. Call before the store
 * whose old files it describes is registered/loaded. Consumer-owned: storage_db
 * keeps only the pointer. Deletable once no v1 files remain in the field. */
void sdbRegisterLegacyLayout(const sdb_schema* schema);

/* If `path` is not already stored in the current on-disk format (format_ver 2
 * with a descriptor byte-identical to `cur`), load it — auto-migrating any older
 * layout — and rewrite it in the current format, then evict. A no-op (returns
 * false) when the file is missing, already current, or an unrecognized layout
 * that sdbLoad refuses (left untouched, never emptied). Returns true when it
 * rewrote the file. The peek is the bounded inflate, so on a steady-state boot
 * this is one cheap descriptor compare per file. */
bool sdbUpgradeFileIfStale(const char* path, const sdb_schema* cur);

/* Free the resident block and index (write-back is the caller's job — check
 * s->dirty and sdbFlush first). After this the store is not loaded. */
void sdbEvict(sdb_store* s);

/* Rewrite the whole gz file from the resident block, dropping tombstoned records
 * (compaction) and rebuilding the index. No-op for RAM-only stores. Clears
 * s->dirty on success. Returns false on I/O failure (stays dirty). */
bool sdbFlush(sdb_store* s);

/* ---- Record access (value as string, to mirror storageSet/GetStr) ---- */

/* True if a live (non-tombstoned) record with this key exists. */
bool sdbHasRecord(const sdb_store* s, const char* key);

/* Read one field of one record into `out`. Returns false if the record or field
 * is absent (out is left untouched). Numeric fields render as decimal. */
bool sdbGetField(sdb_store* s, const char* key, const char* field, std::string& out);

/* Read a raw SDB_DATA field with no hex transcode. `*len` is the caller's buffer
 * capacity on entry, the byte count on return. Returns false (and *len=0) if the
 * record/field is absent, the field isn't SDB_DATA, or the field is unset
 * (all-zero); false with *len set to the needed size if capacity is too small. */
bool sdbGetFieldBin(sdb_store* s, const char* key, const char* field, void* out, size_t* len);

/* Set one field of one record. Creates the record (with defaulted fields) if the
 * key is new. Fixed fields mutate in place; a text field whose value changes
 * length rebuilds the record (rare — text is write-once for messages). Marks the
 * store dirty. Enforces the ephemeral cap (drops oldest) when cap_records > 0. */
void sdbSetField(sdb_store* s, const char* key, const char* field, const char* val);

/* Tombstone a record (RAM-only; dropped at the next flush). Marks dirty. */
void sdbDeleteRecord(sdb_store* s, const char* key);

/* Number of live (non-tombstoned) records. */
size_t sdbRecordCount(const sdb_store* s);

/* Iterate every field of every live record, oldest-first (arena order), calling
 * cb(recordKey, fieldName, valueStr, ctx) for each non-empty field. Mirrors
 * storageForEach over a subtree. */
void sdbForEach(sdb_store* s,
                void (*cb)(const char* key, const char* field, const char* val, void* ctx),
                void* ctx);

/* sdbForEach in steps, resumable across lock releases: sdbWalkStart, then call
 * sdbWalk until it returns true (end reached). A step stops after the record in
 * which cb returned false. Every record live from start to end is visited; one
 * rewritten mid-walk may be visited twice. One walk per store at a time. Caller
 * holds the storage lock for each call. */
void sdbWalkStart(sdb_store* s);
bool sdbWalk(sdb_store* s,
             bool (*cb)(const char* key, const char* field, const char* val, void* ctx),
             void* ctx);

/* Serialize the resident block to a freshly gp_alloc'd gz buffer (the exact
 * bytes of the .db.gz file), for shipping a resident conversation to the
 * browser. Caller frees with free(). NULL on failure. */
uint8_t* sdbSerializeGz(sdb_store* s, size_t* outLen);

/* Compact (drop tombstones) and return a freshly gp_alloc'd copy of the raw
 * uncompressed block. Cheap enough to run under the config lock; the caller then
 * deflates + writes it lock-free (the writeExternalFile discipline — never hold
 * the actor's lock across a deflate/flash write). Caller frees with free(). */
uint8_t* sdbSnapshotRaw(sdb_store* s, size_t* outLen);

/* The binary gz codec, exposed so the flush path can deflate a snapshot taken
 * under lock without re-entering the store. Caller frees with free(). */
uint8_t* sdbGzDeflate(const void* in, size_t inLen, size_t* outLen);

/* A store's file exists in two forms: gzip `<name>.db.gz` and plain `<name>.db`.
 * A store path names either; these give each form of it. A build writes the gzip
 * form under CONFIG_SPANGAP_STORAGE_GZIP and the plain one without, removing
 * the gzip form when it writes plain; reads take the gzip form when both
 * exist. */
std::string sdbGzPath(const std::string& path);
std::string sdbPlainPath(const std::string& path);
