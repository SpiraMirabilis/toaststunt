/*****************************************************************************
 * The incremental database backend: building and committing batches, the
 * writer thread, anonymous objects and waifs, loading on demand and
 * unloading, and the external interface.  See paged_db.h.
 *****************************************************************************/

#include "config.h"

#if defined(SQLITE3_FOUND) || defined(MDBX_FOUND)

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
#include "paged_db.h"
#include "server.h"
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

static bool
same_file(const char *a, const char *b)
{
    struct stat sa, sb;

    return stat(a, &sa) == 0 && stat(b, &sb) == 0
	   && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* The environment variable GENERIC, or else LEGACY, the name it had when
 * SQLite was the only store; null if neither is set to anything.
 */
static const char *
getenv_db(const char *generic, const char *legacy)
{
    const char *v = getenv(generic);

    if (v && *v)
	return v;
    v = getenv(legacy);
    return (v && *v) ? v : nullptr;
}

PagedDatabase::PagedDatabase(const char *default_format)
    : output_format(default_format)
{
}

PagedDatabase::~PagedDatabase()
{
    if (writer.joinable())
	stop_writer();
}


/*********** Change tracking ***********/

void
PagedDatabase::note_changed(Object *o, unsigned parts)
{
    if (tracking)
	dirty[o].parts |= parts;
}

void
PagedDatabase::note_changed_slot(Object *o, int slot)
{
    if (tracking)
	dirty[o].slots.insert(slot);
}

void
PagedDatabase::note_changed_verb(Object *o, int index)
{
    if (tracking)
	dirty[o].verbs.insert(index);
}

void
PagedDatabase::note_destroyed(Object *o)
{
    release_pins(o);
    cache_bytes -= o->value_bytes + o->program_bytes;
    o->value_bytes = o->program_bytes = 0;
    if (!tracking)
	return;

    int64_t rowid = rowid_of(o);

    if (o->id > NOTHING || rowid != 0)
	deleted_rows.insert(rowid);
    if (o->id > NOTHING)
	waif_classes_changed.insert(o->id);	/* its waifs become invalid */
    dirty.erase(o);
    forget_in_flight(o);
}

void
PagedDatabase::note_waif_changed(Waif *w)
{
    /* Only a waif with a number has a row to rewrite. */
    if (tracking && waif_numbers.count(w))
	waif_dirty.insert(w);
}

void
PagedDatabase::note_waif_freed(Waif *w)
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
PagedDatabase::note_waifs_renamed(void)
{
    if (tracking)
	for (auto& n : waif_numbers)
	    waif_dirty.insert(n.first);
}

void
PagedDatabase::note_owner_gone(Objid obj)
{
    if (tracking) {
	owner_fixups.push_back(obj);
	owner_fixups_uncommitted.insert(obj);
    }
}

void
PagedDatabase::note_waif_propdefs_cleared(Object *o)
{
    if (tracking && o->id > NOTHING)
	waif_classes_changed.insert(o->id);
}

void
PagedDatabase::note_all_changed(void)
{
    if (tracking)
	everything_changed = true;
}

/* Object O is going away: drop it from the bookkeeping of the batch in
 * flight, so that a failed batch doesn't bring it back.  (The writer never
 * looks at the bookkeeping, and the batch's rows don't point at O.)
 */
void
PagedDatabase::forget_in_flight(Object *o)
{
    DbBatch *b = in_flight;

    if (!b)
	return;
    b->work_parts.erase(o);
    b->work_slots.erase(o);
    b->work_verbs.erase(o);
    b->pack_of.erase(o);
    for (Object *&g : b->gone)
	if (g == o)
	    g = nullptr;
    for (Object *&n : b->numbered)
	if (n == o)
	    n = nullptr;
}

/* Likewise for waif W. */
void
PagedDatabase::forget_waif_in_flight(Waif *w)
{
    DbBatch *b = in_flight;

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
PagedDatabase::number_refs(DbBatch& b, Var v)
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
	    std::pair<PagedDatabase *, DbBatch *> d(this, &b);

	    mapforeach(v, [](Var key, Var value, void *data, int) -> int {
		    auto *d = (std::pair<PagedDatabase *, DbBatch *> *) data;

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
PagedDatabase::snapshot_value(DbBatch& b, Var v)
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
PagedDatabase::snapshot_waif(DbBatch& b, Waif *w)
{
    std::vector<std::pair<Str, Var> > props;
    DbBatch::WaifRow r;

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
PagedDatabase::snapshot_object(DbBatch& b, Object *o, int64_t rowid,
				unsigned parts, const std::set<int> *slots,
				const std::set<int> *verbs)
{
    bool all = (parts & CH_ALL) == CH_ALL;
    bool pack_hdr = store && store->packs_object_header();
    bool pack_pv = store && store->packs_propvals();
    bool cache_bc = store && store->caches_bytecode();

    if (!b.full) {
	unsigned del = all ? CH_ALL : (parts & (CH_VERBS | CH_PROPDEFS
						 | CH_PROPVALS));
	if (del)
	    b.deletes.push_back(DbBatch::Delete{rowid, del});
    }

    /* A packed header holds the propdefs and the verb definitions too. */
    if ((parts & CH_OBJECT)
	|| (pack_hdr && ((parts & (CH_PROPDEFS | CH_VERBS))
			 || (verbs && !verbs->empty())))) {
	DbBatch::ObjRow r;

	r.id = rowid;
	r.name = str_ref(o->name);
	r.flags = o->flags;
	r.owner = o->owner;
	r.location = o->location.v.obj;
	r.contents = var_ref(o->contents);
	r.parents = var_ref(o->parents);
	r.children = var_ref(o->children);
	r.last_move = var_ref(o->last_move);
	if (pack_hdr) {
	    r.propdefs.reserve(o->propdefs.cur_length);
	    for (int i = 0; i < o->propdefs.cur_length; i++)
		r.propdefs.push_back(str_ref(o->propdefs.l[i].name));
	    r.verbmeta.reserve(o->nverbdefs);
	    for (int i = 0; i < o->nverbdefs; i++) {
		Verbdef *v = &o->verbdefs[i];
		unsigned short perms = (unsigned short) v->perms;
		DbBatch::VerbMetaSnap vm;

		vm.names = str_ref(v->name);
		vm.owner = v->owner;
		vm.flags = perms & ~((OBJMASK << DOBJSHIFT)
				     | (OBJMASK << IOBJSHIFT));
		vm.dobj = (perms >> DOBJSHIFT) & OBJMASK;
		vm.prep = v->prep;
		vm.iobj = (perms >> IOBJSHIFT) & OBJMASK;
		vm.has_code = v->program != nullptr;
		r.verbmeta.push_back(vm);
	    }
	}
	b.objs.push_back(std::move(r));
    }

    auto add_verb = [&](int i) {
	Verbdef *v = &o->verbdefs[i];
	unsigned short perms = (unsigned short) v->perms;
	DbBatch::VerbRow r;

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
	if (r.has_code) {
	    r.code = verb_source(o, i, &r.written);
	    if (cache_bc && v->program != unloaded_program)
		r.prog = program_ref(v->program);
	}
	b.verbs.push_back(std::move(r));
    };
    if (parts & CH_VERBS) {
	for (int i = 0; i < o->nverbdefs; i++)
	    add_verb(i);
    } else if (verbs)
	for (int i : *verbs)
	    if (i < o->nverbdefs)
		add_verb(i);

    if (!pack_hdr && (parts & CH_PROPDEFS))
	for (int i = 0; i < o->propdefs.cur_length; i++)
	    b.propdefs.push_back(DbBatch::PropdefRow{rowid, i,
						   str_ref(o->propdefs.l[i].name)});

    if ((parts & CH_PROPVALS) || (slots && !slots->empty())) {
	std::vector<std::pair<Object *, int> > layout;

	if (parts & CH_PROPVALS)
	    need_propvals(o);
	else
	    need_slots(o);
	priv_property_layout(o, layout);
	if (layout.size() != o->nval) {
	    errlog("%s: Object %lld has %u property values but %u "
		   "property slots; not writing them\n", tag(),
		   (long long) rowid, o->nval, (unsigned) layout.size());
	    return;
	}

	if (pack_pv) {
	    /* All the slots go into one record, so all of them are written
	     * whenever one changes; except the values that the store keeps
	     * on their own, which are left alone unless they changed.
	     */
	    DbBatch::PropvalPack pack;

	    pack.object = rowid;
	    pack.replace_all_large = (parts & CH_PROPVALS) != 0;
	    pack.layout_hash = property_layout_hash(o, rowid, layout);
	    pack.slots.reserve(o->nval);
	    for (unsigned i = 0; i < o->nval; i++) {
		Object *definer = layout[i].first;
		Pval *p = &o->propval[i];
		DbBatch::PackedSlot ps;

		ps.definer = definer == o ? rowid : rowid_of(definer);
		ps.propdef_idx = (uint32_t) layout[i].second;
		ps.owner = p->owner;
		ps.perms = p->perms;
		ps.slot_dirty = pack.replace_all_large
				|| (slots && slots->count((int) i));
		/* PV_EXTERNAL is set only on the store's word (when the
		 * value is read): an unloaded value need not be one it
		 * keeps on its own, since it goes by the encoded size.
		 * Whether a value written now ends up on its own isn't
		 * known here, so until it is read again it is written
		 * with the others.
		 */
		if (ps.slot_dirty && !audit_pass)
		    p->cache &= ~PV_EXTERNAL;
		if (!ps.slot_dirty && (p->cache & PV_EXTERNAL)) {
		    ps.external_unchanged = true;
		    ps.value.type = TYPE_NONE;
		} else {
		    need_value(o, i);
		    ps.external_unchanged = false;
		    ps.value = snapshot_value(b, p->var);
		}
		pack.slots.push_back(ps);
	    }
	    if (!audit_pass)
		b.pack_of[o] = b.packed_propvals.size();
	    b.packed_propvals.push_back(std::move(pack));
	    return;
	}

	auto add_propval = [&](unsigned i) {
	    Object *definer = layout[i].first;
	    Pval *p = &o->propval[i];
	    DbBatch::PropvalRow r;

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

/* A fingerprint of the property layout LAYOUT of object O, stored as
 * ROWID: the definer and propdef index of every slot in order.  A store
 * that packs_propvals() keeps it with the values, to check when they are
 * read that they still belong to these slots.
 */
uint64_t
PagedDatabase::property_layout_hash(Object *o, int64_t rowid,
				    const std::vector<std::pair<Object *, int> >& layout)
{
    uint64_t h = 14695981039346656037ULL;	/* FNV-1a */
    auto mix = [&h](uint64_t x) {
	h ^= x;
	h *= 1099511628211ULL;
    };

    mix((uint64_t) layout.size());
    for (auto& l : layout) {
	mix((uint64_t) (l.first == o ? rowid : rowid_of(l.first)));
	mix((uint64_t) (uint32_t) l.second);
    }
    return h;
}

uint64_t
PagedDatabase::property_layout_hash(Object *o)
{
    std::vector<std::pair<Object *, int> > layout;

    priv_property_layout(o, layout);
    return property_layout_hash(o, rowid_of(o), layout);
}

std::string
PagedDatabase::meta_fingerprint(void)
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
DbBatch *
PagedDatabase::build_batch(bool full, bool audit)
{
    double t0 = now_seconds();
    DbBatch *b = new DbBatch;

    b->full = full;
    store_io = true;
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
	 * descendants'; unless the store packs them, which then keys them
	 * by the definer and the propdef's index.
	 */
	std::vector<Object *> redefined;
	if (!store->packs_propvals())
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

	for (int64_t rowid : b->deleted)
	    b->deletes.push_back(DbBatch::Delete{rowid, CH_ALL});

	/* Waifs freed, and those changed in place. */
	b->deleted_waifs.swap(deleted_waifs);
	for (int64_t id : b->deleted_waifs)
	    b->waif_deletes.push_back(id);
	b->work_waifs.swap(waif_dirty);
	for (Waif *w : b->work_waifs)
	    if (waif_queued.insert(w).second)
		waif_queue.push_back(w);

	for (auto& w : work) {
	    Object *o = w.first;
	    Dirty& d = w.second;
	    int64_t rowid = rowid_of(o);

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

    if (!audit && recompress_pending) {
	b->recompress_largevals = true;
	b->target_compress = desired_compress;
	recompress_pending = false;
    }

    /* The store adds the keys that describe its own format. */
    b->meta_fp = meta_fingerprint();
    if (full || b->meta_fp != last_meta || b->recompress_largevals) {
	b->write_meta = true;
	b->meta_int = {
	    {"db_version", current_db_version},
	    {"last_used_objid", last_used_objid()},
	    {"next_anon", next_anon},
	    {"next_waif", next_waif},
	};
	b->meta_text = {
	    {"users", json_encode_value(all_users_list)},
	};
	b->meta_users = var_ref(all_users_list);
    }

    store_io = full_pass = audit_pass = false;

    b->nchanged = b->work_parts.size() + b->deleted.size()
		  + b->waifs.size() + b->waif_deletes.size();
    b->snapshot_seconds = now_seconds() - t0;

    if (!full && b->deletes.empty() && b->objs.empty() && b->verbs.empty()
	&& b->propdefs.empty() && b->propvals.empty()
	&& b->packed_propvals.empty() && b->waifs.empty()
	&& b->waif_deletes.empty() && b->owner_fixups.empty()
	&& !b->write_runtime && !b->write_meta && b->gone.empty()
	&& !b->recompress_largevals) {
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
PagedDatabase::release_batch(DbBatch *b, bool unchanged)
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
	for (Str s : r.propdefs)
	    free_str(s);
	for (auto& vm : r.verbmeta)
	    free_str(vm.names);
    }
    for (auto& r : b->verbs) {
	free_str(r.names);
	if (r.prog)
	    free_program(r.prog);
    }
    for (auto& r : b->propdefs)
	free_str(r.name);
    for (auto& r : b->propvals) {
	free_str(r.name);
	drop(r.value);
    }
    for (auto& p : b->packed_propvals)
	for (auto& s : p.slots)
	    if (!s.external_unchanged)
		drop(s.value);
    if (b->meta_users.type != TYPE_NONE)
	drop(b->meta_users);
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
PagedDatabase::finish_batch(DbBatch *b)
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
	/* The values that the store now keeps on their own, unless they
	 * (or where they belong) have changed since.
	 */
	for (auto& po : b->pack_of) {
	    DbBatch::PropvalPack& pack = b->packed_propvals[po.second];
	    Object *o = po.first;
	    auto d = dirty.find(o);

	    if (o->unloaded || o->nval != pack.slots.size()
		|| (d != dirty.end() && (d->second.parts & CH_PROPVALS)))
		continue;
	    for (unsigned i = 0; i < o->nval; i++)
		if (pack.slots[i].wrote_external
		    && !(d != dirty.end() && d->second.slots.count((int) i)))
		    o->propval[i].cache |= PV_EXTERNAL;
	}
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
	errlog("%s: %s on %s failed (%s); will retry\n", tag(), b->reason,
	       db_path, b->error.c_str());
	restore_changes(b);
    }
    if (b->unencodable)
	errlog("%s: %s: %u values of types that cannot be stored were "
	       "written as clear\n", tag(), b->reason, b->unencodable);

    if (b->write_seconds >= 0.25 || b->snapshot_seconds >= 0.05
	|| b->bytes >= 4 * 1024 * 1024 || audit_mode == AUDIT_EVERY)
	oklog("%s: %s: %s%u changed objects, %lu bytes; snapshot %.3f s, "
	      "write %.3f s (%.3f s encoding lists and maps); %lu loads, "
	      "%lu evictions\n", tag(),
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
PagedDatabase::restore_changes(DbBatch *b)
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
    if (b->recompress_largevals)
	recompress_pending = true;
    last_meta.clear();
}


/*********** The writer thread ***********/

void
PagedDatabase::writer_main(void)
{
    std::unique_lock<std::mutex> lk(mu);

    for (;;) {
	cv.wait(lk, [this] { return pending != nullptr || stopping; });
	if (pending) {
	    DbBatch *b = pending;

	    pending = nullptr;
	    lk.unlock();
	    store->run_batch(*b);
	    lk.lock();
	    completed = b;
	    cv.notify_all();
	} else
	    break;
    }
}

bool
PagedDatabase::start_writer(void)
{
    std::string err;

    if (!store->open_writer(db_path, err)) {
	errlog("%s: %s\n", tag(), err.c_str());
	return false;
    }

    /* The writer must not receive the server's signals; it inherits the
     * signal mask in effect when it is created.
     */
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    writer = std::thread(&PagedDatabase::writer_main, this);
    pthread_sigmask(SIG_SETMASK, &old, nullptr);
    return true;
}

void
PagedDatabase::stop_writer(void)
{
    {
	std::lock_guard<std::mutex> lk(mu);
	stopping = true;
    }
    cv.notify_all();
    writer.join();
    store->close_writer();
}

void
PagedDatabase::submit(DbBatch *b)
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
DbBatch *
PagedDatabase::reap(bool wait)
{
    if (!in_flight)
	return nullptr;

    std::unique_lock<std::mutex> lk(mu);
    if (wait)
	cv.wait(lk, [this] { return completed != nullptr; });
    DbBatch *b = completed;
    if (b) {
	completed = nullptr;
	in_flight = nullptr;
    }
    return b;
}

/* Starts committing the recorded changes, as REASON, unless a batch is in
 * flight already.  With WAIT, first waits for any batch in flight, and
 * then for the new one.  With CHECKPOINT, the commit (perhaps the next
 * one) is reported to the server as a checkpoint when it completes.
 * Returns false if a batch that was waited for failed.
 */
bool
PagedDatabase::commit(const char *reason, bool wait, bool checkpoint)
{
    bool ok = true;

    if (DbBatch *done = reap(wait))
	ok = finish_batch(done);
    if (checkpoint)
	checkpoint_wanted = true;
    if (in_flight)
	return ok;		/* the next flush() will try again */

    DbBatch *b = build_batch(everything_changed, false);

    last_commit = now_seconds();
    if (!b) {
	if (!checkpoint_wanted)
	    return ok;
	b = new DbBatch;		/* just make it durable */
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
	    errlog("%s: AUDIT FAILED after %s\n", tag(), reason);
	    audit_failed = true;
	}
    }

    return ok;
}

/* Checks that the database matches a full rewrite of the in-memory
 * database (see DbStore::audit_compare()).  There must be no batch in
 * flight.
 */
bool
PagedDatabase::audit(void)
{
    /* Nothing runs between building this batch and releasing it, so
     * releasing it leaves the cycle collector as it was.
     */
    DbBatch *b = build_batch(true, true);
    bool ok = store->audit_compare(*this, db_path, *b);

    release_batch(b, true);
    return ok && !audit_failed;
}


/*********** Creating the database ***********/

/* Builds a new database at db_path from the in-memory database.  It is
 * written to a temporary file that then replaces db_path, so a failure
 * leaves any existing file alone.
 */
bool
PagedDatabase::create_new_db(void)
{
    std::string tmp = std::string(db_path) + ".#new#";
    std::string err;

    oklog("CONVERTING on %s ...\n", db_path);
    store->remove_files(tmp);
    bool ok = store->open_reader(tmp.c_str(), true, false, err)
	      && store->create_schema(err);
    if (ok) {
	DbBatch *b = build_batch(true, false);

	b->reason = "CONVERTING";
	store->run_batch_init(*b);
	ok = finish_batch(b);
    } else
	errlog("%s: %s\n", tag(), err.c_str());
    store->close_reader();
    if (!ok) {
	store->remove_files(tmp);
	return false;
    }

    if (!keep_input_as.empty()) {
	struct stat st;

	if (stat(keep_input_as.c_str(), &st) == 0) {
	    errlog("%s: Not replacing %s: %s exists\n", tag(), db_path,
		   keep_input_as.c_str());
	    store->remove_files(tmp);
	    return false;
	}
	if (rename(db_path, keep_input_as.c_str()) != 0) {
	    log_perror("Keeping the stunt fork's database");
	    store->remove_files(tmp);
	    return false;
	}
	/* With the files next to it, which may hold part of it. */
	for (const std::string& suffix : input_sidecars)
	    rename((db_path + suffix).c_str(),
		   (keep_input_as + suffix).c_str());
	oklog("CONVERTING: the stunt fork's database is kept as %s\n",
	      keep_input_as.c_str());
    }
    /* What was next to the file being replaced doesn't belong to the new
     * one.
     */
    for (const std::string& suffix : input_sidecars)
	remove((db_path + suffix).c_str());
    for (const char *const *s = store->sidecar_suffixes(); *s; s++)
	remove((std::string(db_path) + *s).c_str());
    if (rename(tmp.c_str(), db_path) != 0) {
	log_perror("Renaming new database");
	return false;
    }
    /* A store may have named these after the temporary file. */
    for (const char *const *s = store->sidecar_suffixes(); *s; s++)
	remove((tmp + *s).c_str());
    oklog("CONVERTING on %s finished (%" PRIdN " objects)\n", db_path,
	  last_used_objid() + 1);
    return true;
}


/*********** Anonymous objects ***********/

/* Like anon_valid(), but without its side effect of flagging an object
 * whose ancestors have changed as invalid.  The flat file only serializes
 * in a forked child or at shutdown, so the flag set there never matters;
 * this backend serializes inside the running server, where it would.
 */
bool
PagedDatabase::anon_still_valid(Object *o)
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
PagedDatabase::anon_ref_id(Var v)
{
    if (!store_io)
	return FlatFileDatabase::anon_ref_id(v);
    Object *o = v.v.anon;
    auto it = anon_numbers.find(o);
    int64_t n;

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
	    errlog("%s: AUDIT: a stored value refers to an anonymous "
		   "object that was never stored\n", tag());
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
PagedDatabase::anon_from_ref_id(Objid id)
{
    if (!store_io)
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
PagedDatabase::read_anonymous(DbReader& reader)
{
    if (!store_io)
	return FlatFileDatabase::read_anonymous(reader);
    return anon_from_ref_id(reader.read_num());
}

void
PagedDatabase::write_anonymous(DbWriter& writer, Var v)
{
    if (!store_io)
	FlatFileDatabase::write_anonymous(writer, v);
    else
	writer.write_num(anon_ref_id(v));
}

/* A waif gets a number the first time a value written to the database
 * refers to it, and is queued so that its row is written too; in a full
 * pass, every waif referred to is queued.
 */
int64_t
PagedDatabase::waif_ref_id(Waif *w)
{
    auto it = waif_numbers.find(w);
    int64_t n;

    if (it != waif_numbers.end()) {
	n = it->second;
	if (!full_pass)
	    return n;		/* already stored */
    } else {
	if (audit_pass) {
	    errlog("%s: AUDIT: a stored value refers to a waif that was "
		   "never stored\n", tag());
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
PagedDatabase::waif_from_ref_id(int64_t id)
{
    if (!loading) {
	auto it = waif_by_number.find(id);

	if (it != waif_by_number.end())
	    return var_ref(Var::new_waif(it->second));
    }

    auto it = waif_slot.find(id);

    if (!loading || it == waif_slot.end()) {
	Var e;

	errlog("%s: A stored value refers to waif %lld, which has no "
	       "row; loading it as E_INVIND\n", tag(), (long long) id);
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
PagedDatabase::read_waif(DbReader& reader)
{
    if (!store_io || positional_waifs)
	return FlatFileDatabase::read_waif(reader);
    return waif_from_ref_id(reader.read_num());
}

void
PagedDatabase::write_waif(DbWriter& writer, Var v)
{
    if (!store_io)
	FlatFileDatabase::write_waif(writer, v);
    else
	writer.write_num((Num) waif_ref_id(v.v.waif));
}

void
PagedDatabase::free_anonymous_object(AnonObject *obj)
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

/*********** Pins, loading on demand and unloading ***********/

/* The row id of object O: its object number, or minus its anonymous
 * object number.
 */
int64_t
PagedDatabase::rowid_of(Object *o)
{
    if (o->id > NOTHING)
	return o->id;

    auto it = anon_numbers.find(o);
    return it == anon_numbers.end() ? 0 : -it->second;
}

/* Loads the unloaded program of verb INDEX of O, which is stored as ROWID.
 * On failure (after logging) the program stays unloaded.
 */
bool
PagedDatabase::load_program(Object *o, int index, int64_t rowid)
{
    Program *program = nullptr;

    if (!store->load_verb_program(*this, o, rowid, index, &program)
	|| !program)
	return false;
    load_set_program(o, index, program);
    return true;
}

/* Gives verb INDEX of O the program PROGRAM, just loaded. */
void
PagedDatabase::load_set_program(Object *o, int index, Program *program)
{
    o->verbdefs[index].program = program;
    if (o->id > NOTHING) {
	size_t n = program_bytes(program);

	o->program_bytes += n;
	cache_bytes += n;
	cache_loads++;
	note_load(o, n);
    }
}

/* Adds a reference to each anonymous object and waif V refers to to OUT,
 * once.  *UNSTORABLE is set if V refers to an anonymous object without a
 * number, which is stored as an invalid object without identity, or to a
 * waif without one.
 */
void
PagedDatabase::collect_refs(Var v, std::vector<Var>& out, bool *unstorable)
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
	    struct ctx { PagedDatabase *db; std::vector<Var> *out; bool *bad; }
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
PagedDatabase::release_pins(Object *o)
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

/* Loads the property values of O, which are unloaded. */
void
PagedDatabase::load_values(Object *o, bool skip_large)
{
    static bool failing = false;
    bool was_io = store_io;
    bool ok;

    store_io = true;
    ok = store->fault_propvals(*this, o, rowid_of(o), skip_large);
    store_io = was_io;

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
	    panic_moo("DB: Cannot load the property values of an object");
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
PagedDatabase::fault_slots(Object *o)
{
    load_values(o, true);
}

void
PagedDatabase::fault_propvals(Object *o)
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
PagedDatabase::fault_value(Object *o, int slot)
{
    static bool failing = false;
    Pval *p = &o->propval[slot];
    bool was_io = store_io;
    bool external = false;
    Var v;

    v.type = TYPE_NONE;
    store_io = true;
    if (!store->fault_single_value(*this, o, rowid_of(o), slot, &v, &external))
	v.type = TYPE_NONE;
    store_io = was_io;

    o->unloaded_values--;
    if (v.type == TYPE_NONE) {
	p->var = clear;
	if (!failing) {
	    failing = true;
	    panic_moo("DB: Cannot load a property value of an object");
	}
	return;
    }

    size_t n = value_bytes(v) - sizeof(Var);

    p->var = v;
    p->cache |= PV_LARGE | PV_REFERENCED;
    /* Whether the value is stored on its own is the store's business: it
     * goes by the encoded size, not the size in memory (see
     * snapshot_object()).
     */
    if (external)
	p->cache |= PV_EXTERNAL;
    else
	p->cache &= ~PV_EXTERNAL;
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
PagedDatabase::charge_values(Object *o)
{
    size_t n = 0;

    if (o->id == NOTHING)
	return;
    o->has_large = false;
    if (!o->unloaded) {
	/* value_bytes() counts the Var that is part of the Pval. */
	n = o->nval * (sizeof(Pval) - sizeof(Var));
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
PagedDatabase::charge_programs(Object *o)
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
PagedDatabase::charge_everything(void)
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
PagedDatabase::unload_propvals(Object *o)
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
PagedDatabase::evict_value(Object *o, unsigned slot)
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
PagedDatabase::evict_large(Object *o, bool all)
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
PagedDatabase::evictable(Object *o)
{
    return o->id > NOTHING && !dirty.count(o)
	   && !(in_flight && in_flight->work_parts.count(o));
}

/* Returns whether it unloaded anything. */
bool
PagedDatabase::evict_object(Object *o)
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
PagedDatabase::note_load(Object *o, size_t bytes)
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
PagedDatabase::check_thrashing(time_t now)
{
    if (now - thrash_window_start < (time_t) THRASH_SECONDS)
	return;
    if (cache_limit && window_reload_bytes >= cache_limit / 4
	&& (!last_thrash_warning || now - last_thrash_warning >= 3600)) {
	oklog("%s: the memory limit of %lu MB is below what is in use: "
	      "in the last %ld seconds, %lu loads (%lu MB) were of values and "
	      "programs it had unloaded less than %u seconds before; consider "
	      "raising $server_options.db_cache_mb\n", tag(),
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
PagedDatabase::evict(void)
{
    time_t now = time(0);
    bool over = cache_limit && cache_bytes > cache_limit;
    bool idle = cache_seconds
		&& now - last_idle_sweep >= (time_t) idle_interval;

    if (cache_limit)
	check_thrashing(now);

    if (!tracking || !store || !store->is_reader_open()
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
PagedDatabase::evict_idle(void)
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
		    p->cache = (p->cache & PV_EXTERNAL) | PV_LARGE;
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
PagedDatabase::fault_program(Object *o, int index)
{
    load_program(o, index, rowid_of(o));
}

std::string
PagedDatabase::stored_source(Object *o, int index, bool *written)
{
    std::string source;

    *written = false;
    store->read_verb_source(rowid_of(o), index, &source, written);
    return source;
}


/*********** For the stores, while loading ***********/

Object *
PagedDatabase::load_new_permanent_object(Objid oid)
{
    while (num_objects < oid)
	priv_new_recycled_object();
    return priv_new_object(-1);
}

void
PagedDatabase::load_pad_recycled(Objid up_to)
{
    while (num_objects <= up_to)
	priv_new_recycled_object();
}

int
PagedDatabase::load_replay_runtime(int which, const std::string& text)
{
    return replay_runtime_text(which == 0 ? runtime.read_pending_finalization
			       : which == 1 ? runtime.read_task_queue
			       : runtime.read_connections, text);
}

/* Updates the anonymous object map for anonymous object O, whose parents
 * have been read, as ng_read_object() does.
 */
void
PagedDatabase::load_link_anon_parents(Object *o)
{
    Var parent;
    int i, c;

    if (o->parents.type == TYPE_OBJ && valid(o->parents.v.obj))
	priv_add_anon(o->parents.v.obj, o);
    else if (o->parents.type == TYPE_LIST)
	FOR_EACH(parent, o->parents, i, c)
	    if (parent.type == TYPE_OBJ && valid(parent.v.obj))
		priv_add_anon(parent.v.obj, o);
}

/* Pins what V, a stored value of O (whose values are unloaded), refers
 * to.
 */
void
PagedDatabase::pin_refs_for_object(Object *o, Var v)
{
    bool unused = false;

    collect_refs(v, ref_pins[o], &unused);
}

/* A database from before waifs had rows of their own stores them as the
 * text format does.
 */
void
PagedDatabase::load_begin_waifs(void)
{
    if (positional_waifs)
	waif_before_loading();
}

/* Every waif first exists without its values, so that values read from
 * then on can refer to it (see waif_from_ref_id()).
 */
void
PagedDatabase::load_register_waif(int64_t id, Objid _class, Objid owner)
{
    waif_slot[id] = waif_restore(_class, owner);
}

/* The values of waif ID by name, which it gets once the classes are loaded
 * (see load_finish_waifs()).  Takes over the references in PROPS; returns
 * false, having freed them, if there is no such waif.
 */
bool
PagedDatabase::load_waif_props(int64_t id,
			       std::vector<std::pair<std::string, Var> >&& props)
{
    auto it = waif_slot.find(id);

    if (it == waif_slot.end()) {
	for (auto& p : props)
	    free_var(p.second);
	return false;
    }
    waif_values.push_back(std::make_pair(it->second.v.waif, std::move(props)));
    return true;
}

/* After the objects have been loaded (if OK): gives the waifs their
 * values and numbers, and drops those that nothing refers to.
 */
void
PagedDatabase::load_finish_waifs(bool ok)
{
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
    waif_values.clear();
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
}

/* The anonymous objects in ANON_ROWS that were loaded (into the slots
 * after LAST) keep their numbers; the rows of the others are garbage.
 */
void
PagedDatabase::finalize_loaded_anons(const std::vector<int64_t>& anon_rows,
				     const std::vector<bool>& anon_loaded,
				     Objid last)
{
    for (size_t i = 0; i < anon_rows.size(); i++)
	if (anon_loaded[i]) {
	    Object *o = objects[last + 1 + (Objid) i];

	    anon_numbers[o] = anon_rows[i];
	    anon_by_number[anon_rows[i]] = o;
	} else
	    deleted_rows.insert(-anon_rows[i]);	/* garbage */
}

void
PagedDatabase::load_finish(void)
{
    priv_after_load();
    if (positional_waifs)
	waif_after_loading();
}


/*********** External interface ***********/

const char *
PagedDatabase::usage_string(void)
{
    return "input-db-file output-db-file";
}

int
PagedDatabase::set_dump_format(const char *format)
{
    if (!strcmp(format, "sqlite") || !strcmp(format, "mdbx")) {
	output_format = format;
	flat_mode = false;
	return 1;
    }
    if (!FlatFileDatabase::set_dump_format(format))
	return 0;
    flat_mode = true;
    return 1;
}

int
PagedDatabase::initialize(int *pargc, char ***pargv)
{
    if (*pargc < 2)
	return 0;

    input_format = detect_db_format((*pargv)[0]);
    if (input_format == "flatfile") {
	/* Text or JSONL, which the flat file loads. */
	if (!FlatFileDatabase::initialize(pargc, pargv))
	    return 0;
    } else {
	input_db_name = strdup((*pargv)[0]);
	dump_db_name = strdup((*pargv)[1]);
	*pargc -= 2;
	*pargv += 2;

	/* A database that is used in place is written to; one that is
	 * copied or converted is only read.
	 */
	bool in_place = !flat_mode && input_format == output_format
			&& same_file(input_db_name, dump_db_name);

	if (access(input_db_name, in_place ? R_OK | W_OK : R_OK) != 0) {
	    fprintf(stderr, "Cannot open input database file: %s\n",
		    input_db_name);
	    return 0;
	}
    }
    db_path = dump_db_name;

    if (const char *interval = getenv_db("MOO_DB_COMMIT_INTERVAL",
					 "MOO_SQLITE_COMMIT_INTERVAL")) {
	commit_interval = atof(interval);
	if (commit_interval < 0)
	    commit_interval = 0;
    }
    if (const char *cache = getenv_db("MOO_DB_CACHE_MB",
				      "MOO_SQLITE_CACHE_MB"))
	if (atoi(cache) > 0)
	    default_cache_mb = atoi(cache);
    if (const char *idle = getenv_db("MOO_DB_CACHE_SECONDS",
				     "MOO_SQLITE_CACHE_SECONDS"))
	if (atoi(idle) > 0)
	    default_cache_seconds = atoi(idle);
    if (const char *large = getenv_db("MOO_DB_LARGE_VALUE",
				      "MOO_SQLITE_LARGE_VALUE"))
	if (atol(large) >= 0) {
	    large_value = atol(large);
	    large_value_overridden = true;
	}
    if (const char *evict = getenv_db("MOO_DB_EVICT", "MOO_SQLITE_EVICT")) {
	if (!strcmp(evict, "all"))
	    evict_mode = EVICT_ALL;
	else if (!strncmp(evict, "random", 6)) {
	    evict_mode = EVICT_RANDOM;
	    if (evict[6] == ':')
		evict_random = (unsigned) atol(evict + 7);
	}
    }
    if (const char *audit = getenv_db("MOO_DB_AUDIT", "MOO_SQLITE_AUDIT"))
	audit_mode = !strcmp(audit, "final") ? AUDIT_FINAL : AUDIT_EVERY;
    if (const char *compress = getenv("MOO_MDBX_COMPRESS"))
	if (*compress)
	    default_compress = atoi(compress) != 0;

    struct stat st;
    if (!flat_mode && stat(db_path, &st) == 0 && !S_ISREG(st.st_mode)) {
	fprintf(stderr, "The %s database must be a regular file: %s\n",
		output_format == "sqlite" ? "SQLite" : output_format.c_str(),
		db_path);
	return 0;
    }

    return 1;
}

int
PagedDatabase::load(void)
{
    bool rebuild = true;	/* write a new database from memory */

    if (!flat_mode) {
	store.reset(create_db_store(output_format.c_str()));
	if (!store) {
	    errlog("DB_LOAD: This server was built without the %s database "
		   "backend.\n", output_format.c_str());
	    return 0;
	}
	if (!large_value_overridden)
	    large_value = store->default_large_value();
	store->set_large_value(large_value);
	if (store->supports_compression()) {
	    desired_compress = default_compress >= 0
			       ? default_compress != 0
			       : store->default_compression();
	    store->set_compression_pref(desired_compress);
	}
    }

    if (input_format == "flatfile") {
	if (!FlatFileDatabase::load())
	    return 0;
    } else {
	/* Our own store reads a database of the format we write; one of
	 * the other format, or one that is only read (for text or JSONL
	 * output), is read by a store of its own, in full.
	 */
	bool same_format = !flat_mode && input_format == output_format;
	bool in_place = !flat_mode && same_file(input_db_name, dump_db_name);
	std::unique_ptr<DbStore> other;
	DbStore *in = store.get();
	std::string copy = std::string(dump_db_name) + ".#new#";
	std::string err;
	bool copied = false, old_format = false;
	bool ok;

	if (!same_format) {
	    other.reset(create_db_store(input_format.c_str()));
	    in = other.get();
	    if (!in) {
		errlog("DB_LOAD: This server was built without the %s "
		       "database backend, which %s needs.\n",
		       input_format.c_str(), input_db_name);
		return 0;
	    }
	}

	str_intern_open(0);
	oklog("LOADING: %s\n", input_db_name);
	oklog("LOADING: (%s format)\n",
	      input_format == "sqlite" ? "SQLite" : input_format.c_str());
	/* Opened for reading until we know that it is ours to write to. */
	ok = in->open_reader(input_db_name, false, true, err);
	if (!ok)
	    errlog("%s: %s\n", in->log_tag(), err.c_str());
	ok = ok && in->check_schema(*this, &old_format);
	lazy = same_format && !old_format;
	rebuild = !lazy;
	if (ok && rebuild && in_place) {
	    for (const char *const *s = in->sidecar_suffixes(); *s; s++)
		input_sidecars.push_back(*s);
	    if (in->input_is_stunt_fork())
		/* It is rewritten as this server's; keep the original,
		 * which the fork can still run. */
		keep_input_as = std::string(db_path) + ".stunt-fork";
	}
	if (ok && lazy) {
	    in->close_reader();
	    err.clear();
	    if (in_place)
		ok = in->open_reader(input_db_name, false, false, err);
	    else {
		/* Work on a copy, which becomes the output file once it
		 * has been loaded.
		 */
		copied = true;
		ok = in->copy_db(input_db_name, copy)
		     && in->open_reader(copy.c_str(), false, false, err);
	    }
	    if (!ok && !err.empty())
		errlog("%s: %s\n", in->log_tag(), err.c_str());
	    ok = ok && in->upgrade_db_version();
	}
	/* (An old format is rewritten whole, and for another format the
	 * input is only read.) */
	ok = ok && in->load_db(*this, lazy);
	str_intern_close();
	if (!lazy || copied)
	    in->close_reader();
	if (ok && copied) {
	    for (const char *const *s = store->sidecar_suffixes(); *s; s++)
		remove((std::string(db_path) + *s).c_str());
	    if (rename(copy.c_str(), db_path) != 0) {
		log_perror("Renaming new database");
		ok = false;
	    }
	    for (const char *const *s = store->sidecar_suffixes(); *s; s++)
		remove((copy + *s).c_str());
	}
	if (!ok) {
	    if (copied)
		store->remove_files(copy);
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

    std::string err;

    if (!store->is_reader_open()
	&& !store->open_reader(db_path, false, false, err)) {
	errlog("%s: %s\n", tag(), err.c_str());
	return 0;
    }
    if (store->supports_compression()) {
	/* What is stored is converted if it is not as wanted. */
	bool stored = desired_compress;

	if (store->read_stored_compression(&stored)
	    && stored != desired_compress)
	    recompress_pending = true;
	compress_initialized = true;
    }
    if (!start_writer())
	return 0;

    oklog("%s: committing changes to %s every %g s%s\n", tag(), db_path,
	  commit_interval,
	  audit_mode == AUDIT_EVERY ? " (auditing every commit)"
	  : audit_mode == AUDIT_FINAL ? " (auditing at shutdown)" : "");
    tracking = true;
    last_commit = now_seconds();
    return 1;
}

bool
PagedDatabase::checkpoints_async(void)
{
    return flat_mode ? FlatFileDatabase::checkpoints_async() : true;
}

int
PagedDatabase::flush(enum db_flush_type type)
{
    if (flat_mode)
	return FlatFileDatabase::flush(type);

    switch (type) {
    case FLUSH_IF_FULL:
    case FLUSH_ONE_SECOND:
	store->end_read_tick();
	if (DbBatch *done = reap(false))
	    finish_batch(done);
	if (!in_flight
	    && (checkpoint_wanted || recompress_pending
		|| now_seconds() - last_commit >= commit_interval))
	    commit("COMMIT", false, false);
	evict();
	return 1;
    case FLUSH_ALL_NOW:
	/* Completion is reported through server_checkpoint_finished(). */
	store->end_read_tick();
	commit("CHECKPOINTING", false, true);
	return 1;
    case FLUSH_PANIC:
	/* Don't put possibly inconsistent state into the database;
	 * write a text dump next to it instead.  A batch in flight
	 * simply never commits.  (The panic may have come while reading
	 * or writing the database; the dump is in the flat file's terms.)
	 */
	store_io = false;
	return dump_database(DUMP_PANIC);
    }

    return 0;
}

void
PagedDatabase::set_cache_limit(int megabytes, int idle_seconds)
{
    if (flat_mode || !store)
	return;
    if (megabytes < 0)
	megabytes = default_cache_mb;
    if (idle_seconds < 0)
	idle_seconds = default_cache_seconds;
    /* It is one or the other. */
    if (megabytes && idle_seconds && !warned_both)
	oklog("%s: both a memory limit and an idle time are set; "
	      "using the memory limit\n", tag());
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
	    oklog("%s: unloading property values and verb programs "
		  "not used for %d seconds\n", tag(), idle_seconds);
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
	oklog("%s: keeping at most %d MB of property values and verb "
	      "programs loaded (%lu MB now)\n", tag(), megabytes,
	      (unsigned long) (cache_bytes >> 20));
    else if (!cache_seconds)
	oklog("%s: no limit on loaded property values and verb programs\n",
	      tag());
}

/* Whether the values that the store keeps on their own are compressed:
 * ENABLED, or if that is negative the default.  A change converts what is
 * stored, in the next batch.
 */
void
PagedDatabase::set_compression(int enabled)
{
    if (flat_mode || !store || !store->supports_compression())
	return;

    bool want = enabled >= 0 ? enabled != 0
		: default_compress >= 0 ? default_compress != 0
		: store->default_compression();

    store->set_compression_pref(want);
    if (!compress_initialized) {
	desired_compress = want;
	compress_initialized = true;
	return;
    }

    bool stored = desired_compress;
    bool have_stored = store->read_stored_compression(&stored);

    if (want != desired_compress || (have_stored && stored != want)) {
	desired_compress = want;
	recompress_pending = true;
	oklog("%s: %s the compression of large values (converting the "
	      "stored ones in the background)\n", tag(),
	      want ? "enabling" : "disabling");
    }
}

Num
PagedDatabase::disk_size(void)
{
    if (flat_mode || !store)
	return FlatFileDatabase::disk_size();
    return store->disk_size(db_path);
}

void
PagedDatabase::shutdown(void)
{
    if (flat_mode || !store) {
	FlatFileDatabase::shutdown();
	return;
    }

    oklog("DUMPING on %s ...\n", db_path);
    store->end_read_tick();
    if (commit("DUMPING", true, false) && !in_flight)
	oklog("DUMPING on %s finished\n", db_path);
    stop_writer();
    if (audit_mode == AUDIT_FINAL && !audit()) {
	errlog("%s: AUDIT FAILED at shutdown\n", tag());
	audit_failed = true;
    }
    if (audit_mode != AUDIT_NONE)
	oklog("%s: audit %s\n", tag(), audit_failed ? "FAILED" : "passed");
    if (cache_loads || cache_evictions)
	oklog("%s: %lu loads from and %lu evictions to the database "
	      "(%lu loads of what the memory limit had unloaded less than "
	      "%u seconds before)\n", tag(),
	      cache_loads, cache_evictions, cache_reloads, THRASH_SECONDS);
    tracking = false;
    store->close_reader();

    free(input_db_name);
    free(dump_db_name);
    input_db_name = dump_db_name = nullptr;
    db_path = nullptr;
}

#endif /* SQLITE3_FOUND || MDBX_FOUND */
