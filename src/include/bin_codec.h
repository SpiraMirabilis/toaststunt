/*****************************************************************************
 * The binary value codec of the libmdbx store ("bin-3", and the stunt
 * fork's "bin-2", which it extends), the codec for compiled programs, and
 * the framing of values that may be LZ4-compressed.  See bin_codec.cc for
 * the formats.
 *
 * Everything here stores integers in the byte order of the machine, as
 * libmdbx itself does: a database is not portable between byte orders.
 *****************************************************************************/

#ifndef BinCodec_h
#define BinCodec_h 1

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <functional>
#include <unordered_map>
#include <vector>

#include "config.h"
#include "program.h"
#include "structures.h"

struct Object;

/* The version of the format of a stored compiled program.  Stored programs
 * are also stamped with bin_bytecode_stamp(), so this only needs to change
 * when the layout written by bin_encode_program() does.
 */
constexpr uint16_t BIN_BYTECODE_VERSION = 1;

/* Appends to a byte buffer that is reused from one record to the next. */
class BinWriter
{
public:
    explicit BinWriter(std::vector<uint8_t>& buf) : b(buf) {}

    void clear() { b.clear(); }
    const uint8_t *data() const { return b.data(); }
    size_t size() const { return b.size(); }

    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { put(&v, 2); }
    void u32(uint32_t v) { put(&v, 4); }
    void i32(int32_t v) { put(&v, 4); }
    void u64(uint64_t v) { put(&v, 8); }
    void i64(int64_t v) { put(&v, 8); }
    void f64(double v) { put(&v, 8); }
    /* A length: one byte below 254, else three bytes, or five. */
    void len(uint32_t n) {
	if (n < 0xFE)
	    u8((uint8_t) n);
	else if (n <= 0xFFFF) {
	    u8(0xFE);
	    u16((uint16_t) n);
	} else {
	    u8(0xFF);
	    u32(n);
	}
    }
    /* A signed number of any size, shortest for those near zero: zigzag,
     * then seven bits to a byte, low bits first.
     */
    void sv64(int64_t v) {
	uint64_t u = ((uint64_t) v << 1) ^ (uint64_t) (v >> 63);

	while (u >= 0x80) {
	    u8((uint8_t) (u | 0x80));
	    u >>= 7;
	}
	u8((uint8_t) u);
    }
    void bytes(const void *p, size_t n) { put(p, n); }
    /* A string outside a value: as TAG_STR_* without the tag. */
    void str_raw(Str s) {
	uint32_t blen = (uint32_t) s.bytes();
	uint32_t clen = (uint32_t) s.chars();

	if (blen == clen) {
	    u8(0);
	    len(blen);
	} else {
	    u8(1);
	    len(blen);
	    len(clen);
	}
	bytes(s.data(), blen);
    }

private:
    void put(const void *p, size_t n) {
	if (n) {
	    size_t off = b.size();

	    b.resize(off + n);
	    memcpy(b.data() + off, p, n);
	}
    }

    std::vector<uint8_t>& b;
};

/* Reads from a span of memory (a record in the memory-mapped database, for
 * one), checking its bounds.
 */
class BinReader
{
public:
    BinReader(const uint8_t *ptr, size_t n) : p(ptr), end(ptr + n) {}

    bool eof() const { return p >= end; }
    size_t remaining() const { return (size_t) (end - p); }
    const uint8_t *cur() const { return p; }

    bool u8(uint8_t *out) {
	if (p >= end)
	    return false;
	*out = *p++;
	return true;
    }
    bool u16(uint16_t *out) { return get(out, 2); }
    bool u32(uint32_t *out) { return get(out, 4); }
    bool i32(int32_t *out) { return get(out, 4); }
    bool u64(uint64_t *out) { return get(out, 8); }
    bool i64(int64_t *out) { return get(out, 8); }
    bool f64(double *out) { return get(out, 8); }
    bool len(uint32_t *out) {
	uint8_t b0;
	uint16_t v;

	if (!u8(&b0))
	    return false;
	if (b0 < 0xFE) {
	    *out = b0;
	    return true;
	}
	if (b0 == 0xFF)
	    return u32(out);
	if (!u16(&v))
	    return false;
	*out = v;
	return true;
    }
    bool sv64(int64_t *out) {
	uint64_t u = 0;

	for (int shift = 0; shift < 64; shift += 7) {
	    uint8_t b;

	    if (!u8(&b))
		return false;
	    u |= (uint64_t) (b & 0x7F) << shift;
	    if (!(b & 0x80)) {
		*out = (int64_t) (u >> 1) ^ -(int64_t) (u & 1);
		return true;
	    }
	}
	return false;
    }
    bool skip(size_t n) {
	if (remaining() < n)
	    return false;
	p += n;
	return true;
    }
    bool str_raw(Str *out, bool intern = false);
    bool skip_str_raw(void);

private:
    bool get(void *out, size_t n) {
	if (remaining() < n)
	    return false;
	memcpy(out, p, n);
	p += n;
	return true;
    }

    const uint8_t *p;
    const uint8_t *end;
};

/* The numbers that a value's references to anonymous objects and waifs are
 * stored as (those of the batch being written); either may be null.
 */
struct BinRefs {
    const std::unordered_map<Object *, Objid> *anon = nullptr;
    const std::unordered_map<Waif *, int64_t> *waif = nullptr;
};

/* What bin_encode_var() found in the values it encoded. */
struct BinEncodeInfo {
    std::vector<int64_t> anon_ids;	/* the numbers of the anonymous objects */
    std::vector<int64_t> waif_ids;	/* and waifs referred to */
    unsigned unencodable = 0;		/* values of types with no encoding,
					 * written as clear */

    void clear_refs(void) { anon_ids.clear(); waif_ids.clear(); }
    bool has_refs(void) const { return !anon_ids.empty() || !waif_ids.empty(); }
};

/* How to turn stored numbers back into anonymous objects and waifs. */
struct BinLoader {
    std::function<Var(int64_t)> anon, waif;
};

/* Appends V to W.  May run on the writer thread: it touches no reference
 * counts and allocates nothing through mymalloc().  If INFO is not null,
 * what V refers to is added to it.
 */
extern void bin_encode_var(BinWriter& w, Var v, const BinRefs& refs,
			   BinEncodeInfo *info = nullptr);

/* Decodes a value from R into *OUT, a new reference.  Main thread only.
 * Returns false, with nothing stored, if the data is malformed, or refers
 * to an anonymous object or waif while LOAD (which may be null) cannot
 * resolve it.
 */
extern bool bin_decode_var(BinReader& r, const BinLoader *load, Var *out,
			   int depth = 0);

/* Set when a value could not be decoded because it holds an integer or
 * object number that this server, built with 32-bit integers, has no room
 * for.
 */
extern bool bin_number_too_large;

/* Skips a value in R without decoding it; false if it is malformed. */
extern bool bin_skip_var(BinReader& r, int depth = 0);

/* Appends the compiled form of P to W.  May run on the writer thread. */
extern void bin_encode_program(BinWriter& w, const Program *p);

/* Rebuilds a program from R into *OUT; if WRITTEN, with the SOURCE_LEN
 * bytes at SOURCE_DATA as its source.  Returns false if the data is
 * malformed or not in this format, in which case the caller compiles the
 * source instead.
 */
extern bool bin_decode_program(BinReader& r, const char *source_data,
			       size_t source_len, bool written,
			       Program **out);

/* Identifies the servers that can run each other's compiled programs:
 * those with the same format, database version, integer size and built-in
 * functions.  A stored program with another stamp is compiled again from
 * its source.
 */
extern uint64_t bin_bytecode_stamp(void);

/* A payload that may be compressed: the byte 0 followed by the payload, or
 * the byte 1, the payload's length (u32) and the payload as an LZ4 block.
 * Payloads are compressed only if COMPRESS, the server was built with LZ4
 * and it saves a quarter or more.
 */
extern void lz4_wrap_payload(const uint8_t *raw, size_t raw_len,
			     std::vector<uint8_t>& out, bool compress);

/* The payload in the LEN bytes at DATA: in place if it is not compressed,
 * else in SCRATCH.  Returns false if it is malformed (or compressed, in a
 * server without LZ4).
 */
extern bool lz4_unwrap_payload(const uint8_t *data, size_t len,
			       std::vector<uint8_t>& scratch,
			       const uint8_t *&out_ptr, size_t& out_len);

/* Whether this server can compress. */
extern bool lz4_available(void);

#endif				/* !BinCodec_h */
