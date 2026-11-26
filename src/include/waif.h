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

/* $Id$ */

#ifndef WAIF_h
#define WAIF_h

#include <unordered_map>
#include <string>
#include <utility>
#include <vector>

#define WAIF_PROP_PREFIX	':'
#define WAIF_VERB_PREFIX	':'

extern std::unordered_map<Waif *, bool> destroyed_waifs;

#ifdef WAIF_DICT
#define WAIF_INDEX_VERB ":_index"
#define WAIF_INDEXSET_VERB ":_set_index"
#endif /* WAIF_DICT */

typedef struct WaifPropdef {
	const char	*name;
	int		hash;
} WaifPropdef;

typedef struct WaifPropdefs {
	int		refcount;
	int		length;
	WaifPropdef	defs[1];
} WaifPropdefs;

extern void free_waif(Waif *);
extern Waif *dup_waif(Waif *);
extern enum error waif_get_prop(Waif *, const char *, Var *, Objid progr);
extern enum error waif_put_prop(Waif *, const char *, Var, Objid progr);
extern int waif_bytes(Waif *, int depth);
extern int waif_shallow_bytes(Waif *, std::vector<Var> &kids);
extern void waif_before_saving();
extern void waif_after_saving(bool complete = true);
				/* COMPLETE is false if the waifs saved since
				 * waif_before_saving() need not be all of
				 * them. */
extern unsigned long waif_saved_count();
				/* The number of waifs written since
				 * waif_before_saving(). */
extern unsigned long waif_live_count();
				/* The number of waifs in memory. */
extern void waif_before_loading();
extern void waif_after_loading();
class DbReader;
class DbWriter;
extern void write_waif(DbWriter&, Var);
extern Var read_waif(DbReader&);
				/* The text format, in which a waif is written
				 * in full where a dump first reaches it and
				 * referred to by that position after that. */

/* For a backend that stores waifs by identity instead (see sqlite_db.cc).
 */
extern void waif_props(Waif *, std::vector<std::pair<const char *, Var>>& out);
				/* Appends the name and value (both borrowed)
				 * of each of the waif's property values that
				 * isn't clear, after bringing the waif up to
				 * date with its class.  Appends nothing if
				 * the class is invalid. */
extern Var waif_restore(Objid _class, Objid owner);
				/* A new waif without property values, for
				 * waif_restore_props(). */
extern void waif_restore_props(Waif *,
			       std::vector<std::pair<std::string, Var>>& props);
				/* Gives a waif from waif_restore(), once its
				 * class has been loaded, the (name, value)
				 * pairs PROPS, taking the values.  Names that
				 * aren't the class's waif properties are
				 * dropped, as when the class has lost them. */
extern bool waif_invalidate_if_self_referential(Waif *);
				/* Once every waif has its values: if this one
				 * refers to itself, invalidates it (as
				 * loading a dump does) and returns true. */

/* For dump formats other than the text one (see write_waif() and
 * read_waif()); bracketed by waif_before_saving()/waif_after_saving() and
 * waif_before_loading()/waif_after_loading() as those are.
 */
struct WaifDump {
    unsigned long index;
    Objid _class;
    Objid owner;
    int length;					/* number of propdefs */
    std::vector<std::pair<int, Var>> props;	/* non-clear (index, value),
						 * values borrowed */
};
extern bool waif_dump(Waif *, WaifDump *);
extern Var waif_undump_ref(unsigned index);
extern Var waif_undump_begin(unsigned index, Objid _class, Objid owner);
extern void waif_undump_finish(Var waif, int length,
			       const std::vector<std::pair<int, Var>>& props);
extern void free_waif_propdefs(WaifPropdefs *);
extern void *waif_rename_propdef(void *, const char *, const char *);
				/* Returns the propdefs to keep in place of
				 * the first argument. */

#endif /* WAIF_h */
