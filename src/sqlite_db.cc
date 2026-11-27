/*****************************************************************************
 * The SQLite database backend: building and committing batches, the writer
 * thread, anonymous objects and the external interface.  See sqlite_db.h.
 *****************************************************************************/

#include "config.h"

#ifdef SQLITE3_FOUND

#include <pthread.h>
#include <signal.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include <string>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "dbio.h"
#include "list.h"
#include "log.h"
#include "map.h"
#include "server.h"
#include "sqlite_db.h"
#include "storage.h"
#include "str_intern.h"
#include "utils.h"
#include "version.h"
#include "waif.h"

static double
now_seconds(void)
{
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

SqliteDatabase::~SqliteDatabase()
{
    if (writer.joinable())
	stop_writer();
}


/*********** Change tracking ***********/

void
SqliteDatabase::note_changed(Object *o, unsigned parts)
{
    if (tracking)
	dirty[o].parts |= parts;
}

void
SqliteDatabase::note_changed_slot(Object *o, int slot)
{
    if (tracking)
	dirty[o].slots.insert(slot);
}

void
SqliteDatabase::note_changed_verb(Object *o, int index)
{
    if (tracking)
	dirty[o].verbs.insert(index);
}

void
SqliteDatabase::note_destroyed(Object *o)
{
    release_pins(o);
    cache_bytes -= o->value_bytes + o->program_bytes;
    o->value_bytes = o->program_bytes = 0;
    if (!tracking)
	return;

    sqlite3_int64 rowid = rowid_of(o);

    if (o->id > NOTHING || rowid != 0)
	deleted_rows.insert(rowid);
    if (o->id > NOTHING)
	waif_classes_changed.insert(o->id);	/* its waifs become invalid */
    dirty.erase(o);
    forget_in_flight(o);
}

void
SqliteDatabase::note_waif_changed(Waif *w)
{
    /* Only a waif with a number has a row to rewrite. */
    if (tracking && waif_numbers.count(w))
	waif_dirty.insert(w);
}

void
SqliteDatabase::note_waif_freed(Waif *w)
{
    auto it = waif_numbers.find(w);

    if (it != waif_numbers.end()) {
	if (tracking)
	    deleted_waifs.insert(it->second);
	waif_by_number.erase(it->second);
	waif_numbers.erase(it);
    }
    waif_dirty.erase(w);
    forget_waif_in_flight(w);
    if (waif_queued.erase(w)) {
	for (Waif *&q : waif_queue)
	    if (q == w)
		q = nullptr;
    }
}

void
SqliteDatabase::note_waifs_renamed(void)
{
    if (tracking)
	for (auto& n : waif_numbers)
	    waif_dirty.insert(n.first);
}

void
SqliteDatabase::note_owner_gone(Objid obj)
{
    if (tracking) {
	owner_fixups.push_back(obj);
	owner_fixups_uncommitted.insert(obj);
    }
}

void
SqliteDatabase::note_waif_propdefs_cleared(Object *o)
{
    if (tracking && o->id > NOTHING)
	waif_classes_changed.insert(o->id);
}

void
SqliteDatabase::note_all_changed(void)
{
    if (tracking)
	everything_changed = true;
}

/* Object O is going away: drop it from the bookkeeping of the batch in
 * flight, so that a failed batch doesn't bring it back.  (The writer never
 * looks at the bookkeeping, and the batch's rows don't point at O.)
 */
void
SqliteDatabase::forget_in_flight(Object *o)
{
    Batch *b = in_flight;

    if (!b)
	return;
    b->work_parts.erase(o);
    b->work_slots.erase(o);
    b->work_verbs.erase(o);
    for (Object *&g : b->gone)
	if (g == o)
	    g = nullptr;
    for (Object *&n : b->numbered)
	if (n == o)
	    n = nullptr;
}

/* Likewise for waif W. */
void
SqliteDatabase::forget_waif_in_flight(Waif *w)
{
    Batch *b = in_flight;

    if (!b)
	return;
    b->work_waifs.erase(w);
    b->written_waifs.erase(w);
    for (Waif *&n : b->numbered_waifs)
	if (n == w)
	    n = nullptr;
}


/*********** Building batches (main thread) ***********/

static inline bool
may_refer(Var v)
{
    return v.is_collection() || v.type == TYPE_WAIF;
}

/* Numbers the anonymous objects and waifs V refers to (see anon_ref_id()
 * and waif_ref_id(), which queue new ones for writing) and records the
 * numbers for the writer.  A waif's own values are taken when its row is.
 */
void
SqliteDatabase::number_refs(Batch& b, Var v)
{
    switch ((int) v.type) {
    case TYPE_ANON:
	if (!b.anon_refs.count(v.v.anon))
	    b.anon_refs[v.v.anon] = anon_ref_id(v);
	break;
    case TYPE_WAIF:
	if (!b.waif_refs.count(v.v.waif))
	    b.waif_refs[v.v.waif] = waif_ref_id(v.v.waif);
	break;
    case TYPE_LIST:
	for (Num i = 1; i <= v.v.list[0].v.num; i++)
	    if (may_refer(v.v.list[i]))
		number_refs(b, v.v.list[i]);
	break;
    case TYPE_MAP:
	{
	    std::pair<SqliteDatabase *, Batch *> d(this, &b);

	    mapforeach(v, [](Var key, Var value, void *data, int) -> int {
		    auto *d = (std::pair<SqliteDatabase *, Batch *> *) data;

		    if (may_refer(key))
			d->first->number_refs(*d->second, key);
		    if (may_refer(value))
			d->first->number_refs(*d->second, value);
		    return 0;
		}, &d);
	}
	break;
    }
}

/* Returns a reference to V for batch B, with an iterator replaced by its
 * current value (as the text format stores it).
 */
Var
SqliteDatabase::snapshot_value(Batch& b, Var v)
{
    if (v.type == TYPE_ITER) {
	var_pair pair;

	v = iterget(v, &pair) ? pair.a : clear;
    }
    if (may_refer(v))
	number_refs(b, v);
    return var_ref(v);
}

/* Adds the row of waif W, which has a number, to batch B.  Its values are
 * copied, since a waif changes in place.
 */
void
SqliteDatabase::snapshot_waif(Batch& b, Waif *w)
{
    std::vector<std::pair<Str, Var> > props;
    Batch::WaifRow r;

    waif_props(w, props);	/* may first bring W up to date */
    r.id = waif_numbers[w];
    r._class = w->_class;
    r.owner = w->owner;
    for (auto& p : props)
	r.props.push_back(std::make_pair(str_ref(p.first),
					 snapshot_value(b, p.second)));
    b.waifs.push_back(std::move(r));
    if (!audit_pass) {
	waif_dirty.erase(w);	/* as just taken */
	if (b.full)
	    b.written_waifs.insert(w);
    }
}

/* Adds the given parts of object O, stored as ROWID, to batch B: all of
 * them for CH_ALL; otherwise also the single property values SLOTS and
 * verbs VERBS (either may be null).
 */
void
SqliteDatabase::snapshot_object(Batch& b, Object *o, sqlite3_int64 rowid,
				unsigned parts, const std::set<int> *slots,
				const std::set<int> *verbs)
{
    bool all = (parts & CH_ALL) == CH_ALL;

    if (!b.full) {
	unsigned del = all ? CH_ALL : (parts & (CH_VERBS | CH_PROPDEFS
						 | CH_PROPVALS));
	if (del)
	    b.deletes.push_back(Batch::Delete{rowid, del});
    }

    if (parts & CH_OBJECT) {
	Batch::ObjRow r;

	r.id = rowid;
	r.name = str_ref(o->name);
	r.flags = o->flags;
	r.owner = o->owner;
	r.location = o->location.v.obj;
	r.contents = var_ref(o->contents);
	r.parents = var_ref(o->parents);
	r.children = var_ref(o->children);
	r.last_move = var_ref(o->last_move);
	b.objs.push_back(r);
    }

    auto add_verb = [&](int i) {
	Verbdef *v = &o->verbdefs[i];
	unsigned short perms = (unsigned short) v->perms;
	Batch::VerbRow r;

	r.object = rowid;
	r.idx = i;
	r.names = str_ref(v->name);
	r.owner = v->owner;
	r.flags = perms & ~((OBJMASK << DOBJSHIFT) | (OBJMASK << IOBJSHIFT));
	r.dobj = (perms >> DOBJSHIFT) & OBJMASK;
	r.prep = v->prep;
	r.iobj = (perms >> IOBJSHIFT) & OBJMASK;
	r.has_code = v->program != nullptr;
	r.written = false;
	if (r.has_code)
	    r.code = verb_source(o, i, &r.written);
	b.verbs.push_back(std::move(r));
    };
    if (parts & CH_VERBS) {
	for (int i = 0; i < o->nverbdefs; i++)
	    add_verb(i);
    } else if (verbs)
	for (int i : *verbs)
	    if (i < o->nverbdefs)
		add_verb(i);

    if (parts & CH_PROPDEFS)
	for (int i = 0; i < o->propdefs.cur_length; i++)
	    b.propdefs.push_back(Batch::PropdefRow{rowid, i,
						   str_ref(o->propdefs.l[i].name)});

    if ((parts & CH_PROPVALS) || (slots && !slots->empty())) {
	std::vector<std::pair<Object *, int> > layout;

	if (parts & CH_PROPVALS)
	    need_propvals(o);
	else
	    need_slots(o);
	priv_property_layout(o, layout);
	if (layout.size() != o->nval) {
	    errlog("SQLITE: Object %lld has %u property values but %u "
		   "property slots; not writing them\n", (long long) rowid,
		   o->nval, (unsigned) layout.size());
	    return;
	}
	auto add_propval = [&](unsigned i) {
	    Object *definer = layout[i].first;
	    Pval *p = &o->propval[i];
	    Batch::PropvalRow r;

	    need_value(o, i);
	    r.object = rowid;
	    r.definer = definer == o ? rowid : rowid_of(definer);
	    r.name = str_ref(definer->propdefs.l[layout[i].second].name);
	    r.owner = p->owner;
	    r.perms = p->perms;
	    r.value = snapshot_value(b, p->var);
	    b.propvals.push_back(r);
	};
	if (parts & CH_PROPVALS) {
	    for (unsigned i = 0; i < o->nval; i++)
		add_propval(i);
	} else
	    for (int i : *slots)
		if ((unsigned) i < o->nval)
		    add_propval(i);
    }
}

std::string
SqliteDatabase::meta_fingerprint(void)
{
    return std::to_string(last_used_objid()) + " "
	   + std::to_string(next_anon) + " " + std::to_string(next_waif) + " "
	   + json_encode_value(all_users_list);
}

/* Takes a snapshot of the recorded changes (or, if FULL, of everything)
 * as a new batch, moving the changes into the batch's bookkeeping.
 * Returns null if there is nothing to write.  With AUDIT, builds a full
 * batch for comparison without touching any bookkeeping.
 */
Batch *
SqliteDatabase::build_batch(bool full, bool audit)
{
    double t0 = now_seconds();
    Batch *b = new Batch;

    b->full = full;
    sqlite_io = true;
    full_pass = full;
    audit_pass = audit;
    anon_queue.clear();
    anon_queued.clear();
    waif_queue.clear();
    waif_queued.clear();

    /* The runtime state comes first: it may refer to anonymous objects
     * and waifs for the first time, which then have to be written too.
     */
    for (int i = 0; i < 3; i++)
	b->runtime[i] = capture_runtime_text(i == 0 ? runtime.write_pending_finalization
					     : i == 1 ? runtime.write_task_queue
					     : runtime.write_connections);

    /* Waifs of classes whose waif properties have changed are brought up
     * to date (by snapshot_waif()), as they would be when next used.
     */
    if (!audit)
	b->owner_fixups.swap(owner_fixups);

    if (!audit && !waif_classes_changed.empty()) {
	for (auto& n : waif_numbers)
	    if (waif_classes_changed.count(n.first->_class))
		waif_dirty.insert(n.first);
	waif_classes_changed.clear();
    }

    if (full) {
	if (!audit) {
	    b->everything = everything_changed;
	    everything_changed = false;
	    b->work_waifs.swap(waif_dirty);
	    b->deleted_waifs.swap(deleted_waifs);
	    for (auto& d : dirty) {
		b->work_parts[d.first] = d.second.parts;
		b->work_slots[d.first] = d.second.slots;
		b->work_verbs[d.first] = d.second.verbs;
	    }
	    dirty.clear();
	    b->deleted.swap(deleted_rows);
	}
	b->write_runtime = true;
	Objid last = last_used_objid();
	for (Objid oid = 0; oid <= last; oid++)
	    if (valid(oid)) {
		bool unloaded = !values_loaded(objects[oid]);

		snapshot_object(*b, objects[oid], oid, CH_ALL, nullptr, nullptr);
		/* An audit leaves what is loaded as it was. */
		if (audit && unloaded && evictable(objects[oid]))
		    unload_propvals(objects[oid]);
	    }
    } else {
	/* Anonymous objects that have become invalid (by being recycled,
	 * or by changes to their ancestors) are no longer stored.  They keep
	 * their numbers (see anon_ref_id()), and a reference to a number
	 * without a row loads as an invalid object.
	 */
	for (auto& a : anon_numbers)
	    if (!anon_retired.count(a.first) && !anon_still_valid(a.first))
		b->gone.push_back(a.first);

	/* Changing an object's propdefs (renaming one, in particular)
	 * changes the keys of its own property values and its
	 * descendants'.
	 */
	std::vector<Object *> redefined;
	for (auto& d : dirty)
	    if (d.second.parts & CH_PROPDEFS)
		redefined.push_back(d.first);
	for (Object *o : redefined) {
	    Var obj = object_var(o);

	    dirty[o].parts |= CH_PROPVALS;

	    if (TYPE_OBJ == obj.type) {
		Var kid, kids = descendants(obj, false);
		int i, c;

		FOR_EACH(kid, kids, i, c)
		    dirty[priv_find_object(kid.v.obj)].parts |= CH_PROPVALS;
		free_var(kids);
	    }
	    for (auto& a : anon_numbers) {
		Var anon;

		anon.type = TYPE_ANON;
		anon.v.anon = static_cast<AnonObject *>(a.first);
		if (a.first != o && anon_still_valid(a.first)
		    && object_isa(anon, obj))
		    dirty[a.first].parts |= CH_PROPVALS;
	    }
	}

	std::unordered_map<Object *, Dirty> work;
	work.swap(dirty);
	for (Object *o : b->gone)
	    work.erase(o);
	b->deleted.swap(deleted_rows);
	for (Object *o : b->gone)
	    b->deleted.insert(-anon_numbers[o]);

	b->write_runtime = !runtime_written
			   || b->runtime[0] != last_runtime[0]
			   || b->runtime[1] != last_runtime[1]
			   || b->runtime[2] != last_runtime[2];

	for (sqlite3_int64 rowid : b->deleted)
	    b->deletes.push_back(Batch::Delete{rowid, CH_ALL});

	/* Waifs freed, and those changed in place. */
	b->deleted_waifs.swap(deleted_waifs);
	for (sqlite3_int64 id : b->deleted_waifs)
	    b->waif_deletes.push_back(id);
	b->work_waifs.swap(waif_dirty);
	for (Waif *w : b->work_waifs)
	    if (waif_queued.insert(w).second)
		waif_queue.push_back(w);

	for (auto& w : work) {
	    Object *o = w.first;
	    Dirty& d = w.second;
	    sqlite3_int64 rowid = rowid_of(o);

	    if (o->id == NOTHING
		&& (rowid == 0 || anon_retired.count(o) || !anon_still_valid(o)))
		continue;	/* an anonymous object not (yet, or no longer)
				 * stored */
	    snapshot_object(*b, o, rowid, d.parts, &d.slots, &d.verbs);
	    b->work_parts[o] = d.parts;
	    b->work_slots[o] = std::move(d.slots);
	    b->work_verbs[o] = std::move(d.verbs);
	}
    }

    /* Anonymous objects and waifs referred to for the first time (or, in
     * a full batch, at all), and waifs that changed; snapshotting them may
     * queue more.
     */
    for (size_t ai = 0, wi = 0;
	 ai < anon_queue.size() || wi < waif_queue.size(); ) {
	if (ai < anon_queue.size()) {
	    Object *o = anon_queue[ai++];

	    if (!o)
		continue;
	    if (!full)
		b->numbered.push_back(o);
	    snapshot_object(*b, o, -anon_numbers[o], CH_ALL, nullptr, nullptr);
	} else {
	    Waif *w = waif_queue[wi++];

	    if (!w)
		continue;
	    if (!full && !b->work_waifs.count(w))
		b->numbered_waifs.push_back(w);
	    snapshot_waif(*b, w);
	}
    }
    anon_queue.clear();
    anon_queued.clear();
    waif_queue.clear();
    waif_queued.clear();

    b->meta_fp = meta_fingerprint();
    if (full || b->meta_fp != last_meta) {
	b->write_meta = true;
	b->meta_int = {
	    {"schema_version", schema_version},
	    {"db_version", current_db_version},
	    {"last_used_objid", last_used_objid()},
	    {"next_anon", next_anon},
	    {"next_waif", next_waif},
	};
	b->meta_text = {
	    {"codec", codec_name},
	    {"server", "toaststunt"},
	    {"users", json_encode_value(all_users_list)},
	};
    }

    sqlite_io = full_pass = audit_pass = false;

    b->nchanged = b->work_parts.size() + b->deleted.size()
		  + b->waifs.size() + b->waif_deletes.size();
    b->snapshot_seconds = now_seconds() - t0;

    if (!full && b->deletes.empty() && b->objs.empty() && b->verbs.empty()
	&& b->propdefs.empty() && b->propvals.empty() && b->waifs.empty()
	&& b->waif_deletes.empty() && b->owner_fixups.empty()
	&& !b->write_runtime && !b->write_meta && b->gone.empty()) {
	release_batch(b);
	return nullptr;
    }
    return b;
}

#ifdef ENABLE_GC
/* Drops a reference to V that build_batch() took, when nothing can have
 * happened to V since (see audit()).  Unlike free_var(), which records a
 * container that keeps other references as a possible root of a garbage
 * cycle, this leaves the cycle collector's state as it was: V is no more
 * likely to be garbage than before the reference was taken.
 */
static void
drop_unchanged_ref(Var v)
{
    void *p = nullptr;

    switch ((int) v.type) {
    case TYPE_LIST:
	if (v.v.list == emptylist.v.list)
	    return;		/* as in free_var() */
	p = v.v.list;
	break;
    case TYPE_MAP:
	p = v.v.tree;
	break;
    case TYPE_ANON:
	p = v.v.anon;
	break;
    }
    if (p && refcount(p) > 1)
	delref(p);
    else
	free_var(v);
}
#else
#define drop_unchanged_ref free_var
#endif

/* Releases batch B.  With UNCHANGED, nothing has happened since it was
 * built (see drop_unchanged_ref()).
 */
void
SqliteDatabase::release_batch(Batch *b, bool unchanged)
{
    auto drop = [unchanged](Var v) {
	if (unchanged)
	    drop_unchanged_ref(v);
	else
	    free_var(v);
    };

    for (auto& r : b->objs) {
	free_str(r.name);
	drop(r.contents);
	drop(r.parents);
	drop(r.children);
	drop(r.last_move);
    }
    for (auto& r : b->verbs)
	free_str(r.names);
    for (auto& r : b->propdefs)
	free_str(r.name);
    for (auto& r : b->propvals) {
	free_str(r.name);
	drop(r.value);
    }
    for (auto& r : b->waifs)
	for (auto& p : r.props) {
	    free_str(p.first);
	    drop(p.second);
	}
    delete b;
}

/* Applies the outcome of batch B, which has been run, to the bookkeeping,
 * logs it and releases it.  Returns whether it succeeded.
 */
bool
SqliteDatabase::finish_batch(Batch *b)
{
    bool ok = b->ok;

    if (ok) {
	/* What changed may have changed in size. */
	if (cache_limit || cache_seconds || evict_mode != EVICT_BUDGET)
	    for (auto& w : b->work_parts) {
		charge_values(w.first);
		charge_programs(w.first);
	    }
	for (Object *o : b->gone)
	    if (o)
		anon_retired.insert(o);
	for (Objid obj : b->owner_fixups)
	    owner_fixups_uncommitted.erase(owner_fixups_uncommitted.find(obj));
	if (b->full) {
	    /* Waifs that the database no longer refers to have no row now;
	     * if one is stored again, it gets a new number (and a row).
	     */
	    for (auto it = waif_numbers.begin(); it != waif_numbers.end(); )
		if (b->written_waifs.count(it->first))
		    ++it;
		else {
		    waif_dirty.erase(it->first);
		    waif_by_number.erase(it->second);
		    it = waif_numbers.erase(it);
		}
	}
	if (b->write_runtime) {
	    for (int i = 0; i < 3; i++)
		last_runtime[i] = b->runtime[i];
	    runtime_written = true;
	}
	if (b->write_meta)
	    last_meta = b->meta_fp;
    } else {
	errlog("SQLITE: %s on %s failed (%s); will retry\n", b->reason,
	       db_path, b->error.c_str());
	restore_changes(b);
    }

    if (b->write_seconds >= 0.25 || b->snapshot_seconds >= 0.05
	|| b->bytes >= 4 * 1024 * 1024 || audit_mode == AUDIT_EVERY)
	oklog("SQLITE: %s: %s%u changed objects, %lu bytes; snapshot %.3f s, "
	      "write %.3f s (%.3f s encoding lists and maps); %lu loads, "
	      "%lu evictions\n",
	      b->reason, b->full ? "all objects, " : "", (unsigned) b->nchanged,
	      (unsigned long) b->bytes, b->snapshot_seconds, b->write_seconds,
	      b->encode_seconds, cache_loads, cache_evictions);

    if (b->checkpoint)
	server_checkpoint_finished(ok);

    release_batch(b);
    return ok;
}


/* Puts the changes taken into batch B back, for another attempt.  Objects
 * numbered in B keep their numbers, but still have to be written.
 */
void
SqliteDatabase::restore_changes(Batch *b)
{
    for (auto& w : b->work_parts) {
	Dirty& d = dirty[w.first];
	d.parts |= w.second;
	auto s = b->work_slots.find(w.first);
	if (s != b->work_slots.end())
	    d.slots.insert(s->second.begin(), s->second.end());
	auto v = b->work_verbs.find(w.first);
	if (v != b->work_verbs.end())
	    d.verbs.insert(v->second.begin(), v->second.end());
    }
    for (Object *o : b->numbered)
	if (o)
	    dirty[o].parts |= CH_ALL;
    deleted_rows.insert(b->deleted.begin(), b->deleted.end());
    waif_dirty.insert(b->work_waifs.begin(), b->work_waifs.end());
    for (Waif *w : b->numbered_waifs)
	if (w)
	    waif_dirty.insert(w);
    deleted_waifs.insert(b->deleted_waifs.begin(), b->deleted_waifs.end());
    owner_fixups.insert(owner_fixups.end(), b->owner_fixups.begin(),
			b->owner_fixups.end());
    if (b->everything)
	everything_changed = true;
    last_meta.clear();
}


/*********** The writer thread ***********/

void
SqliteDatabase::writer_main(void)
{
    std::unique_lock<std::mutex> lk(mu);

    for (;;) {
	cv.wait(lk, [this] { return pending != nullptr || stopping; });
	if (pending) {
	    Batch *b = pending;

	    pending = nullptr;
	    lk.unlock();
	    run_batch(wconn, *b);
	    lk.lock();
	    completed = b;
	    cv.notify_all();
	} else
	    break;
    }
}

bool
SqliteDatabase::start_writer(void)
{
    if (!wconn.open(db_path, false)) {
	errlog("SQLITE: %s\n", wconn.error.c_str());
	return false;
    }

    /* The writer must not receive the server's signals; it inherits the
     * signal mask in effect when it is created.
     */
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    writer = std::thread(&SqliteDatabase::writer_main, this);
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    return true;
}

void
SqliteDatabase::stop_writer(void)
{
    {
	std::lock_guard<std::mutex> lk(mu);
	stopping = true;
    }
    cv.notify_all();
    writer.join();
    wconn.close();
}

void
SqliteDatabase::submit(Batch *b)
{
    {
	std::lock_guard<std::mutex> lk(mu);
	pending = b;
    }
    in_flight = b;
    cv.notify_all();
}

/* Returns the batch in flight if it has completed (waiting for it, if
 * WAIT), or null.
 */
Batch *
SqliteDatabase::reap(bool wait)
{
    if (!in_flight)
	return nullptr;

    std::unique_lock<std::mutex> lk(mu);
    if (wait)
	cv.wait(lk, [this] { return completed != nullptr; });
    Batch *b = completed;
    if (b) {
	completed = nullptr;
	in_flight = nullptr;
    }
    return b;
}

/* Runs batch B on connection C on this thread, and finishes it. */
bool
SqliteDatabase::run_sync(Batch *b, SqlConn& c)
{
    run_batch(c, *b);
    return finish_batch(b);
}

/* Starts committing the recorded changes, as REASON, unless a batch is in
 * flight already.  With WAIT, first waits for any batch in flight, and
 * then for the new one.  With CHECKPOINT, the commit (perhaps the next
 * one) is reported to the server as a checkpoint when it completes.
 * Returns false if a batch that was waited for failed.
 */
bool
SqliteDatabase::commit(const char *reason, bool wait, bool checkpoint)
{
    bool ok = true;

    if (Batch *done = reap(wait))
	ok = finish_batch(done);
    if (checkpoint)
	checkpoint_wanted = true;
    if (in_flight)
	return ok;		/* the next flush() will try again */

    Batch *b = build_batch(everything_changed, false);

    last_commit = now_seconds();
    if (!b) {
	if (!checkpoint_wanted)
	    return ok;
	b = new Batch;		/* just checkpoint the WAL */
    }
    b->reason = reason;
    if (checkpoint_wanted) {
	b->checkpoint = true;
	checkpoint_wanted = false;
    }
    submit(b);

    if (wait || audit_mode == AUDIT_EVERY) {
	ok = finish_batch(reap(true));
	if (audit_mode == AUDIT_EVERY && !audit()) {
	    errlog("SQLITE: AUDIT FAILED after %s\n", reason);
	    audit_failed = true;
	}
    }

    return ok;
}

/* Checks that the database matches a full rewrite of the in-memory
 * database, written to a scratch in-memory database.  Rows of anonymous
 * objects and waifs that are no longer referenced may remain in the live
 * database (until they are freed), so only those are allowed to differ.
 * There must be no batch in flight.
 */
bool
SqliteDatabase::audit(void)
{
    SqlConn mem;
    bool ok;

    if (!mem.open(":memory:", true) || !create_schema(mem)) {
	errlog("SQLITE: AUDIT: cannot create a scratch database: %s\n",
	       mem.error.c_str());
	return false;
    }

    /* Nothing runs between building this batch and releasing it, so
     * releasing it leaves the cycle collector as it was.
     */
    Batch *b = build_batch(true, true);
    ok = run_batch(mem, *b);
    if (!ok)
	errlog("SQLITE: AUDIT: writing the scratch database: %s\n",
	       b->error.c_str());
    release_batch(b, true);

    if (ok) {
	std::string attach = std::string("ATTACH DATABASE '") + db_path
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

    return ok && !audit_failed;
}


/*********** Creating the database ***********/

static void
remove_db_files(const std::string& path)
{
    remove(path.c_str());
    remove((path + "-wal").c_str());
    remove((path + "-shm").c_str());
    remove((path + "-journal").c_str());
}

/* Builds a new SQLite database at db_path from the in-memory database.
 * It is written to a temporary file that then replaces db_path, so a
 * failure leaves any existing file alone.
 */
bool
SqliteDatabase::create_new_db(void)
{
    std::string tmp = std::string(db_path) + ".#new#";
    SqlConn c;

    oklog("CONVERTING on %s ...\n", db_path);
    remove_db_files(tmp);
    bool ok = c.open(tmp.c_str(), true) && create_schema(c);
    if (ok) {
	Batch *b = build_batch(true, false);

	b->reason = "CONVERTING";
	ok = run_sync(b, c);
    } else
	errlog("SQLITE: %s\n", c.error.c_str());
    c.close();
    if (!ok) {
	remove_db_files(tmp);
	return false;
    }

    if (!keep_input_as.empty()) {
	struct stat st;

	if (stat(keep_input_as.c_str(), &st) == 0) {
	    errlog("SQLITE: Not replacing %s: %s exists\n", db_path,
		   keep_input_as.c_str());
	    remove_db_files(tmp);
	    return false;
	}
	if (rename(db_path, keep_input_as.c_str()) != 0) {
	    log_perror("Keeping the stunt fork's SQLite database");
	    remove_db_files(tmp);
	    return false;
	}
	oklog("CONVERTING: the stunt fork's database is kept as %s\n",
	      keep_input_as.c_str());
    }
    remove((std::string(db_path) + "-wal").c_str());
    remove((std::string(db_path) + "-shm").c_str());
    if (rename(tmp.c_str(), db_path) != 0) {
	log_perror("Renaming new SQLite database");
	return false;
    }
    oklog("CONVERTING on %s finished (%" PRIdN " objects)\n", db_path,
	  last_used_objid() + 1);
    has_written_col = -1;	/* the new database has the column */
    return true;
}

/* Copies the SQLite database FROM to the new file TO. */
bool
SqliteDatabase::copy_db(const char *from, const std::string& to)
{
    SqlConn c;
    std::string sql = "VACUUM INTO '";

    for (char ch : to) {
	sql += ch;
	if (ch == '\'')
	    sql += ch;
    }
    sql += "'";

    remove_db_files(to);
    if (!c.open(from, false) || !c.exec(sql.c_str())) {
	errlog("SQLITE: Copying %s: %s\n", from, c.error.c_str());
	c.close();
	remove_db_files(to);
	return false;
    }
    return true;
}

static bool
same_file(const char *a, const char *b)
{
    struct stat sa, sb;

    return stat(a, &sa) == 0 && stat(b, &sb) == 0
	   && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}


/*********** Anonymous objects ***********/

/* Like anon_valid(), but without its side effect of flagging an object
 * whose ancestors have changed as invalid.  The flat file only serializes
 * in a forked child or at shutdown, so the flag set there never matters;
 * this backend serializes inside the running server, where it would.
 */
bool
SqliteDatabase::anon_still_valid(Object *o)
{
    if (!o || priv_object_has_flag(o, FLAG_INVALID))
	return false;

    Var parent, parents = o->parents;
    int i, c;

    /* ToastStunt keeps anonymous objects' property layouts up to date
     * when their ancestors change (see the anonymous object map) and marks
     * them invalid explicitly, so only the parents' validity matters. */
    if (TYPE_LIST == parents.type) {
	FOR_EACH(parent, parents, i, c)
	    if (!valid(parent.v.obj))
		return false;
    } else if (NOTHING != parents.v.obj && !valid(parents.v.obj))
	return false;

    return true;
}

/* While reading or writing the SQLite database, anonymous objects are
 * referred to by their persistent numbers; otherwise (text and JSONL
 * dumps) by dump ids, as in the flat file.
 */

Objid
SqliteDatabase::anon_ref_id(Var v)
{
    if (!sqlite_io)
	return FlatFileDatabase::anon_ref_id(v);
    Object *o = v.v.anon;
    auto it = anon_numbers.find(o);
    sqlite3_int64 n;

    /* Once an object has a number, references to it keep it even after
     * it becomes invalid (and its row is deleted), so that stored values
     * never have to be rewritten.
     */
    if (it != anon_numbers.end()) {
	n = it->second;
	if (!full_pass || anon_retired.count(o) || !anon_still_valid(o))
	    return (Objid) n;	/* already stored, or never again */
    } else {
	if (!anon_still_valid(o))
	    return NOTHING;
	if (audit_pass) {
	    errlog("SQLITE: AUDIT: a stored value refers to an anonymous "
		   "object that was never stored\n");
	    audit_failed = true;
	    return NOTHING;
	}
	n = next_anon++;
	anon_numbers[o] = n;
	anon_by_number[n] = o;
    }
    if (anon_queued.insert(o).second)
	anon_queue.push_back(o);

    return (Objid) n;
}

Var
SqliteDatabase::anon_from_ref_id(Objid id)
{
    if (!sqlite_io)
	return FlatFileDatabase::anon_from_ref_id(id);
    if (id == NOTHING)
	return FlatFileDatabase::anon_from_ref_id(NOTHING);

    if (loading) {
	auto it = anon_slot.find(id);

	/* No row means it was invalid when last written. */
	return FlatFileDatabase::anon_from_ref_id(it == anon_slot.end()
						  ? NOTHING : it->second);
    }

    /* Values loaded later refer to objects that their object's pins have
     * kept alive, or to ones that were gone when the database was loaded.
     */
    auto it = anon_by_number.find(id);

    if (it == anon_by_number.end())
	return FlatFileDatabase::anon_from_ref_id(NOTHING);

    Var r;

    r.type = TYPE_ANON;
    r.v.anon = static_cast<AnonObject *>(it->second);
    return var_ref(r);
}

Var
SqliteDatabase::read_anonymous(DbReader& reader)
{
    if (!sqlite_io)
	return FlatFileDatabase::read_anonymous(reader);
    return anon_from_ref_id(reader.read_num());
}

void
SqliteDatabase::write_anonymous(DbWriter& writer, Var v)
{
    if (!sqlite_io)
	FlatFileDatabase::write_anonymous(writer, v);
    else
	writer.write_num(anon_ref_id(v));
}

/* A waif gets a number the first time a value written to the database
 * refers to it, and is queued so that its row is written too; in a full
 * pass, every waif referred to is queued.
 */
sqlite3_int64
SqliteDatabase::waif_ref_id(Waif *w)
{
    auto it = waif_numbers.find(w);
    sqlite3_int64 n;

    if (it != waif_numbers.end()) {
	n = it->second;
	if (!full_pass)
	    return n;		/* already stored */
    } else {
	if (audit_pass) {
	    errlog("SQLITE: AUDIT: a stored value refers to a waif that was "
		   "never stored\n");
	    audit_failed = true;
	    return 0;
	}
	n = next_waif++;
	waif_numbers[w] = n;
	waif_by_number[n] = w;
    }
    if (waif_queued.insert(w).second)
	waif_queue.push_back(w);

    return n;
}

/* Returns a new reference to the waif stored as number ID: while loading,
 * one just created; later (for values loaded on demand), one that the pins
 * of their object have kept alive.
 */
Var
SqliteDatabase::waif_from_ref_id(sqlite3_int64 id)
{
    if (!loading) {
	auto it = waif_by_number.find(id);

	if (it != waif_by_number.end())
	    return var_ref(Var::new_waif(it->second));
    }

    auto it = waif_slot.find(id);

    if (!loading || it == waif_slot.end()) {
	Var e;

	errlog("SQLITE: A stored value refers to waif %lld, which has no "
	       "row; loading it as E_INVIND\n", (long long) id);
	e.type = TYPE_ERR;
	e.v.num = 0;
	e.v.err = E_INVIND;
	return e;
    }
    return var_ref(it->second);
}

/* While reading or writing the SQLite database, waifs are referred to by
 * their numbers (except in a database from before they had rows); otherwise
 * as in the flat file.
 */
Var
SqliteDatabase::read_waif(DbReader& reader)
{
    if (!sqlite_io || positional_waifs)
	return FlatFileDatabase::read_waif(reader);
    return waif_from_ref_id(reader.read_num());
}

void
SqliteDatabase::write_waif(DbWriter& writer, Var v)
{
    if (!sqlite_io)
	FlatFileDatabase::write_waif(writer, v);
    else
	writer.write_num((Num) waif_ref_id(v.v.waif));
}

void
SqliteDatabase::free_anonymous_object(AnonObject *obj)
{
    auto it = anon_numbers.find(obj);

    if (it != anon_numbers.end()) {
	if (tracking && !anon_retired.count(obj))
	    deleted_rows.insert(-it->second);
	anon_by_number.erase(it->second);
	anon_numbers.erase(it);
    }
    anon_retired.erase(obj);
    dirty.erase(obj);
    forget_in_flight(obj);
    if (anon_queued.erase(obj)) {
	for (size_t i = 0; i < anon_queue.size(); i++)
	    if (anon_queue[i] == obj)
		anon_queue[i] = nullptr;
    }
    FlatFileDatabase::free_anonymous_object(obj);
}


/*********** External interface ***********/

const char *
SqliteDatabase::usage_string(void)
{
    return "input-db-file output-db-file";
}

int
SqliteDatabase::set_dump_format(const char *format)
{
    if (!strcmp(format, "sqlite")) {
	flat_mode = false;
	return 1;
    }
    if (!FlatFileDatabase::set_dump_format(format))
	return 0;
    flat_mode = true;
    return 1;
}

int
SqliteDatabase::initialize(int *pargc, char ***pargv)
{
    if (*pargc < 2)
	return 0;

    input_is_sqlite = !strcmp(select_backend((*pargv)[0], nullptr), "sqlite");
    if (!input_is_sqlite) {
	/* Text or JSONL, which the flat file loads. */
	if (!FlatFileDatabase::initialize(pargc, pargv))
	    return 0;
    } else {
	input_db_name = strdup((*pargv)[0]);
	dump_db_name = strdup((*pargv)[1]);
	*pargc -= 2;
	*pargv += 2;
	if (access(input_db_name, R_OK | W_OK) != 0) {
	    fprintf(stderr, "Cannot open input database file: %s\n",
		    input_db_name);
	    return 0;
	}
    }
    db_path = dump_db_name;

    const char *interval = getenv("MOO_SQLITE_COMMIT_INTERVAL");
    if (interval && *interval) {
	commit_interval = atof(interval);
	if (commit_interval < 0)
	    commit_interval = 0;
    }
    const char *cache = getenv("MOO_SQLITE_CACHE_MB");
    if (cache && atoi(cache) > 0)
	default_cache_mb = atoi(cache);
    const char *idle = getenv("MOO_SQLITE_CACHE_SECONDS");
    if (idle && atoi(idle) > 0)
	default_cache_seconds = atoi(idle);
    const char *large = getenv("MOO_SQLITE_LARGE_VALUE");
    if (large && atol(large) >= 0)
	large_value = atol(large);
    const char *evict = getenv("MOO_SQLITE_EVICT");
    if (evict && !strcmp(evict, "all"))
	evict_mode = EVICT_ALL;
    else if (evict && !strncmp(evict, "random", 6)) {
	evict_mode = EVICT_RANDOM;
	if (evict[6] == ':')
	    evict_random = (unsigned) atol(evict + 7);
    }
    const char *audit = getenv("MOO_SQLITE_AUDIT");
    if (audit)
	audit_mode = !strcmp(audit, "final") ? AUDIT_FINAL : AUDIT_EVERY;

    struct stat st;
    if (!flat_mode && stat(db_path, &st) == 0 && !S_ISREG(st.st_mode)) {
	fprintf(stderr, "The SQLite database must be a regular file: %s\n",
		db_path);
	return 0;
    }

    return 1;
}

int
SqliteDatabase::load(void)
{
    bool rebuild = true;	/* write a new database from memory */

    if (!input_is_sqlite) {
	if (!FlatFileDatabase::load())
	    return 0;
    } else {
	bool in_place = !flat_mode && same_file(input_db_name, dump_db_name);
	std::string copy = std::string(dump_db_name) + ".#new#";
	bool copied = false, old_format = false;
	bool ok;

	str_intern_open(0);
	oklog("LOADING: %s\n", input_db_name);
	oklog("LOADING: (SQLite format)\n");
	ok = conn.open(input_db_name, false);
	if (!ok)
	    errlog("SQLITE: %s\n", conn.error.c_str());
	ok = ok && check_schema(&old_format);
	lazy = !flat_mode && !old_format;
	if (ok && stunt_fork && in_place)
	    /* It is rewritten as this server's; keep the original, which
	     * the fork can still run. */
	    keep_input_as = std::string(db_path) + ".stunt-fork";
	rebuild = !lazy;
	if (ok && lazy && !in_place) {
	    /* Work on a copy, which becomes the output file once it has
	     * been loaded.
	     */
	    conn.close();
	    copied = true;
	    ok = copy_db(input_db_name, copy) && conn.open(copy.c_str(), false);
	    if (!ok && !conn.error.empty())
		errlog("SQLITE: %s\n", conn.error.c_str());
	}
	/* (An old format is rewritten whole, and for text or JSONL
	 * output the input is only read.) */
	if (ok && lazy)
	    ok = upgrade_db_version();
	ok = ok && load_db();
	str_intern_close();
	if (!lazy || copied)
	    conn.close();
	if (ok && copied) {
	    remove((std::string(db_path) + "-wal").c_str());
	    remove((std::string(db_path) + "-shm").c_str());
	    if (rename(copy.c_str(), db_path) != 0) {
		log_perror("Renaming new SQLite database");
		ok = false;
	    }
	}
	if (!ok) {
	    if (copied)
		remove_db_files(copy);
	    errlog("DB_LOAD: Cannot load database!\n");
	    return 0;
	}
	oklog("LOADING: %s done, will dump new database on %s\n",
	      input_db_name, dump_db_name);
    }

    if (flat_mode)
	return 1;
    if (rebuild && !create_new_db())
	return 0;
    if (!conn.is_open() && !conn.open(db_path, false)) {
	errlog("SQLITE: %s\n", conn.error.c_str());
	return 0;
    }
    if (!start_writer())
	return 0;

    oklog("SQLITE: committing changes to %s every %g s%s\n", db_path,
	  commit_interval,
	  audit_mode == AUDIT_EVERY ? " (auditing every commit)"
	  : audit_mode == AUDIT_FINAL ? " (auditing at shutdown)" : "");
    tracking = true;
    last_commit = now_seconds();
    return 1;
}

bool
SqliteDatabase::checkpoints_async(void)
{
    return flat_mode ? FlatFileDatabase::checkpoints_async() : true;
}

int
SqliteDatabase::flush(enum db_flush_type type)
{
    if (flat_mode)
	return FlatFileDatabase::flush(type);

    switch (type) {
    case FLUSH_IF_FULL:
    case FLUSH_ONE_SECOND:
	if (Batch *done = reap(false))
	    finish_batch(done);
	if (!in_flight
	    && (checkpoint_wanted
		|| now_seconds() - last_commit >= commit_interval))
	    commit("COMMIT", false, false);
	evict();
	return 1;
    case FLUSH_ALL_NOW:
	/* Completion is reported through server_checkpoint_finished(). */
	commit("CHECKPOINTING", false, true);
	return 1;
    case FLUSH_PANIC:
	/* Don't put possibly inconsistent state into the database;
	 * write a text dump next to it instead.  A batch in flight
	 * simply never commits.
	 */
	return dump_database(DUMP_PANIC);
    }

    return 0;
}

void
SqliteDatabase::set_cache_limit(int megabytes, int idle_seconds)
{
    if (flat_mode)
	return;
    if (megabytes < 0)
	megabytes = default_cache_mb;
    if (idle_seconds < 0)
	idle_seconds = default_cache_seconds;
    /* It is one or the other. */
    if (megabytes && idle_seconds && !warned_both)
	oklog("SQLITE: both a memory limit and an idle time are set; "
	      "using the memory limit\n");
    warned_both = megabytes && idle_seconds;
    if (megabytes)
	idle_seconds = 0;
    if (idle_seconds != cache_seconds) {
	cache_seconds = idle_seconds;
	if (idle_seconds) {
	    /* Look about eight times per idle time. */
	    idle_interval = idle_seconds / 8 > 0 ? idle_seconds / 8 : 1;
	    idle_sweeps = (idle_seconds + idle_interval - 1) / idle_interval;
	    if (idle_sweeps > PV_IDLE_MAX)
		idle_sweeps = PV_IDLE_MAX;
	    last_idle_sweep = time(0);
	    charge_everything();	/* marks the large values */
	    oklog("SQLITE: unloading property values and verb programs "
		  "not used for %d seconds\n", idle_seconds);
	}
    }

    size_t limit = (size_t) megabytes * 1024 * 1024;

    if (limit == cache_limit)
	return;
    if (limit && !cache_limit)
	charge_everything();	/* changes weren't followed without one */
    cache_limit = limit;
    /* A new limit gets a warning of its own. */
    last_thrash_warning = 0;
    thrash_window_start = time(0);
    window_reloads = 0;
    window_reload_bytes = 0;
    if (limit)
	oklog("SQLITE: keeping at most %d MB of property values and verb "
	      "programs loaded (%lu MB now)\n", megabytes,
	      (unsigned long) (cache_bytes >> 20));
    else if (!cache_seconds)
	oklog("SQLITE: no limit on loaded property values and verb programs\n");
}

Num
SqliteDatabase::disk_size(void)
{
    struct stat st;

    if (flat_mode)
	return FlatFileDatabase::disk_size();
    if (stat(db_path, &st) < 0)
	return -1;
    return st.st_size;
}

void
SqliteDatabase::shutdown(void)
{
    if (flat_mode) {
	FlatFileDatabase::shutdown();
	return;
    }

    oklog("DUMPING on %s ...\n", db_path);
    if (commit("DUMPING", true, false) && !in_flight)
	oklog("DUMPING on %s finished\n", db_path);
    stop_writer();
    if (audit_mode == AUDIT_FINAL && !audit()) {
	errlog("SQLITE: AUDIT FAILED at shutdown\n");
	audit_failed = true;
    }
    if (audit_mode != AUDIT_NONE)
	oklog("SQLITE: audit %s\n", audit_failed ? "FAILED" : "passed");
    if (cache_loads || cache_evictions)
	oklog("SQLITE: %lu loads from and %lu evictions to the database "
	      "(%lu loads of what the memory limit had unloaded less than "
	      "%u seconds before)\n",
	      cache_loads, cache_evictions, cache_reloads, THRASH_SECONDS);
    tracking = false;
    conn.close();

    free(input_db_name);
    free(dump_db_name);
    input_db_name = dump_db_name = nullptr;
    db_path = nullptr;
}

#endif /* SQLITE3_FOUND */
