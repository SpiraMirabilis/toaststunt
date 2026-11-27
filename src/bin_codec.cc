/*****************************************************************************
 * The binary value codec of the libmdbx store, the codec for compiled
 * programs, and LZ4 framing.  See bin_codec.h.
 *
 * A value is a tag byte followed by what the tag calls for.  The tags up
 * to TAG_FINALLY are the stunt fork's "bin-2", which had 32-bit integers
 * and object numbers and neither booleans nor waifs; "bin-3" adds the
 * tags after it.  An integer or object number takes the shortest tag that
 * holds it, so the decoder reads both formats and a bin-3 value without
 * any of the new tags is a bin-2 value.
 *****************************************************************************/

#include "config.h"

#ifdef MDBX_FOUND

#include <limits.h>
#include <string.h>

#include <limits>

#include "bin_codec.h"
#include "color.h"
#include "flatfile_db.h"
#include "functions.h"
#include "list.h"
#include "map.h"
#include "numbers.h"
#include "storage.h"
#include "str_intern.h"
#include "utils.h"
#include "version.h"

#ifdef LZ4_FOUND
#include <lz4.h>
#endif

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
/* The stunt fork's databases, and the test fixtures, are little-endian. */
#error "The libmdbx database backend has only been written for little-endian machines."
#endif

enum : uint8_t {
    TAG_CLEAR     = 0x00,
    TAG_NONE      = 0x01,
    TAG_INT_BASE  = 0x02,	/* 0x02..0x3F: the integers 0..61 */
    TAG_INT_MAX   = 0x3F,
    TAG_INT8      = 0x40,
    TAG_INT16     = 0x41,
    TAG_INT32     = 0x42,
    TAG_OBJ8      = 0x43,
    TAG_OBJ16     = 0x44,
    TAG_OBJ32     = 0x45,
    TAG_ERR       = 0x46,	/* u8 */
    TAG_COLOR     = 0x47,	/* u32 */
    TAG_FLOAT     = 0x48,	/* f64 */
    TAG_ANON      = 0x49,	/* i64: its number, or -1 for an invalid one */
    TAG_STR_ASCII = 0x4A,	/* len, then that many bytes */
    TAG_STR_UTF8  = 0x4B,	/* len bytes, len characters, then the bytes */
    TAG_BYTES     = 0x4C,	/* len, then that many bytes */
    TAG_LIST      = 0x4D,	/* len, then that many values */
    TAG_MAP       = 0x4E,	/* len, then that many keys and values
				 * alternately, in the map's order */
    TAG_CATCH     = 0x4F,	/* i32 */
    TAG_FINALLY   = 0x50,	/* i32 */
    /* 0x51 was reserved by the fork and never written. */
    /* bin-3: */
    TAG_INT64     = 0x52,
    TAG_OBJ64     = 0x53,
    TAG_FALSE     = 0x54,
    TAG_TRUE      = 0x55,
    TAG_WAIF      = 0x56,	/* i64: its number */
    TAG_CATCH64   = 0x57,
    TAG_FINALLY64 = 0x58,
};

static constexpr int INLINE_INT_MAX = TAG_INT_MAX - TAG_INT_BASE;

static Str
make_str_unchecked(const char *data, uint32_t blen, uint32_t clen, bool intern)
{
    if (blen == 0)
	return str_new("", 0);
    if (intern)
	return str_intern(StrView(data, (int) blen));

    char *buf = str_alloc((int) blen);

    memcpy(buf, data, blen);
    return str_seal_valid(buf, (int) clen);
}

bool
BinReader::str_raw(Str *out, bool intern)
{
    uint8_t utf8_flag;
    uint32_t blen, clen;

    if (!u8(&utf8_flag) || utf8_flag > 1 || !len(&blen))
	return false;
    if (utf8_flag) {
	if (!len(&clen) || clen > blen)
	    return false;
    } else
	clen = blen;
    if (remaining() < blen || blen > (uint32_t) INT32_MAX)
	return false;
    *out = make_str_unchecked((const char *) p, blen, clen, intern);
    p += blen;
    return true;
}

bool
BinReader::skip_str_raw(void)
{
    uint8_t utf8_flag;
    uint32_t blen, clen;

    return u8(&utf8_flag) && utf8_flag <= 1 && len(&blen)
	   && (!utf8_flag || len(&clen)) && skip(blen);
}


/*********** Values ***********/

struct bin_map_ctx {
    BinWriter *w;
    const BinRefs *refs;
    BinEncodeInfo *info;
};

/* Appends the integer N with the shortest of the tags T8, T16, T32, T64. */
static void
put_int(BinWriter& w, int64_t n, uint8_t t8, uint8_t t16, uint8_t t32,
	uint8_t t64)
{
    if (n >= INT8_MIN && n <= INT8_MAX) {
	w.u8(t8);
	w.u8((uint8_t) (int8_t) n);
    } else if (n >= INT16_MIN && n <= INT16_MAX) {
	w.u8(t16);
	w.u16((uint16_t) (int16_t) n);
    } else if (n >= INT32_MIN && n <= INT32_MAX) {
	w.u8(t32);
	w.i32((int32_t) n);
    } else {
	w.u8(t64);
	w.i64(n);
    }
}

void
bin_encode_var(BinWriter& w, Var v, const BinRefs& refs, BinEncodeInfo *info)
{
    switch ((int) v.type) {
    case TYPE_CLEAR:
	w.u8(TAG_CLEAR);
	break;
    case TYPE_NONE:
	w.u8(TAG_NONE);
	break;
    case TYPE_INT:
	if (v.v.num >= 0 && v.v.num <= INLINE_INT_MAX)
	    w.u8((uint8_t) (TAG_INT_BASE + v.v.num));
	else
	    put_int(w, v.v.num, TAG_INT8, TAG_INT16, TAG_INT32, TAG_INT64);
	break;
    case TYPE_OBJ:
	put_int(w, v.v.obj, TAG_OBJ8, TAG_OBJ16, TAG_OBJ32, TAG_OBJ64);
	break;
    case TYPE_ERR:
	w.u8(TAG_ERR);
	w.u8((uint8_t) v.v.err);
	break;
    case TYPE_BOOL:
	w.u8(v.v.truth ? TAG_TRUE : TAG_FALSE);
	break;
    case TYPE_COLOR:
	w.u8(TAG_COLOR);
	w.u32((uint32_t) v.v.color);
	break;
    case TYPE_FLOAT:
	w.u8(TAG_FLOAT);
	w.f64(v.v.fnum);
	break;
    case TYPE_CATCH:
    case TYPE_FINALLY:
	{
	    bool is_catch = v.type == TYPE_CATCH;

	    if (v.v.num >= INT32_MIN && v.v.num <= INT32_MAX) {
		w.u8(is_catch ? TAG_CATCH : TAG_FINALLY);
		w.i32((int32_t) v.v.num);
	    } else {
		w.u8(is_catch ? TAG_CATCH64 : TAG_FINALLY64);
		w.i64(v.v.num);
	    }
	}
	break;
    case TYPE_STR:
	{
	    uint32_t blen = (uint32_t) v.v.str.bytes();
	    uint32_t clen = (uint32_t) v.v.str.chars();

	    if (blen == clen) {
		w.u8(TAG_STR_ASCII);
		w.len(blen);
	    } else {
		w.u8(TAG_STR_UTF8);
		w.len(blen);
		w.len(clen);
	    }
	    w.bytes(v.v.str.data(), blen);
	}
	break;
    case TYPE_BYTES:
	{
	    uint32_t blen = (uint32_t) v.v.str.bytes();

	    w.u8(TAG_BYTES);
	    w.len(blen);
	    w.bytes(v.v.str.data(), blen);
	}
	break;
    case TYPE_ANON:
	{
	    int64_t id = NOTHING;

	    if (refs.anon) {
		auto it = refs.anon->find(v.v.anon);

		if (it != refs.anon->end())
		    id = it->second;
	    }
	    w.u8(TAG_ANON);
	    w.i64(id);
	    if (info && id != NOTHING)
		info->anon_ids.push_back(id);
	}
	break;
    case TYPE_WAIF:
	{
	    int64_t id = 0;

	    if (refs.waif) {
		auto it = refs.waif->find(v.v.waif);

		if (it != refs.waif->end())
		    id = it->second;
	    }
	    w.u8(TAG_WAIF);
	    w.i64(id);
	    if (info)
		info->waif_ids.push_back(id);
	}
	break;
    case TYPE_LIST:
	{
	    Num count = v.v.list[0].v.num;

	    w.u8(TAG_LIST);
	    w.len((uint32_t) count);
	    for (Num i = 1; i <= count; i++)
		bin_encode_var(w, v.v.list[i], refs, info);
	}
	break;
    case TYPE_MAP:
	{
	    bin_map_ctx ctx = { &w, &refs, info };

	    w.u8(TAG_MAP);
	    w.len((uint32_t) maplength(v));
	    mapforeach(v, [](Var key, Var value, void *data, int) -> int {
		    bin_map_ctx *c = (bin_map_ctx *) data;

		    bin_encode_var(*c->w, key, *c->refs, c->info);
		    bin_encode_var(*c->w, value, *c->refs, c->info);
		    return 0;
		}, &ctx);
	}
	break;
    default:
	/* Nothing that is stored has another type; say so if it does. */
	if (info)
	    info->unencodable++;
	w.u8(TAG_CLEAR);
	break;
    }
}

bool bin_number_too_large = false;

/* Whether N can be an integer (or object number) in this server. */
static inline bool
fits_num(int64_t n)
{
    if (n >= (int64_t) std::numeric_limits<Num>::min()
	&& n <= (int64_t) std::numeric_limits<Num>::max())
	return true;
    bin_number_too_large = true;
    return false;
}

/* Reads the integer that follows TAG, one of T8, T16, T32 and T64. */
static bool
get_int(BinReader& r, uint8_t tag, uint8_t t8, uint8_t t16, uint8_t t32,
	int64_t *out)
{
    if (tag == t8) {
	uint8_t u;

	if (!r.u8(&u))
	    return false;
	*out = (int8_t) u;
    } else if (tag == t16) {
	uint16_t u;

	if (!r.u16(&u))
	    return false;
	*out = (int16_t) u;
    } else if (tag == t32) {
	int32_t n;

	if (!r.i32(&n))
	    return false;
	*out = n;
    } else {
	/* A database written by a 64-bit server may hold integers that a
	 * 32-bit one cannot.
	 */
	if (!r.i64(out) || !fits_num(*out))
	    return false;
    }
    return true;
}

bool
bin_decode_var(BinReader& r, const BinLoader *load, Var *out, int depth)
{
    uint8_t tag;
    int64_t n;
    Var v;

    if (depth > 1000 || !r.u8(&tag))
	return false;

    if (tag >= TAG_INT_BASE && tag <= TAG_INT_MAX) {
	*out = Var::new_int(tag - TAG_INT_BASE);
	return true;
    }

    switch (tag) {
    case TAG_CLEAR:
	v.type = TYPE_CLEAR;
	v.v.num = 0;
	break;
    case TAG_NONE:
	v.type = TYPE_NONE;
	v.v.num = 0;
	break;
    case TAG_INT8:
    case TAG_INT16:
    case TAG_INT32:
    case TAG_INT64:
	if (!get_int(r, tag, TAG_INT8, TAG_INT16, TAG_INT32, &n))
	    return false;
	v = Var::new_int((Num) n);
	break;
    case TAG_OBJ8:
    case TAG_OBJ16:
    case TAG_OBJ32:
    case TAG_OBJ64:
	if (!get_int(r, tag, TAG_OBJ8, TAG_OBJ16, TAG_OBJ32, &n))
	    return false;
	v = Var::new_obj((Objid) n);
	break;
    case TAG_ERR:
	{
	    uint8_t u;

	    if (!r.u8(&u))
		return false;
	    v.type = TYPE_ERR;
	    v.v.num = 0;	/* only part of the union is the error */
	    v.v.err = (enum error) u;
	}
	break;
    case TAG_FALSE:
    case TAG_TRUE:
	v = Var::new_bool(tag == TAG_TRUE);
	break;
    case TAG_COLOR:
	{
	    uint32_t c;

	    if (!r.u32(&c) || !color_is_valid((Num) c))
		return false;
	    v.type = TYPE_COLOR;
	    v.v.color = (Num) c;
	}
	break;
    case TAG_FLOAT:
	{
	    double d;

	    if (!r.f64(&d))
		return false;
	    v = Var::new_float(d);
	}
	break;
    case TAG_CATCH:
    case TAG_FINALLY:
	{
	    int32_t i;

	    if (!r.i32(&i))
		return false;
	    v.type = tag == TAG_CATCH ? TYPE_CATCH : TYPE_FINALLY;
	    v.v.num = i;
	}
	break;
    case TAG_CATCH64:
    case TAG_FINALLY64:
	if (!r.i64(&n) || !fits_num(n))
	    return false;
	v.type = tag == TAG_CATCH64 ? TYPE_CATCH : TYPE_FINALLY;
	v.v.num = (Num) n;
	break;
    case TAG_STR_ASCII:
    case TAG_STR_UTF8:
	{
	    uint32_t blen, clen;

	    if (!r.len(&blen))
		return false;
	    clen = blen;
	    if (tag == TAG_STR_UTF8 && (!r.len(&clen) || clen > blen))
		return false;
	    if (r.remaining() < blen || blen > (uint32_t) INT32_MAX)
		return false;
	    v.type = TYPE_STR;
	    v.v.str = make_str_unchecked((const char *) r.cur(), blen, clen,
					 false);
	    r.skip(blen);
	}
	break;
    case TAG_BYTES:
	{
	    uint32_t blen;

	    if (!r.len(&blen) || r.remaining() < blen
		|| blen > (uint32_t) INT32_MAX)
		return false;
	    v = bytes_new((const char *) r.cur(), (int) blen);
	    r.skip(blen);
	}
	break;
    case TAG_ANON:
	if (!r.i64(&n) || !load || !load->anon)
	    return false;
	v = load->anon(n);
	break;
    case TAG_WAIF:
	if (!r.i64(&n) || !load || !load->waif)
	    return false;
	v = load->waif(n);
	break;
    case TAG_LIST:
	{
	    uint32_t count;

	    /* Every element takes at least one byte. */
	    if (!r.len(&count) || count > r.remaining()
		|| count > (uint32_t) INT32_MAX)
		return false;
	    v = new_list((Num) count);
	    for (uint32_t i = 1; i <= count; i++)
		if (!bin_decode_var(r, load, &v.v.list[i], depth + 1)) {
		    for (uint32_t k = i; k <= count; k++)
			v.v.list[k] = Var::new_int(0);
		    free_var(v);
		    return false;
		}
	}
	break;
    case TAG_MAP:
	{
	    uint32_t count;

	    if (!r.len(&count) || count > r.remaining() / 2)
		return false;
	    if (count == 0) {
		v = new_map();
		break;
	    }

	    std::vector<Var> keys(count), vals(count);
	    bool sorted = true;
	    uint32_t i;

	    for (i = 0; i < count; i++) {
		if (!bin_decode_var(r, load, &keys[i], depth + 1))
		    break;
		/* The keys that mapinsert() refuses. */
		if (keys[i].type == TYPE_NONE || keys[i].type == TYPE_CLEAR
		    || (keys[i].is_collection() && keys[i].type != TYPE_ANON)
		    || !bin_decode_var(r, load, &vals[i], depth + 1)) {
		    free_var(keys[i]);
		    break;
		}
		/* Anonymous objects and waifs are ordered by where they are
		 * in memory, which is not where they were.
		 */
		if (keys[i].type == TYPE_ANON || keys[i].type == TYPE_WAIF
		    || (i > 0 && compare(keys[i - 1], keys[i], 0) >= 0))
		    sorted = false;
	    }
	    if (i < count) {
		for (uint32_t k = 0; k < i; k++) {
		    free_var(keys[k]);
		    free_var(vals[k]);
		}
		return false;
	    }
	    /* The pairs were written in the map's order, which makes the
	     * tree without comparing keys again; unless they are no longer
	     * in order here (above, or if the order of keys ever changes).
	     */
	    if (sorted)
		v = map_from_sorted(keys.data(), vals.data(), count);
	    else {
		v = new_map();
		for (i = 0; i < count; i++)
		    v = mapinsert(v, keys[i], vals[i]);
	    }
	}
	break;
    default:
	return false;
    }

    *out = v;
    return true;
}

bool
bin_skip_var(BinReader& r, int depth)
{
    uint32_t count, blen, clen;
    uint8_t tag;

    if (depth > 1000 || !r.u8(&tag))
	return false;
    if (tag >= TAG_INT_BASE && tag <= TAG_INT_MAX)
	return true;

    switch (tag) {
    case TAG_CLEAR:
    case TAG_NONE:
    case TAG_FALSE:
    case TAG_TRUE:
	return true;
    case TAG_INT8:
    case TAG_OBJ8:
    case TAG_ERR:
	return r.skip(1);
    case TAG_INT16:
    case TAG_OBJ16:
	return r.skip(2);
    case TAG_INT32:
    case TAG_OBJ32:
    case TAG_COLOR:
    case TAG_CATCH:
    case TAG_FINALLY:
	return r.skip(4);
    case TAG_INT64:
    case TAG_OBJ64:
    case TAG_FLOAT:
    case TAG_ANON:
    case TAG_WAIF:
    case TAG_CATCH64:
    case TAG_FINALLY64:
	return r.skip(8);
    case TAG_STR_ASCII:
    case TAG_BYTES:
	return r.len(&blen) && r.skip(blen);
    case TAG_STR_UTF8:
	return r.len(&blen) && r.len(&clen) && r.skip(blen);
    case TAG_LIST:
	if (!r.len(&count) || count > r.remaining())
	    return false;
	for (uint32_t i = 0; i < count; i++)
	    if (!bin_skip_var(r, depth + 1))
		return false;
	return true;
    case TAG_MAP:
	if (!r.len(&count) || count > r.remaining() / 2)
	    return false;
	for (uint32_t i = 0; i < 2 * count; i++)
	    if (!bin_skip_var(r, depth + 1))
		return false;
	return true;
    default:
	return false;
    }
}


/*********** Compiled programs ***********
 *
 * u16 BIN_BYTECODE_VERSION, u16 the program's database version, len
 * first_lineno; the main vector; len count and that many fork vectors;
 * len count and that many literals (values); len count and that many
 * variable names (str_raw); len count and that many u32 of the line map.
 * A vector is the five numbytes_* bytes, len size, len max_stack and the
 * bytes.
 */

static void
encode_bytecodes(BinWriter& w, const Bytecodes& bc)
{
    w.u8(bc.numbytes_label);
    w.u8(bc.numbytes_literal);
    w.u8(bc.numbytes_fork);
    w.u8(bc.numbytes_var_name);
    w.u8(bc.numbytes_stack);
    w.len(bc.size);
    w.len(bc.max_stack);
    w.bytes(bc.vector, bc.size);
}

static bool
decode_bytecodes(BinReader& r, Bytecodes *bc)
{
    uint32_t sz, max_stack;

    if (!r.u8(&bc->numbytes_label)
	|| !r.u8(&bc->numbytes_literal)
	|| !r.u8(&bc->numbytes_fork)
	|| !r.u8(&bc->numbytes_var_name)
	|| !r.u8(&bc->numbytes_stack)
	|| !r.len(&sz)
	|| !r.len(&max_stack)
	|| r.remaining() < sz)
	return false;
    bc->size = sz;
    bc->max_stack = max_stack;
    bc->vector = (Byte *) mymalloc(sz, M_BYTECODES);
    if (sz)
	memcpy(bc->vector, r.cur(), sz);
    r.skip(sz);
    return true;
}

void
bin_encode_program(BinWriter& w, const Program *p)
{
    BinRefs no_refs;

    w.u16(BIN_BYTECODE_VERSION);
    w.u16((uint16_t) p->version);
    w.len(p->first_lineno);

    encode_bytecodes(w, p->main_vector);

    w.len(p->fork_vectors_size);
    for (unsigned i = 0; i < p->fork_vectors_size; i++)
	encode_bytecodes(w, p->fork_vectors[i]);

    w.len(p->num_literals);
    for (unsigned i = 0; i < p->num_literals; i++)
	bin_encode_var(w, p->literals[i], no_refs);

    w.len(p->num_var_names);
    for (unsigned i = 0; i < p->num_var_names; i++)
	w.str_raw(p->var_names[i]);

    unsigned nlines = p->line_map ? p->num_lines : 0;

    w.len(nlines);
    for (unsigned i = 0; i < nlines; i++)
	w.u32((uint32_t) p->line_map[i]);
}

bool
bin_decode_program(BinReader& r, const char *source_data, size_t source_len,
		   bool written, Program **out)
{
    uint16_t bc_ver, db_ver;
    uint32_t first_lineno, nforks, nlits, nvars, nlines;

    if (!r.u16(&bc_ver) || bc_ver != BIN_BYTECODE_VERSION
	|| !r.u16(&db_ver) || !check_db_version((DB_Version) db_ver)
	|| !r.len(&first_lineno))
	return false;

    Program *p = new_program();

    p->version = (DB_Version) db_ver;
    p->first_lineno = first_lineno;
    p->main_vector.vector = nullptr;
    p->main_vector.size = 0;
    p->fork_vectors_size = 0;
    p->fork_vectors = nullptr;
    p->num_literals = 0;
    p->literals = nullptr;
    p->num_var_names = 0;
    p->var_names = nullptr;

    if (!decode_bytecodes(r, &p->main_vector))
	goto bad;

    if (!r.len(&nforks) || nforks > r.remaining())
	goto bad;
    if (nforks) {
	p->fork_vectors = (Bytecodes *) mymalloc(nforks * sizeof(Bytecodes),
						 M_FORK_VECTORS);
	for (uint32_t i = 0; i < nforks; i++) {
	    p->fork_vectors[i].vector = nullptr;
	    p->fork_vectors_size = i + 1;
	    if (!decode_bytecodes(r, &p->fork_vectors[i]))
		goto bad;
	}
    }

    if (!r.len(&nlits) || nlits > r.remaining())
	goto bad;
    if (nlits) {
	p->literals = (Var *) mymalloc(nlits * sizeof(Var), M_LIT_LIST);
	for (uint32_t i = 0; i < nlits; i++) {
	    if (!bin_decode_var(r, nullptr, &p->literals[i]))
		goto bad;
	    p->num_literals = i + 1;
	}
    }

    if (!r.len(&nvars) || nvars > r.remaining())
	goto bad;
    p->var_names = (Str *) mymalloc((nvars ? nvars : 1) * sizeof(Str),
				    M_NAMES);
    for (uint32_t i = 0; i < nvars; i++) {
	if (!r.str_raw(&p->var_names[i], false))
	    goto bad;
	p->num_var_names = i + 1;
    }

    if (!r.len(&nlines) || r.remaining() < (size_t) nlines * 4)
	goto bad;
    if (nlines) {
	p->line_map = (unsigned *) mymalloc(nlines * sizeof(unsigned),
					    M_PROGRAM);
	p->num_lines = nlines;
	for (uint32_t i = 0; i < nlines; i++) {
	    uint32_t ln = 0;

	    r.u32(&ln);
	    p->line_map[i] = ln;
	}
    }

    if (written && source_data) {
	p->has_source = true;
	p->source = str_new(source_data, (int) source_len);
    }

    *out = p;
    return true;

 bad:
    /* What has been filled in so far; free_program() wants all of it. */
    for (unsigned i = 0; i < p->num_literals; i++)
	free_var(p->literals[i]);
    if (p->literals)
	myfree(p->literals, M_LIT_LIST);
    for (unsigned i = 0; i < p->fork_vectors_size; i++)
	if (p->fork_vectors[i].vector)
	    myfree(p->fork_vectors[i].vector, M_BYTECODES);
    if (p->fork_vectors)
	myfree(p->fork_vectors, M_FORK_VECTORS);
    for (unsigned i = 0; i < p->num_var_names; i++)
	free_str(p->var_names[i]);
    if (p->var_names)
	myfree(p->var_names, M_NAMES);
    if (p->main_vector.vector)
	myfree(p->main_vector.vector, M_BYTECODES);
    if (p->line_map)
	myfree(p->line_map, M_PROGRAM);
    myfree(p, M_PROGRAM);
    return false;
}

uint64_t
bin_bytecode_stamp(void)
{
    static uint64_t stamp = 0;

    if (!stamp) {
	uint64_t h = func_table_fingerprint();

	for (uint64_t x : { (uint64_t) BIN_BYTECODE_VERSION,
			    (uint64_t) current_db_version,
			    (uint64_t) sizeof(Num) }) {
	    h ^= x;
	    h *= 1099511628211ULL;
	}
	stamp = h ? h : 1;
    }
    return stamp;
}


/*********** LZ4 framing ***********/

static constexpr size_t LZ4_MIN_SIZE = 4096;

bool
lz4_available(void)
{
#ifdef LZ4_FOUND
    return true;
#else
    return false;
#endif
}

void
lz4_wrap_payload(const uint8_t *raw, size_t raw_len,
		 std::vector<uint8_t>& out, bool compress)
{
#ifdef LZ4_FOUND
    if (compress && raw_len >= LZ4_MIN_SIZE
	&& raw_len <= (size_t) LZ4_MAX_INPUT_SIZE) {
	int bound = LZ4_compressBound((int) raw_len);

	out.resize(5 + (size_t) bound);

	int clen = LZ4_compress_default((const char *) raw,
					(char *) (out.data() + 5),
					(int) raw_len, bound);

	/* Only if it saves a quarter or more. */
	if (clen > 0 && (size_t) clen + 5 <= raw_len * 3 / 4) {
	    uint32_t ulen = (uint32_t) raw_len;

	    out[0] = 1;
	    memcpy(out.data() + 1, &ulen, 4);
	    out.resize(5 + (size_t) clen);
	    return;
	}
    }
#else
    (void) compress;
#endif
    out.resize(1 + raw_len);
    out[0] = 0;
    if (raw_len)
	memcpy(out.data() + 1, raw, raw_len);
}

bool
lz4_unwrap_payload(const uint8_t *data, size_t len,
		   std::vector<uint8_t>& scratch,
		   const uint8_t *&out_ptr, size_t& out_len)
{
    if (len < 1)
	return false;
    if (data[0] == 0) {
	out_ptr = data + 1;
	out_len = len - 1;
	return true;
    }
#ifdef LZ4_FOUND
    if (data[0] == 1 && len >= 5) {
	uint32_t raw_len;

	memcpy(&raw_len, data + 1, 4);
	if (raw_len > (uint32_t) INT32_MAX)
	    return false;
	scratch.resize(raw_len);

	int got = LZ4_decompress_safe((const char *) (data + 5),
				      (char *) scratch.data(),
				      (int) (len - 5), (int) raw_len);

	if (got < 0 || (uint32_t) got != raw_len)
	    return false;
	out_ptr = scratch.data();
	out_len = raw_len;
	return true;
    }
#endif
    return false;
}

#endif /* MDBX_FOUND */
