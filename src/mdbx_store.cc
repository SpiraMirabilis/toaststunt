/*****************************************************************************
 * The libmdbx storage engine of the incremental database backend.  See
 * mdbx_store.h.
 *
 * A database is one libmdbx environment holding these maps.  Integers are
 * in the byte order of the machine, except in the keys of `largevals' and
 * `verbs', which are big-endian so that they sort by number.  A row id is
 * an object's number or, for an anonymous object, minus its anonymous
 * object number (see PagedDatabase::rowid_of()); as a key it is a u64 with
 * the top bit set for an anonymous object and the magnitude in the rest,
 * so the anonymous objects come after the permanent ones.  `sv64', `len',
 * `str_raw' and values are as in bin_codec.h.
 *
 *   meta        name -> i64, or text
 *     "format_version"  2
 *     "codec"           "bin-3"
 *     "server"          "toaststunt"
 *     "db_version", "last_used_objid", "next_anon", "next_waif"
 *     "int_bytes"       the size of the integers of the server that wrote
 *                       it, 8 or 4
 *     "compress"        whether large values are compressed, 0 or 1
 *     "users"           len count, then that many sv64
 *   runtime     u64 0, 1, 2 -> values pending finalization, the task queue
 *               and active connections, as DbWriter text
 *   objects     u64 row id -> i32 flags, sv64 owner, sv64 location, str_raw
 *               name; contents, parents and children, each u8 0 (none), 1
 *               (sv64) or 2 (len count and that many sv64); last_move (a
 *               value); len count and that many propdef names (str_raw);
 *               len count and for that many verbs str_raw names, sv64
 *               owner, u16 perms, u16 prep, u8 whether it has a program
 *   propvals    u64 row id -> u8 2, u8 0, u32 count, u64 hash of the
 *               property layout (PagedDatabase::property_layout_hash());
 *               then for that many slots a u8 of PV_HDR_* bits, the owner
 *               (sv64) and perms (u16) if they differ from the slot
 *               before, and, unless the value is clear or stored in
 *               `largevals', the value
 *   largevals   be64 row id, be64 row id of the definer, be32 index of the
 *               propdef -> the value, framed by lz4_wrap_payload()
 *   verbs       be64 row id, be32 index -> u8 of VERB_FLAG_* bits, u32
 *               length and the source; then, with VERB_FLAG_BYTECODE, u64
 *               bin_bytecode_stamp() and the compiled program
 *   waifs       u64 number -> sv64 class, sv64 owner, len count and that
 *               many property names (str_raw) and values
 *   ref_pins    u64 object number -> len count and that many anonymous
 *               object numbers (sv64), len count and that many waif
 *               numbers (sv64): what the property values of a permanent
 *               object refer to (see `ref_pins' in paged_db.h), for those
 *               that refer to any
 *
 * The stunt fork's format ("format_version" 1, "codec" "bin-2", no
 * "server") is read too, in full, to be rewritten in this one: it has
 * 32-bit object numbers (i32 wherever there is an sv64 above; "users" is
 * u32 count and that many i32), `propvals' starts with u8 1, objects have
 * no last_move, there are no waifs, and its `anon_pins' and compiled
 * programs (which are for that server) are not used.
 *****************************************************************************/

#include "config.h"

#ifdef MDBX_FOUND

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <string>
#include <vector>

#include "bin_codec.h"
#include "dbio.h"
#include "list.h"
#include "log.h"
#include "map.h"
#include "mdbx_store.h"
#include "storage.h"
#include "str_intern.h"
#include "utils.h"
#include "version.h"
#include "waif.h"

static constexpr int64_t FORMAT_VERSION = 2;
static constexpr int64_t FORK_FORMAT_VERSION = 1;
static const char *const CODEC_NAME = "bin-3";
static const char *const FORK_CODEC_NAME = "bin-2";
static const char *const SERVER_NAME = "toaststunt";

static constexpr uint8_t PV_BLOB_VERSION = 2;
static constexpr uint8_t FORK_PV_BLOB_VERSION = 1;
static constexpr uint8_t PV_HDR_OWNER    = 0x01;
static constexpr uint8_t PV_HDR_PERMS    = 0x02;
static constexpr uint8_t PV_HDR_CLEAR    = 0x04;
static constexpr uint8_t PV_HDR_EXTERNAL = 0x08;	/* it is in `largevals' */

static constexpr uint8_t VERB_FLAG_WRITTEN  = 0x01;	/* the source is the
							 * text as written */
static constexpr uint8_t VERB_FLAG_BYTECODE = 0x02;

/* Verb permission bits that hold the dobj and iobj argument specs. */
#define ARGSPEC_BITS ((OBJMASK << DOBJSHIFT) | (OBJMASK << IOBJSHIFT))

static double
now_seconds(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static inline uint64_t
encode_rowid(int64_t rowid)
{
    if (rowid >= 0)
	return (uint64_t) rowid;
    return (1ULL << 63) | (uint64_t) (-rowid);
}

static inline int64_t
decode_rowid(uint64_t k)
{
    if (k & (1ULL << 63))
	return -(int64_t) (k & ~(1ULL << 63));
    return (int64_t) k;
}

static inline void
put_be64(uint8_t *dst, uint64_t v)
{
    for (int i = 7; i >= 0; i--) {
	dst[i] = (uint8_t) (v & 0xFF);
	v >>= 8;
    }
}

static inline void
put_be32(uint8_t *dst, uint32_t v)
{
    dst[0] = (uint8_t) (v >> 24);
    dst[1] = (uint8_t) (v >> 16);
    dst[2] = (uint8_t) (v >> 8);
    dst[3] = (uint8_t) (v & 0xFF);
}

static inline void
make_verb_key(int64_t rowid, uint32_t idx, uint8_t out[12])
{
    put_be64(out, encode_rowid(rowid));
    put_be32(out + 8, idx);
}

static inline void
make_large_key(int64_t rowid, int64_t definer, uint32_t propdef_idx,
	       uint8_t out[20])
{
    put_be64(out, encode_rowid(rowid));
    put_be64(out + 8, encode_rowid(definer));
    put_be32(out + 16, propdef_idx);
}

static inline mdbx::slice
u64_slice(const uint64_t& k)
{
    return mdbx::slice(&k, sizeof(k));
}

/* Whether a lookup that was given `mdbx::slice::invalid()' to return for a
 * missing key found the key.  (A slice's own conversion to bool is true
 * for that one too, in the libmdbx this was written with.)
 */
static inline bool
found(const mdbx::slice& s)
{
    return s.iov_base != nullptr;
}

static inline uint64_t
slice_u64(const mdbx::slice& s)
{
    uint64_t k = 0;

    if (s.size() == sizeof(k))
	memcpy(&k, s.data(), sizeof(k));
    return k;
}

/* Contents, parents or children: an object number or a list of them. */
static void
encode_obj_list(BinWriter& w, Var v)
{
    if (v.type == TYPE_OBJ && v.v.obj != NOTHING) {
	w.u8(1);
	w.sv64(v.v.obj);
    } else if (v.type == TYPE_LIST) {
	uint32_t n = (uint32_t) v.v.list[0].v.num;

	w.u8(2);
	w.len(n);
	for (uint32_t i = 1; i <= n; i++)
	    w.sv64(v.v.list[i].v.obj);
    } else
	w.u8(0);
}

/* Deletes the records of MAP whose keys start with the PLEN bytes at
 * PREFIX.
 */
static void
delete_prefix(mdbx::txn_managed& tx, mdbx::map_handle map,
	      const uint8_t *prefix, size_t plen)
{
    auto cur = tx.open_cursor(map);
    auto res = cur.lower_bound(mdbx::slice(prefix, plen), false);

    while (res.done && res.key.size() >= plen
	   && memcmp(res.key.data(), prefix, plen) == 0) {
	cur.erase();
	res = cur.to_next(false);
    }
}


/*********** Files and schema ***********/

void
mdbx_init_logging(void)
{
    mdbx_setup_debug(MDBX_LOG_ERROR, MDBX_DBG_DONTCHANGE, nullptr);
}

MdbxStore::MdbxStore()
{
    mdbx_init_logging();
    compress_pref.store(lz4_available());
    bytecode_stamp = bin_bytecode_stamp();

    /* By default a commit is written but not synced, so that a crash of
     * the machine (not of the server) can lose the last commits, though
     * never the database; a checkpoint syncs.
     */
    if (const char *s = getenv("MOO_MDBX_SYNC")) {
	if (!strcmp(s, "durable") || !strcmp(s, "full"))
	    durability_mode = mdbx::env::durability::robust_synchronous;
	else if (!strcmp(s, "nometasync"))
	    durability_mode = mdbx::env::durability::half_synchronous_weak_last;
	else if (!strcmp(s, "safe_nosync") || !strcmp(s, "nosync"))
	    durability_mode = mdbx::env::durability::lazy_weak_tail;
    }
    /* The most the database can grow to; address space, not memory. */
#if defined(__SANITIZE_ADDRESS__)
    max_size_bytes = 1LL * mdbx::env::geometry::GiB;
#endif
    if (const char *m = getenv("MOO_MDBX_MAX_MB")) {
	long mb = atol(m);

	if (mb >= 4) {
	    max_size_bytes = (intptr_t) mb * mdbx::env::geometry::MiB;
	    max_size_overridden = true;
	}
    }
}

MdbxStore::~MdbxStore()
{
    close_writer();
    close_reader();
}

const char *const *
MdbxStore::sidecar_suffixes() const
{
    static const char *const suffixes[] = {
	MDBX_LOCK_SUFFIX, nullptr
    };

    return suffixes;
}

/* Opens the maps (or with CREATE, creates them).  Which there are depends
 * on whose database it is, which sets `fork'.
 */
void
MdbxStore::open_maps(mdbx::txn& tx, bool create)
{
    auto open = [&](const char *name, mdbx::key_mode km) {
	return create ? tx.create_map(name, km) : tx.open_map(name, km);
    };

    map.meta = open("meta", mdbx::key_mode::usual);
    fork = false;
    if (!create) {
	int64_t version = -1;

	fork = meta_get_i64(tx, "format_version", &version)
	       && version == FORK_FORMAT_VERSION;
    }
    map.runtime = open("runtime", mdbx::key_mode::ordinal);
    map.objects = open("objects", mdbx::key_mode::ordinal);
    map.propvals = open("propvals", mdbx::key_mode::ordinal);
    map.largevals = open("largevals", mdbx::key_mode::usual);
    map.verbs = open("verbs", mdbx::key_mode::usual);
    if (!fork) {
	map.waifs = open("waifs", mdbx::key_mode::ordinal);
	map.ref_pins = open("ref_pins", mdbx::key_mode::ordinal);
    }
}

bool
MdbxStore::open_reader(const char *path, bool create, bool readonly,
		       std::string& err)
{
    close_reader();
    is_readonly = readonly;
    try {
	mdbx::env::operate_parameters op;

	op.max_maps = 16;
	op.max_readers = 16;
	op.mode = readonly ? mdbx::env::mode::readonly
			   : mdbx::env::mode::write_file_io;
	op.durability = durability_mode;
	op.reclaiming.lifo = true;

	/* The file grows and shrinks by itself, up to an upper bound that
	 * is halved until the address space is there for it.
	 */
	mdbx::env::geometry g;

	g.size_lower = 256 * mdbx::env::geometry::KiB;
	g.size_now = mdbx::env::geometry::default_value;
	g.growth_step = 4 * mdbx::env::geometry::MiB;
	g.shrink_threshold = 32 * mdbx::env::geometry::MiB;
	g.pagesize = mdbx::env::geometry::default_value;

	if (readonly)
	    env = mdbx::env_managed(path, op, true);
	else {
	    if (!create)
		env = mdbx::env_managed(path, op, true);
	    for (intptr_t upper = max_size_bytes; ; upper /= 2) {
		g.size_upper = upper;
		try {
		    if (create) {
			mdbx::env_managed::create_parameters cp;

			cp.use_subdirectory = false;
			cp.file_mode_bits = 0644;
			cp.geometry = g;
			env = mdbx::env_managed(path, cp, op, false);
		    } else
			env.set_geometry(g);
		    max_size_bytes = upper;
		    break;
		} catch (const mdbx::error& ex) {
		    if (max_size_overridden || ex.code() != MDBX_TOO_LARGE
			|| upper <= 256 * mdbx::env::geometry::MiB)
			throw;
		}
	    }
	}

	if (!create) {
	    open_maps(ensure_rtxn(), false);
	    end_read_tick();
	}
	return true;
    } catch (const std::exception& e) {
	err = std::string("cannot open ") + path + ": " + e.what();
	close_reader();
	return false;
    }
}

void
MdbxStore::close_reader()
{
    if (rtxn) {
	try {
	    rtxn.abort();
	} catch (...) {
	}
	rtxn = mdbx::txn_managed();
	rtxn_active = false;
    }
    if (env) {
	try {
	    env.close(false);
	} catch (...) {
	}
    }
}

/* The writer uses the same environment; a write transaction belongs to
 * the thread that starts it.
 */
bool
MdbxStore::open_writer(const char *path, std::string& err)
{
    (void) path;
    if (!env || is_readonly) {
	err = "the database is not open for writing";
	return false;
    }
    return true;
}

void
MdbxStore::close_writer()
{
    if (env && !is_readonly) {
	try {
	    env.sync_to_disk(true, false);
	} catch (...) {
	}
    }
}

bool
MdbxStore::create_schema(std::string& err)
{
    try {
	auto tx = env.start_write();

	open_maps(tx, true);
	tx.commit();
	return true;
    } catch (const std::exception& e) {
	err = std::string("creating the database: ") + e.what();
	return false;
    }
}

/* The main thread reads in one transaction at a time, which sees the
 * database as of when it started; end_read_tick() ends it, so that the
 * next read sees what has been committed since and the pages it kept
 * alive can be reused.
 */
mdbx::txn&
MdbxStore::ensure_rtxn()
{
    if (!rtxn) {
	rtxn = env.start_read();
	rtxn_active = true;
    } else if (!rtxn_active) {
	rtxn.renew_reading();
	rtxn_active = true;
    }
    return rtxn;
}

void
MdbxStore::end_read_tick()
{
    if (rtxn && rtxn_active) {
	rtxn.reset_reading();
	rtxn_active = false;
    }
}

bool
MdbxStore::meta_get_i64(mdbx::txn& tx, const char *key, int64_t *out)
{
    mdbx::slice val = tx.get(map.meta, mdbx::slice(key),
			     mdbx::slice::invalid());

    if (!found(val) || val.size() != 8)
	return false;
    memcpy(out, val.data(), 8);
    return true;
}

bool
MdbxStore::meta_get_str(mdbx::txn& tx, const char *key, std::string *out)
{
    mdbx::slice val = tx.get(map.meta, mdbx::slice(key),
			     mdbx::slice::invalid());

    if (!found(val))
	return false;
    out->assign((const char *) val.data(), val.size());
    return true;
}

bool
MdbxStore::check_schema(PagedDatabase& db, bool *old_format)
{
    *old_format = false;
    try {
	mdbx::txn& tx = ensure_rtxn();
	int64_t version = -1, db_version = -1;
	std::string codec, server;
	bool ok = true;

	meta_get_i64(tx, "format_version", &version);
	meta_get_str(tx, "codec", &codec);
	meta_get_i64(tx, "db_version", &db_version);
	if (version != FORMAT_VERSION && version != FORK_FORMAT_VERSION) {
	    errlog("MDBX: Unsupported format version %lld (expected %lld)\n",
		   (long long) version, (long long) FORMAT_VERSION);
	    ok = false;
	} else if (codec != (fork ? FORK_CODEC_NAME : CODEC_NAME)) {
	    errlog("MDBX: Unsupported value codec \"%s\" (expected \"%s\")\n",
		   codec.c_str(), fork ? FORK_CODEC_NAME : CODEC_NAME);
	    ok = false;
	} else if (!fork && (!meta_get_str(tx, "server", &server)
			     || server != SERVER_NAME)) {
	    errlog("MDBX: Not a database of this server (written by \"%s\")\n",
		   server.c_str());
	    ok = false;
	} else if (fork
		   ? !PagedDatabase::load_accept_stunt_fork_db_version(db_version)
		   : !PagedDatabase::load_accept_db_version(db_version)) {
	    errlog("MDBX: Unsupported db_version %lld (expected %d)\n",
		   (long long) db_version, current_db_version);
	    ok = false;
	}
	/* The fork's database is loaded in full and rewritten as ours. */
	*old_format = fork;

	/* So is one that a server with larger integers wrote, to find out
	 * now, and not when a value is first used, whether they all fit.
	 */
	int64_t int_bytes = sizeof(Num), compress = 0;

	if (ok && !fork && meta_get_i64(tx, "int_bytes", &int_bytes)
	    && int_bytes > (int64_t) sizeof(Num)) {
	    oklog("MDBX: The database was written with %d-bit integers; "
		  "loading all of it to convert it\n", (int) int_bytes * 8);
	    *old_format = true;
	}
	if (ok && meta_get_i64(tx, "compress", &compress) && compress
	    && !lz4_available()) {
	    errlog("MDBX: The large values in this database are compressed, "
		   "and this server was built without LZ4.\n");
	    ok = false;
	}
	db.set_positional_waifs(false);
	end_read_tick();
	return ok;
    } catch (const std::exception& e) {
	errlog("MDBX: Checking the database: %s\n", e.what());
	end_read_tick();
	return false;
    }
}

/* A database of an earlier `db_version' that this format can hold needs
 * no changes: the next batch that writes the meta records brings the
 * version up to date.
 */
bool
MdbxStore::upgrade_db_version()
{
    return true;
}

bool
MdbxStore::read_stored_compression(bool *out)
{
    if (!env)
	return false;
    try {
	int64_t v = 0;
	bool have = meta_get_i64(ensure_rtxn(), "compress", &v);

	end_read_tick();
	if (have)
	    *out = v != 0;
	return have;
    } catch (...) {
	end_read_tick();
	return false;
    }
}

void
MdbxStore::remove_files(const std::string& path)
{
    remove(path.c_str());
    remove((path + MDBX_LOCK_SUFFIX).c_str());
}

/* Copies the database FROM to the new file TO, compacting it. */
bool
MdbxStore::copy_db(const char *from, const std::string& to)
{
    remove_files(to);
    try {
	mdbx::env::operate_parameters op;

	op.max_maps = 16;
	op.max_readers = 16;
	op.mode = mdbx::env::mode::readonly;

	mdbx::env_managed src(from, op, true);

	src.copy(to, true, true);
	src.close(true);
	return true;
    } catch (const std::exception& e) {
	errlog("MDBX: Copying %s: %s\n", from, e.what());
	remove_files(to);
	return false;
    }
}

Num
MdbxStore::disk_size(const char *path)
{
    struct stat st;

    if (stat(path, &st) < 0)
	return -1;
    return st.st_size;
}


/*********** Reading ***********/

BinLoader
MdbxStore::loader_for(PagedDatabase& db)
{
    BinLoader load;

    load.anon = [&db](int64_t id) -> Var { return db.resolve_anon_id(id); };
    load.waif = [&db](int64_t id) -> Var { return db.resolve_waif_id(id); };
    return load;
}

/* An object number outside a value: 32 bits in the fork's format. */
bool
MdbxStore::read_objid(BinReader& r, Objid *out)
{
    int64_t n;

    if (fork) {
	int32_t i;

	if (!r.i32(&i))
	    return false;
	n = i;
    } else if (!r.sv64(&n))
	return false;
    /* A 32-bit server cannot hold every object number of a 64-bit one. */
    if (n < (int64_t) std::numeric_limits<Objid>::min()
	|| n > (int64_t) std::numeric_limits<Objid>::max()) {
	bin_number_too_large = true;
	return false;
    }
    *out = (Objid) n;
    return true;
}

bool
MdbxStore::decode_obj_list(BinReader& r, Var *out)
{
    uint8_t kind;
    uint32_t n;
    Objid oid;

    if (!r.u8(&kind))
	return false;
    switch (kind) {
    case 0:
	*out = Var::new_obj(NOTHING);
	return true;
    case 1:
	if (!read_objid(r, &oid))
	    return false;
	*out = Var::new_obj(oid);
	return true;
    case 2:
	{
	    /* Every element takes at least one byte. */
	    if (!r.len(&n) || r.remaining() < n)
		return false;

	    Var list = new_list((Num) n);

	    for (uint32_t i = 1; i <= n; i++) {
		if (!read_objid(r, &oid)) {
		    for (uint32_t k = i; k <= n; k++)
			list.v.list[k] = Var::new_int(0);
		    free_var(list);
		    return false;
		}
		list.v.list[i] = Var::new_obj(oid);
	    }
	    *out = list;
	}
	return true;
    }
    return false;
}

/* Fills in object O, which must be newly allocated, from its record in
 * `objects' (the LEN bytes at DATA), stored as ROWID.  Unless LAZY, or for
 * an anonymous object, its verb programs are loaded too.
 */
bool
MdbxStore::decode_object_blob(PagedDatabase& db, Object *o, int64_t rowid,
			      const uint8_t *data, size_t len, bool lazy)
{
    BinReader r(data, len);
    uint32_t npropdefs, nverbs;
    Objid owner, location;
    int32_t flags;

    o->name = Str::null();
    o->verbdefs = 0;
    o->nverbdefs = 0;
    o->propdefs.cur_length = o->propdefs.max_length = 0;
    o->propdefs.l = 0;
    o->propval = 0;
    o->nval = 0;
    o->unloaded = lazy && rowid >= 0;

    if (!r.i32(&flags) || !read_objid(r, &owner) || !read_objid(r, &location)
	|| !r.str_raw(&o->name, true)
	|| !decode_obj_list(r, &o->contents)
	|| !decode_obj_list(r, &o->parents)
	|| !decode_obj_list(r, &o->children))
	goto bad;
    o->flags = flags;
    o->owner = owner;
    o->location = Var::new_obj(location);

    if (fork)
	o->last_move = clear_last_move ? var_ref(zero) : new_map();
    else {
	if (!bin_decode_var(r, nullptr, &o->last_move))
	    goto bad;
	if (clear_last_move) {
	    free_var(o->last_move);
	    o->last_move = var_ref(zero);
	}
    }
    if (rowid < 0)
	db.load_link_anon_parents(o);

    if (!r.len(&npropdefs) || r.remaining() < npropdefs)
	goto bad;
    if (npropdefs)
	o->propdefs.l = (Propdef *) mymalloc(npropdefs * sizeof(Propdef),
					     M_PROPDEF);
    for (uint32_t i = 0; i < npropdefs; i++) {
	Str name;

	if (!r.str_raw(&name, true))
	    goto bad;
	o->propdefs.l[i] = db.load_new_propdef(name);
	free_str(name);
	o->propdefs.cur_length = o->propdefs.max_length = (int) i + 1;
#define CHECK_PROP_NAME(PROPERTY, property) !str_casecmp(o->propdefs.l[i].name, #property) ||
	if (BUILTIN_PROPERTIES(CHECK_PROP_NAME) 0)
	    oklog("DB_WARNING: Property #%lld.%s has a reserved name\n",
		  (long long) rowid, o->propdefs.l[i].name.c_trunc());
#undef CHECK_PROP_NAME
    }

    if (!r.len(&nverbs) || r.remaining() < nverbs)
	goto bad;
    if (nverbs)
	o->verbdefs = (Verbdef *) mymalloc(nverbs * sizeof(Verbdef), M_VERBDEF);
    for (uint32_t i = 0; i < nverbs; i++) {
	uint16_t perms, prep;
	uint8_t has_code;
	Objid vowner;
	Str names;

	if (!r.str_raw(&names, true))
	    goto bad;
	if (!read_objid(r, &vowner) || !r.u16(&perms) || !r.u16(&prep)
	    || !r.u8(&has_code)) {
	    free_str(names);
	    goto bad;
	}
	o->verbdefs[i].name = names;
	o->verbdefs[i].owner = vowner;
	o->verbdefs[i].perms = (short) perms;
	o->verbdefs[i].prep = (short) prep;
	o->verbdefs[i].program = has_code
				 ? PagedDatabase::unloaded_program_sentinel()
				 : nullptr;
	o->nverbdefs = (int) i + 1;
    }
    if (!r.eof())
	goto bad;

    /* Programs are loaded on demand, except those of anonymous objects. */
    if (!lazy || rowid < 0)
	for (int i = 0; i < o->nverbdefs; i++)
	    if (o->verbdefs[i].program
		== PagedDatabase::unloaded_program_sentinel()) {
		Program *program = nullptr;

		if (!load_verb_program(db, o, rowid, i, &program))
		    return false;
		db.load_set_program(o, i, program);
	    }
    return true;

 bad:
    errlog("MDBX: Bad record for object %lld\n", (long long) rowid);
    return false;
}

/* Reads the value of the slot for propdef PROPDEF_IDX of DEFINER (a row
 * id) of the object stored as ROWID from `largevals' into *OUT.  *PRESENT
 * tells whether it is there; false is returned if it is and cannot be
 * read.
 */
bool
MdbxStore::read_large_slot(PagedDatabase& db, mdbx::txn& tx, int64_t rowid,
			   int64_t definer, uint32_t propdef_idx, Var *out,
			   bool *present)
{
    const uint8_t *raw = nullptr;
    size_t raw_len = 0;
    uint8_t key[20];

    make_large_key(rowid, definer, propdef_idx, key);

    mdbx::slice val = tx.get(map.largevals, mdbx::slice(key, sizeof(key)),
			     mdbx::slice::invalid());

    *present = found(val);
    if (!*present)
	return true;
    if (!lz4_unwrap_payload((const uint8_t *) val.data(), val.size(),
			    rscratch, raw, raw_len)) {
	errlog("MDBX: Cannot decompress a large value of object %lld\n",
	       (long long) rowid);
	return false;
    }

    BinReader r(raw, raw_len);
    BinLoader load = loader_for(db);

    if (!bin_decode_var(r, &load, out)) {
	errlog("MDBX: Bad large value of object %lld\n", (long long) rowid);
	return false;
    }
    if (!r.eof()) {
	free_var(*out);
	errlog("MDBX: Bad large value of object %lld\n", (long long) rowid);
	return false;
    }
    return true;
}

/* Gives object O, stored as ROWID, the property values in its record in
 * `propvals' (the LEN bytes at DATA).  With SKIP_LARGE, the values in
 * `largevals' are left as values of type TYPE_UNLOADED.
 */
bool
MdbxStore::decode_propvals_blob(PagedDatabase& db, mdbx::txn& tx, Object *o,
				int64_t rowid, const uint8_t *data, size_t len,
				bool skip_large)
{
    std::vector<std::pair<Object *, int> > layout;
    BinLoader load = loader_for(db);
    BinReader r(data, len);
    uint64_t stored_hash, expected_hash;
    uint8_t version, flags;
    Objid owner = NOTHING;
    short perms = 0;
    uint32_t nval, i;

    if (!r.u8(&version)
	|| version != (fork ? FORK_PV_BLOB_VERSION : PV_BLOB_VERSION)
	|| !r.u8(&flags) || !r.u32(&nval) || !r.u64(&stored_hash)) {
	errlog("MDBX: Bad property values record for object %lld\n",
	       (long long) rowid);
	return false;
    }

    /* The values belong to the slots they were written for. */
    db.get_property_layout(o, layout);
    expected_hash = db.property_layout_hash(o, rowid, layout);
    if (nval != layout.size() || stored_hash != expected_hash) {
	errlog("MDBX: The stored property values of object %lld are not for "
	       "its properties (%u values for %u properties)\n",
	       (long long) rowid, nval, (unsigned) layout.size());
	return false;
    }

    o->nval = nval;
    o->propval = nval ? (Pval *) mymalloc(nval * sizeof(Pval), M_PVAL) : 0;

    for (i = 0; i < nval; i++) {
	Pval *slot = &o->propval[i];
	uint8_t hdr;

	if (!r.u8(&hdr))
	    break;
	if ((hdr & PV_HDR_OWNER) && !read_objid(r, &owner))
	    break;
	if (hdr & PV_HDR_PERMS) {
	    uint16_t p;

	    if (!r.u16(&p))
		break;
	    perms = (short) p;
	}
	slot->owner = owner;
	slot->perms = perms;
	slot->cache = 0;

	if (hdr & PV_HDR_CLEAR)
	    slot->var = clear;
	else if (!(hdr & PV_HDR_EXTERNAL)) {
	    if (!bin_decode_var(r, &load, &slot->var))
		break;
	} else if (skip_large) {
	    slot->var.type = TYPE_UNLOADED;
	    slot->var.v.num = 0;
	    slot->cache = PV_EXTERNAL;
	} else {
	    Object *definer = layout[i].first;
	    bool present;

	    if (!read_large_slot(db, tx, rowid,
				 definer == o ? rowid : db.rowid_of(definer),
				 (uint32_t) layout[i].second, &slot->var,
				 &present))
		break;
	    if (!present) {
		errlog("MDBX: A large value of object %lld is missing\n",
		       (long long) rowid);
		break;
	    }
	    slot->cache = PV_EXTERNAL;
	}
    }

    if (i < nval || !r.eof()) {
	for (uint32_t k = 0; k < i; k++)
	    free_var(o->propval[k].var);
	if (o->propval)
	    myfree(o->propval, M_PVAL);
	o->propval = 0;
	o->nval = 0;
	errlog("MDBX: Bad property values for object %lld\n",
	       (long long) rowid);
	return false;
    }
    return true;
}

/* Every waif first exists without its values, so that values read from
 * then on can refer to it; with VALUES, reads those, once everything they
 * may refer to exists.
 */
bool
MdbxStore::load_waifs(PagedDatabase& db, mdbx::txn& tx, bool values)
{
    BinLoader load = loader_for(db);
    auto cur = tx.open_cursor(map.waifs);

    for (auto res = cur.to_first(false); res.done; res = cur.to_next(false)) {
	BinReader r((const uint8_t *) res.value.data(), res.value.size());
	std::vector<std::pair<std::string, Var> > props;
	int64_t id = (int64_t) slice_u64(res.key);
	Objid _class, owner;
	uint32_t n;
	bool ok = read_objid(r, &_class) && read_objid(r, &owner);

	if (ok && !values) {
	    db.load_register_waif(id, _class, owner);
	    continue;
	}
	ok = ok && r.len(&n) && r.remaining() >= n;
	for (uint32_t i = 0; ok && i < n; i++) {
	    Str name;
	    Var value;

	    ok = r.str_raw(&name);
	    if (!ok)
		break;
	    ok = bin_decode_var(r, &load, &value);
	    if (ok)
		props.push_back(std::make_pair(std::string(name.data(),
							   name.bytes()),
					       value));
	    free_str(name);
	}
	if (ok && !r.eof()) {
	    for (auto& p : props)
		free_var(p.second);
	    ok = false;
	} else if (!ok)
	    for (auto& p : props)
		free_var(p.second);
	if (!ok || !db.load_waif_props(id, std::move(props))) {
	    errlog("MDBX: Bad record for waif %lld\n", (long long) id);
	    return false;
	}
    }
    return true;
}

/* Loads the whole database into memory, as the SQLite store does: runtime
 * state first, then the permanent objects in order, then the anonymous
 * objects that turned out to be referenced.  Anonymous objects are given
 * temporary slots in the object table past the last permanent object
 * while loading.
 */
bool
MdbxStore::load_everything(PagedDatabase& db, bool lazy)
{
    std::vector<Object *> perm_objs;
    std::vector<int64_t> anon_rows;
    Objid last = -1;
    bool ok = true;

    try {
	mdbx::txn& tx = ensure_rtxn();
	int64_t v = -1;

	if (meta_get_i64(tx, "last_used_objid", &v))
	    last = (Objid) v;
	if (meta_get_i64(tx, "next_anon", &v))
	    db.set_next_anon(v);
	if (meta_get_i64(tx, "next_waif", &v))
	    db.set_next_waif(v);

	{
	    mdbx::slice us = tx.get(map.meta, mdbx::slice("users"),
				    mdbx::slice::invalid());
	    BinReader r((const uint8_t *) us.data(), found(us) ? us.size() : 0);
	    uint32_t nusers = 0;
	    bool good = found(us)
			&& (fork ? r.u32(&nusers) : r.len(&nusers))
			&& r.remaining() >= nusers;
	    Var users = new_list(good ? (Num) nusers : 0);

	    for (uint32_t i = 1; good && i <= nusers; i++) {
		Objid oid;

		if (read_objid(r, &oid))
		    users.v.list[i] = Var::new_obj(oid);
		else {
		    for (uint32_t k = i; k <= nusers; k++)
			users.v.list[k] = Var::new_int(0);
		    good = false;
		}
	    }
	    if (!good || !r.eof()) {
		free_var(users);
		errlog("MDBX: Missing or bad user list\n");
		end_read_tick();
		return false;
	    }
	    db.load_set_all_users(users);
	}

	/* The anonymous objects come after the permanent ones. */
	{
	    auto cur = tx.open_cursor(map.objects);
	    uint64_t first_anon = 1ULL << 63;

	    for (auto res = cur.lower_bound(u64_slice(first_anon), false);
		 res.done; res = cur.to_next(false))
		anon_rows.push_back(-decode_rowid(slice_u64(res.key)));
	    for (size_t i = 0; i < anon_rows.size(); i++)
		db.register_anon_slot(anon_rows[i], last + 1 + (Objid) i);
	}

	db.set_loading_io(true);
	db.load_begin_waifs();
	if (!fork)
	    ok = load_waifs(db, tx, false);

	static const char *const what[3] = {
	    "values pending finalization",
	    "forked and suspended tasks",
	    "list of formerly active connections"
	};
	for (uint64_t i = 0; ok && i < 3; i++) {
	    mdbx::slice s = tx.get(map.runtime, u64_slice(i),
				   mdbx::slice::invalid());

	    if (!found(s)) {
		errlog("MDBX: Missing runtime state\n");
		ok = false;
		break;
	    }
	    oklog("LOADING: Reading %s ...\n", what[i]);
	    if (!db.load_replay_runtime((int) i,
					std::string((const char *) s.data(),
						    s.size()))) {
		errlog("MDBX: Can't read %s\n", what[i]);
		ok = false;
	    }
	}

	if (ok) {
	    auto cur = tx.open_cursor(map.objects);

	    oklog("LOADING: Reading objects ...\n");
	    for (auto res = cur.to_first(false); ok && res.done;
		 res = cur.to_next(false)) {
		uint64_t k = slice_u64(res.key);

		if (k & (1ULL << 63))
		    break;	/* the anonymous objects */
		if ((int64_t) k > (int64_t) last) {
		    errlog("MDBX: Object #%lld is past the last used object "
			   "number #%" PRIdN "\n", (long long) k, last);
		    ok = false;
		    break;
		}

		Object *o = db.load_new_permanent_object((Objid) k);

		ok = decode_object_blob(db, o, (int64_t) k,
					(const uint8_t *) res.value.data(),
					res.value.size(), lazy);
		perm_objs.push_back(o);
		if (perm_objs.size() % 10000 == 0)
		    oklog("LOADING: Done reading %u objects ...\n",
			  (unsigned) perm_objs.size());
	    }
	    if (ok)
		db.load_pad_recycled(last);
	}

	/* The waifs' values, which may refer to anonymous objects. */
	if (ok && !fork)
	    ok = load_waifs(db, tx, true);

	if (ok && lazy) {
	    /* What the unloaded values refer to, without reading them. */
	    auto cur = tx.open_cursor(map.ref_pins);

	    for (auto res = cur.to_first(false); ok && res.done;
		 res = cur.to_next(false)) {
		BinReader r((const uint8_t *) res.value.data(),
			    res.value.size());
		uint64_t k = slice_u64(res.key);
		Object *o = k < (uint64_t) db.load_num_objects()
			    ? db.load_object_by_slot((Objid) k) : nullptr;

		ok = o != nullptr;
		for (int kind = 0; ok && kind < 2; kind++) {
		    uint32_t n;

		    ok = r.len(&n) && r.remaining() >= n;
		    for (uint32_t i = 0; ok && i < n; i++) {
			int64_t id;

			ok = r.sv64(&id);
			if (ok) {
			    Var ref = kind == 0 ? db.resolve_anon_id(id)
						: db.resolve_waif_id(id);

			    db.pin_refs_for_object(o, ref);
			    free_var(ref);
			}
		    }
		}
		if (!ok || !r.eof()) {
		    errlog("MDBX: Bad record of what the values of object "
			   "#%lld refer to\n", (long long) k);
		    ok = false;
		}
	    }
	} else if (ok) {
	    /* Now that every permanent object has its propdefs. */
	    for (Object *o : perm_objs) {
		uint64_t k = encode_rowid(o->id);
		mdbx::slice pv = tx.get(map.propvals, u64_slice(k),
					mdbx::slice::invalid());

		if (!found(pv)) {
		    errlog("MDBX: Missing property values for object #%"
			   PRIdN "\n", o->id);
		    ok = false;
		} else
		    ok = decode_propvals_blob(db, tx, o, o->id,
					      (const uint8_t *) pv.data(),
					      pv.size(), false);
		if (!ok)
		    break;
	    }
	}

	/* Anonymous objects, until no more turn out to be referenced. */
	std::vector<bool> anon_loaded(anon_rows.size(), false);
	size_t nanon = 0;
	for (bool progress = true; ok && progress; ) {
	    progress = false;
	    for (size_t i = 0; ok && i < anon_rows.size(); i++) {
		Object *o = db.load_object_by_slot(last + 1 + (Objid) i);

		if (anon_loaded[i] || !o)
		    continue;

		int64_t rowid = -anon_rows[i];
		uint64_t k = encode_rowid(rowid);
		mdbx::slice ob = tx.get(map.objects, u64_slice(k),
					mdbx::slice::invalid());
		mdbx::slice pv = tx.get(map.propvals, u64_slice(k),
					mdbx::slice::invalid());

		anon_loaded[i] = true;
		nanon++;
		progress = true;
		if (!found(ob) || !found(pv)) {
		    errlog("MDBX: Missing records for anonymous object %lld\n",
			   (long long) rowid);
		    ok = false;
		    break;
		}
		ok = decode_object_blob(db, o, rowid,
					(const uint8_t *) ob.data(), ob.size(),
					false)
		     && decode_propvals_blob(db, tx, o, rowid,
					     (const uint8_t *) pv.data(),
					     pv.size(), false);
	    }
	}
	if (ok)
	    oklog("LOADING: Done reading %u objects (%u anonymous) ...\n",
		  (unsigned) (perm_objs.size() + nanon), (unsigned) nanon);
	if (ok && nanon < anon_rows.size())
	    oklog("LOADING: Ignoring %u unreferenced anonymous objects\n",
		  (unsigned) (anon_rows.size() - nanon));

	db.set_loading_io(false);

	if (ok && !db.load_validate_hierarchies()) {
	    errlog("MDBX: Errors in object hierarchies.\n");
	    ok = false;
	}

	db.load_finish_waifs(ok);
	if (ok) {
	    db.finalize_loaded_anons(anon_rows, anon_loaded, last);
	    db.load_finish();
	}
	db.clear_anon_slots();
	end_read_tick();
	return ok;
    } catch (const std::exception& e) {
	errlog("MDBX: Loading the database: %s\n", e.what());
	db.set_loading_io(false);
	db.load_finish_waifs(false);
	db.clear_anon_slots();
	end_read_tick();
	return false;
    }
}

bool
MdbxStore::load_db(PagedDatabase& db, bool lazy)
{
    bin_number_too_large = false;

    bool ok = load_everything(db, lazy);

    if (!ok && bin_number_too_large)
	errlog("MDBX: The database holds an integer or object number that "
	       "this server, built with 32-bit integers, has no room for.\n");
    return ok;
}

bool
MdbxStore::fault_propvals(PagedDatabase& db, Object *o, int64_t rowid,
			  bool skip_large)
{
    try {
	mdbx::txn& tx = ensure_rtxn();
	uint64_t k = encode_rowid(rowid);
	mdbx::slice pv = tx.get(map.propvals, u64_slice(k),
				mdbx::slice::invalid());

	if (!found(pv)) {
	    errlog("MDBX: Missing property values for object %lld\n",
		   (long long) rowid);
	    return false;
	}
	return decode_propvals_blob(db, tx, o, rowid,
				    (const uint8_t *) pv.data(), pv.size(),
				    skip_large);
    } catch (const std::exception& e) {
	errlog("MDBX: Reading the property values of object %lld: %s\n",
	       (long long) rowid, e.what());
	return false;
    }
}

/* Reads the value of slot SLOT of O, which is stored as ROWID, into *OUT:
 * from `largevals' if it is there (*EXTERNAL), else from the object's
 * record in `propvals'.  A value that is large in memory need not be large
 * as it is stored.
 */
bool
MdbxStore::fault_single_value(PagedDatabase& db, Object *o, int64_t rowid,
			      int slot, Var *out, bool *external)
{
    std::vector<std::pair<Object *, int> > layout;

    *external = false;
    db.get_property_layout(o, layout);
    if ((size_t) slot >= layout.size() || layout.size() != o->nval)
	return false;

    try {
	mdbx::txn& tx = ensure_rtxn();
	Object *definer = layout[slot].first;

	if (!read_large_slot(db, tx, rowid,
			     definer == o ? rowid : db.rowid_of(definer),
			     (uint32_t) layout[slot].second, out, external))
	    return false;
	if (*external)
	    return true;

	uint64_t k = encode_rowid(rowid);
	mdbx::slice pv = tx.get(map.propvals, u64_slice(k),
				mdbx::slice::invalid());
	BinReader r((const uint8_t *) pv.data(), found(pv) ? pv.size() : 0);
	BinLoader load = loader_for(db);
	uint8_t version, flags;
	uint64_t hash;
	uint32_t nval;

	if (!found(pv) || !r.u8(&version) || version != PV_BLOB_VERSION
	    || !r.u8(&flags) || !r.u32(&nval) || !r.u64(&hash)
	    || (uint32_t) slot >= nval)
	    return false;
	for (uint32_t i = 0; i <= (uint32_t) slot; i++) {
	    uint8_t hdr;
	    int64_t owner;

	    if (!r.u8(&hdr) || ((hdr & PV_HDR_OWNER) && !r.sv64(&owner))
		|| ((hdr & PV_HDR_PERMS) && !r.skip(2)))
		return false;
	    if (i == (uint32_t) slot) {
		if (hdr & PV_HDR_EXTERNAL)
		    return false;	/* but it was not there */
		if (hdr & PV_HDR_CLEAR) {
		    *out = clear;
		    return true;
		}
		return bin_decode_var(r, &load, out);
	    }
	    if (!(hdr & (PV_HDR_CLEAR | PV_HDR_EXTERNAL)) && !bin_skip_var(r))
		return false;
	}
	return false;
    } catch (const std::exception& e) {
	errlog("MDBX: Reading property value %d of object %lld: %s\n",
	       slot, (long long) rowid, e.what());
	return false;
    }
}

/* Reads the stored source of verb INDEX of the object stored as ROWID. */
bool
MdbxStore::read_verb_source(int64_t rowid, int index, std::string *source,
			    bool *written)
{
    try {
	mdbx::txn& tx = ensure_rtxn();
	uint8_t key[12];

	make_verb_key(rowid, (uint32_t) index, key);

	mdbx::slice val = tx.get(map.verbs, mdbx::slice(key, sizeof(key)),
				 mdbx::slice::invalid());
	BinReader r((const uint8_t *) val.data(), found(val) ? val.size() : 0);
	uint8_t flags;
	uint32_t len;

	if (!found(val) || !r.u8(&flags) || !r.u32(&len)
	    || r.remaining() < len) {
	    errlog("MDBX: Cannot read the code of verb %d of object %lld\n",
		   index, (long long) rowid);
	    return false;
	}
	source->assign((const char *) r.cur(), len);
	*written = (flags & VERB_FLAG_WRITTEN) != 0;
	return true;
    } catch (const std::exception& e) {
	errlog("MDBX: Reading verb %d of object %lld: %s\n",
	       index, (long long) rowid, e.what());
	return false;
    }
}

/* The program of verb INDEX of O, which is stored as ROWID: the compiled
 * program that is stored with the source if this server can run it,
 * otherwise compiled from the source.
 */
bool
MdbxStore::load_verb_program(PagedDatabase& db, Object *o, int64_t rowid,
			     int index, Program **out)
{
    (void) o;
    try {
	mdbx::txn& tx = ensure_rtxn();
	uint8_t key[12];

	make_verb_key(rowid, (uint32_t) index, key);

	mdbx::slice val = tx.get(map.verbs, mdbx::slice(key, sizeof(key)),
				 mdbx::slice::invalid());
	BinReader r((const uint8_t *) val.data(), found(val) ? val.size() : 0);
	uint8_t flags;
	uint32_t len;

	if (!found(val) || !r.u8(&flags) || !r.u32(&len)
	    || r.remaining() < len) {
	    errlog("MDBX: Cannot read the code of verb %d of object %lld\n",
		   index, (long long) rowid);
	    return false;
	}

	const char *source = (const char *) r.cur();
	bool written = (flags & VERB_FLAG_WRITTEN) != 0;
	uint64_t stamp;

	r.skip(len);
	if ((flags & VERB_FLAG_BYTECODE) && !fork && r.u64(&stamp)
	    && stamp == bytecode_stamp) {
	    Program *program = nullptr;

	    if (bin_decode_program(r, source, len, written, &program)) {
		if (r.eof()) {
		    *out = program;
		    return true;
		}
		free_program(program);
	    }
	}

	/* The source is copied: compiling may read from the database. */
	Program *program = db.load_compile_source(std::string(source, len),
						  written, (Objid) rowid,
						  index);

	if (!program) {
	    errlog("MDBX: Unparsable program for verb %d of object %lld\n",
		   index, (long long) rowid);
	    return false;
	}
	*out = program;
	return true;
    } catch (const std::exception& e) {
	errlog("MDBX: Loading verb %d of object %lld: %s\n",
	       index, (long long) rowid, e.what());
	return false;
    }
}


/*********** Writing (may run on the writer thread) ***********/

/* Appends the start of a property value slot: its header byte and what
 * that says follows.
 */
static void
put_slot_header(BinWriter& w, uint8_t hdr, Objid owner, short perms,
		Objid *prev_owner, short *prev_perms)
{
    if (owner != *prev_owner)
	hdr |= PV_HDR_OWNER;
    if (perms != *prev_perms)
	hdr |= PV_HDR_PERMS;
    w.u8(hdr);
    if (hdr & PV_HDR_OWNER)
	w.sv64(owner);
    if (hdr & PV_HDR_PERMS)
	w.u16((uint16_t) perms);
    *prev_owner = owner;
    *prev_perms = perms;
}

/* Makes the stored property values that are owned by one of GONE
 * ownerless (see PagedDatabase::note_owner_gone()): rewrites the records
 * in `propvals' that have any.
 */
void
MdbxStore::fix_owners(mdbx::txn_managed& tx, const std::vector<Objid>& gone,
		      size_t *bytes)
{
    std::vector<std::pair<uint64_t, std::vector<uint8_t> > > rewritten;
    auto is_gone = [&gone](int64_t owner) {
	return std::find(gone.begin(), gone.end(), (Objid) owner) != gone.end();
    };
    auto cur = tx.open_cursor(map.propvals);

    for (auto res = cur.to_first(false); res.done; res = cur.to_next(false)) {
	BinReader r((const uint8_t *) res.value.data(), res.value.size());
	std::vector<uint8_t> buf;
	BinWriter w(buf);
	uint8_t version, flags;
	uint64_t hash;
	uint32_t nval;
	int64_t owner = NOTHING;
	Objid new_owner = NOTHING;
	short perms = 0, new_perms = 0;
	bool changed = false, ok;

	ok = r.u8(&version) && version == PV_BLOB_VERSION && r.u8(&flags)
	     && r.u32(&nval) && r.u64(&hash);
	if (ok) {
	    w.u8(version);
	    w.u8(flags);
	    w.u32(nval);
	    w.u64(hash);
	}
	for (uint32_t i = 0; ok && i < nval; i++) {
	    uint8_t hdr;
	    uint16_t p;

	    ok = r.u8(&hdr) && (!(hdr & PV_HDR_OWNER) || r.sv64(&owner));
	    if (ok && (hdr & PV_HDR_PERMS)) {
		ok = r.u16(&p);
		perms = (short) p;
	    }
	    if (!ok)
		break;
	    if (is_gone(owner)) {
		owner = NOTHING;
		changed = true;
	    }
	    put_slot_header(w, hdr & (PV_HDR_CLEAR | PV_HDR_EXTERNAL),
			    (Objid) owner, perms, &new_owner, &new_perms);
	    if (!(hdr & (PV_HDR_CLEAR | PV_HDR_EXTERNAL))) {
		const uint8_t *start = r.cur();

		ok = bin_skip_var(r);
		if (ok)
		    w.bytes(start, (size_t) (r.cur() - start));
	    }
	}
	if (!ok)
	    throw std::runtime_error("bad property values record");
	if (changed)
	    rewritten.push_back(std::make_pair(slice_u64(res.key),
					       std::move(buf)));
    }
    for (auto& rw : rewritten) {
	tx.upsert(map.propvals, u64_slice(rw.first),
		  mdbx::slice(rw.second.data(), rw.second.size()));
	*bytes += rw.second.size();
    }
}

/* Runs batch B as one transaction, recording the outcome in B.  A failed
 * transaction leaves the database as it was.
 */
bool
MdbxStore::run_batch_impl(DbBatch& b)
{
    double t0 = now_seconds();
    size_t total_bytes = 0;
    BinEncodeInfo info;
    BinRefs refs;

    refs.anon = &b.anon_refs;
    refs.waif = &b.waif_refs;
    b.encode_seconds = 0;
    b.error.clear();

    try {
	auto tx = env.start_write();

	if (b.full) {
	    tx.clear_map(map.meta);
	    tx.clear_map(map.runtime);
	    tx.clear_map(map.objects);
	    tx.clear_map(map.propvals);
	    tx.clear_map(map.largevals);
	    tx.clear_map(map.verbs);
	    tx.clear_map(map.waifs);
	    tx.clear_map(map.ref_pins);
	}

	if (b.write_runtime)
	    for (uint64_t i = 0; i < 3; i++) {
		tx.upsert(map.runtime, u64_slice(i),
			  mdbx::slice(b.runtime[i].data(),
				      b.runtime[i].size()));
		total_bytes += b.runtime[i].size();
	    }

	/* Before any record of this batch is written: its owners are
	 * current.
	 */
	if (!b.owner_fixups.empty() && !b.full)
	    fix_owners(tx, b.owner_fixups, &total_bytes);

	for (const DbBatch::Delete& d : b.deletes) {
	    uint64_t k = encode_rowid(d.rowid);
	    uint8_t prefix[8];

	    put_be64(prefix, k);
	    if (d.parts & FlatFileDatabase::CH_OBJECT)
		tx.erase(map.objects, u64_slice(k));
	    if (d.parts & FlatFileDatabase::CH_VERBS)
		delete_prefix(tx, map.verbs, prefix, sizeof(prefix));
	    /* (The propdefs are in the object's record.) */
	    if (d.parts & FlatFileDatabase::CH_PROPVALS) {
		tx.erase(map.propvals, u64_slice(k));
		tx.erase(map.ref_pins, u64_slice(k));
		delete_prefix(tx, map.largevals, prefix, sizeof(prefix));
	    }
	}

	for (const DbBatch::ObjRow& r : b.objs) {
	    BinWriter w(wbuf);
	    uint64_t k = encode_rowid(r.id);

	    w.clear();
	    w.i32(r.flags);
	    w.sv64(r.owner);
	    w.sv64(r.location);
	    w.str_raw(r.name);
	    encode_obj_list(w, r.contents);
	    encode_obj_list(w, r.parents);
	    encode_obj_list(w, r.children);
	    bin_encode_var(w, r.last_move, refs, &info);

	    w.len((uint32_t) r.propdefs.size());
	    for (Str s : r.propdefs)
		w.str_raw(s);

	    w.len((uint32_t) r.verbmeta.size());
	    for (const auto& vm : r.verbmeta) {
		w.str_raw(vm.names);
		w.sv64(vm.owner);
		w.u16((uint16_t) ((vm.flags & ~ARGSPEC_BITS)
				  | ((vm.dobj & OBJMASK) << DOBJSHIFT)
				  | ((vm.iobj & OBJMASK) << IOBJSHIFT)));
		w.u16((uint16_t) vm.prep);
		w.u8(vm.has_code ? 1 : 0);
	    }

	    tx.upsert(map.objects, u64_slice(k),
		      mdbx::slice(w.data(), w.size()));
	    total_bytes += w.size();
	}

	for (const DbBatch::VerbRow& r : b.verbs) {
	    BinWriter w(wbuf);
	    uint8_t key[12];

	    make_verb_key(r.object, (uint32_t) r.idx, key);
	    if (!r.has_code) {
		tx.erase(map.verbs, mdbx::slice(key, sizeof(key)));
		continue;
	    }
	    w.clear();
	    w.u8((r.written ? VERB_FLAG_WRITTEN : 0)
		 | (r.prog ? VERB_FLAG_BYTECODE : 0));
	    w.u32((uint32_t) r.code.size());
	    w.bytes(r.code.data(), r.code.size());
	    if (r.prog) {
		double te0 = now_seconds();

		w.u64(bytecode_stamp);
		bin_encode_program(w, r.prog);
		b.encode_seconds += now_seconds() - te0;
	    }
	    tx.upsert(map.verbs, mdbx::slice(key, sizeof(key)),
		      mdbx::slice(w.data(), w.size()));
	    total_bytes += w.size();
	}

	bool compress = b.recompress_largevals ? b.target_compress
					       : compress_pref.load();

	for (DbBatch::PropvalPack& pack : b.packed_propvals) {
	    double te0 = now_seconds();
	    uint64_t k = encode_rowid(pack.object);
	    BinWriter pw(wbuf);
	    Objid prev_owner = NOTHING;
	    short prev_perms = 0;
	    std::vector<int64_t> anons, waifs;
	    /* Is there a record in `largevals' for the slot to get rid of? */
	    auto drop_large = [&](const DbBatch::PackedSlot& ps) {
		if (ps.slot_dirty && !pack.replace_all_large && !b.full) {
		    uint8_t key[20];

		    make_large_key(pack.object, ps.definer, ps.propdef_idx,
				   key);
		    tx.erase(map.largevals, mdbx::slice(key, sizeof(key)));
		}
	    };

	    if (pack.replace_all_large && !b.full) {
		uint8_t prefix[8];

		put_be64(prefix, k);
		delete_prefix(tx, map.largevals, prefix, sizeof(prefix));
	    }

	    pw.clear();
	    pw.u8(PV_BLOB_VERSION);
	    pw.u8(0);
	    pw.u32((uint32_t) pack.slots.size());
	    pw.u64(pack.layout_hash);

	    for (DbBatch::PackedSlot& ps : pack.slots) {
		if (ps.external_unchanged) {
		    put_slot_header(pw, PV_HDR_EXTERNAL, ps.owner, ps.perms,
				    &prev_owner, &prev_perms);
		    continue;
		}
		if (ps.value.type == TYPE_CLEAR) {
		    put_slot_header(pw, PV_HDR_CLEAR, ps.owner, ps.perms,
				    &prev_owner, &prev_perms);
		    drop_large(ps);
		    continue;
		}

		BinWriter vw(vbuf);

		vw.clear();
		info.clear_refs();
		bin_encode_var(vw, ps.value, refs, &info);
		anons.insert(anons.end(), info.anon_ids.begin(),
			     info.anon_ids.end());
		waifs.insert(waifs.end(), info.waif_ids.begin(),
			     info.waif_ids.end());

		/* A large value goes on its own, unless it refers to
		 * anonymous objects or waifs (see `ref_pins').
		 */
		if (pack.object >= 0 && !info.has_refs()
		    && (is_strlike(ps.value) || ps.value.type == TYPE_LIST
			|| ps.value.type == TYPE_MAP)
		    && (long) vw.size() > large_threshold) {
		    uint8_t key[20];

		    put_slot_header(pw, PV_HDR_EXTERNAL, ps.owner, ps.perms,
				    &prev_owner, &prev_perms);
		    lz4_wrap_payload(vw.data(), vw.size(), cbuf, compress);
		    make_large_key(pack.object, ps.definer, ps.propdef_idx,
				   key);
		    tx.upsert(map.largevals, mdbx::slice(key, sizeof(key)),
			      mdbx::slice(cbuf.data(), cbuf.size()));
		    total_bytes += cbuf.size();
		    ps.wrote_external = true;
		} else {
		    put_slot_header(pw, 0, ps.owner, ps.perms,
				    &prev_owner, &prev_perms);
		    pw.bytes(vw.data(), vw.size());
		    drop_large(ps);
		}
	    }
	    b.encode_seconds += now_seconds() - te0;

	    tx.upsert(map.propvals, u64_slice(k),
		      mdbx::slice(pw.data(), pw.size()));
	    total_bytes += pw.size();

	    if (pack.object < 0)
		continue;
	    if (anons.empty() && waifs.empty()) {
		if (!b.full)
		    tx.erase(map.ref_pins, u64_slice(k));
	    } else {
		BinWriter rw(vbuf);

		rw.clear();
		for (std::vector<int64_t> *ids : { &anons, &waifs }) {
		    std::sort(ids->begin(), ids->end());
		    ids->erase(std::unique(ids->begin(), ids->end()),
			       ids->end());
		    rw.len((uint32_t) ids->size());
		    for (int64_t id : *ids)
			rw.sv64(id);
		}
		tx.upsert(map.ref_pins, u64_slice(k),
			  mdbx::slice(rw.data(), rw.size()));
		total_bytes += rw.size();
	    }
	}

	for (int64_t id : b.waif_deletes)
	    tx.erase(map.waifs, u64_slice((uint64_t) id));

	for (const DbBatch::WaifRow& r : b.waifs) {
	    double te0 = now_seconds();
	    BinWriter w(wbuf);

	    w.clear();
	    w.sv64(r._class);
	    w.sv64(r.owner);
	    w.len((uint32_t) r.props.size());
	    for (auto& p : r.props) {
		w.str_raw(p.first);
		bin_encode_var(w, p.second, refs, &info);
	    }
	    b.encode_seconds += now_seconds() - te0;
	    tx.upsert(map.waifs, u64_slice((uint64_t) r.id),
		      mdbx::slice(w.data(), w.size()));
	    total_bytes += w.size();
	}

	/* A change of $server_options.db_compress: the large values that
	 * are stored the other way are rewritten, here on the writer
	 * thread, without decoding them.
	 */
	if (b.recompress_largevals) {
	    std::vector<std::array<uint8_t, 20> > keys;
	    {
		auto cur = tx.open_cursor(map.largevals);

		for (auto res = cur.to_first(false); res.done;
		     res = cur.to_next(false))
		    if (res.key.size() == 20 && res.value.size() >= 1
			&& (((const uint8_t *) res.value.data())[0] != 0)
			   != b.target_compress) {
			std::array<uint8_t, 20> key;

			memcpy(key.data(), res.key.data(), 20);
			keys.push_back(key);
		    }
	    }
	    for (const auto& key : keys) {
		mdbx::slice ks(key.data(), 20);
		mdbx::slice val = tx.get(map.largevals, ks,
					 mdbx::slice::invalid());
		const uint8_t *raw = nullptr;
		size_t raw_len = 0;

		if (!found(val)
		    || !lz4_unwrap_payload((const uint8_t *) val.data(),
					   val.size(), vbuf, raw, raw_len))
		    continue;
		lz4_wrap_payload(raw, raw_len, cbuf, b.target_compress);
		if (cbuf[0] != ((const uint8_t *) val.data())[0]) {
		    tx.upsert(map.largevals, ks,
			      mdbx::slice(cbuf.data(), cbuf.size()));
		    total_bytes += cbuf.size();
		}
	    }
	}

	if (b.write_meta) {
	    auto put_i64 = [&](const char *key, int64_t val) {
		tx.upsert(map.meta, mdbx::slice(key),
			  mdbx::slice(&val, sizeof(val)));
	    };

	    put_i64("format_version", FORMAT_VERSION);
	    tx.upsert(map.meta, mdbx::slice("codec"), mdbx::slice(CODEC_NAME));
	    tx.upsert(map.meta, mdbx::slice("server"),
		      mdbx::slice(SERVER_NAME));
	    put_i64("int_bytes", (int64_t) sizeof(Num));
	    put_i64("compress", compress ? 1 : 0);
	    for (const auto& m : b.meta_int)
		put_i64(m.first.c_str(), m.second);
	    if (b.meta_users.type == TYPE_LIST) {
		BinWriter w(wbuf);
		uint32_t n = (uint32_t) b.meta_users.v.list[0].v.num;

		w.clear();
		w.len(n);
		for (uint32_t i = 1; i <= n; i++)
		    w.sv64(b.meta_users.v.list[i].v.obj);
		tx.upsert(map.meta, mdbx::slice("users"),
			  mdbx::slice(w.data(), w.size()));
		total_bytes += w.size();
	    }
	}

	tx.commit();
	if (b.checkpoint)
	    env.sync_to_disk(true, false);
	b.ok = true;
    } catch (const std::exception& e) {
	b.ok = false;
	b.error = e.what();
    }
    b.unencodable = info.unencodable;
    b.bytes = total_bytes;
    b.write_seconds = now_seconds() - t0;
    return b.ok;
}

bool
MdbxStore::run_batch(DbBatch& b)
{
    return run_batch_impl(b);
}

bool
MdbxStore::run_batch_init(DbBatch& b)
{
    return run_batch_impl(b);
}


/*********** Auditing ***********/

static bool
slice_eq(mdbx::slice a, mdbx::slice b)
{
    return a.size() == b.size()
	   && (a.size() == 0 || memcmp(a.data(), b.data(), a.size()) == 0);
}

/* The same verb: a compiled program may be stored with one and not the
 * other.
 */
static bool
verb_eq(mdbx::slice a, mdbx::slice b)
{
    BinReader ra((const uint8_t *) a.data(), a.size());
    BinReader rb((const uint8_t *) b.data(), b.size());
    uint8_t fa, fb;
    uint32_t la, lb;

    return ra.u8(&fa) && ra.u32(&la) && ra.remaining() >= la
	   && rb.u8(&fb) && rb.u32(&lb) && rb.remaining() >= lb
	   && (fa & VERB_FLAG_WRITTEN) == (fb & VERB_FLAG_WRITTEN)
	   && la == lb && (la == 0 || memcmp(ra.cur(), rb.cur(), la) == 0);
}

/* The same large value: one may be compressed and not the other. */
static bool
large_eq(mdbx::slice a, mdbx::slice b)
{
    std::vector<uint8_t> sa, sb;
    const uint8_t *pa = nullptr, *pb = nullptr;
    size_t la = 0, lb = 0;

    return lz4_unwrap_payload((const uint8_t *) a.data(), a.size(), sa, pa, la)
	   && lz4_unwrap_payload((const uint8_t *) b.data(), b.size(), sb, pb,
				 lb)
	   && la == lb && (la == 0 || memcmp(pa, pb, la) == 0);
}

/* Checks that the database (at LIVE_PATH, and open here) matches
 * FULL_BATCH, a full rewrite of the in-memory database, by writing that to
 * a scratch database next to it.  Records of anonymous objects and waifs
 * that are no longer referenced may remain in the live database (until
 * they are freed), so only those are allowed to differ.  There must be no
 * batch in flight.
 */
bool
MdbxStore::audit_compare(PagedDatabase& db, const char *live_path,
			 DbBatch& full_batch)
{
    std::string scratch_path = std::string(live_path) + ".#audit#";
    MdbxStore scratch;
    std::string err;
    bool ok;

    (void) db;
    scratch.set_compression_pref(compress_pref.load());
    scratch.large_threshold = large_threshold;
    scratch.durability_mode = mdbx::env::durability::whole_fragile;
    scratch.remove_files(scratch_path);
    if (!scratch.open_reader(scratch_path.c_str(), true, false, err)
	|| !scratch.create_schema(err)) {
	errlog("MDBX: AUDIT: cannot create a scratch database: %s\n",
	       err.c_str());
	scratch.close_reader();
	scratch.remove_files(scratch_path);
	return false;
    }

    ok = scratch.run_batch_init(full_batch);
    if (!ok)
	errlog("MDBX: AUDIT: writing the scratch database: %s\n",
	       full_batch.error.c_str());

    if (ok) {
	try {
	    /* The main thread has one read transaction per database. */
	    end_read_tick();

	    mdbx::txn& ltx = ensure_rtxn();
	    mdbx::txn& stx = scratch.ensure_rtxn();

	    enum { EXACT, VERB, LARGE };
	    enum { NO_EXTRA, EXTRA_ANON_U64, EXTRA_ANON_BE, EXTRA_ANY };
	    auto compare = [&](const char *name, mdbx::map_handle lmap,
			       mdbx::map_handle smap, int how, int extra) {
		int diffs = 0;

		/* What should be there is, and is the same. */
		{
		    auto cur = stx.open_cursor(smap);

		    for (auto res = cur.to_first(false); res.done;
			 res = cur.to_next(false)) {
			mdbx::slice lv = ltx.get(lmap, res.key,
						 mdbx::slice::invalid());

			if (!found(lv)
			    || !(how == VERB ? verb_eq(res.value, lv)
				 : how == LARGE ? large_eq(res.value, lv)
				 : slice_eq(res.value, lv)))
			    if (diffs++ < 5)
				errlog("MDBX: AUDIT: a record in %s is %s\n",
				       name,
				       found(lv) ? "different" : "missing");
		    }
		}
		/* Nothing else is, except what is allowed to remain. */
		if (extra != EXTRA_ANY) {
		    auto cur = ltx.open_cursor(lmap);

		    for (auto res = cur.to_first(false); res.done;
			 res = cur.to_next(false)) {
			const uint8_t *k = (const uint8_t *) res.key.data();

			if (extra == EXTRA_ANON_U64
			    && (slice_u64(res.key) & (1ULL << 63)))
			    continue;
			if (extra == EXTRA_ANON_BE && res.key.size() >= 8
			    && (k[0] & 0x80))
			    continue;
			if (!found(stx.get(smap, res.key,
					   mdbx::slice::invalid())))
			    if (diffs++ < 5)
				errlog("MDBX: AUDIT: an extra record in %s\n",
				       name);
		    }
		}
		return diffs == 0;
	    };

	    /* (All of them, so that all that differs is logged.) */
	    bool same[] = {
		compare("meta", map.meta, scratch.map.meta, EXACT, NO_EXTRA),
		compare("runtime", map.runtime, scratch.map.runtime, EXACT,
			NO_EXTRA),
		compare("objects", map.objects, scratch.map.objects, EXACT,
			EXTRA_ANON_U64),
		compare("propvals", map.propvals, scratch.map.propvals, EXACT,
			EXTRA_ANON_U64),
		compare("largevals", map.largevals, scratch.map.largevals,
			LARGE, EXTRA_ANON_BE),
		compare("verbs", map.verbs, scratch.map.verbs, VERB,
			EXTRA_ANON_BE),
		compare("waifs", map.waifs, scratch.map.waifs, EXACT,
			EXTRA_ANY),
		compare("ref_pins", map.ref_pins, scratch.map.ref_pins, EXACT,
			NO_EXTRA),
	    };

	    for (bool s : same)
		ok = ok && s;
	    end_read_tick();
	} catch (const std::exception& e) {
	    errlog("MDBX: AUDIT: %s\n", e.what());
	    ok = false;
	}
    }

    scratch.close_reader();
    scratch.remove_files(scratch_path);
    return ok;
}

#endif /* MDBX_FOUND */
