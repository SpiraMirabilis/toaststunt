/*****************************************************************************
 * The SQLite storage engine of the incremental database backend:
 * connections, schema, the value codec, loading, and running batches.  See
 * paged_db.h and sqlite_store.h.
 *
 * Everything under "Writing" may run on the writer thread: it uses only
 * the batch and its connection, and does not log, allocate through
 * mymalloc() or touch reference counts.
 *****************************************************************************/

#include "config.h"

#ifdef SQLITE3_FOUND

#include <sys/stat.h>
#include <time.h>

#include <map>
#include <string>
#include <vector>

#include <stdio.h>
#include <string.h>
#include <strings.h>

#include "color.h"
#include "dbio.h"
#include "list.h"
#include "log.h"
#include "map.h"
#include "numbers.h"
#include "server.h"
#include "sqlite_store.h"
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
static const int schema_version = 4;

/* The value codec.  Lists and maps were first stored as JSON ("json-1");
 * now they are stored in the binary format below ("bin-1").  The two can
 * be told apart by their first byte, so a database may contain both.
 */
static const char *const codec_name = "bin-1";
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

/* S with its single quotes doubled, for use in an SQL string literal. */
static std::string
sql_quote_literal(const char *s)
{
    std::string out;

    for (const char *p = s; *p; p++) {
	out += *p;
	if (*p == '\'')
	    out += '\'';
    }
    return out;
}


/*********** Connections and statements ***********/

/* A database that is only read (to be copied, or converted to another
 * format) is opened READONLY: it need not be writable, and its journal
 * mode is left alone.
 */
bool
SqlConn::open(const char *path, bool create, bool readonly)
{
    int flags = readonly ? SQLITE_OPEN_READONLY
			 : (SQLITE_OPEN_READWRITE
			    | (create ? SQLITE_OPEN_CREATE : 0));

    error.clear();
    if (sqlite3_open_v2(path, &h, flags, nullptr) != SQLITE_OK) {
	error = std::string("cannot open ") + path + ": "
		+ (h ? sqlite3_errmsg(h) : "out of memory");
	close();
	return false;
    }
    sqlite3_busy_timeout(h, 5000);
    if (!readonly
	&& !exec("PRAGMA journal_mode = WAL; PRAGMA synchronous = NORMAL;")) {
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

SqlStmt::SqlStmt(SqlConn& conn, const char *sql)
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

SqlStmt::~SqlStmt()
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
SqlStmt::done(void)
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


/*********** Files and schema ***********/

SqliteStore::~SqliteStore()
{
    wconn.close();
    conn.close();
}

const char *const *
SqliteStore::sidecar_suffixes() const
{
    static const char *const suffixes[] = {
	"-wal", "-shm", "-journal", nullptr
    };

    return suffixes;
}

bool
SqliteStore::open_reader(const char *path, bool create, bool readonly,
			 std::string& err)
{
    has_written_col = -1;
    if (!conn.open(path, create, readonly)) {
	err = conn.error;
	return false;
    }
    return true;
}

void
SqliteStore::close_reader()
{
    conn.close();
    has_written_col = -1;
}

bool
SqliteStore::open_writer(const char *path, std::string& err)
{
    if (!wconn.open(path, false)) {
	err = wconn.error;
	return false;
    }
    return true;
}

void
SqliteStore::close_writer()
{
    wconn.close();
}

void
SqliteStore::remove_files(const std::string& path)
{
    remove(path.c_str());
    for (const char *const *s = sidecar_suffixes(); *s; s++)
	remove((path + *s).c_str());
}

/* Copies the SQLite database FROM to the new file TO. */
bool
SqliteStore::copy_db(const char *from, const std::string& to)
{
    SqlConn c;
    std::string sql = "VACUUM INTO '" + sql_quote_literal(to.c_str()) + "'";

    remove_files(to);
    if (!c.open(from, false, true) || !c.exec(sql.c_str())) {
	errlog("SQLITE: Copying %s: %s\n", from, c.error.c_str());
	c.close();
	remove_files(to);
	return false;
    }
    return true;
}

/* The database and its write-ahead log, which holds what has been
 * committed since the last checkpoint.
 */
Num
SqliteStore::disk_size(const char *path)
{
    struct stat st, wal;

    if (stat(path, &st) < 0)
	return -1;

    Num total = st.st_size;

    if (stat((std::string(path) + "-wal").c_str(), &wal) == 0)
	total += wal.st_size;
    return total;
}

bool
SqliteStore::create_schema(std::string& err)
{
    if (!create_schema_on(conn)) {
	err = conn.error;
	return false;
    }
    has_written_col = -1;	/* the new database has the column */
    return true;
}

bool
SqliteStore::create_schema_on(SqlConn& c)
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
SqliteStore::meta_int(const char *key, sqlite3_int64 dflt)
{
    SqlStmt s(conn, "SELECT value FROM meta WHERE key = ?");

    s.bind_text(1, key);
    if (s.step() == SQLITE_ROW)
	return s.col_int(0);
    return dflt;
}

/* Checks that we can read the database on `conn'.  *OLD_FORMAT is set if
 * it is in an older format, which has to be rewritten.
 */
bool
SqliteStore::check_schema(PagedDatabase& db, bool *old_format)
{
    SqlStmt s(conn, "SELECT value FROM meta WHERE key = 'codec'");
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
    db.set_positional_waifs(*old_format);	/* see read_waif() */
    if (s.step() == SQLITE_ROW)
	codec = s.col_blob(0);
    if (codec != codec_name
	&& !(*old_format && codec == old_codec_name)) {
	errlog("SQLITE: Unsupported value codec \"%s\" (expected \"%s\")\n",
	       codec.c_str(), codec_name);
	return false;
    }
    if (stunt_fork
	? !PagedDatabase::load_accept_stunt_fork_db_version(meta_int("db_version", -1))
	: !PagedDatabase::load_accept_db_version(meta_int("db_version", -1))) {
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
SqliteStore::upgrade_db_version()
{
    if (meta_int("db_version", -1) >= current_db_version)
	return true;

    bool has_written = false;
    {
	SqlStmt s(conn, "SELECT 1 FROM pragma_table_info('verbs')"
		     " WHERE name = 'written'");

	has_written = s.step() == SQLITE_ROW;
    }
    bool ok = conn.exec("BEGIN");

    if (ok && !has_written)
	ok = conn.exec("ALTER TABLE verbs"
		       " ADD COLUMN written INTEGER NOT NULL DEFAULT 0");
    if (ok) {
	SqlStmt s(conn, "UPDATE meta SET value = ? WHERE key = 'db_version'");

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
SqliteStore::column_value(PagedDatabase& db, SqlStmt& s, int type_col)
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
	v = db.resolve_anon_id(s.col_int(type_col + 1));
	break;
    case _TYPE_WAIF:
	if (s.col_type(type_col + 1) == SQLITE_INTEGER) {
	    v = db.resolve_waif_id(s.col_int(type_col + 1));
	    break;
	}
	/* An older database's waif, in JSON. */
	/* fall through */
    case _TYPE_LIST:
    case _TYPE_MAP:
	{
	    std::string blob = s.col_blob(type_col + 1);
	    bool ok = (!blob.empty() && (unsigned char) blob[0] == BIN_V1)
		      ? bin_decode_value(db, blob, &v)
		      : db.load_json_decode(blob, &v);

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
SqliteStore::bin_get(PagedDatabase& db, const unsigned char *&p,
		     const unsigned char *end,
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
	v = db.resolve_anon_id(n);
	break;
    case _TYPE_WAIF:
	if (!get_svarint(p, end, &n))
	    return false;
	v = db.resolve_waif_id(n);
	break;
    case _TYPE_LIST:
	{
	    /* Every element takes at least one byte. */
	    if (!get_varint(p, end, &u) || u > (uint64_t) (end - p))
		return false;
	    int count = (int) u;

	    v = new_list(count);
	    for (int i = 1; i <= count; i++) {
		if (!bin_get(db, p, end, &v.v.list[i], depth + 1)) {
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

		if (!bin_get(db, p, end, &key, depth + 1))
		    goto bad_map;
		if (!bin_get(db, p, end, &value, depth + 1)) {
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
SqliteStore::bin_decode_value(PagedDatabase& db, const std::string& blob,
			      Var *out)
{
    const unsigned char *p = (const unsigned char *) blob.data();
    const unsigned char *end = p + blob.size();
    Var v;

    if (p < end && *p == BIN_V1) {
	p++;
	if (bin_get(db, p, end, &v, 0)) {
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

/* Fills in object O, which must be newly allocated, from the rows for
 * ROWID.  Property values are returned in PENDING, to be placed once the
 * whole hierarchy has been loaded.
 */
bool
SqliteStore::read_object(PagedDatabase& db, Object *o, sqlite3_int64 rowid,
			 bool lazy,
			 std::vector<FlatFileDatabase::PendingPropval>& pending)
{
    o->name = Str::null();
    o->verbdefs = 0;
    o->nverbdefs = 0;
    o->propdefs.cur_length = o->propdefs.max_length = 0;
    o->propdefs.l = 0;
    o->propval = 0;
    o->nval = 0;

    {
	SqlStmt s(conn, stunt_fork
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
	if (!db.load_json_decode(s.col_blob(4), &o->contents)
	    || !db.load_json_decode(s.col_blob(5), &o->parents)
	    || !db.load_json_decode(s.col_blob(6), &o->children)) {
	    errlog("SQLITE: Bad hierarchy values for object %lld\n",
		   (long long) rowid);
	    return false;
	}
	if (s.col_type(7) == SQLITE_NULL)
	    o->last_move = clear_last_move ? var_ref(zero) : new_map();
	else if (!db.load_json_decode(s.col_blob(7), &o->last_move)) {
	    errlog("SQLITE: Bad last_move value for object %lld\n",
		   (long long) rowid);
	    return false;
	} else if (clear_last_move) {
	    free_var(o->last_move);
	    o->last_move = var_ref(zero);
	}
	if (rowid < 0)
	    db.load_link_anon_parents(o);
    }

    {
	SqlStmt s(conn, "SELECT names, owner, flags, dobj, prep, iobj,"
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
	    v.program = s.col_int(6)
			? PagedDatabase::unloaded_program_sentinel() : 0;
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
	    if (o->verbdefs[i].program
		== PagedDatabase::unloaded_program_sentinel()) {
		Program *program = nullptr;

		if (!load_verb_program(db, o, rowid, i, &program))
		    return false;
		db.load_set_program(o, i, program);
	    }

    {
	SqlStmt s(conn, "SELECT name FROM propdefs WHERE object = ? ORDER BY idx");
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

	    o->propdefs.l[i] = db.load_new_propdef(name);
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
    return read_propvals(db, o, rowid, pending);
}

/* Appends the stored property values of object O, stored as ROWID, to
 * PENDING, to be placed by json_place_propvals().  With SKIP_LARGE, large
 * values (which don't refer to anonymous objects) are not read, and are
 * given as values of type TYPE_UNLOADED.
 */
bool
SqliteStore::read_propvals(PagedDatabase& db, Object *o, sqlite3_int64 rowid,
			   std::vector<FlatFileDatabase::PendingPropval>& pending,
			   bool skip_large)
{
    {
	/* length() of a blob doesn't read it.  (Strings are stored as
	 * blobs.)  Values that refer to anonymous objects or waifs are
	 * never left out: see `ref_pins'.
	 */
#define LARGE "(NOT has_anon AND NOT has_waif AND type IN (2, 4, 10, 15)" \
	      " AND length(value) > ?2)"
	SqlStmt s(conn, skip_large
		     ? "SELECT definer, name, owner, perms, type,"
		       " CASE WHEN " LARGE " THEN NULL ELSE value END, " LARGE
		       " FROM propvals WHERE object = ?1 ORDER BY rowid"
		     : "SELECT definer, name, owner, perms, type, value"
		       " FROM propvals WHERE object = ? ORDER BY rowid");
#undef LARGE
	FlatFileDatabase::PendingPropval p;
	int rc;

	static_assert(_TYPE_BYTES == 15, "type codes in the query above");
	static_assert(_TYPE_STR == 2 && _TYPE_LIST == 4 && _TYPE_MAP == 10,
		      "type codes in the query above");
	p.object = o;
	s.bind_int(1, rowid);
	if (skip_large)
	    s.bind_int(2, db.large_value_threshold());
	while ((rc = s.step()) == SQLITE_ROW) {
	    sqlite3_int64 definer = s.col_int(0);

	    if (definer >= 0)
		p.definer = (Objid) definer;
	    else		/* only while loading */
		p.definer = db.lookup_anon_slot(-definer);
	    p.name = s.col_blob(1);
	    p.owner = (int) s.col_int(2);
	    p.perms = (int) s.col_int(3);
	    if (skip_large && s.col_int(6)) {
		p.value.type = TYPE_UNLOADED;
		p.value.v.num = 0;
		pending.push_back(p);
		continue;
	    }
	    p.value = column_value(db, s, 4);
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
SqliteStore::read_verb_source(int64_t rowid, int index, std::string *source,
			      bool *written)
{
    /* A database from before DBV_Source that is only being read (for
     * text or JSONL output) has no `written' column.
     */
    if (has_written_col < 0) {
	SqlStmt c(conn, "SELECT 1 FROM pragma_table_info('verbs')"
		     " WHERE name = 'written'");

	has_written_col = c.step() == SQLITE_ROW;
    }

    SqlStmt s(conn, has_written_col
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

/* Reads and compiles the program of verb INDEX of O, which is stored as
 * ROWID.  Returns false (after logging) if that fails.
 */
bool
SqliteStore::load_verb_program(PagedDatabase& db, Object *o, int64_t rowid,
			       int index, Program **out)
{
    std::string source;
    bool written;

    if (!read_verb_source(rowid, index, &source, &written))
	return false;

    Program *program = db.load_compile_source(source, written, (Objid) rowid,
					      index);

    if (!program) {
	errlog("SQLITE: Unparsable program for verb %d of object %lld\n",
	       index, (long long) rowid);
	return false;
    }
    *out = program;
    return true;
}

/* Reads the property values of O, stored as ROWID, and places them. */
bool
SqliteStore::fault_propvals(PagedDatabase& db, Object *o, int64_t rowid,
			    bool skip_large)
{
    std::vector<FlatFileDatabase::PendingPropval> pending;
    bool ok = read_propvals(db, o, rowid, pending, skip_large)
	      && db.load_place_propvals(o, pending, 0, pending.size());

    for (size_t i = 0; i < pending.size(); i++)
	free_var(pending[i].value);	/* only those not placed */
    return ok;
}

/* Reads the value of slot SLOT of O, which is stored as ROWID, into *OUT. */
bool
SqliteStore::fault_single_value(PagedDatabase& db, Object *o, int64_t rowid,
				int slot, Var *out, bool *external)
{
    std::vector<std::pair<Object *, int> > layout;

    *external = false;
    db.get_property_layout(o, layout);
    if ((size_t) slot >= layout.size() || layout.size() != o->nval)
	return false;

    SqlStmt s(conn, "SELECT type, value FROM propvals"
		    " WHERE object = ? AND definer = ? AND name = ?");
    Object *definer = layout[slot].first;
    Str name = definer->propdefs.l[layout[slot].second].name;

    s.bind_int(1, rowid);
    s.bind_int(2, definer == o ? rowid : db.rowid_of(definer));
    s.bind_blob(3, name.data(), name.bytes());
    if (s.step() != SQLITE_ROW) {
	errlog("SQLITE: Cannot read property \"%s\" of object %lld%s%s\n",
	       name.c_trunc(), (long long) rowid, conn.h ? ": " : "",
	       conn.h ? sqlite3_errmsg(conn.h) : "");
	return false;
    }
    *out = column_value(db, s, 0);
    return out->type != TYPE_NONE;
}

/* While loading: pins the anonymous objects and waifs that the stored
 * values of permanent objects, all still unloaded, refer to.
 */
bool
SqliteStore::read_pins(PagedDatabase& db)
{
    /* One query per partial index. */
    static const char *queries[] = {
	"SELECT object, type, value FROM propvals"
	" WHERE has_anon AND object >= 0",
	"SELECT object, type, value FROM propvals"
	" WHERE has_waif AND NOT has_anon AND object >= 0",
    };

    for (const char *q : queries) {
	SqlStmt s(conn, q);
	int rc;

	while ((rc = s.step()) == SQLITE_ROW) {
	    Objid oid = (Objid) s.col_int(0);
	    Var v = column_value(db, s, 1);
	    Object *o = oid < db.load_num_objects()
			? db.load_object_by_slot(oid) : nullptr;

	    if (v.type == TYPE_NONE || !o) {
		errlog("SQLITE: Bad stored value of object #%" PRIdN "\n", oid);
		free_var(v);
		return false;
	    }
	    db.pin_refs_for_object(o, v);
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


/*********** Loading ***********/

/* Loads the whole database into memory, in the same way as the JSONL
 * loader: runtime state first, then the permanent objects in order, then
 * the anonymous objects that turned out to be referenced.  Anonymous
 * objects are given temporary slots in the object table past the last
 * permanent object while loading.
 */
bool
SqliteStore::load_db(PagedDatabase& db, bool lazy)
{
    std::vector<FlatFileDatabase::PendingPropval> pending;
    std::vector<std::pair<Object *, std::pair<size_t, size_t> > > loaded;
    std::vector<int64_t> anon_rows;
    Objid last;
    bool ok = true;

    /* One read transaction for all of it, rather than one per query. */
    if (!conn.exec("BEGIN")) {
	errlog("SQLITE: %s\n", conn.error.c_str());
	return false;
    }

    last = (Objid) meta_int("last_used_objid", -1);
    db.set_next_anon(meta_int("next_anon", 1));
    db.set_next_waif(meta_int("next_waif", 1));

    {
	SqlStmt s(conn, "SELECT value FROM meta WHERE key = 'users'");
	Var users;

	if (s.step() != SQLITE_ROW
	    || !db.load_json_decode(s.col_blob(0), &users)
	    || users.type != TYPE_LIST) {
	    errlog("SQLITE: Missing or bad user list\n");
	    conn.exec("ROLLBACK");
	    return false;
	}
	db.load_set_all_users(users);
    }

    {
	SqlStmt s(conn, "SELECT -id FROM objects WHERE id < 0 ORDER BY id DESC");

	while (s.step() == SQLITE_ROW)
	    anon_rows.push_back(s.col_int(0));
	for (size_t i = 0; i < anon_rows.size(); i++)
	    db.register_anon_slot(anon_rows[i], last + 1 + (Objid) i);
    }

    db.set_loading_io(true);
    db.load_begin_waifs();
    if (!db.load_positional_waifs()) {
	/* Every waif first exists without its values, so that values read
	 * from here on can refer to it (see waif_from_ref_id()).
	 */
	SqlStmt s(conn, "SELECT id, class, owner FROM waifs");
	int rc;

	while ((rc = s.step()) == SQLITE_ROW)
	    db.load_register_waif(s.col_int(0), (Objid) s.col_int(1),
				  (Objid) s.col_int(2));
	if (rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading waifs: %s\n", sqlite3_errmsg(conn.h));
	    ok = false;
	}
    }

    {
	SqlStmt s(conn, "SELECT pending_finalization, task_queue, connections"
		     " FROM runtime WHERE id = 1");

	if (s.step() != SQLITE_ROW) {
	    errlog("SQLITE: Missing runtime state\n");
	    ok = false;
	} else {
	    oklog("LOADING: Reading values pending finalization ...\n");
	    if (!db.load_replay_runtime(0, s.col_blob(0))) {
		errlog("SQLITE: Can't read values pending finalization\n");
		ok = false;
	    }
	    oklog("LOADING: Reading forked and suspended tasks ...\n");
	    if (ok && !db.load_replay_runtime(1, s.col_blob(1))) {
		errlog("SQLITE: Can't read task queue\n");
		ok = false;
	    }
	    oklog("LOADING: Reading list of formerly active connections ...\n");
	    if (ok && !db.load_replay_runtime(2, s.col_blob(2))) {
		errlog("SQLITE: Can't read active connections\n");
		ok = false;
	    }
	}
    }

    if (ok) {
	SqlStmt s(conn, "SELECT id FROM objects WHERE id >= 0 ORDER BY id");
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
	    o = db.load_new_permanent_object(oid);

	    size_t begin = pending.size();
	    ok = read_object(db, o, oid, lazy, pending);
	    loaded.push_back(std::make_pair(o, std::make_pair(begin, pending.size())));
	    if (loaded.size() % 10000 == 0)
		oklog("LOADING: Done reading %u objects ...\n",
		      (unsigned) loaded.size());
	}
	if (ok && rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading objects: %s\n", sqlite3_errmsg(conn.h));
	    ok = false;
	}
	if (ok)
	    db.load_pad_recycled(last);
    }

    /* The waifs' values, which may refer to anonymous objects. */
    if (ok && !db.load_positional_waifs()) {
	SqlStmt s(conn, "SELECT id, props FROM waifs");
	int rc;

	while (ok && (rc = s.step()) == SQLITE_ROW) {
	    std::vector<std::pair<std::string, Var> > props;
	    sqlite3_int64 id = s.col_int(0);
	    Var list;

	    ok = bin_decode_value(db, s.col_blob(1), &list);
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
	    if (!db.load_waif_props(id, std::move(props))) {
		errlog("SQLITE: Bad values for waif %lld\n", (long long) id);
		ok = false;
		break;
	    }
	}
	if (ok && rc != SQLITE_DONE) {
	    errlog("SQLITE: Error reading waifs: %s\n", sqlite3_errmsg(conn.h));
	    ok = false;
	}
    }
    if (ok && lazy)
	ok = read_pins(db);

    /* Anonymous objects, until no more turn out to be referenced. */
    std::vector<bool> anon_loaded(anon_rows.size(), false);
    size_t nanon = 0;
    for (bool progress = true; ok && progress; ) {
	progress = false;
	for (size_t i = 0; ok && i < anon_rows.size(); i++) {
	    Object *o = db.load_object_by_slot(last + 1 + (Objid) i);

	    if (anon_loaded[i] || !o)
		continue;

	    size_t begin = pending.size();
	    ok = read_object(db, o, -anon_rows[i], lazy, pending);
	    loaded.push_back(std::make_pair(o, std::make_pair(begin,
							      pending.size())));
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

    conn.exec("COMMIT");
    db.set_loading_io(false);

    if (ok && !db.load_validate_hierarchies()) {
	errlog("SQLITE: Errors in object hierarchies.\n");
	ok = false;
    }

    for (size_t i = 0; i < loaded.size() && ok; i++)
	if (!loaded[i].first->unloaded)
	    ok = db.load_place_propvals(loaded[i].first, pending,
					loaded[i].second.first,
					loaded[i].second.second);
    for (size_t i = 0; i < pending.size(); i++)
	free_var(pending[i].value);	/* only those not placed */

    db.load_finish_waifs(ok);
    if (ok) {
	db.finalize_loaded_anons(anon_rows, anon_loaded, last);
	db.load_finish();
    }
    db.clear_anon_slots();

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
    const DbBatch *b;
    int *refs;
};

/* Appends V in the binary format (see bin_get()), adding to *REFS what it
 * refers to; B holds the numbers of the anonymous objects and waifs it
 * refers to.  Like the JSON encoder, this depends only on V and B, and
 * allocates nothing through mymalloc().
 */
static void
bin_put(std::string& o, Var v, const DbBatch& b, int *refs)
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
SqliteStore::bind_value(SqlStmt& s, int type_col, Var v, DbBatch& b)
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
SqliteStore::run_batch_on(SqlConn& c, DbBatch& b)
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
	SqlStmt s(c, "INSERT OR REPLACE INTO runtime (id, pending_finalization,"
		  " task_queue, connections) VALUES (1, ?, ?, ?)");

	for (int i = 0; i < 3; i++)
	    s.bind_blob(i + 1, b.runtime[i].data(), b.runtime[i].size());
	ok = s.done();
    }

    /* Before any row of this batch is written: its owners are current. */
    for (size_t i = 0; ok && i < b.owner_fixups.size(); i++) {
	SqlStmt s(c, "UPDATE propvals SET owner = ? WHERE owner = ?");

	s.bind_int(1, NOTHING);
	s.bind_int(2, b.owner_fixups[i]);
	ok = s.done();
    }

    for (const DbBatch::Delete& d : b.deletes) {
	if (ok && (d.parts & FlatFileDatabase::CH_OBJECT)) {
	    SqlStmt s(c, "DELETE FROM objects WHERE id = ?");
	    s.bind_int(1, d.rowid);
	    ok = s.done();
	}
	if (ok && (d.parts & FlatFileDatabase::CH_VERBS)) {
	    SqlStmt s(c, "DELETE FROM verbs WHERE object = ?");
	    s.bind_int(1, d.rowid);
	    ok = s.done();
	}
	if (ok && (d.parts & FlatFileDatabase::CH_PROPDEFS)) {
	    SqlStmt s(c, "DELETE FROM propdefs WHERE object = ?");
	    s.bind_int(1, d.rowid);
	    ok = s.done();
	}
	if (ok && (d.parts & FlatFileDatabase::CH_PROPVALS)) {
	    SqlStmt s(c, "DELETE FROM propvals WHERE object = ?");
	    s.bind_int(1, d.rowid);
	    ok = s.done();
	}
    }

    for (size_t i = 0; ok && i < b.objs.size(); i++) {
	const DbBatch::ObjRow& r = b.objs[i];
	SqlStmt s(c, "INSERT OR REPLACE INTO objects (id, name, flags, owner,"
		  " location, contents, parents, children, last_move)"
		  " VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?)");
	auto none = [](Var) -> Objid { return NOTHING; };

	s.bind_int(1, r.id);
	s.bind_blob(2, r.name.data(), r.name.bytes());
	s.bind_int(3, r.flags);
	s.bind_int(4, r.owner);
	s.bind_int(5, r.location);
	s.bind_text(6, FlatFileDatabase::json_encode_value(r.contents, none));
	s.bind_text(7, FlatFileDatabase::json_encode_value(r.parents, none));
	s.bind_text(8, FlatFileDatabase::json_encode_value(r.children, none));
	s.bind_text(9, FlatFileDatabase::json_encode_value(r.last_move, none));
	ok = s.done();
    }

    for (size_t i = 0; ok && i < b.verbs.size(); i++) {
	const DbBatch::VerbRow& r = b.verbs[i];
	SqlStmt s(c, "INSERT OR REPLACE INTO verbs (object, idx, names, owner,"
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
	const DbBatch::PropdefRow& r = b.propdefs[i];
	SqlStmt s(c, "INSERT OR REPLACE INTO propdefs (object, idx, name)"
		  " VALUES (?, ?, ?)");

	s.bind_int(1, r.object);
	s.bind_int(2, r.idx);
	s.bind_blob(3, r.name.data(), r.name.bytes());
	ok = s.done();
    }

    for (size_t i = 0; ok && i < b.propvals.size(); i++) {
	const DbBatch::PropvalRow& r = b.propvals[i];
	SqlStmt s(c, "INSERT OR REPLACE INTO propvals (object, definer, name,"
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
	SqlStmt s(c, "DELETE FROM waifs WHERE id = ?");

	s.bind_int(1, b.waif_deletes[i]);
	ok = s.done();
    }

    for (size_t i = 0; ok && i < b.waifs.size(); i++) {
	const DbBatch::WaifRow& r = b.waifs[i];
	SqlStmt s(c, "INSERT OR REPLACE INTO waifs (id, class, owner, props)"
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
	SqlStmt s(c, "INSERT OR REPLACE INTO meta (key, value) VALUES (?, ?)");

	/* The store's own keys, and those the batch brings. */
	s.bind_text(1, "schema_version");
	s.bind_int(2, schema_version);
	ok = s.done();
	for (auto& m : b.meta_int) {
	    if (!ok)
		break;
	    s.bind_text(1, m.first.c_str());
	    s.bind_int(2, m.second);
	    ok = s.done();
	}
	if (ok) {
	    s.bind_text(1, "codec");
	    s.bind_text(2, codec_name);
	    ok = s.done();
	}
	if (ok) {
	    s.bind_text(1, "server");
	    s.bind_text(2, "toaststunt");
	    ok = s.done();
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

bool
SqliteStore::run_batch(DbBatch& b)
{
    return run_batch_on(wconn, b);
}

bool
SqliteStore::run_batch_init(DbBatch& b)
{
    return run_batch_on(conn, b);
}


/*********** Auditing ***********/

/* Checks that the database at LIVE_PATH matches FULL_BATCH, a full rewrite
 * of the in-memory database, by writing that to a scratch in-memory
 * database.  Rows of anonymous objects and waifs that are no longer
 * referenced may remain in the live database (until they are freed), so
 * only those are allowed to differ.  There must be no batch in flight.
 */
bool
SqliteStore::audit_compare(PagedDatabase& db, const char *live_path,
			   DbBatch& full_batch)
{
    SqlConn mem;
    bool ok;

    (void) db;
    if (!mem.open(":memory:", true) || !create_schema_on(mem)) {
	errlog("SQLITE: AUDIT: cannot create a scratch database: %s\n",
	       mem.error.c_str());
	return false;
    }

    ok = run_batch_on(mem, full_batch);
    if (!ok)
	errlog("SQLITE: AUDIT: writing the scratch database: %s\n",
	       full_batch.error.c_str());

    if (ok) {
	std::string attach = "ATTACH DATABASE '" + sql_quote_literal(live_path)
			     + "' AS live";

	ok = mem.exec(attach.c_str());
	if (!ok)
	    errlog("SQLITE: AUDIT: %s\n", mem.error.c_str());
    }

    static const char *checks[] = {
	"SELECT 'meta', key FROM (SELECT * FROM main.meta EXCEPT SELECT * FROM live.meta"
	" UNION ALL SELECT * FROM live.meta EXCEPT SELECT * FROM main.meta)",
	"SELECT 'runtime', id FROM (SELECT * FROM main.runtime EXCEPT SELECT * FROM live.runtime"
	" UNION ALL SELECT * FROM live.runtime EXCEPT SELECT * FROM main.runtime)",
	"SELECT 'objects', id FROM (SELECT * FROM main.objects EXCEPT SELECT * FROM live.objects"
	" UNION ALL SELECT * FROM (SELECT * FROM live.objects WHERE id >= 0"
	" EXCEPT SELECT * FROM main.objects))",
	"SELECT 'propdefs', object FROM (SELECT * FROM main.propdefs EXCEPT SELECT * FROM live.propdefs"
	" UNION ALL SELECT * FROM (SELECT * FROM live.propdefs WHERE object >= 0"
	" EXCEPT SELECT * FROM main.propdefs))",
	"SELECT 'verbs', object FROM (SELECT * FROM main.verbs EXCEPT SELECT * FROM live.verbs"
	" UNION ALL SELECT * FROM (SELECT * FROM live.verbs WHERE object >= 0"
	" EXCEPT SELECT * FROM main.verbs))",
	"SELECT 'propvals', 'missing or different: ' || object || ' ' || definer || ' ' || name"
	" FROM (SELECT * FROM main.propvals EXCEPT SELECT * FROM live.propvals)",
	"SELECT 'propvals', 'extra or different: ' || object || ' ' || definer || ' ' || name"
	" FROM (SELECT * FROM live.propvals WHERE object >= 0 EXCEPT SELECT * FROM main.propvals)",
	/* A waif that is no longer stored keeps its row until it is freed. */
	"SELECT 'waifs', 'missing or different: ' || id"
	" FROM (SELECT * FROM main.waifs EXCEPT SELECT * FROM live.waifs)",
	"SELECT 'waifs', 'different: ' || id FROM (SELECT * FROM live.waifs WHERE id IN"
	" (SELECT id FROM main.waifs) EXCEPT SELECT * FROM main.waifs)",
    };
    for (size_t i = 0; ok && i < sizeof(checks) / sizeof(*checks); i++) {
	sqlite3_stmt *st;
	int n = 0;

	if (sqlite3_prepare_v2(mem.h, checks[i], -1, &st, nullptr) != SQLITE_OK) {
	    errlog("SQLITE: AUDIT: %s\n", sqlite3_errmsg(mem.h));
	    ok = false;
	    break;
	}
	while (sqlite3_step(st) == SQLITE_ROW) {
	    if (n++ < 5)
		errlog("SQLITE: AUDIT: %s differs for %s\n",
		       (const char *) sqlite3_column_text(st, 0),
		       (const char *) sqlite3_column_text(st, 1));
	}
	sqlite3_finalize(st);
	if (n)
	    ok = false;
    }

    return ok;
}

#endif /* SQLITE3_FOUND */
