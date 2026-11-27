/*****************************************************************************
 * The SQLite database backend: connections, schema, the value codec,
 * loading, and running batches.  See sqlite_db.h.
 *
 * Everything under "Writing" may run on the writer thread: it uses only
 * the batch and its connection, and does not log, allocate through
 * mymalloc() or touch reference counts.
 *****************************************************************************/

#include "config.h"

#ifdef SQLITE3_FOUND

#include <time.h>

#include <map>
#include <string>
#include <vector>

#include <string.h>
#include <strings.h>

#include "color.h"
#include "dbio.h"
#include "list.h"
#include "log.h"
#include "map.h"
#include "numbers.h"
#include "server.h"
#include "sqlite_db.h"
#include "storage.h"
#include "str_intern.h"
#include "utils.h"
#include "version.h"
#include "waif.h"

/* Schema version 1 had no propvals.has_anon and could hold lists and maps
 * as JSON.  Version 2 is the stunt fork's version of what was version 3
 * here, without last_move: its databases use that server's type codes
 * and database versions (see stunt_fork_db_version()), and the text in
 * its runtime table does too.  Version 3
 * stored waifs inside the values that refer to them, numbered in the order
 * a full rewrite reaches them (as the text format does); version 4 gives
 * them rows of their own.  Databases in versions 1, 2 and 3 are loaded in
 * full and rewritten.  Versions 3 and up have "server" = "toaststunt" in their
 * meta table.
 */
const int SqliteDatabase::schema_version = 4;

/* The value codec.  Lists and maps were first stored as JSON ("json-1");
 * now they are stored in the binary format below ("bin-1").  The two can
 * be told apart by their first byte, so a database may contain both.
 */
const char *const SqliteDatabase::codec_name = "bin-1";
static const char *old_codec_name = "json-1";
static const unsigned char BIN_V1 = 0x01;	/* JSON starts with [ or { */

/* Verb permission bits that hold the dobj and iobj argument specs. */
#define ARGSPEC_BITS ((OBJMASK << DOBJSHIFT) | (OBJMASK << IOBJSHIFT))

static double
now_seconds(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}


/*********** Connections and statements ***********/

bool
SqlConn::open(const char *path, bool create)
{
    int flags = SQLITE_OPEN_READWRITE | (create ? SQLITE_OPEN_CREATE : 0);

    error.clear();
    if (sqlite3_open_v2(path, &h, flags, nullptr) != SQLITE_OK) {
	error = std::string("cannot open ") + path + ": "
		+ (h ? sqlite3_errmsg(h) : "out of memory");
	close();
	return false;
    }
    sqlite3_busy_timeout(h, 5000);
    if (!exec("PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL;")) {
	close();
	return false;
    }
    return true;
}

void
SqlConn::close(void)
{
    for (auto& s : stmts)
	sqlite3_finalize(s.second);
    stmts.clear();
    busy.clear();
    if (h) {
	sqlite3_close(h);
	h = nullptr;
    }
}

void
SqlConn::fail(const char *what)
{
    if (error.empty())
	error = std::string(what) + ": "
		+ (h ? sqlite3_errmsg(h) : "database not open");
}

bool
SqlConn::exec(const char *sql)
{
    char *msg = nullptr;

    if (sqlite3_exec(h, sql, nullptr, nullptr, &msg) != SQLITE_OK) {
	if (error.empty())
	    error = std::string("executing `") + std::string(sql).substr(0, 60)
		    + "': " + (msg ? msg : sqlite3_errmsg(h));
	sqlite3_free(msg);
	return false;
    }
    return true;
}

Stmt::Stmt(SqlConn& conn, const char *sql)
    : c(conn), st(nullptr), owned(false)
{
    auto it = c.stmts.find(sql);

    if (it != c.stmts.end() && !c.busy.count(it->second))
	st = it->second;
    else {
	if (sqlite3_prepare_v2(c.h, sql, -1, &st, nullptr) != SQLITE_OK) {
	    c.fail("preparing a statement");
	    st = nullptr;
	    return;
	}
	if (it == c.stmts.end())
	    c.stmts[sql] = st;
	else
	    owned = true;	/* the cached one is in use */
    }
    if (!owned)
	c.busy.insert(st);
}

Stmt::~Stmt()
{
    if (!st)
	return;
    if (owned)
	sqlite3_finalize(st);
    else {
	sqlite3_reset(st);
	sqlite3_clear_bindings(st);
	c.busy.erase(st);
    }
}

bool
Stmt::done(void)
{
    int rc = step();

    if (st)
	sqlite3_reset(st);
    if (rc != SQLITE_DONE) {
	c.fail("executing a statement");
	return false;
    }
    return true;
}


/*********** Schema ***********/

bool
SqliteDatabase::create_schema(SqlConn& c)
{
    return c.exec(
	"CREATE TABLE meta ("
	"  key TEXT PRIMARY KEY,"
	"  value);"
	"CREATE TABLE runtime ("
	"  id INTEGER PRIMARY KEY CHECK (id = 1),"
	"  pending_finalization BLOB NOT NULL,"
	"  task_queue BLOB NOT NULL,"
	"  connections BLOB NOT NULL);"
	"CREATE TABLE objects ("
	"  id INTEGER PRIMARY KEY,"
	"  name BLOB NOT NULL,"
	"  flags INTEGER NOT NULL,"
	"  owner INTEGER NOT NULL,"
	"  location INTEGER NOT NULL,"
	"  last_move TEXT,"
	"  contents TEXT NOT NULL,"
	"  parents TEXT NOT NULL,"
	"  children TEXT NOT NULL);"
	"CREATE TABLE propdefs ("
	"  object INTEGER NOT NULL,"
	"  idx INTEGER NOT NULL,"
	"  name BLOB NOT NULL,"
	"  PRIMARY KEY (object, idx));"
	"CREATE TABLE verbs ("
	"  object INTEGER NOT NULL,"
	"  idx INTEGER NOT NULL,"
	"  names BLOB NOT NULL,"
	"  owner INTEGER NOT NULL,"
	"  flags INTEGER NOT NULL,"
	"  dobj INTEGER NOT NULL,"
	"  prep INTEGER NOT NULL,"
	"  iobj INTEGER NOT NULL,"
	"  code BLOB,"
	/* Is `code' the text as it was written (1), or rebuilt from
	 * the program (0)?  The last column: ALTER TABLE adds it there
	 * to a database from before DBV_Source.
	 */
	"  written INTEGER NOT NULL DEFAULT 0,"
	"  PRIMARY KEY (object, idx));"
	"CREATE TABLE propvals ("
	"  object INTEGER NOT NULL,"
	"  definer INTEGER NOT NULL,"
	"  name BLOB NOT NULL,"
	"  owner INTEGER NOT NULL,"
	"  perms INTEGER NOT NULL,"
	"  type INTEGER NOT NULL,"
	"  value,"
	"  has_anon INTEGER NOT NULL DEFAULT 0,"
	"  has_waif INTEGER NOT NULL DEFAULT 0,"
	"  PRIMARY KEY (object, definer, name));"
	/* The values that refer to anonymous objects, and to waifs. */
	"CREATE INDEX propvals_anon ON propvals (object) WHERE has_anon;"
	"CREATE INDEX propvals_waif ON propvals (object) WHERE has_waif;"
	/* PROPS: alternating property names and values, as a list. */
	"CREATE TABLE waifs ("
	"  id INTEGER PRIMARY KEY,"
	"  class INTEGER NOT NULL,"
	"  owner INTEGER NOT NULL,"
	"  props BLOB NOT NULL);");
}

sqlite3_int64
SqliteDatabase::meta_int(const char *key, sqlite3_int64 dflt)
{
    Stmt s(conn, "SELECT value FROM meta WHERE key = ?");

    s.bind_text(1, key);
    if (s.step() == SQLITE_ROW)
	return s.col_int(0);
    return dflt;
}

/* Checks that we can read the database on `conn'.  *OLD_FORMAT is set if
 * it is in an older format, which has to be rewritten.
 */
bool
SqliteDatabase::check_schema(bool *old_format)
{
    Stmt s(conn, "SELECT value FROM meta WHERE key = 'codec'");
    std::string codec;
    sqlite3_int64 version = meta_int("schema_version", -1);

    stunt_fork = version == 2;
    if (version != schema_version && version != 1 && version != 2
	&& version != 3) {
	errlog("SQLITE: Unsupported schema version %lld (expected %d)\n",
	       (long long) version, schema_version);
	return false;
    }
    *old_format = version != schema_version;
    positional_waifs = *old_format;	/* see read_waif() */
    if (s.step() == SQLITE_ROW)
	codec = s.col_blob(0);
    if (codec != codec_name
	&& !(*old_format && codec == old_codec_name)) {
	errlog("SQLITE: Unsupported value codec \"%s\" (expected \"%s\")\n",
	       codec.c_str(), codec_name);
	return false;
    }
    if (stunt_fork
	? !accept_stunt_fork_db_version(meta_int("db_version", -1))
	: !accept_stored_db_version(meta_int("db_version", -1))) {
	errlog("SQLITE: Unsupported db_version %lld (expected %d)\n",
	       (long long) meta_int("db_version", -1), current_db_version);
	return false;
    }

    /* A database from before strings were UTF-8 may hold other bytes.
     * Strings are converted as they are loaded, but then what is in
     * memory no longer matches what is stored; for property names that
     * is fatal, because stored values are found by name.  So such a
     * database is loaded whole and rewritten once, like the other old
     * formats, and from then on everything stored is UTF-8.
     */
    if (!stunt_fork && meta_int("db_version", -1) < DBV_Unicode)
	*old_format = true;

    return true;
}


/* Brings a database of an earlier `db_version' that needs no rewriting
 * up to the current one, in place: DBV_Source added `verbs.written'.
 */
bool
SqliteDatabase::upgrade_db_version(void)
{
    if (meta_int("db_version", -1) >= current_db_version)
	return true;

    bool has_written = false;
    {
	Stmt s(conn, "SELECT 1 FROM pragma_table_info('verbs')"
		     " WHERE name = 'written'");

	has_written = s.step() == SQLITE_ROW;
    }
    bool ok = conn.exec("BEGIN");

    if (ok && !has_written)
	ok = conn.exec("ALTER TABLE verbs"
		       " ADD COLUMN written INTEGER NOT NULL DEFAULT 0");
    if (ok) {
	Stmt s(conn, "UPDATE meta SET value = ? WHERE key = 'db_version'");

	s.bind_int(1, current_db_version);
	ok = s.done();
    }
    ok = ok && conn.exec("COMMIT");
    if (!ok)
	errlog("SQLITE: Upgrading the database: %s\n", conn.error.c_str());
    has_written_col = -1;
    return ok;
}


/*********** Reading ***********/

/* Returns a new reference to the value in columns TYPE_COL and the one
 * after it, or a value of type TYPE_NONE (after logging) if it cannot be
 * decoded.
 */
Var
SqliteDatabase::column_value(Stmt& s, int type_col)
{
    Var v;
    int type = (int) s.col_int(type_col);

    if (stunt_fork && (type == 13 || type == 14))
	type = type == 13 ? _TYPE_BYTES : TYPE_COLOR;
    v.type = TYPE_NONE;
    switch (type) {
    case TYPE_CLEAR:
	v.type = TYPE_CLEAR;
	break;
    case TYPE_NONE:
	break;
    case TYPE_INT:
    case TYPE_OBJ:
    case TYPE_CATCH:
    case TYPE_FINALLY:
	v.type = (var_type) type;
	v.v.num = (Num) s.col_int(type_col + 1);
	break;
    case TYPE_ERR:
	v.type = TYPE_ERR;
	v.v.num = 0;
	v.v.err = (enum error) s.col_int(type_col + 1);
	break;
    case TYPE_BOOL:
	v = Var::new_bool(s.col_int(type_col + 1) != 0);
	break;
    case TYPE_COLOR:
	v.type = TYPE_COLOR;
	v.v.color = (Num) s.col_int(type_col + 1);
	if (!color_is_valid(v.v.color)) {
	    errlog("SQLITE: Invalid colour value %" PRIdN "\n", v.v.color);
	    v.type = TYPE_NONE;
	}
	break;
    case _TYPE_STR:
	v.type = TYPE_STR;
	v.v.str = str_new(s.col_blob(type_col + 1));
	break;
    case _TYPE_BYTES:
	{
	    std::string blob = s.col_blob(type_col + 1);

	    v = bytes_new(blob.data(), blob.size());
	}
	break;
    case _TYPE_FLOAT:
	v = Var::new_float(s.col_double(type_col + 1));
	break;
    case _TYPE_ANON:
	v = anon_from_ref_id((Objid) s.col_int(type_col + 1));
	break;
    case _TYPE_WAIF:
	if (s.col_type(type_col + 1) == SQLITE_INTEGER) {
	    v = waif_from_ref_id(s.col_int(type_col + 1));
	    break;
	}
	/* An older database's waif, in JSON. */
	/* fall through */
    case _TYPE_LIST:
    case _TYPE_MAP:
	{
	    std::string blob = s.col_blob(type_col + 1);
	    bool ok = (!blob.empty() && (unsigned char) blob[0] == BIN_V1)
		      ? bin_decode_value(blob, &v)
		      : json_decode_value(blob, &v);

	    if (!ok)
		v.type = TYPE_NONE;
	}
	break;
    default:
	errlog("SQLITE: Unknown type (%d) in stored value\n", type);
	break;
    }

    return v;
}



/* The binary format of a value: a type code (as in the text format) in
 * one byte, followed by
 *   int, obj, anon (number), catch, finally   zigzag varint
 *   err                                       varint
 *   bool                                      one byte, 0 or 1
 *   str                                       varint length, then bytes
 *   float                                     8 bytes, little-endian IEEE
 *   list                                      varint count, then values
 *   map                                       varint count, then keys and
 *                                             values alternately
 *   clear, none                               nothing
 *   waif                                      zigzag varint (its number)
 * A stored value is BIN_V1 followed by one encoded value.  (Databases in
 * older formats may hold JSON, which starts with `[' or `{', instead.)
 */

static bool
get_varint(const unsigned char *&p, const unsigned char *end, uint64_t *out)
{
    uint64_t v = 0;
    int shift = 0;

    while (p < end && shift < 64) {
	unsigned char c = *p++;

	v |= (uint64_t) (c & 0x7F) << shift;
	if (!(c & 0x80)) {
	    *out = v;
	    return true;
	}
	shift += 7;
    }
    return false;
}

static bool
get_svarint(const unsigned char *&p, const unsigned char *end, int64_t *out)
{
    uint64_t u;

    if (!get_varint(p, end, &u))
	return false;
    *out = (int64_t) (u >> 1) ^ -(int64_t) (u & 1);
    return true;
}

/* Decodes one value at P (advancing P) into *OUT, a new reference.
 * Returns false (with nothing stored) if the data is malformed.
 */
bool
SqliteDatabase::bin_get(const unsigned char *&p, const unsigned char *end,
			Var *out, int depth)
{
    Var v;
    int64_t n;
    uint64_t u;

    if (p >= end || depth > 1000)
	return false;

    int tag = *p++;

    if (stunt_fork && (tag == 13 || tag == 14))
	tag = tag == 13 ? _TYPE_BYTES : TYPE_COLOR;
    switch (tag) {
    case TYPE_CLEAR:
	v.type = TYPE_CLEAR;
	break;
    case TYPE_NONE:
	v.type = TYPE_NONE;
	break;
    case TYPE_INT:
    case TYPE_OBJ:
    case TYPE_CATCH:
    case TYPE_FINALLY:
	if (!get_svarint(p, end, &n))
	    return false;
	v.type = (var_type) tag;
	v.v.num = (Num) n;
	break;
    case TYPE_ERR:
	if (!get_varint(p, end, &u))
	    return false;
	v.type = TYPE_ERR;
	v.v.num = 0;
	v.v.err = (enum error) u;
	break;
    case TYPE_COLOR:
	if (!get_varint(p, end, &u) || !color_is_valid((Num) u))
	    return false;
	v.type = TYPE_COLOR;
	v.v.color = (Num) u;
	break;
    case TYPE_BOOL:
	if (p >= end || *p > 1)
	    return false;
	v = Var::new_bool(*p++ != 0);
	break;
    case _TYPE_STR:
	{
	    if (!get_varint(p, end, &u) || u > (uint64_t) (end - p))
		return false;
	    std::string str((const char *) p, (size_t) u);
	    p += u;
	    v.type = TYPE_STR;
	    v.v.str = str_new(str);
	}
	break;
    case _TYPE_BYTES:
	if (!get_varint(p, end, &u) || u > (uint64_t) (end - p))
	    return false;
	v = bytes_new((const char *) p, (int) u);
	p += u;
	break;
    case _TYPE_FLOAT:
	{
	    uint64_t bits = 0;
	    double d;

	    if (end - p < 8)
		return false;
	    for (int i = 0; i < 8; i++)
		bits |= (uint64_t) p[i] << (8 * i);
	    p += 8;
	    memcpy(&d, &bits, sizeof(d));
	    v = Var::new_float(d);
	}
	break;
    case _TYPE_ANON:
	if (!get_svarint(p, end, &n))
	    return false;
	v = anon_from_ref_id((Objid) n);
	break;
    case _TYPE_WAIF:
	if (!get_svarint(p, end, &n))
	    return false;
	v = waif_from_ref_id(n);
	break;
    case _TYPE_LIST:
	{
	    /* Every element takes at least one byte. */
	    if (!get_varint(p, end, &u) || u > (uint64_t) (end - p))
		return false;
	    int count = (int) u;

	    v = new_list(count);
	    for (int i = 1; i <= count; i++) {
		if (!bin_get(p, end, &v.v.list[i], depth + 1)) {
		    for (int k = i; k <= count; k++)
			v.v.list[k] = Var::new_int(0);
		    free_var(v);
		    return false;
		}
	    }
	}
	break;
    case _TYPE_MAP:
	{
	    if (!get_varint(p, end, &u) || u > (uint64_t) (end - p) / 2)
		return false;
	    v = new_map();
	    for (uint64_t i = 0; i < u; i++) {
		Var key, value;

		if (!bin_get(p, end, &key, depth + 1))
		    goto bad_map;
		if (!bin_get(p, end, &value, depth + 1)) {
		    free_var(key);
		    goto bad_map;
		}
		v = mapinsert(v, key, value);
	    }
	    break;
	  bad_map:
	    free_var(v);
	    return false;
	}
    default:
	return false;
    }

    *out = v;
    return true;
}

/* Decodes a stored value in the binary format into *OUT, a new reference.
 * Returns false (after logging) if it is malformed.
 */
bool
SqliteDatabase::bin_decode_value(const std::string& blob, Var *out)
{
    const unsigned char *p = (const unsigned char *) blob.data();
    const unsigned char *end = p + blob.size();
    Var v;

    if (p < end && *p == BIN_V1) {
	p++;
	if (bin_get(p, end, &v, 0)) {
	    if (p == end) {
		*out = v;
		return true;
	    }
	    free_var(v);
	}
    }
    errlog("SQLITE: Malformed stored value (%u bytes)\n",
	   (unsigned) blob.size());
    return false;
}

/*********** Objects ***********/

/* The row id of object O: its object number, or minus its anonymous
 * object number.
 */
sqlite3_int64
SqliteDatabase::rowid_of(Object *o)
{
    if (o->id > NOTHING)
	return o->id;

    auto it = anon_numbers.find(o);
    return it == anon_numbers.end() ? 0 : -it->second;
}

/* Fills in object O, which must be newly allocated, from the rows for
 * ROWID.  Property values are returned in PENDING, to be placed once the
 * whole hierarchy has been loaded.
 */
bool
SqliteDatabase::read_object(Object *o, sqlite3_int64 rowid,
			    std::vector<PendingPropval>& pending)
{
    o->name = Str::null();
    o->verbdefs = 0;
    o->nverbdefs = 0;
    o->propdefs.cur_length = o->propdefs.max_length = 0;
    o->propdefs.l = 0;
    o->propval = 0;
    o->nval = 0;

    {
	Stmt s(conn, stunt_fork
		     ? "SELECT name, flags, owner, location, contents, parents,"
		       " children, NULL FROM objects WHERE id = ?"
		     : "SELECT name, flags, owner, location, contents, parents,"
		       " children, last_move FROM objects WHERE id = ?");

	s.bind_int(1, rowid);
	if (s.step() != SQLITE_ROW) {
	    errlog("SQLITE: No row for object %lld\n", (long long) rowid);
	    return false;
	}
	o->name = str_intern(s.col_blob(0));
	o->flags = (int) s.col_int(1);
	o->owner = (Objid) s.col_int(2);
	o->location = Var::new_obj((Objid) s.col_int(3));
	if (!json_decode_value(s.col_blob(4), &o->contents)
	    || !json_decode_value(s.col_blob(5), &o->parents)
	    || !json_decode_value(s.col_blob(6), &o->children)) {
	    errlog("SQLITE: Bad hierarchy values for object %lld\n",
		   (long long) rowid);
	    return false;
	}
	if (s.col_type(7) == SQLITE_NULL)
	    o->last_move = clear_last_move ? var_ref(zero) : new_map();
	else if (!json_decode_value(s.col_blob(7), &o->last_move)) {
	    errlog("SQLITE: Bad last_move value for object %lld\n",
		   (long long) rowid);
	    return false;
	} else if (clear_last_move) {
	    free_var(o->last_move);
	    o->last_move = var_ref(zero);
	}
	if (rowid < 0) {
	    /* Update the anonymous object map, as ng_read_object() does. */
	    Var parent;
	    int i, c;

	    if (o->parents.type == TYPE_OBJ && valid(o->parents.v.obj))
		priv_add_anon(o->parents.v.obj, o);
	    else if (o->parents.type == TYPE_LIST)
		FOR_EACH(parent, o->parents, i, c)
		    if (parent.type == TYPE_OBJ && valid(parent.v.obj))
			priv_add_anon(parent.v.obj, o);
	}
    }

    {
	Stmt s(conn, "SELECT names, owner, flags, dobj, prep, iobj,"
		     " code IS NOT NULL FROM verbs WHERE object = ? ORDER BY idx");
	std::vector<Verbdef> verbs;
	int rc;

	s.bind_int(1, rowid);
	while ((rc = s.step()) == SQLITE_ROW) {
	    Verbdef v;
	    long perms = (s.col_int(2) & ~ARGSPEC_BITS)
			 | ((s.col_int(3) & OBJMASK) << DOBJSHIFT)
			 | ((s.col_int(5) & OBJMASK) << IOBJSHIFT);

	    v.name = str_intern(s.col_blob(0));
	    v.owner = (Objid) s.col_int(1);
	    v.perms = (short) perms;
	    v.prep = (short) s.col_int(4);
	    v.program = s.col_int(6) ? unloaded_program : 0;
	    verbs.push_back(v);
	}
	if (rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading verbs: %s\n", sqlite3_errmsg(conn.h));
	    for (size_t i = 0; i < verbs.size(); i++)
		free_str(verbs[i].name);
	    return false;
	}

	o->nverbdefs = verbs.size();
	if (o->nverbdefs) {
	    o->verbdefs = (Verbdef *) mymalloc(o->nverbdefs * sizeof(Verbdef),
					       M_VERBDEF);
	    for (int i = 0; i < o->nverbdefs; i++)
		o->verbdefs[i] = verbs[i];
	}
    }
    /* Programs are loaded on demand, except those of anonymous objects. */
    if (!lazy || rowid < 0)
	for (int i = 0; i < o->nverbdefs; i++)
	    if (o->verbdefs[i].program == unloaded_program
		&& !load_program(o, i, rowid))
		return false;

    {
	Stmt s(conn, "SELECT name FROM propdefs WHERE object = ? ORDER BY idx");
	std::vector<std::string> names;
	int rc;

	s.bind_int(1, rowid);
	while ((rc = s.step()) == SQLITE_ROW)
	    names.push_back(s.col_blob(0));
	if (rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading propdefs: %s\n", sqlite3_errmsg(conn.h));
	    return false;
	}

	int n = names.size();
	o->propdefs.cur_length = o->propdefs.max_length = n;
	if (n)
	    o->propdefs.l = (Propdef *) mymalloc(n * sizeof(Propdef), M_PROPDEF);
	for (int i = 0; i < n; i++) {
	    Str name = str_intern(names[i]);

	    o->propdefs.l[i] = priv_new_propdef(name);
	    free_str(name);
#define CHECK_PROP_NAME(PROPERTY, property) !str_casecmp(o->propdefs.l[i].name, #property) ||
	    if (BUILTIN_PROPERTIES(CHECK_PROP_NAME) 0)
		oklog("DB_WARNING: Property #%lld.%s has a reserved name\n",
		      (long long) rowid, o->propdefs.l[i].name.c_trunc());
#undef CHECK_PROP_NAME
	}
    }

    /* Property values are loaded on demand, except those of anonymous
     * objects.
     */
    if (lazy && rowid >= 0) {
	o->unloaded = true;
	return true;
    }
    return read_propvals(o, rowid, pending);
}

/* Appends the stored property values of object O, stored as ROWID, to
 * PENDING, to be placed by json_place_propvals().  With SKIP_LARGE, large
 * values (which don't refer to anonymous objects) are not read, and are
 * given as values of type TYPE_UNLOADED.
 */
bool
SqliteDatabase::read_propvals(Object *o, sqlite3_int64 rowid,
			      std::vector<PendingPropval>& pending,
			      bool skip_large)
{
    {
	/* length() of a blob doesn't read it.  (Strings are stored as
	 * blobs.)  Values that refer to anonymous objects or waifs are
	 * never left out: see `ref_pins'.
	 */
#define LARGE "(NOT has_anon AND NOT has_waif AND type IN (2, 4, 10, 15)" \
	      " AND length(value) > ?2)"
	Stmt s(conn, skip_large
		     ? "SELECT definer, name, owner, perms, type,"
		       " CASE WHEN " LARGE " THEN NULL ELSE value END, " LARGE
		       " FROM propvals WHERE object = ?1 ORDER BY rowid"
		     : "SELECT definer, name, owner, perms, type, value"
		       " FROM propvals WHERE object = ? ORDER BY rowid");
#undef LARGE
	PendingPropval p;
	int rc;

	static_assert(_TYPE_BYTES == 15, "type codes in the query above");
	static_assert(_TYPE_STR == 2 && _TYPE_LIST == 4 && _TYPE_MAP == 10,
		      "type codes in the query above");
	p.object = o;
	s.bind_int(1, rowid);
	if (skip_large)
	    s.bind_int(2, large_value);
	while ((rc = s.step()) == SQLITE_ROW) {
	    sqlite3_int64 definer = s.col_int(0);

	    if (definer >= 0)
		p.definer = (Objid) definer;
	    else {		/* only while loading */
		auto it = anon_slot.find(-definer);
		p.definer = it == anon_slot.end() ? NOTHING : it->second;
	    }
	    p.name = s.col_blob(1);
	    p.owner = (int) s.col_int(2);
	    p.perms = (int) s.col_int(3);
	    if (skip_large && s.col_int(6)) {
		p.value.type = TYPE_UNLOADED;
		p.value.v.num = 0;
		pending.push_back(p);
		continue;
	    }
	    p.value = column_value(s, 4);
	    if (p.value.type == TYPE_NONE && s.col_int(4) != TYPE_NONE) {
		errlog("SQLITE: Bad value for property \"%s\" of object %lld\n",
		       p.name.c_str(), (long long) rowid);
		return false;
	    }
	    pending.push_back(p);
	}
	if (rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading property values: %s\n", sqlite3_errmsg(conn.h));
	    return false;
	}
    }

    return true;
}



/* Reads the stored source of verb INDEX of the object stored as ROWID. */
bool
SqliteDatabase::read_code(sqlite3_int64 rowid, int index, std::string *source,
			  bool *written)
{
    /* A database from before DBV_Source that is only being read (for
     * text or JSONL output) has no `written' column.
     */
    if (has_written_col < 0) {
	Stmt c(conn, "SELECT 1 FROM pragma_table_info('verbs')"
		     " WHERE name = 'written'");

	has_written_col = c.step() == SQLITE_ROW;
    }

    Stmt s(conn, has_written_col
	   ? "SELECT code, written FROM verbs WHERE object = ? AND idx = ?"
	   : "SELECT code, 0 FROM verbs WHERE object = ? AND idx = ?");

    s.bind_int(1, rowid);
    s.bind_int(2, index);
    if (s.step() != SQLITE_ROW || s.col_null(0)) {
	errlog("SQLITE: Cannot read the code of verb %d of object %lld%s%s\n",
	       index, (long long) rowid, conn.h ? ": " : "",
	       conn.h ? sqlite3_errmsg(conn.h) : "");
	return false;
    }
    *source = s.col_blob(0);
    *written = s.col_int(1) != 0;
    return true;
}

/* Loads the unloaded program of verb INDEX of O, which is stored as ROWID.
 * On failure (after logging) the program stays unloaded.
 */
bool
SqliteDatabase::load_program(Object *o, int index, sqlite3_int64 rowid)
{
    std::string source;
    bool written;

    if (!read_code(rowid, index, &source, &written))
	return false;

    Program *program = program_from_source(source, written, (Objid) rowid,
					   index);

    if (!program) {
	errlog("SQLITE: Unparsable program for verb %d of object %lld\n",
	       index, (long long) rowid);
	return false;
    }
    o->verbdefs[index].program = program;
    if (o->id > NOTHING) {
	size_t n = program_bytes(program);

	o->program_bytes += n;
	cache_bytes += n;
	cache_loads++;
	note_load(o, n);
    }
    return true;
}

/* Adds a reference to each anonymous object and waif V refers to to OUT,
 * once.  *UNSTORABLE is set if V refers to an anonymous object without a
 * number, which is stored as an invalid object without identity, or to a
 * waif without one.
 */
void
SqliteDatabase::collect_refs(Var v, std::vector<Var>& out, bool *unstorable)
{
    switch ((int) v.type) {
    case TYPE_ANON:
	if (!v.v.anon)
	    break;
	if (!loading && !anon_numbers.count(v.v.anon)) {
	    *unstorable = true;
	    break;
	}
	for (Var& have : out)
	    if (have.type == TYPE_ANON && have.v.anon == v.v.anon)
		return;
	out.push_back(var_ref(v));
	break;
    case TYPE_WAIF:
	if (!loading && !waif_numbers.count(v.v.waif)) {
	    *unstorable = true;
	    break;
	}
	for (Var& have : out)
	    if (have.type == TYPE_WAIF && have.v.waif == v.v.waif)
		return;
	out.push_back(var_ref(v));
	break;
    case TYPE_LIST:
	for (int i = 1; i <= v.v.list[0].v.num; i++)
	    if (v.v.list[i].is_collection() || v.v.list[i].type == TYPE_WAIF)
		collect_refs(v.v.list[i], out, unstorable);
	break;
    case TYPE_MAP:
	{
	    struct ctx { SqliteDatabase *db; std::vector<Var> *out; bool *bad; }
		d = { this, &out, unstorable };

	    mapforeach(v, [](Var key, Var value, void *data, int) -> int {
		    ctx *d = (ctx *) data;

		    if (key.is_collection() || key.type == TYPE_WAIF)
			d->db->collect_refs(key, *d->out, d->bad);
		    if (value.is_collection() || value.type == TYPE_WAIF)
			d->db->collect_refs(value, *d->out, d->bad);
		    return 0;
		}, &d);
	}
	break;
    }
}

void
SqliteDatabase::release_pins(Object *o)
{
    auto it = ref_pins.find(o);

    if (it == ref_pins.end())
	return;

    std::vector<Var> pins;

    pins.swap(it->second);
    ref_pins.erase(it);
    for (Var& v : pins)
	free_var(v);
}

/* While loading: pins the anonymous objects and waifs that the stored
 * values of permanent objects, all still unloaded, refer to.
 */
bool
SqliteDatabase::read_pins(void)
{
    /* One query per partial index. */
    static const char *queries[] = {
	"SELECT object, type, value FROM propvals"
	" WHERE has_anon AND object >= 0",
	"SELECT object, type, value FROM propvals"
	" WHERE has_waif AND NOT has_anon AND object >= 0",
    };

    for (const char *q : queries) {
	Stmt s(conn, q);
	int rc;

	while ((rc = s.step()) == SQLITE_ROW) {
	    Objid oid = (Objid) s.col_int(0);
	    Var v = column_value(s, 1);
	    bool unused = false;

	    if (v.type == TYPE_NONE || oid >= num_objects || !objects[oid]) {
		errlog("SQLITE: Bad stored value of object #%" PRIdN "\n", oid);
		free_var(v);
		return false;
	    }
	    collect_refs(v, ref_pins[objects[oid]], &unused);
	    free_var(v);
	}
	if (rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading property values: %s\n",
		   sqlite3_errmsg(conn.h));
	    return false;
	}
    }
    return true;
}

/* Loads the property values of O, which are unloaded. */
void
SqliteDatabase::load_values(Object *o, bool skip_large)
{
    static bool failing = false;
    std::vector<PendingPropval> pending;
    bool was_io = sqlite_io;
    bool ok;

    sqlite_io = true;
    ok = read_propvals(o, rowid_of(o), pending, skip_large)
	 && json_place_propvals(o, pending, 0, pending.size());
    sqlite_io = was_io;
    for (size_t i = 0; i < pending.size(); i++)
	free_var(pending[i].value);	/* only those not placed */

    o->unloaded = false;
    if (ok && !owner_fixups_uncommitted.empty())
	for (unsigned i = 0; i < o->nval; i++)
	    if (owner_fixups_uncommitted.count(o->propval[i].owner))
		o->propval[i].owner = NOTHING;	/* as on disk, soon */
    o->unloaded_values = 0;
    if (!ok) {
	o->nval = 0;
	o->propval = 0;
	if (!failing) {
	    failing = true;
	    panic_moo("SQLITE: Cannot load the property values of an object");
	}
	return;
    }
    for (unsigned i = 0; i < o->nval; i++)
	if (o->propval[i].var.type == TYPE_UNLOADED)
	    o->unloaded_values++;

    /* The values now hold the references. */
    size_t before = o->value_bytes;

    release_pins(o);
    charge_values(o);
    cache_loads++;
    if (o->id > NOTHING)
	note_load(o, o->value_bytes > before ? o->value_bytes - before : 0);
}

void
SqliteDatabase::fault_slots(Object *o)
{
    load_values(o, true);
}

void
SqliteDatabase::fault_propvals(Object *o)
{
    if (o->unloaded)
	load_values(o, false);
    else
	for (unsigned i = 0; i < o->nval && o->unloaded_values; i++)
	    if (o->propval[i].var.type == TYPE_UNLOADED)
		fault_value(o, i);
}

/* Loads the value in slot SLOT of O, which was left out or unloaded as a
 * large one.
 */
void
SqliteDatabase::fault_value(Object *o, int slot)
{
    static bool failing = false;
    std::vector<std::pair<Object *, int> > layout;
    sqlite3_int64 rowid = rowid_of(o);
    Pval *p = &o->propval[slot];
    bool was_io = sqlite_io;
    Var v;

    v.type = TYPE_NONE;
    priv_property_layout(o, layout);
    sqlite_io = true;
    if ((size_t) slot < layout.size() && layout.size() == o->nval) {
	Stmt s(conn, "SELECT type, value FROM propvals"
		     " WHERE object = ? AND definer = ? AND name = ?");
	Object *definer = layout[slot].first;
	Str name = definer->propdefs.l[layout[slot].second].name;

	s.bind_int(1, rowid);
	s.bind_int(2, definer == o ? rowid : rowid_of(definer));
	s.bind_blob(3, name.data(), name.bytes());
	if (s.step() == SQLITE_ROW)
	    v = column_value(s, 0);
	else
	    errlog("SQLITE: Cannot read property \"%s\" of object %lld%s%s\n",
		   name.c_trunc(), (long long) rowid, conn.h ? ": " : "",
		   conn.h ? sqlite3_errmsg(conn.h) : "");
    }
    sqlite_io = was_io;

    o->unloaded_values--;
    if (v.type == TYPE_NONE) {
	p->var = clear;
	if (!failing) {
	    failing = true;
	    panic_moo("SQLITE: Cannot load a property value of an object");
	}
	return;
    }

    size_t n = value_bytes(v) - sizeof(Var);

    p->var = v;
    p->cache |= PV_LARGE | PV_REFERENCED;
    o->has_large = true;
    o->value_bytes += n;
    cache_bytes += n;
    cache_loads++;
    note_load(o, n);
}

/* Brings what permanent object O is charged for its loaded values (or
 * programs) up to date, and marks the large ones among them.
 */
void
SqliteDatabase::charge_values(Object *o)
{
    size_t n = 0;

    if (o->id == NOTHING)
	return;
    o->has_large = false;
    if (!o->unloaded) {
	n = o->nval * sizeof(Pval);
	for (unsigned i = 0; i < o->nval; i++) {
	    Pval *p = &o->propval[i];
	    size_t bytes = value_bytes(p->var);

	    n += bytes;
	    if ((is_strlike(p->var) || p->var.is_collection())
		&& p->var.type != TYPE_ANON
		&& bytes > (size_t) large_value) {
		p->cache |= PV_LARGE;
		o->has_large = true;
	    } else
		p->cache &= ~PV_LARGE;
	}
    }
    cache_bytes += n - o->value_bytes;
    o->value_bytes = n;
}

void
SqliteDatabase::charge_programs(Object *o)
{
    size_t n = 0;

    if (o->id == NOTHING)
	return;
    for (int i = 0; i < o->nverbdefs; i++) {
	Program *p = o->verbdefs[i].program;

	if (p && p != unloaded_program)
	    n += program_bytes(p);
    }
    cache_bytes += n - o->program_bytes;
    o->program_bytes = n;
}

void
SqliteDatabase::charge_everything(void)
{
    for (int i = 0; i < num_objects; i++)
	if (objects[i]) {
	    charge_values(objects[i]);
	    charge_programs(objects[i]);
	}
}

/* Unloads the property values of permanent object O, which must be
 * unchanged since they were loaded or last committed.  Returns false if
 * they are (or must stay) loaded.
 */
bool
SqliteDatabase::unload_propvals(Object *o)
{
    std::vector<Var> pins;
    bool unstorable = false;

    if (o->unloaded || o->id == NOTHING)
	return false;

    for (unsigned i = 0; i < o->nval; i++)
	if (o->propval[i].var.is_collection()
	    || o->propval[i].var.type == TYPE_WAIF)
	    collect_refs(o->propval[i].var, pins, &unstorable);
    if (unstorable) {
	/* Reloading would replace the object referred to by another. */
	for (Var& v : pins)
	    free_var(v);
	return false;
    }

    if (!pins.empty())
	ref_pins[o].swap(pins);
    for (unsigned i = 0; i < o->nval; i++)
	free_var(o->propval[i].var);
    if (o->propval)
	myfree(o->propval, M_PVAL);
    o->propval = 0;
    o->nval = 0;
    o->unloaded = true;
    o->unloaded_values = 0;
    charge_values(o);
    return true;
}

/* Unloads the loaded value in slot SLOT of permanent object O, which must
 * be unchanged like for unload_propvals().  Returns false if it must stay
 * loaded: values that refer to anonymous objects or waifs go with their
 * object.
 */
bool
SqliteDatabase::evict_value(Object *o, unsigned slot)
{
    Pval *p = &o->propval[slot];
    std::vector<Var> pins;
    bool unstorable = false;

    if (p->var.type == TYPE_UNLOADED)
	return false;
    if (p->var.is_collection() || p->var.type == TYPE_WAIF)
	collect_refs(p->var, pins, &unstorable);
    if (unstorable || !pins.empty()) {
	for (Var& v : pins)
	    free_var(v);
	p->cache &= ~PV_LARGE;
	return false;
    }

    size_t n = value_bytes(p->var) - sizeof(Var);

    if (n > o->value_bytes)
	n = o->value_bytes;
    free_var(p->var);
    p->var.type = TYPE_UNLOADED;
    p->var.v.num = 0;
    o->unloaded_values++;
    o->value_bytes -= n;
    cache_bytes -= n;
    return true;
}

/* Unloads the large values of O that haven't been read since the last
 * call, or with ALL all of them.  Returns whether it unloaded any.
 */
bool
SqliteDatabase::evict_large(Object *o, bool all)
{
    bool any = false, left = false;

    if (!o->unloaded)
	for (unsigned i = 0; i < o->nval; i++) {
	    Pval *p = &o->propval[i];

	    if (!(p->cache & PV_LARGE) || p->var.type == TYPE_UNLOADED)
		continue;
	    if (!all && (p->cache & PV_REFERENCED)) {
		p->cache &= ~PV_REFERENCED;
		left = true;
	    } else if (evict_value(o, i))
		any = true;
	}
    o->has_large = left;
    if (any)
	cache_evictions++;
    return any;
}

/* Whether what is loaded of object O is certain to be on disk. */
bool
SqliteDatabase::evictable(Object *o)
{
    return o->id > NOTHING && !dirty.count(o)
	   && !(in_flight && in_flight->work_parts.count(o));
}

/* Returns whether it unloaded anything. */
bool
SqliteDatabase::evict_object(Object *o)
{
    bool any = !o->unloaded && unload_propvals(o);

    for (int i = 0; i < o->nverbdefs; i++) {
	Verbdef *v = &o->verbdefs[i];

	if (v->program && v->program != unloaded_program) {
	    free_program(v->program);
	    v->program = unloaded_program;
	    any = true;
	}
    }
    charge_programs(o);
    if (any)
	cache_evictions++;
    return any;
}

/* Counts a load of BYTES into permanent object O towards the thrashing
 * warning, if the memory limit unloaded something of O less than
 * THRASH_SECONDS ago.
 */
void
SqliteDatabase::note_load(Object *o, size_t bytes)
{
    if (o->evicted_at
	&& (unsigned) time(0) - o->evicted_at < THRASH_SECONDS) {
	cache_reloads++;
	window_reloads++;
	window_reload_bytes += bytes;
    }
}

/* Every THRASH_SECONDS, warns (at most once an hour) if what was loaded
 * again in that time soon after the limit unloaded it comes to a quarter
 * of the limit or more: the limit is then below what the server keeps
 * using, and it spends its time reading and recompiling the same values
 * and programs.
 */
void
SqliteDatabase::check_thrashing(time_t now)
{
    if (now - thrash_window_start < (time_t) THRASH_SECONDS)
	return;
    if (cache_limit && window_reload_bytes >= cache_limit / 4
	&& (!last_thrash_warning || now - last_thrash_warning >= 3600)) {
	oklog("SQLITE: the memory limit of %lu MB is below what is in use: "
	      "in the last %ld seconds, %lu loads (%lu MB) were of values and "
	      "programs it had unloaded less than %u seconds before; consider "
	      "raising $server_options.sqlite_cache_mb\n",
	      (unsigned long) (cache_limit >> 20),
	      (long) (now - thrash_window_start),
	      window_reloads, (unsigned long) (window_reload_bytes >> 20),
	      THRASH_SECONDS);
	last_thrash_warning = now;
    }
    thrash_window_start = now;
    window_reloads = 0;
    window_reload_bytes = 0;
}

/* Unloads what the cache limit (or the test mode) calls for.  Called
 * between tasks.
 */
void
SqliteDatabase::evict(void)
{
    time_t now = time(0);
    bool over = cache_limit && cache_bytes > cache_limit;
    bool idle = cache_seconds
		&& now - last_idle_sweep >= (time_t) idle_interval;

    if (cache_limit)
	check_thrashing(now);

    if (!tracking || !conn.is_open()
	|| (evict_mode == EVICT_BUDGET && !over && !idle))
	return;

    /* A renumbering changes how everything is stored, and a change to an
     * object's propdefs how its descendants' values are; those are only
     * marked as changed when the batch is built.
     */
    if (everything_changed || (in_flight && in_flight->full))
	return;
    for (auto& d : dirty)
	if (d.second.parts & CH_PROPDEFS)
	    return;

    if (evict_mode != EVICT_BUDGET) {
	for (int i = 0; i < num_objects; i++) {
	    Object *o = objects[i];

	    if (!o || !evictable(o))
		continue;
	    if (evict_mode == EVICT_RANDOM) {
		evict_random = evict_random * 1103515245u + 12345u;
		if (evict_random & 0x10000)
		    continue;
		if (evict_random & 0x20000) {
		    evict_large(o, true);
		    continue;
		}
	    }
	    evict_object(o);
	}
	return;
    }

    if (idle) {
	evict_idle();
	return;
    }

    for (int steps = 2 * num_objects; steps > 0 && cache_bytes > cache_limit;
	 steps--) {
	if (++clock_hand >= num_objects)
	    clock_hand = 0;

	Object *o = objects[clock_hand];

	if (!o || !(o->value_bytes || o->program_bytes) || !evictable(o))
	    continue;
	bool any = o->has_large && evict_large(o, false);

	if (o->referenced)
	    o->referenced = false;
	else if (evict_object(o))
	    any = true;
	if (any)
	    o->evicted_at = (unsigned) now;
    }
}

/* Unloads what has not been used the last `idle_sweeps' times this was
 * called.  An object's count stops at 255 once there is nothing more to
 * unload.
 */
void
SqliteDatabase::evict_idle(void)
{
    last_idle_sweep = time(0);

    for (int i = 0; i < num_objects; i++) {
	Object *o = objects[i];

	if (!o)
	    continue;

	if (o->has_large && !o->unloaded && evictable(o)) {
	    bool any = false, left = false;

	    for (unsigned k = 0; k < o->nval; k++) {
		Pval *p = &o->propval[k];

		if (!(p->cache & PV_LARGE) || p->var.type == TYPE_UNLOADED)
		    continue;
		if (p->cache & PV_REFERENCED)
		    p->cache = PV_LARGE;
		else if (p->cache / PV_IDLE_1 < PV_IDLE_MAX)
		    p->cache += PV_IDLE_1;
		if (p->cache / PV_IDLE_1 >= idle_sweeps && evict_value(o, k))
		    any = true;
		else if (p->cache & PV_LARGE)
		    left = true;
	    }
	    o->has_large = left;
	    if (any)
		cache_evictions++;
	}

	if (o->referenced) {
	    o->referenced = false;
	    o->idle = 0;
	} else if (o->idle < 254)
	    o->idle++;
	if (o->idle != 255 && o->idle >= idle_sweeps && evictable(o)) {
	    evict_object(o);
	    o->idle = 255;
	}
    }
}

void
SqliteDatabase::fault_program(Object *o, int index)
{
    load_program(o, index, rowid_of(o));
}

std::string
SqliteDatabase::stored_source(Object *o, int index, bool *written)
{
    std::string source;

    *written = false;
    read_code(rowid_of(o), index, &source, written);
    return source;
}


/*********** Loading ***********/

/* Loads the whole database into memory, in the same way as the JSONL
 * loader: runtime state first, then the permanent objects in order, then
 * the anonymous objects that turned out to be referenced.  Anonymous
 * objects are given temporary slots in the object table past the last
 * permanent object while loading.
 */
bool
SqliteDatabase::load_db(void)
{
    std::vector<PendingPropval> pending;
    std::vector<std::pair<Object *, std::pair<size_t, size_t> > > loaded;
    std::vector<sqlite3_int64> anon_rows;
    Objid last;
    bool ok = true;

    last = (Objid) meta_int("last_used_objid", -1);
    next_anon = meta_int("next_anon", 1);
    next_waif = meta_int("next_waif", 1);

    {
	Stmt s(conn, "SELECT value FROM meta WHERE key = 'users'");
	Var users;

	if (s.step() != SQLITE_ROW
	    || !json_decode_value(s.col_blob(0), &users)
	    || users.type != TYPE_LIST) {
	    errlog("SQLITE: Missing or bad user list\n");
	    return false;
	}
	priv_set_all_users(users);
    }

    {
	Stmt s(conn, "SELECT -id FROM objects WHERE id < 0 ORDER BY id DESC");

	while (s.step() == SQLITE_ROW)
	    anon_rows.push_back(s.col_int(0));
	for (size_t i = 0; i < anon_rows.size(); i++)
	    anon_slot[anon_rows[i]] = last + 1 + (Objid) i;
    }

    sqlite_io = loading = true;
    if (positional_waifs)
	waif_before_loading();
    else {
	/* Every waif first exists without its values, so that values read
	 * from here on can refer to it (see waif_from_ref_id()).
	 */
	Stmt s(conn, "SELECT id, class, owner FROM waifs");
	int rc;

	while ((rc = s.step()) == SQLITE_ROW)
	    waif_slot[s.col_int(0)] = waif_restore((Objid) s.col_int(1),
						    (Objid) s.col_int(2));
	if (rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading waifs: %s\n", sqlite3_errmsg(conn.h));
	    ok = false;
	}
    }

    {
	Stmt s(conn, "SELECT pending_finalization, task_queue, connections"
		     " FROM runtime WHERE id = 1");

	if (s.step() != SQLITE_ROW) {
	    errlog("SQLITE: Missing runtime state\n");
	    ok = false;
	} else {
	    oklog("LOADING: Reading values pending finalization ...\n");
	    if (!replay_runtime_text(runtime.read_pending_finalization,
				     s.col_blob(0))) {
		errlog("SQLITE: Can't read values pending finalization\n");
		ok = false;
	    }
	    oklog("LOADING: Reading forked and suspended tasks ...\n");
	    if (ok && !replay_runtime_text(runtime.read_task_queue,
					   s.col_blob(1))) {
		errlog("SQLITE: Can't read task queue\n");
		ok = false;
	    }
	    oklog("LOADING: Reading list of formerly active connections ...\n");
	    if (ok && !replay_runtime_text(runtime.read_connections,
					   s.col_blob(2))) {
		errlog("SQLITE: Can't read active connections\n");
		ok = false;
	    }
	}
    }

    if (ok) {
	Stmt s(conn, "SELECT id FROM objects WHERE id >= 0 ORDER BY id");
	int rc;

	oklog("LOADING: Reading objects ...\n");
	while (ok && (rc = s.step()) == SQLITE_ROW) {
	    Objid oid = (Objid) s.col_int(0);
	    Object *o;

	    if (oid > last) {
		errlog("SQLITE: Object #%" PRIdN " is past the last used object "
		       "number #%" PRIdN "\n", oid, last);
		ok = false;
		break;
	    }
	    while (num_objects < oid)
		priv_new_recycled_object();
	    o = priv_new_object(-1);

	    size_t begin = pending.size();
	    ok = read_object(o, oid, pending);
	    loaded.push_back(std::make_pair(o, std::make_pair(begin, pending.size())));
	    if (loaded.size() % 10000 == 0)
		oklog("LOADING: Done reading %u objects ...\n",
		      (unsigned) loaded.size());
	}
	if (ok && rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading objects: %s\n", sqlite3_errmsg(conn.h));
	    ok = false;
	}
	while (ok && num_objects <= last)
	    priv_new_recycled_object();
    }

    /* The waifs' values, which may refer to anonymous objects. */
    std::vector<std::pair<Waif *, std::vector<std::pair<std::string, Var> > > > waif_values;
    if (ok && !positional_waifs) {
	Stmt s(conn, "SELECT id, props FROM waifs");
	int rc;

	while (ok && (rc = s.step()) == SQLITE_ROW) {
	    std::vector<std::pair<std::string, Var> > props;
	    sqlite3_int64 id = s.col_int(0);
	    Var list;

	    ok = bin_decode_value(s.col_blob(1), &list);
	    if (ok && (list.type != TYPE_LIST || list.v.list[0].v.num % 2)) {
		free_var(list);
		ok = false;
	    }
	    for (Num i = 1; ok && i < list.v.list[0].v.num; i += 2) {
		if (list.v.list[i].type != TYPE_STR) {
		    ok = false;
		    break;
		}
		props.push_back(std::make_pair(std::string(list.v.list[i].v.str.data(),
							   list.v.list[i].v.str.bytes()),
					       var_ref(list.v.list[i + 1])));
	    }
	    if (ok)
		free_var(list);
	    else {
		for (auto& p : props)
		    free_var(p.second);
		errlog("SQLITE: Bad values for waif %lld\n", (long long) id);
		break;
	    }
	    waif_values.push_back(std::make_pair(waif_slot[id].v.waif,
						 std::move(props)));
	}
	if (ok && rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading waifs: %s\n", sqlite3_errmsg(conn.h));
	    ok = false;
	}
    }
    if (ok && lazy)
	ok = read_pins();

    /* Anonymous objects, until no more turn out to be referenced. */
    std::vector<bool> anon_loaded(anon_rows.size(), false);
    size_t nanon = 0;
    for (bool progress = true; ok && progress; ) {
	progress = false;
	for (size_t i = 0; ok && i < anon_rows.size(); i++) {
	    Objid slot = last + 1 + (Objid) i;

	    if (anon_loaded[i] || slot >= max_objects || !objects[slot])
		continue;

	    size_t begin = pending.size();
	    ok = read_object(objects[slot], -anon_rows[i], pending);
	    loaded.push_back(std::make_pair(objects[slot],
					    std::make_pair(begin, pending.size())));
	    anon_loaded[i] = true;
	    nanon++;
	    progress = true;
	}
    }
    if (ok)
	oklog("LOADING: Done reading %u objects (%u anonymous) ...\n",
	      (unsigned) loaded.size(), (unsigned) nanon);
    if (ok && nanon < anon_rows.size())
	oklog("LOADING: Ignoring %u unreferenced anonymous objects\n",
	      (unsigned) (anon_rows.size() - nanon));

    sqlite_io = loading = false;

    if (ok && !ng_validate_hierarchies()) {
	errlog("SQLITE: Errors in object hierarchies.\n");
	ok = false;
    }

    for (size_t i = 0; i < loaded.size() && ok; i++)
	if (!loaded[i].first->unloaded)
	    ok = json_place_propvals(loaded[i].first, pending,
				     loaded[i].second.first,
				     loaded[i].second.second);
    for (size_t i = 0; i < pending.size(); i++)
	free_var(pending[i].value);	/* only those not placed */

    /* Now that the classes are loaded, the waifs get their values. */
    unsigned self_referential = 0;
    for (auto& wv : waif_values)
	if (ok)
	    waif_restore_props(wv.first, wv.second);
	else
	    for (auto& p : wv.second)
		free_var(p.second);
    if (ok)
	for (auto& wv : waif_values)
	    if (waif_invalidate_if_self_referential(wv.first))
		self_referential++;
    if (self_referential)
	errlog("VALIDATE: Invalidated %u self-referential waif%s.\n",
	       self_referential, self_referential == 1 ? "" : "s");

    /* A waif that only the table above refers to is garbage: nothing that
     * was stored refers to it any more.  Freeing one may make others
     * garbage.  (Such waifs were unreferenced before the server stopped,
     * so they are freed without being recycled.)
     */
    size_t garbage = 0;
    for (bool more = ok; more; ) {
	more = false;
	for (auto it = waif_slot.begin(); it != waif_slot.end(); )
	    if (refcount(it->second.v.waif) == 1) {
		Waif *w = it->second.v.waif;

		deleted_waifs.insert(it->first);
		it = waif_slot.erase(it);
		delref(w);
		free_waif(w);
		garbage++;
		more = true;
	    } else
		++it;
    }
    if (garbage)
	oklog("LOADING: Dropping %u unreferenced waifs\n", (unsigned) garbage);
    for (auto& ws : waif_slot) {
	if (ok) {
	    waif_numbers[ws.second.v.waif] = ws.first;
	    waif_by_number[ws.first] = ws.second.v.waif;
	}
	free_var(ws.second);
    }
    waif_slot.clear();

    if (ok) {
	for (size_t i = 0; i < anon_rows.size(); i++)
	    if (anon_loaded[i]) {
		Object *o = objects[last + 1 + (Objid) i];

		anon_numbers[o] = anon_rows[i];
		anon_by_number[anon_rows[i]] = o;
	    } else
		deleted_rows.insert(-anon_rows[i]);	/* garbage */
	priv_after_load();
	if (positional_waifs)
	    waif_after_loading();
    }
    anon_slot.clear();

    return ok;
}


/*********** Writing (may run on the writer thread) ***********/

static void
put_varint(std::string& o, uint64_t v)
{
    while (v >= 0x80) {
	o += (char) (v | 0x80);
	v >>= 7;
    }
    o += (char) v;
}

static void
put_svarint(std::string& o, int64_t v)
{
    put_varint(o, ((uint64_t) v << 1) ^ (uint64_t) (v >> 63));
}

/* What a stored value refers to (see bind_value()). */
enum { REFERS_TO_ANON = 1, REFERS_TO_WAIF = 2 };

struct bin_map_data {
    std::string *o;
    const Batch *b;
    int *refs;
};

/* Appends V in the binary format (see bin_get()), adding to *REFS what it
 * refers to; B holds the numbers of the anonymous objects and waifs it
 * refers to.  Like the JSON encoder, this depends only on V and B, and
 * allocates nothing through mymalloc().
 */
static void
bin_put(std::string& o, Var v, const Batch& b, int *refs)
{
    int type = (int) v.type;

    switch (type) {
    case TYPE_INT:
    case TYPE_OBJ:
    case TYPE_ERR:
    case TYPE_BOOL:
    case TYPE_COLOR:
    case TYPE_CATCH:
    case TYPE_FINALLY:
    case TYPE_STR:
    case TYPE_BYTES:
    case TYPE_FLOAT:
    case TYPE_LIST:
    case TYPE_MAP:
    case TYPE_ANON:
    case TYPE_WAIF:
    case TYPE_CLEAR:
    case TYPE_NONE:
	break;
    default:			/* iterators are resolved beforehand */
	type = TYPE_CLEAR;
	break;
    }
    o += (char) (type & TYPE_DB_MASK);

    switch (type) {
    case TYPE_INT:
    case TYPE_OBJ:
    case TYPE_CATCH:
    case TYPE_FINALLY:
	put_svarint(o, v.v.num);
	break;
    case TYPE_ERR:
	put_varint(o, (uint64_t) v.v.err);
	break;
    case TYPE_BOOL:
	o += (char) (v.v.truth ? 1 : 0);
	break;
    case TYPE_COLOR:
	put_varint(o, (uint64_t) v.v.color);
	break;
    case TYPE_STR:
    case TYPE_BYTES:
	{
	    size_t len = v.v.str.bytes();

	    put_varint(o, len);
	    o.append(v.v.str.data(), len);
	}
	break;
    case TYPE_FLOAT:
	{
	    uint64_t bits;

	    memcpy(&bits, &v.v.fnum, sizeof(bits));
	    for (int i = 0; i < 8; i++)
		o += (char) (bits >> (8 * i));
	}
	break;
    case TYPE_LIST:
	put_varint(o, v.v.list[0].v.num);
	for (int i = 1; i <= v.v.list[0].v.num; i++)
	    bin_put(o, v.v.list[i], b, refs);
	break;
    case TYPE_MAP:
	{
	    bin_map_data d = { &o, &b, refs };

	    put_varint(o, maplength(v));
	    mapforeach(v, [](Var key, Var value, void *data, int) -> int {
		    bin_map_data *d = (bin_map_data *) data;

		    bin_put(*d->o, key, *d->b, d->refs);
		    bin_put(*d->o, value, *d->b, d->refs);
		    return 0;
		}, &d);
	}
	break;
    case TYPE_ANON:
	{
	    auto it = b.anon_refs.find(v.v.anon);
	    Objid n = it == b.anon_refs.end() ? NOTHING : it->second;

	    if (n != NOTHING)
		*refs |= REFERS_TO_ANON;
	    put_svarint(o, n);
	}
	break;
    case TYPE_WAIF:
	{
	    auto it = b.waif_refs.find(v.v.waif);

	    *refs |= REFERS_TO_WAIF;
	    put_svarint(o, it == b.waif_refs.end() ? 0 : it->second);
	}
	break;
    }
}

/* Binds the type code of V to column TYPE_COL and its value to the next
 * column.  Iterators have already been replaced by their current value,
 * and B.anon_refs holds the numbers of the anonymous objects V refers to.
 * Returns what the stored value refers to (REFERS_TO_*).
 */
int
SqliteDatabase::bind_value(Stmt& s, int type_col, Var v, Batch& b)
{
    int refs = 0;

    s.bind_int(type_col, (int) v.type & TYPE_DB_MASK);

    switch ((int) v.type) {
    case TYPE_CLEAR:
    case TYPE_NONE:
	s.bind_null(type_col + 1);
	break;
    case TYPE_INT:
    case TYPE_OBJ:
    case TYPE_CATCH:
    case TYPE_FINALLY:
	s.bind_int(type_col + 1, v.v.num);
	break;
    case TYPE_ERR:
	/* Only the enum error member of the union is set. */
	s.bind_int(type_col + 1, v.v.err);
	break;
    case TYPE_BOOL:
	s.bind_int(type_col + 1, v.v.truth ? 1 : 0);
	break;
    case TYPE_COLOR:
	s.bind_int(type_col + 1, v.v.color);
	break;
    case TYPE_STR:
    case TYPE_BYTES:
	s.bind_blob(type_col + 1, v.v.str.data(), v.v.str.bytes());
	break;
    case TYPE_FLOAT:
	s.bind_double(type_col + 1, v.v.fnum);
	break;
    case TYPE_ANON:
	{
	    auto it = b.anon_refs.find(v.v.anon);
	    Objid n = it == b.anon_refs.end() ? NOTHING : it->second;

	    s.bind_int(type_col + 1, n);
	    if (n != NOTHING)
		refs |= REFERS_TO_ANON;
	}
	break;
    case TYPE_WAIF:
	{
	    auto it = b.waif_refs.find(v.v.waif);

	    s.bind_int(type_col + 1, it == b.waif_refs.end() ? 0 : it->second);
	    refs |= REFERS_TO_WAIF;
	}
	break;
    case TYPE_LIST:
    case TYPE_MAP:
	{
	    double t0 = now_seconds();
	    std::string enc(1, (char) BIN_V1);

	    bin_put(enc, v, b, &refs);
	    b.encode_seconds += now_seconds() - t0;
	    s.bind_blob(type_col + 1, enc.data(), enc.size());
	}
	break;
    default:
	/* Can't happen: build_batch() only takes storable values. */
	s.bind_int(type_col, (int) TYPE_CLEAR & TYPE_DB_MASK);
	s.bind_null(type_col + 1);
	break;
    }

    return refs;
}

/* Runs batch B as one transaction on connection C, recording the outcome
 * in B.  On failure the transaction is rolled back.
 */
bool
SqliteDatabase::run_batch(SqlConn& c, Batch& b)
{
    double t0 = now_seconds();
    bool ok;

    c.bytes = 0;
    c.error.clear();
    b.encode_seconds = 0;

    ok = c.exec("BEGIN IMMEDIATE");
    if (ok && b.full)
	ok = c.exec("DELETE FROM meta; DELETE FROM runtime;"
		    " DELETE FROM objects; DELETE FROM propdefs;"
		    " DELETE FROM verbs; DELETE FROM propvals;"
		    " DELETE FROM waifs;");

    if (ok && b.write_runtime) {
	Stmt s(c, "INSERT OR REPLACE INTO runtime (id, pending_finalization,"
		  " task_queue, connections) VALUES (1, ?, ?, ?)");

	for (int i = 0; i < 3; i++)
	    s.bind_blob(i + 1, b.runtime[i].data(), b.runtime[i].size());
	ok = s.done();
    }

    /* Before any row of this batch is written: its owners are current. */
    for (size_t i = 0; ok && i < b.owner_fixups.size(); i++) {
	Stmt s(c, "UPDATE propvals SET owner = ? WHERE owner = ?");

	s.bind_int(1, NOTHING);
	s.bind_int(2, b.owner_fixups[i]);
	ok = s.done();
    }

    for (const Batch::Delete& d : b.deletes) {
	if (ok && (d.parts & CH_OBJECT)) {
	    Stmt s(c, "DELETE FROM objects WHERE id = ?");
	    s.bind_int(1, d.rowid);
	    ok = s.done();
	}
	if (ok && (d.parts & CH_VERBS)) {
	    Stmt s(c, "DELETE FROM verbs WHERE object = ?");
	    s.bind_int(1, d.rowid);
	    ok = s.done();
	}
	if (ok && (d.parts & CH_PROPDEFS)) {
	    Stmt s(c, "DELETE FROM propdefs WHERE object = ?");
	    s.bind_int(1, d.rowid);
	    ok = s.done();
	}
	if (ok && (d.parts & CH_PROPVALS)) {
	    Stmt s(c, "DELETE FROM propvals WHERE object = ?");
	    s.bind_int(1, d.rowid);
	    ok = s.done();
	}
    }

    for (size_t i = 0; ok && i < b.objs.size(); i++) {
	const Batch::ObjRow& r = b.objs[i];
	Stmt s(c, "INSERT OR REPLACE INTO objects (id, name, flags, owner,"
		  " location, contents, parents, children, last_move)"
		  " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)");
	auto none = [](Var) -> Objid { return NOTHING; };

	s.bind_int(1, r.id);
	s.bind_blob(2, r.name.data(), r.name.bytes());
	s.bind_int(3, r.flags);
	s.bind_int(4, r.owner);
	s.bind_int(5, r.location);
	s.bind_text(6, json_encode_value(r.contents, none));
	s.bind_text(7, json_encode_value(r.parents, none));
	s.bind_text(8, json_encode_value(r.children, none));
	s.bind_text(9, json_encode_value(r.last_move, none));
	ok = s.done();
    }

    for (size_t i = 0; ok && i < b.verbs.size(); i++) {
	const Batch::VerbRow& r = b.verbs[i];
	Stmt s(c, "INSERT OR REPLACE INTO verbs (object, idx, names, owner,"
		  " flags, dobj, prep, iobj, code, written)"
		  " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)");

	s.bind_int(1, r.object);
	s.bind_int(2, r.idx);
	s.bind_blob(3, r.names.data(), r.names.bytes());
	s.bind_int(4, r.owner);
	s.bind_int(5, r.flags);
	s.bind_int(6, r.dobj);
	s.bind_int(7, r.prep);
	s.bind_int(8, r.iobj);
	if (r.has_code)
	    s.bind_blob(9, r.code.data(), r.code.size());
	else
	    s.bind_null(9);
	s.bind_int(10, r.written);
	ok = s.done();
    }

    for (size_t i = 0; ok && i < b.propdefs.size(); i++) {
	const Batch::PropdefRow& r = b.propdefs[i];
	Stmt s(c, "INSERT OR REPLACE INTO propdefs (object, idx, name)"
		  " VALUES (?, ?, ?)");

	s.bind_int(1, r.object);
	s.bind_int(2, r.idx);
	s.bind_blob(3, r.name.data(), r.name.bytes());
	ok = s.done();
    }

    for (size_t i = 0; ok && i < b.propvals.size(); i++) {
	const Batch::PropvalRow& r = b.propvals[i];
	Stmt s(c, "INSERT OR REPLACE INTO propvals (object, definer, name,"
		  " owner, perms, type, value, has_anon, has_waif)"
		  " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)");

	s.bind_int(1, r.object);
	s.bind_int(2, r.definer);
	s.bind_blob(3, r.name.data(), r.name.bytes());
	s.bind_int(4, r.owner);
	s.bind_int(5, r.perms);
	int refs = bind_value(s, 6, r.value, b);
	s.bind_int(8, (refs & REFERS_TO_ANON) != 0);
	s.bind_int(9, (refs & REFERS_TO_WAIF) != 0);
	ok = s.done();
    }

    for (size_t i = 0; ok && i < b.waif_deletes.size(); i++) {
	Stmt s(c, "DELETE FROM waifs WHERE id = ?");

	s.bind_int(1, b.waif_deletes[i]);
	ok = s.done();
    }

    for (size_t i = 0; ok && i < b.waifs.size(); i++) {
	const Batch::WaifRow& r = b.waifs[i];
	Stmt s(c, "INSERT OR REPLACE INTO waifs (id, class, owner, props)"
		  " VALUES (?, ?, ?, ?)");
	std::string enc(1, (char) BIN_V1);
	int refs = 0;

	/* A list of alternating names and values. */
	enc += (char) (TYPE_LIST & TYPE_DB_MASK);
	put_varint(enc, 2 * r.props.size());
	for (auto& p : r.props) {
	    size_t len = p.first.bytes();

	    enc += (char) (TYPE_STR & TYPE_DB_MASK);
	    put_varint(enc, len);
	    enc.append(p.first.data(), len);
	    bin_put(enc, p.second, b, &refs);
	}
	s.bind_int(1, r.id);
	s.bind_int(2, r._class);
	s.bind_int(3, r.owner);
	s.bind_blob(4, enc.data(), enc.size());
	ok = s.done();
    }

    if (ok && b.write_meta) {
	Stmt s(c, "INSERT OR REPLACE INTO meta (key, value) VALUES (?, ?)");

	for (auto& m : b.meta_int) {
	    s.bind_text(1, m.first.c_str());
	    s.bind_int(2, m.second);
	    if (!(ok = s.done()))
		break;
	}
	for (auto& m : b.meta_text) {
	    if (!ok)
		break;
	    s.bind_text(1, m.first.c_str());
	    s.bind_text(2, m.second);
	    ok = s.done();
	}
    }

    if (ok)
	ok = c.exec("COMMIT");
    if (!ok)
	c.exec("ROLLBACK");
    if (ok && b.checkpoint)
	c.exec("PRAGMA wal_checkpoint(TRUNCATE)");	/* best effort */

    b.ok = ok;
    b.error = c.error;
    b.bytes = c.bytes;
    b.write_seconds = now_seconds() - t0;
    return ok;
}

#endif /* SQLITE3_FOUND */
