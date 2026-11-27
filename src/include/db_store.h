/*****************************************************************************
 * The interface between PagedDatabase (see paged_db.h) and the storage
 * engine that holds its database on disk: SQLite (sqlite_store.h) or
 * libmdbx (mdbx_store.h).
 *
 * PagedDatabase decides what is written and when, and hands it to the
 * store as a DbBatch; the store knows how it is laid out on disk and reads
 * it back, at start-up and on demand.
 *****************************************************************************/

#ifndef DbStore_h
#define DbStore_h 1

#include <stdint.h>

#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "flatfile_db.h"

class PagedDatabase;
struct Waif;

/* A snapshot of changes to be written in one transaction.  Built and
 * released on the main thread; between those, only read (by the writer).
 * Strings, Vars and Programs are references owned by the batch.
 */
struct DbBatch {
    struct VerbMetaSnap {
	Str names;
	Objid owner;
	int flags, dobj, prep, iobj;
	bool has_code;
    };
    struct ObjRow {
	int64_t id;
	Str name;
	int flags;
	Objid owner, location;
	Var contents, parents, children, last_move;
	/* Only for a store that packs_object_header(). */
	std::vector<Str> propdefs;
	std::vector<VerbMetaSnap> verbmeta;
    };
    struct VerbRow {
	int64_t object;
	int idx;
	Str names;
	Objid owner;
	int flags, dobj, prep, iobj;
	bool has_code;
	bool written;		/* `code' is the text as it was written */
	std::string code;
	Program *prog = nullptr;/* the compiled program, if it is loaded, for
				 * a store that caches_bytecode() */
    };
    struct PropdefRow {
	int64_t object;
	int idx;
	Str name;
    };
    struct PropvalRow {
	int64_t object, definer;
	Str name;
	Objid owner;
	int perms;
	Var value;
    };
    /* For a store that packs_propvals(): all the slots of an object. */
    struct PackedSlot {
	int64_t definer;
	uint32_t propdef_idx;
	Objid owner;
	short perms;
	bool external_unchanged;/* the value is stored on its own, and that
				 * copy is current: leave it alone */
	bool slot_dirty;	/* changed since it was last written */
	Var value;		/* TYPE_NONE when external_unchanged */
	bool wrote_external = false;	/* set by the store: it has stored
				 * this value on its own */
    };
    struct PropvalPack {
	int64_t object;
	bool replace_all_large;	/* the layout changed: first drop the
				 * values stored on their own */
	uint64_t layout_hash;
	std::vector<PackedSlot> slots;
    };
    struct WaifRow {
	int64_t id;
	Objid _class, owner;
	std::vector<std::pair<Str, Var> > props;	/* name, value */
    };
    struct Delete {
	int64_t rowid;
	unsigned parts;			/* CH_* */
    };

    /* What to write, in this order. */
    bool full = false;			/* first delete everything */
    bool write_runtime = false;
    std::string runtime[3];
    std::vector<Objid> owner_fixups;	/* stored values owned by these
					 * are made ownerless, first */
    std::vector<Delete> deletes;
    std::vector<ObjRow> objs;
    std::vector<VerbRow> verbs;
    std::vector<PropdefRow> propdefs;
    std::vector<PropvalRow> propvals;
    std::vector<PropvalPack> packed_propvals;
    std::vector<int64_t> waif_deletes;
    std::vector<WaifRow> waifs;
    bool write_meta = false;
    std::vector<std::pair<std::string, std::string> > meta_text;
    std::vector<std::pair<std::string, int64_t> > meta_int;
    Var meta_users;			/* the list of users, with write_meta */
    bool checkpoint = false;		/* also make it durable (checkpoint
					 * the WAL, sync to disk) */
    bool recompress_largevals = false;	/* rewrite the values stored on
					 * their own ... */
    bool target_compress = true;	/* ... compressed, or not */

    /* How the writer encodes references to anonymous objects and waifs.
     * (The waifs are kept alive by the values that refer to them.) */
    std::unordered_map<Object *, Objid> anon_refs;
    std::unordered_map<Waif *, int64_t> waif_refs;

    /* Results, set by whoever runs the batch. */
    bool ok = false;
    std::string error;
    double write_seconds = 0, encode_seconds = 0;
    size_t bytes = 0;
    unsigned unencodable = 0;		/* values of types the store has no
					 * encoding for, written as clear */

    /* Main-thread bookkeeping for when the batch completes. */
    double snapshot_seconds = 0;
    const char *reason = "";
    size_t nchanged = 0;
    bool everything = false;		/* was everything_changed */
    std::unordered_map<Object *, unsigned> work_parts;
    std::unordered_map<Object *, std::set<int> > work_slots, work_verbs;
    std::unordered_map<Object *, size_t> pack_of;	/* the index in
					 * packed_propvals of an object's */
    std::set<int64_t> deleted;
    std::vector<Object *> gone;
    std::vector<Object *> numbered;	/* anonymous objects first numbered */
    std::unordered_set<Waif *> work_waifs;	/* changed waifs taken */
    std::vector<Waif *> numbered_waifs;	/* waifs first numbered */
    std::set<int64_t> deleted_waifs;
    std::unordered_set<Waif *> written_waifs;	/* by a full batch */
    std::string meta_fp;

    DbBatch() { meta_users.type = TYPE_NONE; }
};

/* A storage engine.  Everything runs on the main thread except run_batch(),
 * which runs on the writer thread: it may use only the batch and the
 * store's writing side, and must not log, allocate through mymalloc() or
 * touch reference counts.
 */
class DbStore
{
public:
    virtual ~DbStore() {}

    virtual const char *log_tag() const = 0;	/* "SQLITE", "MDBX" */
    virtual const char *format_name() const = 0;/* "sqlite", "mdbx" */

    /* What PagedDatabase::snapshot_object() puts in a batch for this
     * store: an object's propdefs and verb definitions with its ObjRow,
     * its property values as one PropvalPack, and compiled programs.
     */
    virtual bool packs_object_header() const { return false; }
    virtual bool packs_propvals() const { return false; }
    virtual bool caches_bytecode() const { return false; }

    /* Values above this many bytes are loaded and unloaded on their own. */
    virtual long default_large_value() const { return 16384; }
    virtual void set_large_value(long bytes) { (void) bytes; }

    /* The suffixes of the files the engine keeps next to a database, ending
     * with a null pointer.
     */
    virtual const char *const *sidecar_suffixes() const = 0;

    /* The reading side, which the main thread also uses to build a new
     * database (see run_batch_init()).
     */
    virtual bool open_reader(const char *path, bool create, bool readonly,
			     std::string& err) = 0;
    virtual void close_reader() = 0;
    virtual bool is_reader_open() const = 0;
    virtual bool create_schema(std::string& err) = 0;

    /* Checks that the open database can be read.  *OLD_FORMAT is set if it
     * is in a format that has to be loaded in full and rewritten.
     */
    virtual bool check_schema(PagedDatabase& db, bool *old_format) = 0;
    /* After check_schema(): is it a database the stunt fork wrote? */
    virtual bool input_is_stunt_fork() const { return false; }
    /* Brings a database of an earlier `db_version' that needs no rewriting
     * up to the current one, in place.
     */
    virtual bool upgrade_db_version() = 0;

    /* The writing side, used by the writer thread. */
    virtual bool open_writer(const char *path, std::string& err) = 0;
    virtual void close_writer() = 0;

    virtual bool copy_db(const char *from, const std::string& to) = 0;
    virtual void remove_files(const std::string& path) = 0;
    virtual Num disk_size(const char *path) = 0;

    /* Loads the open database into DB; with LAZY, leaving the property
     * values and verb programs of permanent objects unloaded.
     */
    virtual bool load_db(PagedDatabase& db, bool lazy) = 0;

    /* Loading on demand.  fault_propvals() places the values of O (stored
     * as ROWID), giving large ones as TYPE_UNLOADED with SKIP_LARGE.
     * fault_single_value() reads the value of one slot; a store that
     * packs_propvals() sets *EXTERNAL if it is stored on its own.
     */
    virtual bool fault_propvals(PagedDatabase& db, Object *o, int64_t rowid,
				bool skip_large) = 0;
    virtual bool fault_single_value(PagedDatabase& db, Object *o,
				    int64_t rowid, int slot, Var *out,
				    bool *external) = 0;
    virtual bool read_verb_source(int64_t rowid, int index,
				  std::string *source, bool *written) = 0;
    virtual bool load_verb_program(PagedDatabase& db, Object *o,
				   int64_t rowid, int index,
				   Program **out) = 0;

    /* Called between tasks, so that a store with multi-version reads can
     * let go of the version it was reading.
     */
    virtual void end_read_tick() {}

    /* Compression of the values stored on their own, if supported. */
    virtual bool supports_compression() const { return false; }
    virtual bool default_compression() const { return false; }
    virtual void set_compression_pref(bool enabled) { (void) enabled; }
    virtual bool read_stored_compression(bool *out) { (void) out; return false; }

    /* Runs batch B as one transaction, recording the outcome in it:
     * run_batch() on the writing side, run_batch_init() on the reading
     * side (for a database being built, before there is a writer).
     */
    virtual bool run_batch(DbBatch& b) = 0;
    virtual bool run_batch_init(DbBatch& b) = 0;

    /* Checks that the database at LIVE_PATH matches FULL_BATCH, a full
     * rewrite of the database in memory; logs the differences.
     */
    virtual bool audit_compare(PagedDatabase& db, const char *live_path,
			       DbBatch& full_batch) = 0;
};

/* Returns a new store for FORMAT ("sqlite" or "mdbx"), or null if this
 * server was built without it.  (database.cc)
 */
extern DbStore *create_db_store(const char *format);

#endif				/* !DbStore_h */
