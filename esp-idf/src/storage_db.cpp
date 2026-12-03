/**
 * storage_db — packed fixed-schema record stores. See storage_db.h for the
 * design; this file is the value-agnostic store engine (no routing, no notify,
 * no browser). storage.cpp wires it into the config-key namespace.
 */
#include "storage_db.h"
#include "fs.h"
#include "log.h"
#include "mem.h"

#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <cstdint>
#include <sys/stat.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "miniz.h"        /* ROM tdefl/tinfl — same gz codec as storage.cpp */
#include "esp_rom_crc.h"  /* esp_rom_crc32_le == zlib crc32 for the gzip footer */

/* ---- File header ---- */

static const uint8_t SDB_MAGIC[4] = { 'S', 'G', 'D', 'B' };
static constexpr uint16_t SDB_FORMAT_VER = 2;   /* 2 = embedded field descriptor on disk */
static constexpr size_t   SDB_FILE_HDR   = 16;  /* magic(4)+fmt(2)+id(2)+ver(2)+hdr(2)+count(4) */

/* ---- little-endian scalar access into the block ---- */

static inline uint16_t rdU16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rdU32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline void     wrU16(uint8_t* p, uint16_t v) { memcpy(p, &v, 2); }
static inline void     wrU32(uint8_t* p, uint32_t v) { memcpy(p, &v, 4); }

/* ---- binary gzip (own copies: storage.cpp's are text/NUL-oriented; these
 *      carry explicit lengths so a record block with embedded NULs round-trips) */

#define SDB_GZ_HDR   10
#define SDB_GZ_FOOT  8
#define SDB_GZ_FLAGS (32 | TDEFL_GREEDY_PARSING_FLAG)

static uint8_t* gzDeflateBin(const void* in, size_t inLen, size_t* outLen) {
  size_t cap = SDB_GZ_HDR + SDB_GZ_FOOT + inLen + inLen / 8 + 192;
  uint8_t* out = (uint8_t*)gp_alloc(cap);
  if (!out) return nullptr;
  tdefl_compressor* comp = (tdefl_compressor*)gp_alloc(sizeof(tdefl_compressor));
  if (!comp) { free(out); return nullptr; }
  static const uint8_t hdr[SDB_GZ_HDR] = { 0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 0xff };
  memcpy(out, hdr, SDB_GZ_HDR);
  size_t inSz = inLen, outSz = cap - SDB_GZ_HDR - SDB_GZ_FOOT;
  tdefl_init(comp, nullptr, nullptr, SDB_GZ_FLAGS);
  tdefl_status st = tdefl_compress(comp, in, &inSz, out + SDB_GZ_HDR, &outSz, TDEFL_FINISH);
  free(comp);
  if (st != TDEFL_STATUS_DONE || inSz != inLen) { free(out); return nullptr; }
  uint32_t crc = esp_rom_crc32_le(0, (const uint8_t*)in, inLen);
  uint32_t isz = (uint32_t)inLen;
  memcpy(out + SDB_GZ_HDR + outSz,     &crc, 4);
  memcpy(out + SDB_GZ_HDR + outSz + 4, &isz, 4);
  *outLen = SDB_GZ_HDR + outSz + SDB_GZ_FOOT;
  return out;
}

static uint8_t* gzInflateBin(const uint8_t* gz, size_t n, size_t* outLen) {
  if (n < SDB_GZ_HDR + SDB_GZ_FOOT || gz[0] != 0x1f || gz[1] != 0x8b || gz[2] != 8)
    return nullptr;
  uint8_t flg = gz[3];
  size_t off = SDB_GZ_HDR;
  if (flg & 0x04) { if (off + 2 > n) return nullptr; off += 2 + rdU16(gz + off); }
  if (flg & 0x08) { while (off < n && gz[off]) off++; off++; }
  if (flg & 0x10) { while (off < n && gz[off]) off++; off++; }
  if (flg & 0x02) off += 2;
  if (off + SDB_GZ_FOOT > n) return nullptr;
  uint32_t crc = rdU32(gz + n - 8), isz = rdU32(gz + n - 4);
  if (isz > 8 * 1024 * 1024) return nullptr;
  uint8_t* out = (uint8_t*)gp_alloc(isz ? isz : 1);
  if (!out) return nullptr;
  tinfl_decompressor* inf = (tinfl_decompressor*)gp_alloc(sizeof(tinfl_decompressor));
  if (!inf) { free(out); return nullptr; }
  size_t inSz = n - off - SDB_GZ_FOOT, outSz = isz;
  tinfl_init(inf);
  tinfl_status st = tinfl_decompress(inf, gz + off, &inSz, out, out, &outSz,
                                     TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  free(inf);
  if (st != TINFL_STATUS_DONE || outSz != isz ||
      esp_rom_crc32_le(0, out, outSz) != crc) { free(out); return nullptr; }
  *outLen = isz;
  return out;
}

/* Inflate only the leading `maxOut` bytes of a gzip stream into `out`. Enough to
 * read the file header + descriptor without paying to inflate a whole (possibly
 * large) conversation just to peek. Uses a non-wrapping output buffer sized to
 * the prefix: back-references within the first maxOut bytes stay in range, and a
 * stream that would produce more simply stops (HAS_MORE_OUTPUT is success here).
 * No CRC check — a partial inflate can't verify it; the real load does. Returns
 * bytes produced, or 0 on a malformed stream. */
static size_t gzInflatePrefix(const uint8_t* gz, size_t n, uint8_t* out, size_t maxOut) {
  if (n < SDB_GZ_HDR + SDB_GZ_FOOT || gz[0] != 0x1f || gz[1] != 0x8b || gz[2] != 8) return 0;
  uint8_t flg = gz[3];
  size_t off = SDB_GZ_HDR;
  if (flg & 0x04) { if (off + 2 > n) return 0; off += 2 + rdU16(gz + off); }
  if (flg & 0x08) { while (off < n && gz[off]) off++; off++; }
  if (flg & 0x10) { while (off < n && gz[off]) off++; off++; }
  if (flg & 0x02) off += 2;
  if (off + SDB_GZ_FOOT > n) return 0;
  tinfl_decompressor* inf = (tinfl_decompressor*)gp_alloc(sizeof(tinfl_decompressor));
  if (!inf) return 0;
  size_t inSz = n - off - SDB_GZ_FOOT, outSz = maxOut;
  tinfl_init(inf);
  tinfl_status st = tinfl_decompress(inf, gz + off, &inSz, out, out, &outSz,
                                     TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  free(inf);
  if (st != TINFL_STATUS_DONE && st != TINFL_STATUS_HAS_MORE_OUTPUT) return 0;
  return outSz;
}

/* ---- hex transcode (SDB_DATA renders/accepts its raw bytes as hex, so the
 *      string-oriented routing layer and browser mirror carry it losslessly) ---- */

static inline int hexNib(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
static void hexEncodeBytes(const uint8_t* p, size_t n, std::string& out) {
  static const char* H = "0123456789abcdef";
  out.clear(); out.reserve(n * 2);
  for (size_t i = 0; i < n; i++) { out.push_back(H[p[i] >> 4]); out.push_back(H[p[i] & 0xf]); }
}
/* Decode up to maxOut bytes from a hex string into out; returns bytes written.
 * Stops at a non-hex char or an odd trailing nibble. */
static size_t hexDecodeInto(const char* s, uint8_t* out, size_t maxOut) {
  size_t n = 0;
  while (s[0] && s[1] && n < maxOut) {
    int hi = hexNib(s[0]), lo = hexNib(s[1]);
    if (hi < 0 || lo < 0) break;
    out[n++] = (uint8_t)((hi << 4) | lo);
    s += 2;
  }
  return n;
}
static bool isAllZero(const uint8_t* p, size_t n) {
  for (size_t i = 0; i < n; i++) if (p[i]) return false;
  return true;
}

/* ---- schema builders ---- */

sdb_schema& sdb_schema::u8(const char* name) {
  fields.push_back({ name, SDB_U8, hdr_size, 0 }); hdr_size += 1; return *this;
}
sdb_schema& sdb_schema::u32(const char* name) {
  /* keep u32 4-byte aligned within the header */
  if (hdr_size & 3) hdr_size = (hdr_size + 3) & ~3u;
  fields.push_back({ name, SDB_U32, hdr_size, 0 }); hdr_size += 4; return *this;
}
sdb_schema& sdb_schema::fixstr(const char* name, uint16_t width) {
  fields.push_back({ name, SDB_FIXSTR, hdr_size, width }); hdr_size += width; return *this;
}
sdb_schema& sdb_schema::data(const char* name, uint16_t nbytes) {
  fields.push_back({ name, SDB_DATA, hdr_size, nbytes }); hdr_size += nbytes; return *this;
}
sdb_schema& sdb_schema::text(const char* name) {
  fields.push_back({ name, SDB_TEXT, textCount(), 0 }); return *this;
}
const sdb_field* sdb_schema::find(const char* name) const {
  for (auto& f : fields) if (f.name == name) return &f;
  return nullptr;
}
uint16_t sdb_schema::textCount() const {
  uint16_t n = 0;
  for (auto& f : fields) if (f.kind == SDB_TEXT) n++;
  return n;
}

/* ---- schema descriptor (the self-describing layout embedded on disk) ---- */

/* Serialize a schema's field table: u16 field_count, then per field
 * u8 kind, u16 off, u16 width, u8 name_len, name bytes. The 16-byte file header
 * already carries schema_id/ver/hdr_size, so those are not repeated here. */
static void serializeDescriptor(const sdb_schema& sc, std::string& out) {
  out.clear();
  uint8_t lb[2];
  wrU16(lb, (uint16_t)sc.fields.size()); out.append((const char*)lb, 2);
  for (auto& f : sc.fields) {
    out.push_back((char)f.kind);
    wrU16(lb, f.off);   out.append((const char*)lb, 2);
    wrU16(lb, f.width); out.append((const char*)lb, 2);
    uint8_t nl = (uint8_t)(f.name.size() > 255 ? 255 : f.name.size());
    out.push_back((char)nl);
    out.append(f.name.data(), nl);
  }
}

/* Rebuild an sdb_schema from a serialized descriptor + the file header's
 * id/ver/hdr. Preserves stored off/width verbatim (does NOT recompute via the
 * builder helpers) so it decodes records exactly as they were written. Returns
 * false on a truncated/garbled descriptor. */
static bool parseDescriptor(const uint8_t* p, size_t n, uint16_t id, uint16_t ver,
                            uint16_t hdr, sdb_schema& out) {
  out = sdb_schema{};
  out.schema_id = id; out.schema_ver = ver; out.hdr_size = hdr;
  if (n < 2) return false;
  uint16_t nf = rdU16(p); size_t o = 2;
  for (uint16_t i = 0; i < nf; i++) {
    if (o + 6 > n) return false;
    sdb_field f;
    f.kind  = (sdb_kind)p[o];         o += 1;
    f.off   = rdU16(p + o);           o += 2;
    f.width = rdU16(p + o);           o += 2;
    uint8_t nl = p[o];                o += 1;
    if (o + nl > n) return false;
    f.name.assign((const char*)p + o, nl); o += nl;
    out.fields.push_back(std::move(f));
  }
  return true;
}

/* Two schemas decode records identically iff their field tables and hdr_size
 * match field-for-field (name, kind, off, width). schema_ver is provenance only
 * and deliberately excluded — a field add/delete needs no version bump. */
static bool schemaLayoutEqual(const sdb_schema& a, const sdb_schema& b) {
  if (a.hdr_size != b.hdr_size) return false;
  if (a.fields.size() != b.fields.size()) return false;
  for (size_t i = 0; i < a.fields.size(); i++) {
    const sdb_field& x = a.fields[i];
    const sdb_field& y = b.fields[i];
    if (x.kind != y.kind || x.off != y.off || x.width != y.width || x.name != y.name)
      return false;
  }
  return true;
}

/* ---- legacy (format_ver 1) layout hint table ---- */

struct sdb_legacy { uint16_t id; uint16_t hdr; const sdb_schema* schema; };
static std::vector<sdb_legacy> g_legacyLayouts;

void sdbRegisterLegacyLayout(const sdb_schema* schema) {
  if (!schema) return;
  for (auto& l : g_legacyLayouts)
    if (l.id == schema->schema_id && l.hdr == schema->hdr_size) { l.schema = schema; return; }
  g_legacyLayouts.push_back({ schema->schema_id, schema->hdr_size, schema });
}
static const sdb_schema* sdbFindLegacy(uint16_t id, uint16_t hdr) {
  for (auto& l : g_legacyLayouts) if (l.id == id && l.hdr == hdr) return l.schema;
  return nullptr;
}

/* ---- block / record helpers ---- */

static void writeFileHeader(sdb_store* s, uint32_t recCount) {
  uint8_t* b = s->block;
  memcpy(b, SDB_MAGIC, 4);
  wrU16(b + 4,  SDB_FORMAT_VER);
  wrU16(b + 6,  s->schema->schema_id);
  wrU16(b + 8,  s->schema->schema_ver);
  wrU16(b + 10, s->schema->hdr_size);
  wrU32(b + 12, recCount);
}

/* Build the uncompressed on-disk image from the resident block: the 16-byte
 * header (rewritten current), then the embedded field descriptor, then the
 * records verbatim. The descriptor is always serialized from the LIVE schema, so
 * every write self-describes as the current layout and old formats age out.
 * gp_alloc'd; caller frees. Returns nullptr on OOM. */
static uint8_t* buildDiskImage(sdb_store* s, size_t* outLen) {
  std::string desc;
  serializeDescriptor(*s->schema, desc);
  size_t recBytes = s->used - SDB_FILE_HDR;
  size_t total = SDB_FILE_HDR + 2 + desc.size() + recBytes;
  uint8_t* img = (uint8_t*)gp_alloc(total);
  if (!img) return nullptr;
  memcpy(img, s->block, SDB_FILE_HDR);            /* header (already current) */
  wrU16(img + 4, SDB_FORMAT_VER);                 /* force fmt=2 even for adopted v1 blocks */
  wrU16(img + SDB_FILE_HDR, (uint16_t)desc.size());
  memcpy(img + SDB_FILE_HDR + 2, desc.data(), desc.size());
  memcpy(img + SDB_FILE_HDR + 2 + desc.size(), s->block + SDB_FILE_HDR, recBytes);
  *outLen = total;
  return img;
}

static bool ensureCap(sdb_store* s, size_t need) {
  if (need <= s->cap) { s->grow_failed = false; return true; }
  size_t ncap = s->cap ? s->cap : 256;
  while (ncap < need) ncap *= 2;
  uint8_t* nb = (uint8_t*)gp_realloc(s->block, ncap);
  if (!nb) {
    /* Doubling asks for a large contiguous run a fragmented heap may lack even
     * with ample total free; retry at just what's needed (page-rounded) before
     * declaring failure. Sacrifices amortized-O(1) growth only under pressure. */
    ncap = (need + 4095) & ~size_t(4095);
    nb = (uint8_t*)gp_realloc(s->block, ncap);
  }
  if (!nb) {
    if (!s->grow_failed) {   /* one warning per failed episode, with the fragmentation signal */
      s->grow_failed = true;
      warn("storage_db[%s]: grow %u->%u B failed (heap free %u, largest block %u)\n",
           s->path.empty() ? "(ram)" : s->path.c_str(),
           (unsigned)s->cap, (unsigned)need,
           (unsigned)heap_caps_get_free_size(MALLOC_CAP_DEFAULT),
           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_DEFAULT));
    }
    return false;
  }
  s->block = nb;
  s->cap = ncap;
  s->grow_failed = false;
  return true;
}

/* Walk the resident block and (re)build the key->offset index over live records.
 * Returns false on a structurally corrupt record (caller resets to empty). */
static bool rebuildIndex(sdb_store* s) {
  s->index.clear();
  uint16_t hs = s->schema->hdr_size;
  size_t off = SDB_FILE_HDR;
  while (off < s->used) {
    if (off + hs > s->used) return false;
    uint32_t rlen = rdU32(s->block + off + SDB_REC_LEN_OFF);
    if (rlen < hs || off + rlen > s->used) return false;
    uint8_t flags = s->block[off + SDB_FLAGS_OFF];
    if (!(flags & SDB_FLAG_DELETED)) {
      const uint8_t* tp = s->block + off + hs;
      uint16_t klen = rdU16(tp);
      if (hs + 2u + klen > rlen) return false;
      s->index[std::string((const char*)tp + 2, klen)] = (uint32_t)off;
    }
    off += rlen;
  }
  return true;
}

/* Locate a live record's byte offset; returns SIZE_MAX if absent. */
static size_t findRec(const sdb_store* s, const char* key) {
  auto it = s->index.find(key);
  return it == s->index.end() ? SIZE_MAX : it->second;
}

/* Read the key and every text field of the record at `off` into out params.
 * `texts` is sized to the schema's text-field count. */
static void readRecordText(const sdb_store* s, size_t off,
                           std::string& key, std::vector<std::string>& texts) {
  uint16_t hs = s->schema->hdr_size;
  const uint8_t* p = s->block + off + hs;
  uint16_t klen = rdU16(p); p += 2;
  key.assign((const char*)p, klen); p += klen;
  uint16_t nt = s->schema->textCount();
  texts.assign(nt, std::string());
  for (uint16_t i = 0; i < nt; i++) {
    uint16_t l = rdU16(p); p += 2;
    texts[i].assign((const char*)p, l); p += l;
  }
}

/* Build a record image: [fixed hdr copy][key][text fields], rec_len fixed up. */
static std::string buildRecord(const sdb_store* s, const uint8_t* hdrCopy,
                               const std::string& key,
                               const std::vector<std::string>& texts) {
  uint16_t hs = s->schema->hdr_size;
  std::string r;
  r.append((const char*)hdrCopy, hs);
  uint8_t lb[2];
  wrU16(lb, (uint16_t)key.size()); r.append((const char*)lb, 2); r.append(key);
  for (auto& t : texts) { wrU16(lb, (uint16_t)t.size()); r.append((const char*)lb, 2); r.append(t); }
  wrU32((uint8_t*)&r[0] + SDB_REC_LEN_OFF, (uint32_t)r.size());
  r[SDB_FLAGS_OFF] = (char)(hdrCopy[SDB_FLAGS_OFF]);
  return r;
}

/* Scratch buffer for in-place compaction — batches live records so we flush a
 * few large copies instead of thousands of per-record moves. Static (store
 * mutations are serialized under the storage lock, single-threaded), so the OOM
 * reclaim path needs no heap; PSRAM-resident where there is PSRAM, and small
 * where there is not. */
static constexpr size_t SDB_COMPACT_SCRATCH = CONFIG_SPANGAP_SDB_COMPACT_SCRATCH;
static uint8_t PSRAM_BSS sdbScratch[SDB_COMPACT_SCRATCH];

/* Repoint the live index entry for the record whose image starts at `recPtr` to
 * `newOff`. Every live key already owns a map node (tombstoned keys are erased at
 * tombstone time), so this only overwrites an offset — no node allocation. */
static inline void sdbReindexRec(sdb_store* s, const uint8_t* recPtr, size_t newOff) {
  const uint8_t* tp = recPtr + s->schema->hdr_size;
  uint16_t klen = rdU16(tp);
  s->index[std::string((const char*)tp + 2, klen)] = (uint32_t)newOff;
}

/* Compact the resident block in place, dropping tombstones. Live records stream
 * through sdbScratch and flush back to the arena write cursor in big batches; the
 * write cursor always trails the read cursor (we only remove bytes) so a flush
 * never clobbers unread records. Allocates nothing large. Rebuilds no index —
 * offsets are patched as records move. */
static void sdbCompactInPlace(sdb_store* s) {
  uint16_t hs = s->schema->hdr_size;
  size_t w = SDB_FILE_HDR;    /* destination (write) cursor */
  size_t off = SDB_FILE_HDR;  /* source (read) cursor */
  size_t sc = 0;              /* live bytes currently buffered in sdbScratch */
  uint32_t kept = 0;
  size_t walk = s->walk_off;  /* re-pointed at the first live record at/after it */
  while (off < s->used) {
    if (off == s->walk_off) walk = w + sc;
    uint32_t rlen = rdU32(s->block + off + SDB_REC_LEN_OFF);
    if (rlen < hs || off + rlen > s->used) break;
    if (!(s->block[off + SDB_FLAGS_OFF] & SDB_FLAG_DELETED)) {
      if (rlen > SDB_COMPACT_SCRATCH) {                 /* too big to batch: move direct */
        if (sc) { memcpy(s->block + w, sdbScratch, sc); w += sc; sc = 0; }
        sdbReindexRec(s, s->block + off, w);
        memmove(s->block + w, s->block + off, rlen);
        w += rlen; kept++;
      } else {
        if (sc + rlen > SDB_COMPACT_SCRATCH) { memcpy(s->block + w, sdbScratch, sc); w += sc; sc = 0; }
        sdbReindexRec(s, s->block + off, w + sc);       /* final resting offset once flushed */
        memcpy(sdbScratch + sc, s->block + off, rlen);
        sc += rlen; kept++;
      }
    }
    off += rlen;
  }
  if (sc) { memcpy(s->block + w, sdbScratch, sc); w += sc; }
  if (s->walk_off && (s->walk_off >= s->used || walk > w)) walk = w;
  s->walk_off = walk;
  s->used = w;
  writeFileHeader(s, kept);
}

/* OOM reclaim for an append that neither fit nor could grow the arena. One scan
 * sizes the live set, then: if tombstones are scarce (live still ~fills the
 * block) relocate the live records into a fresh, 20%-larger contiguous block — a
 * new allocation can land where an in-place grow could not; otherwise compact in
 * place (cheap, no large allocation). Returns true if `recSize` more bytes now
 * fit within s->cap. */
static bool reclaimForAppend(sdb_store* s, size_t recSize) {
  uint16_t hs = s->schema->hdr_size;
  const char* label = s->path.empty() ? "(ram)" : s->path.c_str();
  size_t oldUsed = s->used;
  size_t liveBytes = SDB_FILE_HDR;
  size_t off = SDB_FILE_HDR;
  while (off < s->used) {
    uint32_t rlen = rdU32(s->block + off + SDB_REC_LEN_OFF);
    if (rlen < hs || off + rlen > s->used) break;
    if (!(s->block[off + SDB_FLAGS_OFF] & SDB_FLAG_DELETED)) liveBytes += rlen;
    off += rlen;
  }
  size_t target = liveBytes + recSize;

  if (liveBytes * 10 >= s->cap * 9) {   /* < ~10% reclaimable: relocate rather than shuffle */
    size_t newcap = liveBytes + liveBytes / 5;      /* +20% headroom */
    if (newcap < target) newcap = target;
    newcap = (newcap + 4095) & ~size_t(4095);
    uint8_t* nb = (uint8_t*)gp_alloc(newcap);
    if (nb) {
      memcpy(nb, s->block, SDB_FILE_HDR);
      size_t w = SDB_FILE_HDR, o = SDB_FILE_HDR;
      uint32_t kept = 0;
      size_t walk = s->walk_off;
      while (o < s->used) {
        if (o == s->walk_off) walk = w;
        uint32_t rlen = rdU32(s->block + o + SDB_REC_LEN_OFF);
        if (rlen < hs || o + rlen > s->used) break;
        if (!(s->block[o + SDB_FLAGS_OFF] & SDB_FLAG_DELETED)) {
          memcpy(nb + w, s->block + o, rlen);
          sdbReindexRec(s, nb + w, w);
          w += rlen; kept++;
        }
        o += rlen;
      }
      if (s->walk_off && (s->walk_off >= s->used || walk > w)) walk = w;
      s->walk_off = walk;
      gp_free(s->block);
      s->block = nb; s->cap = newcap; s->used = w;
      writeFileHeader(s, kept);
      s->grow_failed = false;
      dbg("storage_db[%s]: relocate compact %u->%u B, cap ->%u\n",
          label, (unsigned)oldUsed, (unsigned)s->used, (unsigned)s->cap);
      return s->used + recSize <= s->cap;
    }
    /* the larger block didn't fit either — reclaim what we can in place */
  }

  sdbCompactInPlace(s);
  dbg("storage_db[%s]: inplace compact %u->%u B, cap %u\n",
      label, (unsigned)oldUsed, (unsigned)s->used, (unsigned)s->cap);
  if (s->used + recSize <= s->cap) { s->grow_failed = false; return true; }
  return false;
}

/* Append a fully-built record image, indexing it by `key`. */
static bool appendRecord(sdb_store* s, const std::string& key, const std::string& rec) {
  if (!ensureCap(s, s->used + rec.size())) {
    /* Grow failed on a fragmented heap: reclaim (drop tombstones, or relocate the
     * live set into a fresh block) and retry without a big in-place grow. */
    if (!reclaimForAppend(s, rec.size())) return false;
  }
  memcpy(s->block + s->used, rec.data(), rec.size());
  s->index[key] = (uint32_t)s->used;
  s->used += rec.size();
  return true;
}

/* Drop the oldest `dropOldest` live records (arena order) and reclaim every
 * tombstone.
 *
 * Tombstoning the victims first and then streaming the survivors through
 * sdbCompactInPlace patches each moved record's index entry as it goes, so
 * nothing rebuilds the key index. That rebuild was the expensive half on a store
 * with thousands of records — a full teardown and repopulate of the map, two
 * heap ops per key for the node and its (non-SSO) key string — and it sat on top
 * of a whole second copy of the arena in a temp buffer. Neither is needed to
 * remove bytes from the front of an arena. */
static void compact(sdb_store* s, size_t dropOldest) {
  uint16_t hs = s->schema->hdr_size;
  size_t oldUsed = s->used;
  size_t dropped = 0;
  size_t off = SDB_FILE_HDR;
  while (dropped < dropOldest && off < s->used) {
    uint32_t rlen = rdU32(s->block + off + SDB_REC_LEN_OFF);
    if (rlen < hs || off + rlen > s->used) break;
    if (!(s->block[off + SDB_FLAGS_OFF] & SDB_FLAG_DELETED)) {
      /* Erase at tombstone time — sdbCompactInPlace only repoints live keys. */
      const uint8_t* tp = s->block + off + hs;
      uint16_t klen = rdU16(tp);
      s->index.erase(std::string((const char*)tp + 2, klen));
      s->block[off + SDB_FLAGS_OFF] |= SDB_FLAG_DELETED;
      dropped++;
    }
    off += rlen;
  }
  sdbCompactInPlace(s);
  /* drop-oldest fires when an ephemeral cap overflows — verbose; the
   * flush/serialize compaction (dropOldest==0) is occasional — debug. */
  const char* label = s->path.empty() ? "(ram)" : s->path.c_str();
  if (dropOldest)
    verb("storage_db[%s]: cap compact %u->%u B, dropped %u, kept %u\n",
         label, (unsigned)oldUsed, (unsigned)s->used, (unsigned)dropped,
         (unsigned)s->index.size());
  else
    dbg("storage_db[%s]: flush compact %u->%u B, kept %u\n",
        label, (unsigned)oldUsed, (unsigned)s->used, (unsigned)s->index.size());
}

/* ---- lifecycle ---- */

void sdbInitEmpty(sdb_store* s) {
  if (s->loaded) return;
  s->index.clear();
  if (!ensureCap(s, SDB_FILE_HDR)) return;
  s->used = SDB_FILE_HDR;
  writeFileHeader(s, 0);
  s->loaded = true;
  s->dirty = false;
}

/* ---- the two on-disk forms (storage_db.h) ---- */

static bool endsWithGz(const std::string& p) {
  return p.size() >= 3 && p.compare(p.size() - 3, 3, ".gz") == 0;
}
std::string sdbGzPath(const std::string& p)    { return endsWithGz(p) ? p : p + ".gz"; }
std::string sdbPlainPath(const std::string& p) { return endsWithGz(p) ? p.substr(0, p.size() - 3) : p; }

static inline bool isGzip(const uint8_t* p, size_t n) {
  return n >= 2 && p[0] == 0x1f && p[1] == 0x8b;
}

/* The form of a store's file that is on disk — gzip first, as a write in the
 * plain form removes it — with its size; empty when neither is. */
static std::string sdbExistingPath(const std::string& p, off_t* size) {
  struct stat st;
  std::string gz = sdbGzPath(p);
  if (fs_stat(gz.c_str(), &st) == 0 && st.st_size > 0) { *size = st.st_size; return gz; }
  std::string plain = sdbPlainPath(p);
  if (fs_stat(plain.c_str(), &st) == 0 && st.st_size > 0) { *size = st.st_size; return plain; }
  return std::string();
}

/* Read up to `cap` bytes of a store file's decoded prefix into `out`. Returns
 * the byte count (0 on missing/unreadable/corrupt). The bounded inflate keeps a
 * per-boot sweep cheap — no whole-file decompress just to read a header. */
static size_t peekPrefix(const char* path, uint8_t* out, size_t cap) {
  off_t size = 0;
  std::string file = sdbExistingPath(path, &size);
  if (file.empty()) return 0;
  int f = fs_open(file.c_str(), "rb");
  if (f < 0) return 0;
  uint8_t* raw = (uint8_t*)gp_alloc(size);
  if (!raw) { fs_close(f); return 0; }
  size_t got = fs_read(raw, 1, size, f);
  fs_close(f);
  size_t n;
  if (isGzip(raw, got)) {
    n = gzInflatePrefix(raw, got, out, cap);
  } else {
    n = got < cap ? got : cap;
    memcpy(out, raw, n);
  }
  free(raw);
  return n;
}

bool sdbPeekHeader(const char* path, uint16_t* schema_id,
                   uint16_t* schema_ver, uint16_t* hdr_size) {
  if (!path) return false;
  uint8_t pre[SDB_FILE_HDR];
  size_t n = peekPrefix(path, pre, sizeof(pre));
  if (n < SDB_FILE_HDR || memcmp(pre, SDB_MAGIC, 4) != 0) return false;
  if (schema_id)  *schema_id  = rdU16(pre + 6);
  if (schema_ver) *schema_ver = rdU16(pre + 8);
  if (hdr_size)   *hdr_size   = rdU16(pre + 10);
  return true;
}

/* True iff `path` is a format_ver>=2 file whose embedded descriptor is
 * byte-identical to `cur`'s — i.e. already stored in the current layout, so a
 * sweep can skip it. Bounded inflate; false on missing / v1 / any mismatch. */
static bool sdbFileMatchesSchema(const char* path, const sdb_schema* cur) {
  uint8_t pre[512];
  size_t n = peekPrefix(path, pre, sizeof(pre));
  if (n < SDB_FILE_HDR + 2 || memcmp(pre, SDB_MAGIC, 4) != 0) return false;
  if (rdU16(pre + 4) < 2) return false;                 /* v1: no descriptor */
  uint16_t descLen = rdU16(pre + SDB_FILE_HDR);
  if ((size_t)SDB_FILE_HDR + 2 + descLen > n) return false;   /* didn't fit the window */
  std::string want; serializeDescriptor(*cur, want);
  return want.size() == descLen &&
         memcmp(pre + SDB_FILE_HDR + 2, want.data(), descLen) == 0;
}

/* Re-pack every live record of `src` (decoded with its own, older schema) into
 * `dst` (the current schema) via the field API's string round-trip. Fields gone
 * from the current schema are dropped; fields new to it stay defaulted; a field
 * present in both is converted through its string form (u8<->u32, fixstr<->text,
 * DATA<->hex, ...); a value the target parser can't represent lands on the
 * default. Arena (arrival) order is preserved. Yields periodically: a store with
 * many records (a full contact directory, a long conversation) is one file, so
 * without this the whole re-pack runs in a single uninterrupted pass and trips
 * the task WDT. */
static void sdbMigrateRecords(sdb_store* dst, sdb_store* src) {
  uint16_t hs = src->schema->hdr_size;
  size_t off = SDB_FILE_HDR;
  int dropped = 0;
  uint32_t seen = 0;
  while (off < src->used) {
    uint32_t rlen = rdU32(src->block + off + SDB_REC_LEN_OFF);
    if (rlen < hs || off + rlen > src->used) break;
    if ((++seen & 0x3f) == 0) vTaskDelay(1);   /* feed the WDT every 64 records */
    if (!(src->block[off + SDB_FLAGS_OFF] & SDB_FLAG_DELETED)) {
      std::string key; std::vector<std::string> texts;
      readRecordText(src, off, key, texts);
      bool materialized = false;
      for (auto& fd : src->schema->fields) {
        if (!dst->schema->find(fd.name.c_str())) { dropped++; continue; }  /* field removed */
        std::string val;
        if (sdbGetField(src, key.c_str(), fd.name.c_str(), val)) {
          sdbSetField(dst, key.c_str(), fd.name.c_str(), val.c_str());
          materialized = true;
        }
      }
      /* No field survived (schemas share nothing but the key) — still create the
       * record so it isn't silently lost; the first current field defaults. */
      if (!materialized && !dst->schema->fields.empty())
        sdbSetField(dst, key.c_str(), dst->schema->fields[0].name.c_str(), "");
    }
    off += rlen;
  }
  if (dropped)
    dbg("storage_db: migrate dropped %d field value(s) absent from the current schema\n", dropped);
}

/* Reset a store to loaded-empty after a failed load (block already freed). */
static bool sdbLoadFailEmpty(sdb_store* s, const char* why, const char* path) {
  warn("storage_db: %s %s, starting empty\n", why, path);
  s->block = nullptr; s->cap = 0; s->used = 0; s->loaded = false;
  sdbInitEmpty(s);
  return false;
}

bool sdbLoad(sdb_store* s) {
  if (s->loaded) return true;
  if (s->path.empty()) { sdbInitEmpty(s); return true; }

  off_t size = 0;
  std::string gzPath = sdbExistingPath(s->path, &size);   /* whichever form is on disk */
  if (gzPath.empty()) { sdbInitEmpty(s); return true; }
  int f = fs_open(gzPath.c_str(), "rb");
  if (f < 0) { sdbInitEmpty(s); return true; }
  uint8_t* raw = (uint8_t*)gp_alloc(size);
  if (!raw) { fs_close(f); sdbInitEmpty(s); return false; }
  size_t got = fs_read(raw, 1, size, f);
  fs_close(f);

  size_t inflated = 0;
  uint8_t* blk;
  if (isGzip(raw, got)) {
    blk = gzInflateBin(raw, got, &inflated);
    free(raw);
  } else {                     /* the plain form: the file is the block */
    blk = raw;
    inflated = got;
  }
  if (!blk) { warn("storage_db: corrupt %s, starting empty\n", gzPath.c_str()); sdbInitEmpty(s); return false; }

  if (inflated < SDB_FILE_HDR || memcmp(blk, SDB_MAGIC, 4) != 0) {
    free(blk); return sdbLoadFailEmpty(s, "header mismatch", gzPath.c_str());
  }
  uint16_t fmt  = rdU16(blk + 4);
  uint16_t fid  = rdU16(blk + 6);
  uint16_t fver = rdU16(blk + 8);
  uint16_t fhdr = rdU16(blk + 10);
  if (fid != s->schema->schema_id) {   /* different store entirely — never auto-convert */
    free(blk); return sdbLoadFailEmpty(s, "schema_id mismatch", gzPath.c_str());
  }

  /* Resolve the schema the file's records were written with, and where records
   * begin. format_ver>=2 carries its own descriptor; v1 has none, so match the
   * current layout by (ver,hdr) or fall back to the legacy hint table. */
  sdb_schema parsed;
  const sdb_schema* reader = nullptr;
  size_t recStart = SDB_FILE_HDR;
  if (fmt >= 2) {
    if (inflated < SDB_FILE_HDR + 2) { free(blk); return sdbLoadFailEmpty(s, "truncated descriptor", gzPath.c_str()); }
    uint16_t descLen = rdU16(blk + SDB_FILE_HDR);
    recStart = SDB_FILE_HDR + 2 + descLen;
    if (recStart > inflated ||
        !parseDescriptor(blk + SDB_FILE_HDR + 2, descLen, fid, fver, fhdr, parsed)) {
      free(blk); return sdbLoadFailEmpty(s, "bad descriptor", gzPath.c_str());
    }
    reader = &parsed;
  } else {
    /* v1 exposes only (id, hdr) as a layout signal; hdr match ⇒ current layout
     * (ver is provenance, never gates). Otherwise consult the legacy hint table. */
    if (fhdr == s->schema->hdr_size) reader = s->schema;
    else reader = sdbFindLegacy(fid, fhdr);
    if (!reader) {
      free(blk);
      warn("storage_db: unknown v1 layout id=%u ver=%u hdr=%u in %s, starting empty\n",
           fid, fver, fhdr, gzPath.c_str());
      s->block = nullptr; s->cap = 0; s->used = 0; s->loaded = false;
      sdbInitEmpty(s);
      return false;
    }
  }

  /* Rebuild a resident [16-byte header][records] block for the reader schema
   * (strip the on-disk descriptor). */
  size_t recBytes = inflated - recStart;
  uint8_t* rb = (uint8_t*)gp_alloc(SDB_FILE_HDR + recBytes);
  if (!rb) { free(blk); sdbInitEmpty(s); return false; }
  memcpy(rb, blk, SDB_FILE_HDR);
  memcpy(rb + SDB_FILE_HDR, blk + recStart, recBytes);
  free(blk);

  if (schemaLayoutEqual(*reader, *s->schema)) {
    /* Current layout — adopt as-is (v1 files upgrade to v2 framing on next flush). */
    free(s->block);
    s->block = rb;
    s->cap = SDB_FILE_HDR + recBytes;
    s->used = SDB_FILE_HDR + recBytes;
    s->loaded = true;
    s->dirty = false;
    if (!rebuildIndex(s)) { free(rb); return sdbLoadFailEmpty(s, "bad records in", gzPath.c_str()); }
    writeFileHeader(s, (uint32_t)s->index.size());   /* normalize header to fmt=2 in RAM */
    return true;
  }

  /* Layout differs — auto-migrate: decode with the reader schema, re-pack under
   * the current one. */
  sdb_store rs{};
  rs.schema = reader; rs.block = rb;
  rs.cap = SDB_FILE_HDR + recBytes; rs.used = SDB_FILE_HDR + recBytes; rs.loaded = true;
  if (!rebuildIndex(&rs)) { free(rb); return sdbLoadFailEmpty(s, "bad records in", gzPath.c_str()); }

  sdb_store ds{};
  ds.schema = s->schema; ds.path = s->path;
  sdbInitEmpty(&ds);
  if (!ds.loaded) { free(rb); sdbInitEmpty(s); return false; }
  sdbMigrateRecords(&ds, &rs);
  free(rb);   /* rs.block */

  free(s->block);
  s->block = ds.block;
  s->cap = ds.cap;
  s->used = ds.used;
  s->index = std::move(ds.index);
  s->loaded = true;
  s->dirty = true;   /* the migrated layout persists on the next flush */
  writeFileHeader(s, (uint32_t)s->index.size());
  info("storage_db: migrated %s to the current layout (%u records)\n",
       gzPath.c_str(), (unsigned)s->index.size());
  return true;
}

bool sdbUpgradeFileIfStale(const char* path, const sdb_schema* cur) {
  if (!path || !cur) return false;
  off_t size = 0;
  if (sdbExistingPath(path, &size).empty()) return false;          /* nothing to upgrade */
  if (sdbFileMatchesSchema(path, cur)) return false;              /* already current v2 */
  sdb_store s{};
  s.schema = cur; s.path = path;
  if (!sdbLoad(&s)) { sdbEvict(&s); return false; }   /* unknown/corrupt → left untouched */
  bool ok = sdbFlush(&s);                              /* rewrite in current (v2) framing */
  sdbEvict(&s);
  return ok;
}

void sdbEvict(sdb_store* s) {
  free(s->block);
  s->block = nullptr;
  s->cap = 0;
  s->used = 0;
  s->loaded = false;
  s->dirty = false;
  s->walk_off = 0;
  s->index.clear();
}

bool sdbFlush(sdb_store* s) {
  if (!s->loaded || s->path.empty()) { s->dirty = false; return true; }
  compact(s, 0);   /* drop tombstones; the flush IS the compaction */

  size_t imgLen = 0;
  uint8_t* img = buildDiskImage(s, &imgLen);
  if (!img) { warn("storage_db: image %s failed\n", s->path.c_str()); return false; }
#if CONFIG_SPANGAP_STORAGE_GZIP
  const std::string target = sdbGzPath(s->path);
  size_t gzLen = 0;
  uint8_t* gz = gzDeflateBin(img, imgLen, &gzLen);
  free(img);
  if (!gz) { warn("storage_db: deflate %s failed\n", s->path.c_str()); return false; }
#else
  const std::string target = sdbPlainPath(s->path);
  size_t gzLen = imgLen;
  uint8_t* gz = img;
#endif

  std::string tmp = target + ".new";
  int f = fs_open(tmp.c_str(), "w");
  if (f < 0) { free(gz); return false; }
  bool ok = true;
  for (size_t o = 0; o < gzLen; ) {
    size_t n = gzLen - o; if (n > 8192) n = 8192;   /* chunk: keep PSRAM cache windows short */
    if (fs_write((const char*)gz + o, 1, n, f) != n) { ok = false; break; }
    o += n; if (o < gzLen) vTaskDelay(1);
  }
  fs_close(f);
  free(gz);
  if (!ok) { fs_remove(tmp.c_str()); return false; }
  fs_rename(tmp.c_str(), target.c_str());
#if !CONFIG_SPANGAP_STORAGE_GZIP
  fs_remove(sdbGzPath(s->path).c_str());   /* a read prefers it: it must not linger */
#endif
  s->dirty = false;
  return true;
}

/* ---- record access ---- */

bool sdbHasRecord(const sdb_store* s, const char* key) {
  return s->loaded && s->index.count(key) != 0;
}

size_t sdbRecordCount(const sdb_store* s) {
  return s->index.size();
}

bool sdbGetField(sdb_store* s, const char* key, const char* field, std::string& out) {
  if (!s->loaded) return false;
  size_t off = findRec(s, key);
  if (off == SIZE_MAX) return false;
  const sdb_field* fd = s->schema->find(field);
  if (!fd) return false;
  const uint8_t* h = s->block + off;
  char buf[16];
  switch (fd->kind) {
    case SDB_U8:  snprintf(buf, sizeof(buf), "%u", (unsigned)h[fd->off]); out = buf; return true;
    case SDB_U32: snprintf(buf, sizeof(buf), "%u", (unsigned)rdU32(h + fd->off)); out = buf; return true;
    case SDB_FIXSTR: {
      const char* p = (const char*)h + fd->off;
      size_t l = strnlen(p, fd->width);
      out.assign(p, l);
      return true;
    }
    case SDB_DATA: {
      const uint8_t* p = h + fd->off;
      if (isAllZero(p, fd->width)) { out.clear(); return true; }   /* unset */
      hexEncodeBytes(p, fd->width, out);
      return true;
    }
    case SDB_TEXT: {
      std::string k; std::vector<std::string> texts;
      readRecordText(s, off, k, texts);
      if (fd->off < texts.size()) { out = texts[fd->off]; return true; }
      return false;
    }
  }
  return false;
}

bool sdbGetFieldBin(sdb_store* s, const char* key, const char* field, void* out, size_t* len) {
  if (!len) return false;
  size_t cap = *len; *len = 0;
  if (!s->loaded) return false;
  size_t off = findRec(s, key);
  if (off == SIZE_MAX) return false;
  const sdb_field* fd = s->schema->find(field);
  if (!fd || fd->kind != SDB_DATA) return false;
  const uint8_t* p = s->block + off + fd->off;
  if (isAllZero(p, fd->width)) return false;          /* unset sentinel */
  if (fd->width > cap) { *len = fd->width; return false; }  /* buffer too small */
  memcpy(out, p, fd->width);
  *len = fd->width;
  return true;
}

void sdbSetField(sdb_store* s, const char* key, const char* field, const char* val) {
  if (!s->loaded) return;
  const sdb_field* fd = s->schema->find(field);
  if (!fd) { warn("storage_db: unknown field '%s'\n", field); return; }

  size_t off = findRec(s, key);
  if (off == SIZE_MAX) {
    /* Create an empty record: zeroed fixed header, empty key+text. */
    uint16_t hs = s->schema->hdr_size;
    std::vector<uint8_t> hdr(hs, 0);
    std::vector<std::string> texts(s->schema->textCount());
    std::string rec = buildRecord(s, hdr.data(), key, texts);
    if (!appendRecord(s, key, rec)) return;
    off = findRec(s, key);
    if (off == SIZE_MAX) return;
    /* Enforce an ephemeral cap by dropping the oldest live records. Trim a batch,
     * not the single record that breached the cap: a compaction costs a pass over
     * the whole arena whatever it drops, so trimming one per insert makes EVERY
     * insert past the cap pay for one — and at the cap, a mesh firehose of
     * first-heard destinations is nothing but inserts. Dropping an eighth of the
     * cap amortizes that pass over the next cap/8 arrivals, at the price of
     * holding 7/8 cap instead of exactly cap. */
    if (s->cap_records && s->index.size() > s->cap_records) {
      size_t drop = (s->index.size() - s->cap_records) + s->cap_records / 8;
      if (drop >= s->index.size()) drop = s->index.size() - 1;   /* never the new record */
      compact(s, drop);
      off = findRec(s, key);
      if (off == SIZE_MAX) { s->dirty = true; return; }
    }
  }

  uint8_t* h = s->block + off;
  switch (fd->kind) {
    case SDB_U8:  h[fd->off] = (uint8_t)atoi(val); break;
    case SDB_U32: wrU32(h + fd->off, (uint32_t)strtoul(val, nullptr, 10)); break;
    case SDB_FIXSTR: {
      size_t l = strlen(val);
      if (l >= fd->width) l = fd->width - 1;
      memset(h + fd->off, 0, fd->width);
      memcpy(h + fd->off, val, l);
      break;
    }
    case SDB_DATA: {
      /* val is 2N hex; anything else (incl. "") clears the field to the unset
       * sentinel. Mutated in place — it lives in the fixed header. */
      memset(h + fd->off, 0, fd->width);
      if (strlen(val) == (size_t)fd->width * 2) hexDecodeInto(val, h + fd->off, fd->width);
      break;
    }
    case SDB_TEXT: {
      std::string k; std::vector<std::string> texts;
      readRecordText(s, off, k, texts);
      /* Unchanged text: return, do NOT break. `break` leaves the switch and
       * falls into `s->dirty = true` below, which schedules a deflate + flash
       * write of the whole store for a value that did not change. That is the
       * common case, not a corner: a peer re-announces the same display_name
       * every announce interval, so a handful of contacts on a busy link kept
       * the store permanently dirty and the flash permanently busy — and a
       * flash write disables the cache on both cores, stalling every task. */
      if (fd->off < texts.size() && texts[fd->off] == val) return;
      if (fd->off < texts.size()) texts[fd->off] = val;
      /* Rebuild: copy the fixed header (in-place fields preserved), reserialize.
       * If the size is unchanged we overwrite in place; else tombstone + append. */
      std::vector<uint8_t> hdr(s->schema->hdr_size);
      memcpy(hdr.data(), h, s->schema->hdr_size);
      std::string rec = buildRecord(s, hdr.data(), k, texts);
      if (rec.size() == rdU32(h + SDB_REC_LEN_OFF)) {
        memcpy(h, rec.data(), rec.size());
      } else {
        s->block[off + SDB_FLAGS_OFF] |= SDB_FLAG_DELETED;   /* tombstone old */
        s->index.erase(k);
        if (!appendRecord(s, k, rec)) { s->dirty = true; return; }
      }
      break;
    }
  }
  s->dirty = true;
}

void sdbDeleteRecord(sdb_store* s, const char* key) {
  if (!s->loaded) return;
  size_t off = findRec(s, key);
  if (off == SIZE_MAX) return;
  s->block[off + SDB_FLAGS_OFF] |= SDB_FLAG_DELETED;
  s->index.erase(key);
  s->dirty = true;
}

/* Call `emit` for every non-empty field of the live record at `off`. */
template <typename F>
static void emitRecord(const sdb_store* s, size_t off, F emit) {
  char buf[16];
  std::string key; std::vector<std::string> texts;
  readRecordText(s, off, key, texts);
  const uint8_t* h = s->block + off;
  for (auto& fd : s->schema->fields) {
    switch (fd.kind) {
      case SDB_U8:  snprintf(buf, sizeof(buf), "%u", (unsigned)h[fd.off]); emit(key.c_str(), fd.name.c_str(), buf); break;
      case SDB_U32: snprintf(buf, sizeof(buf), "%u", (unsigned)rdU32(h + fd.off)); emit(key.c_str(), fd.name.c_str(), buf); break;
      case SDB_FIXSTR: {
        const char* p = (const char*)h + fd.off;
        size_t l = strnlen(p, fd.width);
        if (l) emit(key.c_str(), fd.name.c_str(), std::string(p, l).c_str());
        break;
      }
      case SDB_DATA: {
        const uint8_t* p = h + fd.off;
        if (!isAllZero(p, fd.width)) {
          std::string hx; hexEncodeBytes(p, fd.width, hx);
          emit(key.c_str(), fd.name.c_str(), hx.c_str());
        }
        break;
      }
      case SDB_TEXT:
        if (fd.off < texts.size() && !texts[fd.off].empty())
          emit(key.c_str(), fd.name.c_str(), texts[fd.off].c_str());
        break;
    }
  }
}

void sdbForEach(sdb_store* s,
                void (*cb)(const char* key, const char* field, const char* val, void* ctx),
                void* ctx) {
  if (!s->loaded) return;
  uint16_t hs = s->schema->hdr_size;
  size_t off = SDB_FILE_HDR;
  while (off < s->used) {
    uint32_t rlen = rdU32(s->block + off + SDB_REC_LEN_OFF);
    if (rlen < hs || off + rlen > s->used) break;
    if (!(s->block[off + SDB_FLAGS_OFF] & SDB_FLAG_DELETED))
      emitRecord(s, off, [&](const char* k, const char* f, const char* v) { cb(k, f, v, ctx); });
    off += rlen;
  }
}

void sdbWalkStart(sdb_store* s) {
  s->walk_off = s->loaded ? SDB_FILE_HDR : 0;
}

bool sdbWalk(sdb_store* s,
             bool (*cb)(const char* key, const char* field, const char* val, void* ctx),
             void* ctx) {
  if (!s->loaded || !s->walk_off) { s->walk_off = 0; return true; }
  uint16_t hs = s->schema->hdr_size;
  size_t off = s->walk_off;
  bool more = true;
  while (more && off < s->used) {
    uint32_t rlen = rdU32(s->block + off + SDB_REC_LEN_OFF);
    if (rlen < hs || off + rlen > s->used) { off = s->used; break; }
    if (!(s->block[off + SDB_FLAGS_OFF] & SDB_FLAG_DELETED))
      emitRecord(s, off, [&](const char* k, const char* f, const char* v) {
        if (!cb(k, f, v, ctx)) more = false;
      });
    off += rlen;
  }
  if (off >= s->used) { s->walk_off = 0; return true; }
  s->walk_off = off;
  return false;
}

uint8_t* sdbSerializeGz(sdb_store* s, size_t* outLen) {
  if (!s->loaded) return nullptr;
  compact(s, 0);
  size_t imgLen = 0;
  uint8_t* img = buildDiskImage(s, &imgLen);
  if (!img) return nullptr;
  uint8_t* gz = gzDeflateBin(img, imgLen, outLen);
  free(img);
  return gz;
}

uint8_t* sdbSnapshotRaw(sdb_store* s, size_t* outLen) {
  if (!s->loaded) return nullptr;
  compact(s, 0);
  /* The disk image (header + descriptor + records) — the caller deflates it
   * lock-free. buildDiskImage already copies, so this is the snapshot. */
  return buildDiskImage(s, outLen);
}

uint8_t* sdbGzDeflate(const void* in, size_t inLen, size_t* outLen) {
  return gzDeflateBin(in, inLen, outLen);
}
