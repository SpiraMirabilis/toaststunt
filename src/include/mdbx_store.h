/*****************************************************************************
 * The libmdbx storage engine of the incremental database backend (see
 * paged_db.h and db_store.h; mdbx_store.cc describes the layout on disk).
 *
 * Where the SQLite store has a row per verb, propdef and property value,
 * this one packs an object into a few records: one with everything but
 * its property values and verb code (so start-up reads one record per
 * object), one with all its property values, and one per verb.  Large
 * values (strings, lists and maps whose encoding takes more than
 * MOO_DB_LARGE_VALUE bytes, by default 4096, and that refer to no
 * anonymous object or waif) are stored on their own, optionally compressed
 * with LZ4, so that rewriting an object's values need not rewrite them.
 * Next to a verb's source it keeps the compiled program, which is used
 * instead of compiling the source when it was written by a server that
 * compiles alike.
 *
 * A database is one file, DB, with a lock file DB-lck next to it while it
 * is open.  Commits are not synced to disk one by one (MOO_MDBX_SYNC); a
 * checkpoint and a shutdown are.
 *
 * This header is private to mdbx_store.cc and database.cc.
 *****************************************************************************/

#ifndef MdbxStore_h
#define MdbxStore_h 1

#include "config.h"

#ifdef MDBX_FOUND

#include <stdint.h>

#include <atomic>
#include <string>
#include <vector>

#ifdef MDBX_VENDORED
#include "mdbx/mdbx.h++"
#else
#include <mdbx.h++>
#endif

#include "bin_codec.h"
#include "db_store.h"
#include "paged_db.h"

class MdbxStore : public DbStore
{
public:
    MdbxStore();
    virtual ~MdbxStore();

    const char *log_tag() const override { return "MDBX"; }
    const char *format_name() const override { return "mdbx"; }
    bool packs_object_header() const override { return true; }
    bool packs_propvals() const override { return true; }
    bool caches_bytecode() const override { return true; }
    long default_large_value() const override { return 4096; }
    void set_large_value(long bytes) override { large_threshold = bytes; }
    const char *const *sidecar_suffixes() const override;

    bool open_reader(const char *path, bool create, bool readonly,
		     std::string& err) override;
    void close_reader() override;
    bool is_reader_open() const override { return static_cast<bool>(env); }
    bool create_schema(std::string& err) override;
    bool check_schema(PagedDatabase& db, bool *old_format) override;
    bool input_is_stunt_fork() const override { return fork; }
    bool upgrade_db_version() override;
    bool open_writer(const char *path, std::string& err) override;
    void close_writer() override;
    bool copy_db(const char *from, const std::string& to) override;
    void remove_files(const std::string& path) override;
    Num disk_size(const char *path) override;

    bool load_db(PagedDatabase& db, bool lazy) override;

    bool fault_propvals(PagedDatabase& db, Object *o, int64_t rowid,
			bool skip_large) override;
    bool fault_single_value(PagedDatabase& db, Object *o, int64_t rowid,
			    int slot, Var *out, bool *external) override;
    bool read_verb_source(int64_t rowid, int index, std::string *source,
			  bool *written) override;
    bool load_verb_program(PagedDatabase& db, Object *o, int64_t rowid,
			   int index, Program **out) override;

    void end_read_tick() override;

    bool supports_compression() const override { return lz4_available(); }
    bool default_compression() const override { return lz4_available(); }
    void set_compression_pref(bool enabled) override {
	compress_pref.store(enabled && lz4_available());
    }
    bool read_stored_compression(bool *out) override;

    bool run_batch(DbBatch& b) override;
    bool run_batch_init(DbBatch& b) override;
    bool audit_compare(PagedDatabase& db, const char *live_path,
		       DbBatch& full_batch) override;

private:
    struct Maps {
	mdbx::map_handle meta;
	mdbx::map_handle runtime;
	mdbx::map_handle objects;
	mdbx::map_handle propvals;
	mdbx::map_handle largevals;
	mdbx::map_handle verbs;
	mdbx::map_handle waifs;		/* not in the fork's format */
	mdbx::map_handle ref_pins;	/* the fork's is `anon_pins' */
    };

    mdbx::txn& ensure_rtxn();
    void open_maps(mdbx::txn& tx, bool create);
    bool meta_get_i64(mdbx::txn& tx, const char *key, int64_t *out);
    bool meta_get_str(mdbx::txn& tx, const char *key, std::string *out);
    bool read_objid(BinReader& r, Objid *out);
    bool decode_obj_list(BinReader& r, Var *out);
    bool decode_object_blob(PagedDatabase& db, Object *o, int64_t rowid,
			    const uint8_t *data, size_t len, bool lazy);
    bool decode_propvals_blob(PagedDatabase& db, mdbx::txn& tx, Object *o,
			      int64_t rowid, const uint8_t *data, size_t len,
			      bool skip_large);
    bool read_large_slot(PagedDatabase& db, mdbx::txn& tx, int64_t rowid,
			 int64_t definer, uint32_t propdef_idx, Var *out,
			 bool *found);
    bool load_waifs(PagedDatabase& db, mdbx::txn& tx, bool values);
    bool load_everything(PagedDatabase& db, bool lazy);
    BinLoader loader_for(PagedDatabase& db);
    void fix_owners(mdbx::txn_managed& tx, const std::vector<Objid>& gone,
		    size_t *bytes);
    bool run_batch_impl(DbBatch& b);

    mdbx::env_managed env;
    mdbx::txn_managed rtxn;		/* the main thread's reads */
    bool rtxn_active = false;
    bool is_readonly = false;
    bool fork = false;			/* a database the stunt fork wrote */
    Maps map;

    /* The writer thread's buffers, reused from one record to the next. */
    std::vector<uint8_t> wbuf, vbuf, cbuf;

    /* The main thread's, for decompressing. */
    std::vector<uint8_t> rscratch;

    long large_threshold = 4096;
    uint64_t bytecode_stamp;
    std::atomic<bool> compress_pref{true};
    mdbx::env::durability durability_mode
	= mdbx::env::durability::lazy_weak_tail;
    intptr_t max_size_bytes = 16LL * mdbx::env::geometry::GiB;
    bool max_size_overridden = false;
};

/* Has libmdbx log only errors.  For the start of main(), before the server
 * forks anything.
 */
extern void mdbx_init_logging(void);

#endif				/* MDBX_FOUND */
#endif				/* !MdbxStore_h */
