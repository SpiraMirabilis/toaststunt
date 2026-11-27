/*****************************************************************************
 * The incremental database backend, PagedDatabase.
 *
 * The object graph lives in memory exactly as in the flat-file backend,
 * whose semantics this class inherits unchanged.  Instead of dumping
 * the whole graph to a text file, it persists it to a database on disk
 * through a storage engine (a DbStore, see db_store.h): SQLite
 * (sqlite_store.cc) or libmdbx (mdbx_store.cc).  This class decides what
 * is written and when, and what is kept loaded; the store knows the layout
 * on disk.  What follows describes the SQLite store, whose layout is the
 * model; mdbx_store.cc describes where libmdbx differs.
 *
 * Schema (see sqlite_store.cc):
 *   meta(key, value)            schema/codec/db versions, server, last
 *                               used objid, users, next anonymous object
 *                               and waif numbers
 *   runtime(id = 1, ...)        values pending finalization, the task queue
 *                               and active connections, as DbWriter text
 *   objects(id, ...)            one row per object; id < 0 is the
 *                               anonymous object number -id
 *   propdefs(object, idx, name)
 *   verbs(object, idx, ...)     with the code as written, or the listing
 *                               rebuilt from the program (`written')
 *   propvals(object, definer, name, owner, perms, type, value, has_anon,
 *            has_waif)
 *   waifs(id, class, owner, props)
 *
 * Property values (and values in general) use a hybrid encoding: `type' is
 * the type code of the text format, and `value' holds an INTEGER (int, obj,
 * err, anonymous object number or -1 for an invalid one), a REAL (float), a
 * BLOB (string, byte-exact) or NULL (clear); lists and maps are a BLOB in
 * a compact binary format.  `has_anon' is set if the value refers to an
 * anonymous object by number, and `has_waif' if it refers to a waif.
 *
 * A database is always used in place.  If the output file is not the input
 * file, the input is first copied to it; a text or JSONL input, a database
 * of the other engine, or one in an older format, is loaded in full and
 * written out as a new database.
 *
 * Anonymous objects get a persistent number the first time a value written
 * to the database refers to them, and are stored like other objects.  Once
 * one becomes invalid its row is deleted, but references to it keep its
 * number; a number without a row loads as an invalid object.
 *
 * Waifs, whose identity values share, likewise get a persistent number the
 * first time a stored value refers to them, and a row of their own holding
 * their class, owner and property values by name (so that changes to the
 * class's waif properties can't shift them).  Values, including the
 * runtime state, refer to waifs by number.  A waif's row is rewritten when
 * its values change in place and deleted when it is freed; rows that
 * nothing refers to any more are dropped at the next start.
 *
 * Changes are written incrementally.  The change hooks of FlatFileDatabase
 * record which parts of which objects changed.  At most once per commit
 * interval (MOO_DB_COMMIT_INTERVAL seconds, default 1), flush(), which
 * runs between tasks, takes a snapshot of the changed rows and the runtime
 * state as a DbBatch: scalars are copied, and strings and values are held by
 * reference, which (since values are copy-on-write) keeps them unchanged.
 * A writer thread then encodes the batch and commits it in one transaction
 * while the server carries on.  One batch is in flight at a time; changes
 * made meanwhile go into the next one.  So each commit is a consistent
 * snapshot, and the main thread's cost is proportional to the number of
 * changed rows, not their size.
 *
 * Verb programs are loaded lazily: loading an object reads its verbs
 * without their code, which is read and compiled when the program is first
 * needed (see fault_program() in flatfile_db.h).  Writing such a verb
 * out again copies the stored source.  The main thread reads through the
 * store's reading side, which it can do while the writer commits.  A
 * verb whose program is unloaded is unchanged since it was read or last
 * committed, and (see delete_verb()) still at the same position, so the
 * committed row is current.  Anonymous objects are always loaded in full,
 * as is everything when the database is being written as text or JSONL.
 *
 * Property values are loaded lazily too, an object at a time: start-up
 * reads only the objects, their propdefs and their verbs.  An object whose
 * values are unloaded is unchanged, and so is its property layout (see
 * need_propvals() in flatfile_db.h), so again the committed rows are
 * current.  Values on disk may hold the only references to an anonymous
 * object or a waif, which the reference count in memory then doesn't
 * include; so each object with unloaded values holds a reference (in
 * `ref_pins') to every anonymous object and waif its stored values refer
 * to.
 * `has_anon' and `has_waif' are what find those values at start-up without
 * decoding all the others.
 * unload_propvals() is the inverse of loading.
 *
 * Large values (strings, lists and maps stored in more than `large_value'
 * bytes, MOO_DB_LARGE_VALUE) are left out when an object's values are
 * loaded, unless they refer to anonymous objects: so the pins above are
 * unaffected.  Their slots hold a value of type TYPE_UNLOADED until the
 * value itself is read (fault_value()), and loaded large values (PV_LARGE,
 * judged by their size in memory) are unloaded one by one, with a second
 * chance bit of their own (evict_large()).
 *
 * With a cache limit ($server_options.db_cache_mb, or by default
 * MOO_DB_CACHE_MB; megabytes), flush() unloads values and programs
 * again while the loaded ones take more than that, choosing by a clock
 * (second chance) sweep over the objects.  Only what is certain to be on
 * disk as it is in memory is unloaded: never an object with uncommitted
 * changes or in the batch in flight, and nothing at all while a change is
 * pending that affects the stored form of objects not themselves marked
 * as changed.  Unloading happens only in flush(), that is, between tasks.
 * MOO_DB_EVICT=all or =random[:seed] unloads all (or a random half)
 * of what it can at every flush(), for testing.  A limit below what the
 * server keeps using makes it load the same values and programs over and
 * over; check_thrashing() logs a warning when, within a minute, a quarter
 * of the limit's worth is loaded again less than a minute after the limit
 * unloaded it.
 *
 * The alternative to a limit is an idle time
 * ($server_options.db_cache_seconds, MOO_DB_CACHE_SECONDS):
 * evict_idle() then looks at every object a few times per idle time and
 * unloads what was not used the last `idle_sweeps' times it looked, under
 * the same conditions.  Nothing records when something was used: objects
 * and large values count the looks since (`Object::idle', PV_IDLE_*).
 *
 * The writer thread only reads batches and talks to the store.  Everything
 * else (reference counts, anonymous objects, logging, mymalloc()) stays on
 * the main thread, which also releases a batch once it is done.
 *
 * With MOO_DB_AUDIT=1, every batch is waited for and the database then
 * compared with a full rewrite of the in-memory database; with
 * MOO_DB_AUDIT=final, commits stay concurrent and the comparison is
 * made once, at shutdown (for testing).
 *
 * The server options and environment variables above were named for
 * SQLite before there was a second engine: $server_options.sqlite_cache_mb
 * and .sqlite_cache_seconds, and MOO_SQLITE_* for each MOO_DB_*, are still
 * read when the new name is not set.
 *
 * This header is private to paged_db.cc and the stores.
 *****************************************************************************/

#ifndef PagedDatabase_h
#define PagedDatabase_h 1

#include <stdint.h>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "db_store.h"
#include "flatfile_db.h"

class PagedDatabase : public FlatFileDatabase
{
public:
    explicit PagedDatabase(const char *default_format);
    virtual ~PagedDatabase();

    const char *usage_string(void) override;
    int initialize(int *pargc, char ***pargv) override;
    int load(void) override;
    int flush(enum db_flush_type type) override;
    bool checkpoints_async(void) override;
    Num disk_size(void) override;
    void shutdown(void) override;
    int set_dump_format(const char *format) override;
    void set_cache_limit(int megabytes, int idle_seconds) override;
    void set_compression(int enabled) override;

    Var read_anonymous(DbReader& reader) override;
    void write_anonymous(DbWriter& writer, Var v) override;
    void free_anonymous_object(AnonObject *obj) override;
    Var read_waif(DbReader& reader) override;
    void write_waif(DbWriter& writer, Var v) override;
    void note_waif_changed(Waif *w) override;
    void note_waif_freed(Waif *w) override;

    /*********** For the stores (main thread only) ***********/

    int64_t rowid_of(Object *o);
    long large_value_threshold(void) const { return large_value; }
    uint64_t property_layout_hash(Object *o);
    uint64_t property_layout_hash(Object *o, int64_t rowid,
				  const std::vector<std::pair<Object *, int> >& layout);
    void get_property_layout(Object *o,
			     std::vector<std::pair<Object *, int> >& out) {
	priv_property_layout(o, out);
    }

    /* Decoding stored values. */
    Var resolve_anon_id(int64_t id) { return anon_from_ref_id((Objid) id); }
    Var resolve_waif_id(int64_t id) { return waif_from_ref_id(id); }
    bool load_json_decode(const std::string& text, Var *out) {
	return json_decode_value(text, out);
    }
    Program *load_compile_source(const std::string& source, bool written,
				 Objid oid, int index) {
	return program_from_source(source, written, oid, index);
    }
    static Program *unloaded_program_sentinel(void) { return unloaded_program; }
    bool load_place_propvals(Object *o, std::vector<PendingPropval>& pending,
			     size_t begin, size_t end) {
	return json_place_propvals(o, pending, begin, end);
    }

    /* What check_schema() found. */
    static bool load_accept_db_version(long long v) {
	return accept_stored_db_version(v);
    }
    static bool load_accept_stunt_fork_db_version(long long v) {
	return accept_stunt_fork_db_version(v);
    }
    void set_positional_waifs(bool on) { positional_waifs = on; }

    /* For load_db(), in the order it uses them. */
    void set_next_anon(int64_t n) { next_anon = n; }
    void set_next_waif(int64_t n) { next_waif = n; }
    void load_set_all_users(Var users) { priv_set_all_users(users); }
    void register_anon_slot(int64_t anon_num, Objid slot) {
	anon_slot[anon_num] = slot;
    }
    Objid lookup_anon_slot(int64_t anon_num) const {
	auto it = anon_slot.find(anon_num);
	return it == anon_slot.end() ? NOTHING : it->second;
    }
    void set_loading_io(bool on) { store_io = loading = on; }
    bool load_positional_waifs(void) const { return positional_waifs; }
    void load_begin_waifs(void);
    void load_register_waif(int64_t id, Objid _class, Objid owner);
    int load_replay_runtime(int which, const std::string& text);
    Object *load_new_permanent_object(Objid oid);
    void load_pad_recycled(Objid up_to);
    Object *load_object_by_slot(Objid slot) {
	return (slot >= 0 && slot < max_objects) ? objects[slot] : nullptr;
    }
    Num load_num_objects(void) const { return num_objects; }
    Propdef load_new_propdef(Str name) { return priv_new_propdef(name); }
    void load_link_anon_parents(Object *o);
    void load_set_program(Object *o, int index, Program *program);
    bool load_waif_props(int64_t id,
			 std::vector<std::pair<std::string, Var> >&& props);
    void pin_refs_for_object(Object *o, Var v);
    bool load_validate_hierarchies(void) { return ng_validate_hierarchies(); }
    void load_finish_waifs(bool ok);
    void finalize_loaded_anons(const std::vector<int64_t>& anon_rows,
			       const std::vector<bool>& anon_loaded,
			       Objid last);
    void load_finish(void);
    void clear_anon_slots(void) { anon_slot.clear(); }

protected:
    Objid anon_ref_id(Var v) override;
    Var anon_from_ref_id(Objid id) override;

    void note_changed(Object *o, unsigned parts) override;
    void note_changed_slot(Object *o, int slot) override;
    void note_changed_verb(Object *o, int index) override;
    void note_destroyed(Object *o) override;
    void note_all_changed(void) override;
    void note_waifs_renamed(void) override;
    void note_waif_propdefs_cleared(Object *o) override;
    void note_owner_gone(Objid obj) override;

    void fault_propvals(Object *o) override;
    void fault_slots(Object *o) override;
    void fault_value(Object *o, int slot) override;
    void unfault_propvals(Object *o) override
	{ if (evictable(o)) unload_propvals(o); }
    void fault_program(Object *o, int index) override;
    std::string stored_source(Object *o, int index, bool *written) override;

private:
    /* Lifecycle, batches and the writer thread */
    bool create_new_db(void);
    DbBatch *build_batch(bool full, bool audit);
    void snapshot_object(DbBatch& b, Object *o, int64_t rowid,
			 unsigned parts, const std::set<int> *slots,
			 const std::set<int> *verbs);
    Var snapshot_value(DbBatch& b, Var v);
    void snapshot_waif(DbBatch& b, Waif *w);
    void number_refs(DbBatch& b, Var v);
    bool finish_batch(DbBatch *b);
    void restore_changes(DbBatch *b);
    void forget_in_flight(Object *o);
    void forget_waif_in_flight(Waif *w);
    void release_batch(DbBatch *b, bool unchanged = false);
    void submit(DbBatch *b);
    DbBatch *reap(bool wait);
    bool commit(const char *reason, bool wait, bool checkpoint);
    void writer_main(void);
    bool start_writer(void);
    void stop_writer(void);
    std::string meta_fingerprint(void);
    bool audit(void);
    const char *tag(void) const { return store ? store->log_tag() : "DB"; }

    /* Pins, loading on demand and unloading */
    void collect_refs(Var v, std::vector<Var>& out, bool *unstorable);
    void release_pins(Object *o);
    bool unload_propvals(Object *o);
    void load_values(Object *o, bool skip_large);
    bool evict_value(Object *o, unsigned slot);
    bool evict_large(Object *o, bool all);
    void evict_idle(void);
    void charge_values(Object *o);
    void charge_programs(Object *o);
    void charge_everything(void);
    bool evictable(Object *o);
    bool evict_object(Object *o);
    void evict(void);
    void note_load(Object *o, size_t bytes);
    void check_thrashing(time_t now);
    bool load_program(Object *o, int index, int64_t rowid);
    bool anon_still_valid(Object *o);
    int64_t waif_ref_id(Waif *w);
    Var waif_from_ref_id(int64_t id);

    /* Files and mode. */
    char *db_path = nullptr;		/* the database we write */
    std::string input_format;		/* "flatfile", "sqlite" or "mdbx" */
    std::string output_format;		/* "sqlite" or "mdbx" */
    bool flat_mode = false;		/* writing text or JSONL instead */
    std::unique_ptr<DbStore> store;	/* of the database we write */
    bool lazy = false;			/* leave what we can unloaded */

    /* The writer thread. */
    std::thread writer;
    std::mutex mu;
    std::condition_variable cv;
    DbBatch *pending = nullptr;		/* handed to the writer */
    DbBatch *completed = nullptr;	/* finished by the writer */
    bool stopping = false;
    DbBatch *in_flight = nullptr;	/* submitted and not yet reaped */
    bool checkpoint_wanted = false;

    /* Anonymous objects. */
    std::unordered_map<Object *, int64_t> anon_numbers;
    std::unordered_set<Object *> anon_retired;	/* numbered, but invalid
					 * and no longer stored */
    int64_t next_anon = 1;
    bool store_io = false;		/* reading or writing the database,
					 * as opposed to a text dump */
    bool full_pass = false;		/* writing every object */
    bool audit_pass = false;		/* building the audit copy */
    std::unordered_set<Object *> anon_queued;
    std::vector<Object *> anon_queue;	/* referenced, still to snapshot */

    /* While loading: anonymous object number -> load slot. */
    std::unordered_map<int64_t, Objid> anon_slot;
    bool loading = false;

    /* The inverse of anon_numbers, for values loaded later. */
    std::unordered_map<int64_t, Object *> anon_by_number;

    /* For each object whose property values are unloaded, a reference to
     * every anonymous object and waif that the stored values refer to.
     */
    std::unordered_map<Object *, std::vector<Var> > ref_pins;

    /* Changes not yet in a batch. */
    struct Dirty {
	unsigned parts = 0;		/* CH_* */
	std::set<int> slots;		/* property values */
	std::set<int> verbs;
    };
    bool tracking = false;		/* recording changes */
    std::unordered_map<Object *, Dirty> dirty;
    std::set<int64_t> deleted_rows;
    bool everything_changed = false;

    /* Waifs (see waif_ref_id()). */
    std::unordered_map<Waif *, int64_t> waif_numbers;
    int64_t next_waif = 1;
    std::unordered_set<Waif *> waif_queued;
    std::vector<Waif *> waif_queue;	/* referenced, still to snapshot */
    std::unordered_set<Waif *> waif_dirty;	/* changed since the last batch */
    std::set<int64_t> deleted_waifs;	/* freed since the last batch */
    std::unordered_set<Objid> waif_classes_changed;	/* whose waifs may
					 * need bringing up to date */

    /* fixup_owners() can't fix unloaded property values, so the next batch
     * fixes them on disk; values loaded before that batch has committed
     * are fixed as they load.
     */
    std::vector<Objid> owner_fixups;	/* not yet in a batch */
    std::multiset<Objid> owner_fixups_uncommitted;
    std::unordered_map<int64_t, Var> waif_slot;	/* while loading */
    std::vector<std::pair<Waif *, std::vector<std::pair<std::string, Var> > > >
	waif_values;			/* while loading: to be restored once
					 * the classes are loaded */
    std::unordered_map<int64_t, Waif *> waif_by_number;
    bool positional_waifs = false;	/* loading an older database, which
					 * stored waifs as the text format
					 * does */
    std::string keep_input_as;		/* where create_new_db() moves the
					 * input it replaces, if anywhere */
    std::vector<std::string> input_sidecars;	/* the suffixes of the files
					 * next to an input that
					 * create_new_db() replaces */
    std::string last_runtime[3];	/* as last committed */
    bool runtime_written = false;
    std::string last_meta;		/* meta_fingerprint() as last written */

    /* Compression of the values stored on their own, for a store that
     * supports it ($server_options.db_compress, MOO_MDBX_COMPRESS).
     */
    int default_compress = -1;		/* MOO_MDBX_COMPRESS; -1: the
					 * store's default */
    bool desired_compress = true;
    bool compress_initialized = false;
    bool recompress_pending = false;	/* the next batch converts what is
					 * stored */

    /* The cache: the property values and verb programs of permanent
     * objects that are loaded.  What is unchanged since it was loaded or
     * committed can be unloaded again (see evict()).
     */
    size_t cache_bytes = 0;		/* sum of the objects' *_bytes */
    size_t cache_limit = 0;		/* evict above this; 0 for never */
    int default_cache_mb = 0;		/* MOO_DB_CACHE_MB */
    int default_cache_seconds = 0;	/* MOO_DB_CACHE_SECONDS */
    int cache_seconds = 0;		/* without a limit: unload what has
					 * not been used for this long */
    int idle_interval = 1;		/* seconds between evict_idle()s */
    int idle_sweeps = 1;		/* how many of them make cache_seconds */
    time_t last_idle_sweep = 0;
    bool warned_both = false;
    enum { EVICT_BUDGET, EVICT_ALL, EVICT_RANDOM } evict_mode = EVICT_BUDGET;
    unsigned evict_random = 1;		/* for EVICT_RANDOM */
    int clock_hand = 0;
    long large_value = 16384;		/* values above this many bytes are
					 * loaded and unloaded on their own;
					 * MOO_DB_LARGE_VALUE */
    bool large_value_overridden = false;
    unsigned long cache_loads = 0, cache_evictions = 0;
    unsigned long cache_reloads = 0;	/* of what the limit had unloaded
					 * less than THRASH_SECONDS before */

    /* Thrashing: with a limit below what the server keeps using, flush()
     * unloads what tasks load again straight after.  Counted over
     * THRASH_SECONDS at a time (check_thrashing()).
     */
    static const unsigned THRASH_SECONDS = 60;
    time_t thrash_window_start = 0;
    unsigned long window_reloads = 0;
    size_t window_reload_bytes = 0;
    time_t last_thrash_warning = 0;

    double commit_interval = 1.0;	/* seconds */
    double last_commit = 0;

    /* Audit mode. */
    enum { AUDIT_NONE, AUDIT_EVERY, AUDIT_FINAL } audit_mode = AUDIT_NONE;
    bool audit_failed = false;
};

#endif				/* !PagedDatabase_h */
