/* Copyright (c) 1998-2002 Ben Jackson (ben@ben.com).  All rights reserved.
 *
 * Use and copying of this software and preparation of derivative works based
 * upon this software are permitted provided this copyright notice remains
 * intact.
 *
 * THIS SOFTWARE IS PROVIDED BY BEN J JACKSON ``AS IS'' AND ANY
 * EXPRESSED OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT BEN J JACKSON BE LIABLE FOR
 * ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE
 * GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER
 * IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR
 * OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN
 * IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "structures.h"
#include "bf_register.h"
#include "config.h"
#include "functions.h"
#include "storage.h"
#include "streams.h"
#include "utils.h"
#include "dbio.h"
#include <algorithm>
#include <string>
#include <vector>

#include "waif.h"
#include <string.h>
#include "list.h"       // FOR_EACH
#include "server.h"     // panic
#include "database.h"         // valid
#include "log.h"        // errlog
#include "map.h"
#include <unordered_map>

static unsigned long waif_count = 0;
static std::unordered_map<Objid, unsigned int> waif_class_count;
std::unordered_map<Waif *, bool> destroyed_waifs;

#define PROP_MAPPED(Mmap, Mbit) ((Mmap)[(Mbit) / 32] & (1 << ((Mbit) % 32)))
#define MAP_PROP(Mmap, Mbit) (Mmap)[(Mbit) / 32] |= 1 << ((Mbit) % 32)
#define N_MAPPABLE_PROPS (WAIF_MAPSZ * 32)

static int refers_to(Var target, Var key, bool);

static int
count_set_bits(unsigned long x)
{
    unsigned long i = x;    /* take no chances! */

    /* clever trick for adding bits together in parallel to count them */
    i = ((i & 0xAAAAAAAA) >> 1) + (i & ~0xAAAAAAAA);
    i = ((i & 0xCCCCCCCC) >> 2) + (i & ~0xCCCCCCCC);
    i = ((i & 0xF0F0F0F0) >> 4) + (i & ~0xF0F0F0F0);
    i = ((i & 0xFF00FF00) >> 8) + (i & ~0xFF00FF00);
    i = ((i & 0xFFFF0000) >> 16) + (i & ~0xFFFF0000);

    return i;
}

void
free_waif_propdefs(WaifPropdefs *wpd)
{
    int i;

    if (!wpd || --wpd->refcount > 0)
        return;

    /* Release the strings! */
    for (i = 0; i < wpd->length; ++i)
        free_str(wpd->defs[i].name);

    /* the actual defs are allocated right with the header. */
    myfree(wpd, M_WAIF_XTRA);
}

static WaifPropdefs *
ref_waif_propdefs(WaifPropdefs *wpd)
{
    ++wpd->refcount;
    return wpd;
}

/* Find all of the .:props defined on an object or its ancestors and
 * build a useful structure for keeping track of them within waifs.
 *
 * Assume this will only be called when it should change or doesn't
 * already exist.  Spuriously calling this when waif_propdefs was
 * already up to date would not be performant.  If there's a reason
 * to do that, modify this function to leave waif_propdefs untouched
 * if it can, to avoid triggering propval remapping
 */
static void
gen_waif_propdefs(Objid _class)
{
    WaifPropdefs *wpd;
    int cnt, x, c;
    Var ancestors, ancestor;
    std::vector<Str> names;

    ancestors = db->ancestors(Var::new_obj(_class), true);
    FOR_EACH(ancestor, ancestors, x, c) {
        Var pnames = db->all_propdef_names(ancestor), pname;
        int y, d;
        FOR_EACH(pname, pnames, y, d)
            if (pname.v.str.data()[0] == WAIF_PROP_PREFIX)
                names.push_back(str_ref(pname.v.str));
        free_var(pnames);
    }
    cnt = names.size();

    wpd = (WaifPropdefs *) mymalloc(sizeof(WaifPropdefs) +
                                    (cnt - 1) * sizeof(WaifPropdef), M_WAIF_XTRA);
    /* must free this after to avoid getting the same pointer! */
    free_waif_propdefs((WaifPropdefs *)db->waif_propdefs(_class));

    wpd->refcount = 1;
    wpd->length = cnt;
    for (int i = 0; i < cnt; ++i) {
        wpd->defs[i].name = names[i];   /* takes the reference */
        wpd->defs[i].hash = str_hash(names[i]);
    }
    db->set_waif_propdefs(_class, wpd);
    free_var(ancestors);
}

/* Rename a property in a set of propdefs.  Returns the propdefs to keep
 * (nullptr if they had to be discarded).
 */
void *
waif_rename_propdef(void *propdefs, Str old, Str _new)
{
    WaifPropdefs *wpd = (WaifPropdefs *)propdefs;
    int i;

    /* If the old AND new names are both waif properties just rename
     * the entry in the propdefs.  That way existing waifs with
     * up-to-date propdefs will be able to keep their values for this
     * property.  To others which go through an update after this, the
     * property value will appear to have been deleted and re-added (and
     * the value will be lost).
     *
     * This is an ugly bug, but the Easy Way Out would be to cause   XXX
     * them to all lose their values.  The Right Thing would be for  XXX
     * them to all KEEP the values, but that's not going to be easy! XXX
     */
    if (old.data()[0] == WAIF_PROP_PREFIX && _new.data()[0] == WAIF_PROP_PREFIX) {
        for (i = 0; i < wpd->length; ++i)
            if (wpd->defs[i].name.same(old)) {
                free_str(old);
                wpd->defs[i].name = str_ref(_new);
                wpd->defs[i].hash = str_hash(_new);
                return wpd;
            }
        panic_moo("waif_rename_propdef(): missing old propdef?");
    }

    /* Otherwise a waif property has been created or deleted.  This
     * case is handled by update_waif_propdefs() like property addition
     * or removal.
     */
    free_waif_propdefs(wpd);
    return nullptr;
}

/* Figure out how many actual propvals are allocated for a waif, if any.
 * This is not waif->propdefs->length because the propvals array tries to
 * contain only non-clear values.
 */
static int
count_waif_propvals(Waif *w)
{
    int i, j;

    /* The peril of saving waifs of recycled classes was not recognized
     * initially, so it is possible to have databases with invalid waifs
     * saved.  On load their class objects will not have propdefs defined
     * and the waif itself will not have enough information even to free
     * it.  In that case we just leak the memory, and we will finally get
     * rid of the waif on the next dump/restart.  That's better than a
     * server panic!
     */
    if (!w->propdefs)
        return 0;

    /* Properties which fit in the bitmap are unallocated until assigned
     * (when they get an entry in the bitmap).  Values which don't fit
     * just have to be allocated all the time.
     */
    i = w->propdefs->length - N_MAPPABLE_PROPS;
    if (i < 0)
        i = 0;
    for (j = 0; j < WAIF_MAPSZ; ++j)
        i += count_set_bits(w->map[j]);
    return i;
}

static Var *
alloc_waif_propvals(Waif *w, int clear)
{
    int cnt;
    Var *p;

    cnt = count_waif_propvals(w);
    if (cnt == 0)
        return nullptr;

    p = (Var *)mymalloc(cnt * sizeof(Var), M_WAIF_XTRA);
    if (clear)
        while (cnt--)
            p[cnt].type = TYPE_CLEAR;

    return p;
}

static int
map_refers_to(Var key, Var value, void *data, int first)
{
    Var *new_var = (Var*)data;
    return refers_to(key, *new_var, true) || refers_to(value, *new_var, true);
}

static int
refers_to(Var target, Var key, bool waif_self_check)
{
    int i;
    Var *p;

    switch ((int) target.type) {
        case TYPE_LIST:
            for (i = 1; i <= target.v.list[0].v.num; ++i)
                if (refers_to(target.v.list[i], key, true))
                    return 1;
            return 0;
        case TYPE_WAIF:
            if (waif_self_check && target.v.waif == key.v.waif)
                return 1;
            p = target.v.waif->propvals;
            i = count_waif_propvals(target.v.waif);
            while (i-- > 0)
                if (refers_to(*p++, key, true))
                    return 1;
            return 0;
        case TYPE_MAP:
            return mapforeach(target, map_refers_to, &key);
        default:
            return 0;
    }
}

Var
new_waif(Objid _class, Objid owner)
{
    Var res;
    int i;

    if (!db->valid(_class))
        panic_moo("new_waif() called with invalid class");

    res.type = TYPE_WAIF;
    res.v.waif = (Waif *) mymalloc(sizeof(Waif), M_WAIF);
    res.v.waif->waif_save_index = ~0UL;
    res.v.waif->_class = _class;
    res.v.waif->owner = owner;
    if (!db->waif_propdefs(_class))
        gen_waif_propdefs(_class);
    res.v.waif->propdefs = ref_waif_propdefs((WaifPropdefs *)db->waif_propdefs(_class));
    for (i = 0; i < WAIF_MAPSZ; ++i)
        res.v.waif->map[i] = 0;
    res.v.waif->propvals = alloc_waif_propvals(res.v.waif, 1);
    ++waif_count;
    waif_class_count[_class]++;

    return res;
}

/* Find the offset into the waif properties for the class (pidx) and
 * the offset into this waif's propvals.
 */
static int
find_propval_offset(Waif *w, StrView name, int *pidx)
{
    int i, j, idx;
    int hash = str_hash(name);
    WaifPropdef *pd;

    /* First find the offset into the list of possible properties
     */
    for (i = 0, pd = w->propdefs->defs; i < w->propdefs->length; ++i, ++pd)
        if (pd->hash == hash && str_caseeq(pd->name, name))
            goto found;
    return -2;

found:
    if (pidx)
        *pidx = i;

    /* Now determine the offset into the actual property values.  Use a
     * bitmap that indicates which values aren't clear, so we don't have
     * to represent undifferentiated (TYPE_CLEAR) values.  Since the map
     * is of limited size, if there are more properties than will fit in
     * the map, the rest are always represented, even if they are clear.
     * If you make a WAIF class with more than N_MAPPABLE_PROPS (currently
     * 96) properties then empty waifs will just be bigger.
     */
    if (i >= N_MAPPABLE_PROPS) {
        /* count all of the map words to find the start of the
         * unmappable propvals which are always allocated.
         */
        for (idx = j = 0; j < WAIF_MAPSZ; ++j)
            idx += count_set_bits(w->map[j]);
        return i - N_MAPPABLE_PROPS + idx;
    } else if (!PROP_MAPPED(w->map, i)) {
        /* property unmapped, so it's clear */
        return -1;
    } else {
        /* count completely full map words, then count the partial
         * word to the right of the bit we found
         */
        for (idx = j = 0; j < i / 32; ++j)
            idx += count_set_bits(w->map[j]);
        if (i % 32 != 0) {
            unsigned long mask = ~0U;
            mask >>= 32 - i % 32;
            idx += count_set_bits(w->map[j] & mask);
        }
        return idx;
    }
}

/* We want to write into an unmapped propval, so map it and adjust the
 * propval array accordingly.
 */
static int
alloc_propval_offset(Waif *w, int idx)
{
    int result = -1;    /* avoid warning */
    Var *newpv, *old, *_new;
    int i;

    /* assert(idx < N_MAPPABLE_PROPS) */
    if (PROP_MAPPED(w->map, idx))
        panic_moo("alloc_propval_offset for already allocated idx");
    MAP_PROP(w->map, idx);

    newpv = alloc_waif_propvals(w, 0);

    old = w->propvals;
    _new = newpv;
    for (i = 0; i < N_MAPPABLE_PROPS; ++i)
        if (PROP_MAPPED(w->map, i)) {
            if (i == idx) {
                _new->type = TYPE_CLEAR;
                result = _new - newpv;
                _new++;
            } else
                *_new++ = *old++;
        }
    for (; i < w->propdefs->length; ++i)
        *_new++ = *old++;
    if (w->propvals)
        myfree(w->propvals, M_WAIF_XTRA);
    w->propvals = newpv;
    return result;
}

static void
invalidate_waif(Waif *waif)
{
    int cnt;

    db->note_waif_changed(waif);
    cnt = count_waif_propvals(waif);
    free_waif_propdefs(waif->propdefs);
    waif->propdefs = nullptr;
    for (int i = 0; i < cnt; ++i)
        free_var(waif->propvals[i]);
    if (waif->propvals) {
        myfree(waif->propvals, M_WAIF_XTRA);
        waif->propvals = nullptr;
    }
    waif_class_count[waif->_class]--;
    if (waif_class_count[waif->_class] <= 0)
        waif_class_count.erase(waif->_class);
    waif->_class = NOTHING;
    waif_class_count[waif->_class]++;
}

/* When class object properties change, waifs are not immediately updated.
 * The next time they're accessed their old propdef list is reconciled with
 * the current one and their propvals adjusted accordingly.
 */
static void
update_waif_propdefs(Waif *waif)
{
    WaifPropdefs *old;
    Objid _class = waif->_class;
    WaifPropdef *a, *a_end, *b, *b_end;
    Var *xp, *ov;
    int i, cnt;
    static Var *xfer;
    static int xfer_sz;

    /* If the class has been destroyed we're invalid!  Destroy the
     * properties and release our reference to the old propvals.
     * Mark the waif invalid so that future renumbers() won't hose us.
     */
    if (!db->valid(_class)) {
        invalidate_waif(waif);
        return;
    }

    /* Compare pointers to see if we're in sync.  Changes to the
     * class object hierarchy will cause this to be NULL'd so that
     * we'll get a mismatch and cause a regen as needed.
     */
    if (waif->propdefs == db->waif_propdefs(_class))
        return;

    if (!db->waif_propdefs(_class)) {
        /* This is true between the time that a new property is
         * added (or one is deleted) and the first lazy waif
         * update (here) or a waif creation.  The prop update
         * doesn't know if there are any WAIF instances when
         * it updates the object.
         */
        gen_waif_propdefs(_class);
    }

    old = waif->propdefs;
    waif->propdefs = ref_waif_propdefs((WaifPropdefs *)db->waif_propdefs(_class));
    db->note_waif_changed(waif);	/* values may be dropped */

    /* If the waif is totally undifferentiated, there's no need for
     * any remapping, is there?
     */
    if (!waif->propvals) {
        free_waif_propdefs(old);
        /* In the rare case that the update is happening because
         * the parent just added a prop which takes us past the
         * mappable size, must allocate propvals here.  You could
         * optimize this case but it's probably pointless.
         */
        waif->propvals = alloc_waif_propvals(waif, 1);
        return;
    }

    /* Make the transfer var list (xfer) big enough to hold all
     * propvals in the new object.
     */
    cnt = waif->propdefs->length;
    if (xfer_sz < cnt) {
        xfer_sz = cnt;
        if (xfer)
            myfree(xfer, M_WAIF_XTRA);
        xfer = (Var *)mymalloc(xfer_sz * sizeof(Var), M_WAIF_XTRA);
    }
    /* they're clear unless filled explicitly below */
    for (i = 0; i < cnt; ++i)
        xfer[i].type = TYPE_CLEAR;

    /* Get back in sync by iterating over the old and new lists and
     * looking for insertions and deletions.  We don't need to search
     * for propdefs by name because if the pointer to the name or the
     * order has changed then it was deleted and recreated, and we
     * want to revert to a clear value in that case anyway.  Remember
     * the new property name can't get the same pointer because we hold
     * a ref to it which means even though the object was done with it
     * it couldn't be freed.
     */
    ov = waif->propvals;        /* old vals */
    xp = xfer;          /* copy old vals with new spacing */
    a = old->defs;          /* old propdefs */
    a_end = a + old->length;    /* end of old propdefs */
    b = waif->propdefs->defs;   /* new propdefs */
    b_end = b + cnt;        /* end of new propdefs */

    while (b < b_end) {
        WaifPropdef *tmp;

        if (a >= a_end) {
            /* There can't be any more old vals because
             * we're out of old defs!
             */
            break;
        } else if (a->name.same(b->name)) {
            /* Unchanged, keep going, copy propval if any */
            int idx = a - old->defs;

            if (idx >= N_MAPPABLE_PROPS ||
                    PROP_MAPPED(waif->map, idx))
                *xp = *ov++;
            ++xp; ++a; ++b;
            continue;
        }

        /* search A to find out if a group of propdefs has been
         * inserted in B or a group of propdefs has been deleted
         * from A.
         */
        for (tmp = a + 1; tmp < a_end; ++tmp)
            if (tmp->name.same(b->name))
                break;
        if (tmp != a_end) {
            /* If the above loop found b, then everything between
             * a and tmp-1 must have been deleted.  All we have
             * to do is free our values for those props, if we
             * have any.
             */
            for (i = a - old->defs; a < tmp; ++a, ++i) {
                if (i >= N_MAPPABLE_PROPS ||
                        PROP_MAPPED(waif->map, i))
                    free_var(*ov++);
            }
            /* now a and b match.  continue and let the next
             * pass catch this so it can copy the propval.
             */
            continue;
        }
        /* At this point, b was not found in the rest of a, so it
         * must be inserted.  Nothing we have to do here but skip
         * a slot in the xfer propvals.
         */
        ++b;
        ++xp;
    }
    for (i = a - old->defs; a < a_end; ++a, ++i) {
        /* We're out of new defs, if there are leftover old defs
         * free those values, if any.
         */
        if (i >= N_MAPPABLE_PROPS ||
                PROP_MAPPED(waif->map, i))
            free_var(*ov++);
    }

    /* Ok!  Now we have all the propvals we want to keep in a boring
     * old flat array.  Reset the waif, generate the map for the mapped
     * propvals, allocate the new space and pack them down.
     */
    for (i = 0; i < WAIF_MAPSZ; ++i)
        waif->map[i] = 0U;
    for (i = 0; i < cnt && i < N_MAPPABLE_PROPS; ++i)
        if (xfer[i].type != TYPE_CLEAR)
            MAP_PROP(waif->map, i);

    if (waif->propvals)
        myfree(waif->propvals, M_WAIF_XTRA);
    ov = waif->propvals = alloc_waif_propvals(waif, 1);
    for (i = 0; i < cnt && i < N_MAPPABLE_PROPS; ++i)
        if (xfer[i].type != TYPE_CLEAR)
            *ov++ = xfer[i];
    for (; i < cnt; ++i)
        *ov++ = xfer[i];

    free_waif_propdefs(old);
}

/* Called from complex_free_var()
 */
void
free_waif(Waif *waif)
{
    int i, cnt;

    db->note_waif_freed(waif);
    waif_class_count[waif->_class]--;
    if (waif_class_count[waif->_class] <= 0)
        waif_class_count.erase(waif->_class);

    /* assert(refcount(waif) == 0) */
    cnt = count_waif_propvals(waif);
    free_waif_propdefs(waif->propdefs);
    for (i = 0; i < cnt; ++i)
        free_var(waif->propvals[i]);
    if (waif->propvals)
        myfree(waif->propvals, M_WAIF_XTRA);
    myfree(waif, M_WAIF);
    --waif_count;

}

/* Called from complex_var_dup().  Callers of var_dup() generally already
 * know the type of the var, so this will never happen unless someone adds
 * an explicit call expecting to do this.
 */
Waif *
dup_waif(Waif *waif)
{
    update_waif_propdefs(waif);
    panic_moo("can't dup waif yet");
    return nullptr;
}

static package
bf_new_waif(Var arglist, Byte next, void *vdata, Objid progr)
{
    free_var(arglist);

    if (!db->is_valid(caller()))
        return make_error_pack(E_INVIND);
    else if (caller().type == TYPE_ANON)
        return make_error_pack(E_INVARG);
    return make_var_pack(new_waif(caller().v.obj, progr));
}

static package
bf_waif_stats(Var arglist, Byte next, void *vdata, Objid progr)
{
    free_var(arglist);

    Var r = new_map();
    r = mapinsert(r, str_dup_to_var("total"), Var::new_int(waif_count));
    r = mapinsert(r, str_dup_to_var("pending_recycle"), Var::new_int(destroyed_waifs.size()));

    for (auto& x : waif_class_count) {
        r = mapinsert(r, Var::new_obj(x.first), Var::new_int(x.second));
    }

    return make_var_pack(r);
}

void
register_waif()
{
    register_function("new_waif", 0, 0, bf_new_waif);
    register_function("waif_stats", 0, 0, bf_waif_stats);
}

/* Waif property permissions are derived from the class object's property
 * definition, except that in the case of +c properties waif.owner is
 * considered the owner of the property rather than using the owner in the
 * std::optional<PropRef>.
 */
static int
waif_property_allows(Waif *w, const PropRef& h, Objid progr, db_prop_flag flag)
{
    int flags = db->property_flags(h);

    return (flags & flag) ||
           ((flags & PF_CHOWN) ? w->owner : db->property_owner(h)) == progr ||
           db->is_wizard(progr);
}

/* called from execute.c run() when reading a property value.  This returns
 * the prop ALREADY REFERENCED because the interpreter is going to free OBJ
 * immediately upon return, and if that is the last ref the prop returned
 * could already be invalid.
 */
enum error
waif_get_prop(Waif *w, StrView name, Var *prop, Objid progr)
{
    std::optional<PropRef> h;
    static Stream *s;
    int idx;

    update_waif_propdefs(w);

    if (str_caseeq(name, "owner")) {
        prop->type = TYPE_OBJ;
        prop->v.obj = w->owner;
        return E_NONE;
    } else if (str_caseeq(name, "class")) {
        prop->type = TYPE_OBJ;
        prop->v.obj = w->_class;
        return E_NONE;
    } else if (str_caseeq(name, "wizard")) {
        *prop = zero;
        return E_NONE;
    } else if (str_caseeq(name, "programmer")) {
        *prop = zero;
        return E_NONE;
    } else if (!db->valid(w->_class))
        return E_INVIND;

    /* There doesn't seem to be any way around constructing the
     * prefixed name when doing the db_find_property later.
     */
    if (!s)
        s = new_stream(50);
    stream_add_char(s, WAIF_PROP_PREFIX);
    stream_add_str(s, name);
    name = StrView(stream_contents(s), stream_length(s));
    reset_stream(s);

    /* First find the in offset into the waif's own propvals for
     * this property.  This will tell us more quickly if it doesn't
     * exist.
     */
    idx = find_propval_offset(w, name, nullptr);
    switch (idx) {
        case -2:
            return E_PROPNF;
        case -1:
            /* clear, note that */
            prop->type = TYPE_CLEAR;
            break;
        default:
            *prop = w->propvals[idx];
            break;
    }

    /* If it exists, we have to find the class's def of it to get
     * flags and owner.  Get the value from the class object if
     * the waif's value is clear.
     */
    bool from_class = (prop->type == TYPE_CLEAR);   /* a new reference */
    h = db->find_property(Var::new_obj(w->_class), name,
                         from_class ? prop : nullptr);
    if (!h.has_value())
        panic_moo("waif propdef update failed in waif_get_prop");
    else if (h->built_in != BP_NONE)
        panic_moo("built-in property beginning with WAIF_PROP_PREFIX?!");
    else if (!waif_property_allows(w, *h, progr, PF_READ)) {
        if (from_class)
            free_var(*prop);
        return E_PERM;
    }

    if (!from_class)
        *prop = var_ref(*prop);
    return E_NONE;
}

/* called from execute.c run() when setting a property value
 */
enum error
waif_put_prop(Waif *w, StrView name, Var val, Objid progr)
{
    std::optional<PropRef> h;
    static Stream *s;
    int idx, pdef_idx;
    Var *dest;

    update_waif_propdefs(w);

    if (str_caseeq(name, "owner") || str_caseeq(name, "class"))
        /* FYI, allowing these assignments would work, because
         * .owner can be anything without changing the waif, and
         * .class can change and the magic of update_waif_propdefs()
         * will make it work just like chparent (I recommend an
         * explicit call at the chparent rather than really being
         * lazy in this case).
         */
        return E_PERM;
    else if (str_caseeq(name, "wizard"))
        return E_PERM;
    else if (str_caseeq(name, "programmer"))
        return E_PERM;
    else if (!db->valid(w->_class))
        return E_INVIND;

    /* There doesn't seem to be any way around constructing the
     * prefixed name when doing the db_find_property later.
     */
    if (!s)
        s = new_stream(50);
    stream_add_char(s, WAIF_PROP_PREFIX);
    stream_add_str(s, name);
    name = StrView(stream_contents(s), stream_length(s));
    reset_stream(s);

    /* First find the in offset into the waif's own propvals for
     * this property.  This will tell us more quickly if it doesn't
     * exist.
     */
    idx = find_propval_offset(w, name, &pdef_idx);
    switch (idx) {
        case -2:
            return E_PROPNF;
        case -1:
            /* clear, we'll need to allocate a slot for it later.  It
             * would be cleaner to do it here but we could still fail
             * with E_PERM so let's hold off.
             */
            dest = nullptr;
            break;
        default:
            dest = &w->propvals[idx];
            break;
    }

    /* If it exists, we have to find the class's def of it to get
     * flags and owner.
     */
    h = db->find_property(Var::new_obj(w->_class), name, nullptr);
    if (!h.has_value())
        panic_moo("waif propdef update failed in waif_put_prop");
    else if (h->built_in != BP_NONE)
        panic_moo("built-in property beginning with WAIF_PROP_PREFIX?!");
    else if (!waif_property_allows(w, *h, progr, PF_WRITE))
        return E_PERM;

    /* Could do this sooner, but it doesn't really matter.  Disallow
     * self-reference.
     */
    {
        Var me;

        me.type = TYPE_WAIF;
        me.v.waif = w;
        if (refers_to(val, me, true))
            return E_RECMOVE;
    }

    if (dest) {
        /* This is the easy case, there's already a slot for it.
         * Just fill it in.
         */
        free_var(*dest);
        *dest = var_ref(val);
    } else {
        /* This will require mapping a new propval slot.
         */
        idx = alloc_propval_offset(w, pdef_idx);
        w->propvals[idx] = var_ref(val);
    }
    db->note_waif_changed(w);
    return E_NONE;
}

/* Called from value_bytes()
 */
int
waif_bytes(Waif *w, int depth)
{
    int len;
    int cnt;

    update_waif_propdefs(w);

    /* never need to count the propdefs because we're now guaranteed to
     * be sharing that with the class object which is billed for that
     * space
     */
    len = sizeof(Waif);
    cnt = count_waif_propvals(w);
    while (cnt--)
        len += value_bytes_depth(w->propvals[cnt], depth + 1);
    return len;
}

/* Called from value_bytes_deep(): size of the waif itself, with its property
 * values appended to `kids'.
 */
int
waif_shallow_bytes(Waif *w, std::vector<Var> &kids)
{
    int len = sizeof(Waif);
    int cnt;

    update_waif_propdefs(w);
    cnt = count_waif_propvals(w);
    while (cnt--)
        kids.push_back(w->propvals[cnt]);
    return len;
}

static Waif **saved_waifs;
static unsigned long n_saved_waifs;

void
waif_before_saving()
{
    int size;

    size = sizeof(Waif *) * waif_count;
    saved_waifs = (Waif **) mymalloc(size, M_WAIF_XTRA);
    memset(saved_waifs, 0, size);
    n_saved_waifs = 0;
}

/* Prepares W to be written to a dump.  If W has already been written in
 * this dump, returns false and sets only D->index; the dump should then
 * refer to that index.  Otherwise assigns W the next index and fills in D,
 * whose property values are borrowed.  Must be called between
 * waif_before_saving() and waif_after_saving().
 */
bool
waif_dump(Waif *w, WaifDump *d)
{
    unsigned long index;
    Num i, len;
    unsigned long map[WAIF_MAPSZ];
    Var *val;

    /* doesn't matter if it's a random number, because then the reverse
     * mapping will be wrong and we'll just ignore the index.
     */
    index = w->waif_save_index;
    if (index < waif_count && saved_waifs[index] == w) {
        /* just refer to an old one */
        d->index = index;
        return false;
    }

    /* Has to be after the table check because in forked checkpoints
     * the saved waif will be trashed.  Has to be before the next
     * bit because that's where we trash it!
     */
    update_waif_propdefs(w);

    /* Save the propval map info (for forked checkpoints we'll have to
     * clobber it before saving to stash the index).  Then allocate a
     * table index for this waif and record it.  The table has to be
     * up-to-date before any property value is written, because a value
     * could refer back to this waif.
     */
    memcpy(map, w->map, sizeof(map));
    w->waif_save_index = index = n_saved_waifs++;
    saved_waifs[index] = w;

    d->index = index;
    d->_class = w->_class;
    d->owner = w->owner;

    /* Collect all of the non-clear properties.  Don't rely on mapsize
     * in output format so that it can be changed between dbsave/load
     * without ill effects.
     */
    len = w->propdefs ? w->propdefs->length : 0;
    d->length = len;
    d->props.clear();
    val = w->propvals;
    for (i = 0; i < len; ++i) {
        if ((i < N_MAPPABLE_PROPS) ? PROP_MAPPED(map, i) :
                val->type != TYPE_CLEAR)
            d->props.push_back(std::make_pair((int) i, *val));
        /* step through the propvals, different rule than above */
        if (i >= N_MAPPABLE_PROPS || PROP_MAPPED(map, i))
            ++val;
    }
    return true;
}

void
write_waif(DbWriter& out, Var v)
{
    WaifDump d;

    if (!waif_dump(v.v.waif, &d)) {
        out.printf("r %d\n.\n", (int) d.index);    /* XXX 1.9 terminator*/
        return;
    }

    out.printf("c %d\n", (int) d.index);
    out.write_objid(d._class);
    out.write_objid(d.owner);
    out.write_num(d.length);
    for (auto& p : d.props) {
        out.printf("%d\n", p.first);
        /* Look out!  This could recurse someday.  That's why
         * waif_dump() records the waif before returning, so if we come
         * back here we write out a ref rather than another copy.
         */
        out.write_var(p.second);
    }
    out.write_num(-1); /* our terminator */
    out.printf(".\n"); /* XXX 1.9 terminator? */
}

void
waif_after_saving(bool complete)
{
    myfree(saved_waifs, M_WAIF_XTRA);
    if (complete && n_saved_waifs != waif_count)
        errlog("WARN: waif_count != n_saved_waifs!\n");
}

unsigned long
waif_saved_count()
{
    return n_saved_waifs;
}

unsigned long
waif_live_count()
{
    return waif_count;
}

void
waif_before_loading()
{
    int size;

    /* woop woop gross variable reuse */
    n_saved_waifs = 256;
    size = sizeof(Waif *) * n_saved_waifs;
    saved_waifs = (Waif **) mymalloc(size, M_WAIF_XTRA);
    memset(saved_waifs, 0, size);
}

/* Returns a new reference to the waif that was given INDEX earlier in
 * the dump being loaded.
 */
Var
waif_undump_ref(unsigned index)
{
    Var res;

    if (index >= n_saved_waifs || !saved_waifs[index])
        panic_moo("waif ref to unsaved waif!");

    res.type = TYPE_WAIF;
    res.v.waif = saved_waifs[index];
    return var_ref(res);
}

/* Creates the waif written with INDEX, without its property values, so
 * that values loaded afterwards can refer to it.  Indexes must be loaded
 * in order.  waif_undump_finish() supplies the values.
 */
Var
waif_undump_begin(unsigned index, Objid _class, Objid owner)
{
    Var res;

    /* Extend the table by doubling its size if we've filled it.
     */
    if (waif_count == n_saved_waifs) {
        int size;

        n_saved_waifs *= 2;
        size = sizeof(Waif *) * n_saved_waifs;
        saved_waifs = (Waif **) myrealloc(saved_waifs, size,
                                          M_WAIF_XTRA);
        size /= 2;
        memset((char *)saved_waifs + size, 0, size);
    }

    /* These have to line up or subsequent refs will not get the right
     * waif.
     */
    if (index != waif_count)
        panic_moo("WAIF index mismatch");

    /* I'd like to use new_waif() here but this is so hacked up it
     * seemed silly to try and overload new_waif() to do it.
     */
    res.type = TYPE_WAIF;
    res.v.waif = (Waif *) mymalloc(sizeof(Waif), M_WAIF);
    res.v.waif->waif_save_index = ~0UL;
    saved_waifs[waif_count++] = res.v.waif;
    res.v.waif->propdefs = nullptr;
    res.v.waif->propvals = nullptr;
    res.v.waif->_class = _class;
    res.v.waif->owner = owner;
    for (int i = 0; i < WAIF_MAPSZ; ++i)
        res.v.waif->map[i] = 0;
    waif_class_count[_class]++;

    return res;
}

/* Gives the waif made by waif_undump_begin() its property values: LENGTH
 * is the number of property definitions it had when it was written, and
 * PROPS the (index, value) pairs of its non-clear values, in increasing
 * index order.  Takes ownership of the values.
 */
void
waif_undump_finish(Var waif, int length, const std::vector<std::pair<int, Var>>& props)
{
    Waif *w = waif.v.waif;
    int cnt = 0, size, i;
    size_t k;
    Var *q;

    /* Mappable properties are packed at the front of the value array;
     * the rest are stored in memory no matter what.
     */
    for (k = 0; k < props.size() && props[k].first < N_MAPPABLE_PROPS; k++)
        cnt++;
    size = cnt;
    if (length > N_MAPPABLE_PROPS)
        size += length - N_MAPPABLE_PROPS;
    w->propvals = (Var *)mymalloc(size * sizeof(Var), M_WAIF_XTRA);
    q = w->propvals;
    for (k = 0; k < (size_t) cnt; k++) {
        *q++ = props[k].second;
        MAP_PROP(w->map, props[k].first);
    }

    /* The dump may still be sparse here, so clear out the ones that
     * weren't saved.
     */
    i = N_MAPPABLE_PROPS;
    for (; k < props.size(); k++) {
        for (; i < props[k].first; ++i, ++q)
            q->type = TYPE_CLEAR;
        *q++ = props[k].second;
        ++i;
    }
    for (; i < length; ++i, ++q)
        q->type = TYPE_CLEAR;
}

Var
read_waif(DbReader& in)
{
    char ref;
    unsigned int index;
    Var res;
    int cur, propdefs_length;
    std::vector<std::pair<int, Var>> props;

    /* WAIFs are saved as _r_eferences or _c_reations.  The first
     * occurance in a db should be a C, subsequent ones R.
     */
    in.scanf("%c %u\n", &ref, &index);
    if (ref == 'r') {
        (void) in.read_string();  /* XXX 1.9 terminator */
        return waif_undump_ref(index);
    }

    Objid _class = in.read_objid();
    Objid owner = in.read_objid();
    res = waif_undump_begin(index, _class, owner);
    propdefs_length = in.read_num();

    while ((cur = in.read_num()) >= 0) {
        Var v = in.read_var();
        props.push_back(std::make_pair(cur, v));
    }
    waif_undump_finish(res, propdefs_length, props);

    (void) in.read_string();  /* XXX 1.9 terminator */

    return res;
}

/* For a backend that stores waifs by identity rather than in the order a
 * dump reaches them (see sqlite_db.cc).
 */

void
waif_props(Waif *w, std::vector<std::pair<Str, Var>>& out)
{
    update_waif_propdefs(w);
    if (!w->propdefs)
        return;

    Var *val = w->propvals;
    for (int i = 0; i < w->propdefs->length; ++i) {
        if (i >= N_MAPPABLE_PROPS || PROP_MAPPED(w->map, i)) {
            if (val->type != TYPE_CLEAR)
                out.push_back(std::make_pair(w->propdefs->defs[i].name, *val));
            ++val;
        }
    }
}

Var
waif_restore(Objid _class, Objid owner)
{
    Var res;

    res.type = TYPE_WAIF;
    res.v.waif = (Waif *) mymalloc(sizeof(Waif), M_WAIF);
    res.v.waif->waif_save_index = ~0UL;
    res.v.waif->propdefs = nullptr;
    res.v.waif->propvals = nullptr;
    res.v.waif->_class = _class;
    res.v.waif->owner = owner;
    for (int i = 0; i < WAIF_MAPSZ; ++i)
        res.v.waif->map[i] = 0;
    ++waif_count;
    waif_class_count[_class]++;

    return res;
}

void
waif_restore_props(Waif *w, std::vector<std::pair<std::string, Var>>& props)
{
    std::vector<std::pair<int, Var>> vals;

    if (!db->valid(w->_class)) {
        /* As waif_after_loading() leaves such a waif: no propdefs. */
        for (auto& p : props)
            free_var(p.second);
        props.clear();
        return;
    }
    if (!db->waif_propdefs(w->_class))
        gen_waif_propdefs(w->_class);
    WaifPropdefs *pd = (WaifPropdefs *) db->waif_propdefs(w->_class);
    w->propdefs = ref_waif_propdefs(pd);

    for (auto& p : props) {
        int i;

        for (i = 0; i < pd->length; ++i)
            if (!str_casecmp(pd->defs[i].name, p.first))
                break;
        if (i < pd->length && p.second.type != TYPE_CLEAR)
            vals.push_back(std::make_pair(i, p.second));
        else
            free_var(p.second);
    }
    props.clear();
    std::sort(vals.begin(), vals.end(),
              [](const std::pair<int, Var>& a, const std::pair<int, Var>& b) {
                  return a.first < b.first;
              });
    for (size_t k = 1; k < vals.size(); k++)
        if (vals[k].first == vals[k - 1].first)
            panic_moo("waif_restore_props(): a property given twice");

    Var waif;
    waif.type = TYPE_WAIF;
    waif.v.waif = w;
    waif_undump_finish(waif, pd->length, vals);
}

bool
waif_invalidate_if_self_referential(Waif *w)
{
    Var me = Var::new_waif(w);

    if (!w->propdefs || !refers_to(me, me, false))
        return false;
    invalidate_waif(w);
    return true;
}

void
waif_after_loading()
{
    int i;
    int self_reference = 0;

    /* This part is no fun.  Now that all of the objs are loaded, go
     * generate waif_propdefs for them and backfill all of the waifs
     * we loaded.  If this is abominably slow due to memory thrashing,
     * I recommend qsort()ing the pointers.
     */
    oklog("VALIDATE: Check for self-referential waifs ...\n");
    for (i = 0; i < waif_count; ++i) {
        Waif *w = saved_waifs[i];
        if (!db->valid(w->_class)) {
            /* see count_waif_propvals() for the workaround to
             * this problem.  For newer databases the saving of
             * propvals will be suppressed, so this won't matter.
             */
            continue;
        }
        if (!db->waif_propdefs(w->_class))
            gen_waif_propdefs(w->_class);
        w->propdefs = ref_waif_propdefs((WaifPropdefs *)db->waif_propdefs(w->_class));

        Var me = Var::new_waif(w);
        if (refers_to(me, me, false))
        {
            self_reference++;
            invalidate_waif(w);
        }
    }
    myfree(saved_waifs, M_WAIF_XTRA);

    if (self_reference > 0)
        errlog("VALIDATE: Invalidated %i self-referential waif%s.\n", self_reference, self_reference > 1 ? "s" : "");
}
