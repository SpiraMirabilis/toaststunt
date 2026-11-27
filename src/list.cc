/******************************************************************************
  Copyright (c) 1992, 1995, 1996 Xerox Corporation.  All rights reserved.
  Portions of this code were written by Stephen White, aka ghond.
  Use and copying of this software and preparation of derivative works based
  upon this software are permitted.  Any distribution of this software or
  derivative works must comply with all applicable United States export
  control laws.  This software is made available AS IS, and Xerox Corporation
  makes no warranty about the software, its performance or its conformity to
  any specification.  Any person obtaining a copy of this software is requested
  to send their name and post office or electronic mail address to:
    Pavel Curtis
    Xerox PARC
    3333 Coyote Hill Rd.
    Palo Alto, CA 94304
    Pavel@Xerox.Com
 *****************************************************************************/

#include <assert.h>
#include <ctype.h>
#include <stdlib.h>
#include <algorithm> // std::sort
#include <mutex>
#include <vector>

#include <ctype.h>
#include <string.h>
#include "my-math.h"

#include "bf_register.h"
#include "collection.h"
#include "color.h"
#include "config.h"
#include "functions.h"
#include "list.h"
#include "log.h"
#include "map.h"
#include "options.h"
#include "pattern.h"
#include "streams.h"
#include "storage.h"
#include "structures.h"
#include "unparse.h"
#include "utf8.h"
#include "utils.h"
#include "server.h"
#include "background.h"   // Threads
#include "random.h"

/* Bandaid: Something is killing all of our references to the
 * empty list, which is causing the server to crash. So this is
 * now a global and utils.cc won't free the list if it's emptylist. */
Var emptylist;

Var
new_list(int size)
{
    Var list;
    Var *ptr;

    if (size == 0) {
        static std::once_flag emptylist_init;

        std::call_once(emptylist_init, []() {
            Var *ptr = (Var *)mymalloc(1 * sizeof(Var), M_LIST);
            if (ptr == nullptr)
                panic_moo("EMPTY_LIST: mymalloc failed");

            emptylist.type = TYPE_LIST;
            emptylist.v.list = ptr;
            emptylist.v.list[0].type = TYPE_INT;
            emptylist.v.list[0].v.num = 0;
        });

#ifdef ENABLE_GC
        assert(gc_get_color(emptylist.v.list) == GC_GREEN);
#endif

        addref(emptylist.v.list);

        return emptylist;
    }

    if ((ptr = (Var *)mymalloc((size + 1) * sizeof(Var), M_LIST)) == nullptr)
        panic_moo("EMPTY_LIST: mymalloc failed");

    list.type = TYPE_LIST;
    list.v.list = ptr;
    list.v.list[0].type = TYPE_INT;
    list.v.list[0].v.num = size;

#ifdef ENABLE_GC
    gc_set_color(list.v.list, GC_YELLOW);
#endif

    return list;
}

/* called from utils.c */
void
destroy_list(Var list)
{
    int i;
    Var *pv;

    for (i = list.v.list[0].v.num, pv = list.v.list + 1; i > 0; i--, pv++)
        free_var(*pv);

    /* Since this list could possibly be the root of a cycle, final
     * destruction is handled in the garbage collector if garbage
     * collection is enabled.
     */
#ifndef ENABLE_GC
    myfree(list.v.list, M_LIST);
#endif
}

/* called from utils.c */
Var
list_dup(Var list)
{
    int i, n = list.v.list[0].v.num;
    Var _new = new_list(n);

    for (i = 1; i <= n; i++)
        _new.v.list[i] = var_ref(list.v.list[i]);

#ifdef ENABLE_GC
    gc_set_color(_new.v.list, gc_get_color(list.v.list));
#endif

    return _new;
}

int
listforeach(Var list, listfunc func, void *data)
{   /* does NOT consume `list' */
    int i, n;
    int first = 1;
    int ret;

    for (i = 1, n = list.v.list[0].v.num; i <= n; i++) {
        if ((ret = (*func)(list.v.list[i], data, first)))
            return ret;
        first = 0;
    }

    return 0;
}

Var
setadd(Var list, Var value)
{
    if (ismember(value, list, 0)) {
        free_var(value);
        return list;
    }
    return listappend(list, value);
}

Var
setremove(Var list, Var value)
{
    int i;

    if ((i = ismember(value, list, 0)) != 0) {
        return listdelete(list, i);
    } else {
        return list;
    }
}

Var
listset(Var list, Var value, int pos)
{   /* consumes `list', `value' */
    Var _new = list;

    if (var_refcount(list) > 1) {
        _new = var_dup(list);
        free_var(list);
    }

#ifdef MEMO_SIZE
    /* reset the memoized size */
    var_metadata *metadata = ((var_metadata*)_new.v.list) - 1;
    metadata->size = 0;
#endif

    free_var(_new.v.list[pos]);
    _new.v.list[pos] = value;

#ifdef ENABLE_GC
    gc_set_color(_new.v.list, GC_YELLOW);
#endif

    return _new;
}

static Var
doinsert(Var list, Var value, int pos)
{
    Var _new;
    int i;
    int size = list.v.list[0].v.num + 1;

    /* Bandaid: See the top of list.cc for an explanation */
    if (list.v.list != emptylist.v.list && var_refcount(list) == 1 && pos == size) {
        list.v.list = (Var *) myrealloc(list.v.list, (size + 1) * sizeof(Var), M_LIST);
#ifdef MEMO_SIZE
        /* reset the memoized size */
        var_metadata *metadata = ((var_metadata*)list.v.list) - 1;
        metadata->size = 0;
#endif
        list.v.list[0].v.num = size;
        list.v.list[pos] = value;

#ifdef ENABLE_GC
        gc_set_color(list.v.list, GC_YELLOW);
#endif

        return list;
    }
    _new = new_list(size);
    for (i = 1; i < pos; i++)
        _new.v.list[i] = var_ref(list.v.list[i]);
    _new.v.list[pos] = value;
    for (i = pos; i <= list.v.list[0].v.num; i++)
        _new.v.list[i + 1] = var_ref(list.v.list[i]);

    free_var(list);

#ifdef ENABLE_GC
    gc_set_color(_new.v.list, GC_YELLOW);
#endif

    return _new;
}

Var
listinsert(Var list, Var value, int pos)
{
    if (pos <= 0)
        pos = 1;
    else if (pos > list.v.list[0].v.num)
        pos = list.v.list[0].v.num + 1;
    return doinsert(list, value, pos);
}

Var
listappend(Var list, Var value)
{
    return doinsert(list, value, list.v.list[0].v.num + 1);
}

Var
listdelete(Var list, int pos)
{
    Var _new;
    int i;
    int size = list.v.list[0].v.num - 1;

    _new = new_list(size);
    for (i = 1; i < pos; i++) {
        _new.v.list[i] = var_ref(list.v.list[i]);
    }
    for (i = pos + 1; i <= list.v.list[0].v.num; i++)
        _new.v.list[i - 1] = var_ref(list.v.list[i]);

    free_var(list);

#ifdef ENABLE_GC
    if (size > 0)       /* only non-empty lists */
        gc_set_color(_new.v.list, GC_YELLOW);
#endif

    return _new;
}

Var
listconcat(Var first, Var second)
{
    int lsecond = second.v.list[0].v.num;
    int lfirst = first.v.list[0].v.num;
    Var _new;
    int i;

    _new = new_list(lsecond + lfirst);
    for (i = 1; i <= lfirst; i++)
        _new.v.list[i] = var_ref(first.v.list[i]);
    for (i = 1; i <= lsecond; i++)
        _new.v.list[i + lfirst] = var_ref(second.v.list[i]);

    free_var(first);
    free_var(second);

#ifdef ENABLE_GC
    if (lsecond + lfirst > 0)   /* only non-empty lists */
        gc_set_color(_new.v.list, GC_YELLOW);
#endif

    return _new;
}

Var
listrangeset(Var base, int from, int to, Var value)
{
    /* base and value are free'd */
    int index, offset = 0;
    int val_len = value.v.list[0].v.num;
    int base_len = base.v.list[0].v.num;
    int lenleft = (from > 1) ? from - 1 : 0;
    int lenmiddle = val_len;
    int lenright = (base_len > to) ? base_len - to : 0;
    int newsize = lenleft + lenmiddle + lenright;
    Var ans;

    ans = new_list(newsize);
    for (index = 1; index <= lenleft; index++)
        ans.v.list[++offset] = var_ref(base.v.list[index]);
    for (index = 1; index <= lenmiddle; index++)
        ans.v.list[++offset] = var_ref(value.v.list[index]);
    for (index = 1; index <= lenright; index++)
        ans.v.list[++offset] = var_ref(base.v.list[to + index]);

    free_var(base);
    free_var(value);

#ifdef ENABLE_GC
    if (newsize > 0)    /* only non-empty lists */
        gc_set_color(ans.v.list, GC_YELLOW);
#endif

    return ans;
}

Var
sublist(Var list, int lower, int upper)
{
    if (lower > upper) {
        Var empty = new_list(0);
        free_var(list);
        return empty;
    } else {
        Var r;
        int i;

        r = new_list(upper - lower + 1);
        for (i = lower; i <= upper; i++)
            r.v.list[i - lower + 1] = var_ref(list.v.list[i]);

        free_var(list);

#ifdef ENABLE_GC
        gc_set_color(r.v.list, GC_YELLOW);
#endif

        return r;
    }
}

int
listequal(Var lhs, Var rhs, int case_matters)
{
    if (lhs.v.list == rhs.v.list)
        return 1;

    if (lhs.v.list[0].v.num != rhs.v.list[0].v.num)
        return 0;

    int i, c = lhs.v.list[0].v.num;
    for (i = 1; i <= c; i++) {
        if (!equality(lhs.v.list[i], rhs.v.list[i], case_matters))
            return 0;
    }

    return 1;
}

static void
stream_add_tostr(Stream * s, Var v)
{
    switch (v.type) {
        case TYPE_INT:
            stream_printf(s, "%" PRIdN, v.v.num);
            break;
        case TYPE_OBJ:
            stream_printf(s, "#%" PRIdN, v.v.obj);
            break;
        case TYPE_STR:
            stream_add_str(s, v.v.str);
            break;
        case TYPE_ERR:
            stream_add_string(s, unparse_error(v.v.err));
            break;
        case TYPE_FLOAT:
            unparse_value(s, v);
            break;
        case TYPE_MAP:
            stream_add_string(s, "[map]");
            break;
    case TYPE_BYTES:
	stream_add_string(s, "[bytes]");
	break;
        case TYPE_LIST:
            stream_add_string(s, "{list}");
            break;
        case TYPE_ANON:
            stream_add_string(s, "*anonymous*");
            break;
        case TYPE_WAIF:
            stream_add_string(s, "[[waif]]");
            break;
        case TYPE_BOOL:
            stream_add_string(s, v.v.truth ? "true" : "false");
            break;
        case TYPE_COLOR:
            /* what makes a terminal write in the colour */
            color_add_code(s, v.v.color, false, 0);
            break;
        default:
            panic_moo("STREAM_ADD_TOSTR: Unknown Var type");
    }
}

Str
value2str(Var value)
{
    if (value.type == TYPE_STR) {
        /* do this case separately to avoid two copies
         * and to ensure that the stream never grows */
        return str_ref(value.v.str);
    }
    else {
        static Stream *s = nullptr;
        if (!s)
            s = new_stream(32);
        stream_add_tostr(s, value);
        return str_from_stream(s);
    }
}

struct unparse_map_data {
    Stream *s;
    int escape_controls;
};

static int
print_map_to_stream(Var key, Var value, void *data, int first)
{
    struct unparse_map_data *d = (struct unparse_map_data *) data;

    if (!first) {
        stream_add_string(d->s, ", ");
    }

    unparse_value(d->s, key, d->escape_controls);
    stream_add_string(d->s, " -> ");
    unparse_value(d->s, value, d->escape_controls);

    return 0;
}

int unparse_new_escapes = 0;
int unparse_new_colors = 0;

/* A string as a MOO literal.  A newline, carriage return or NUL is
 * always written as an escape (and counted in `unparse_new_escapes',
 * because servers before DBV_Unicode do not read those escapes).  The
 * other control characters are written as they are unless
 * `escape_controls' is set: verb code and the literals that value hashes
 * are computed from keep the form they always had.
 */
static void
unparse_string(Stream * s, StrView str, int escape_controls)
{
    stream_add_char(s, '"');
    for (int i = 0; i < str.len; i++) {
        unsigned char c = str.p[i];

        switch (c) {
            case '"':
            case '\\':
                stream_add_char(s, '\\');
                stream_add_char(s, c);
                break;
            case '\n':
                stream_add_string(s, "\\n");
                unparse_new_escapes++;
                break;
            case '\r':
                stream_add_string(s, "\\r");
                unparse_new_escapes++;
                break;
            case '\0':
                stream_add_string(s, "\\0");
                unparse_new_escapes++;
                break;
            default:
                if (!escape_controls || (c >= 0x20 && c != 0x7F))
                    stream_add_char(s, c);
                else if (c == '\t')
                    stream_add_string(s, "\\t");
                else if (c == 0x1B)
                    stream_add_string(s, "\\e");
                else {
                    stream_add_string(s, "\\x");
                    stream_add_char(s, "0123456789ABCDEF"[c >> 4]);
                    stream_add_char(s, "0123456789ABCDEF"[c & 0xF]);
                }
                break;
        }
    }
    stream_add_char(s, '"');
}

/* The literal form of a bytes value: b"...", with every byte outside
 * printable ASCII written as an escape. */
static void
unparse_bytes(Stream * s, Str b)
{
    const unsigned char *p = (const unsigned char *) b.data();
    int i, len = b.bytes();

    /* a dump with a bytes literal in verb code needs the newer format */
    unparse_new_escapes++;
    stream_add_string(s, "b\"");
    for (i = 0; i < len; i++) {
	unsigned char c = p[i];

	switch (c) {
	case '"':
	case '\\':
	    stream_add_char(s, '\\');
	    stream_add_char(s, c);
	    break;
	case '\n':
	    stream_add_string(s, "\\n");
	    break;
	case '\r':
	    stream_add_string(s, "\\r");
	    break;
	case '\t':
	    stream_add_string(s, "\\t");
	    break;
	default:
	    if (c >= 0x20 && c < 0x7F)
		stream_add_char(s, c);
	    else {
		stream_add_string(s, "\\x");
		stream_add_char(s, "0123456789ABCDEF"[c >> 4]);
		stream_add_char(s, "0123456789ABCDEF"[c & 0xF]);
	    }
	    break;
	}
    }
    stream_add_char(s, '"');
}

void
unparse_value(Stream * s, Var v, int escape_controls)
{
    switch (v.type) {
        case TYPE_INT:
            stream_printf(s, "%" PRIdN, v.v.num);
            break;
        case TYPE_OBJ:
            stream_printf(s, "#%" PRIdN, v.v.obj);
            break;
        case TYPE_ERR:
            stream_add_string(s, error_name(v.v.err));
            break;
        case TYPE_FLOAT:
            char buffer[41];
            snprintf(buffer, 40, "%.*g", DBL_DIG, v.v.fnum);
            if (!strchr(buffer, '.') && !strchr(buffer, 'e'))
                strncat(buffer, ".0", 40);
            stream_add_string(s, buffer);
            break;
        case TYPE_STR:
            unparse_string(s, v.v.str, escape_controls);
            break;
    case TYPE_BYTES:
	unparse_bytes(s, v.v.str);
	break;
        case TYPE_COLOR:
            color_add_literal(s, v.v.color);
            unparse_new_colors++;
            break;
        case TYPE_LIST:
        {
            const char *sep = "";
            int len, i;

            stream_add_char(s, '{');
            len = v.v.list[0].v.num;
            for (i = 1; i <= len; i++) {
                stream_add_string(s, sep);
                sep = ", ";
                unparse_value(s, v.v.list[i], escape_controls);
            }
            stream_add_char(s, '}');
        }
        break;
        case TYPE_MAP:
        {
            struct unparse_map_data d = { s, escape_controls };

            stream_add_char(s, '[');
            mapforeach(v, print_map_to_stream, (void *) &d);
            stream_add_char(s, ']');
        }
        break;
        case TYPE_ANON:
            stream_add_string(s, "*anonymous*");
            break;
        case TYPE_WAIF:
            stream_printf(s, "[[class = #%" PRIdN ", owner = #%" PRIdN "]]", v.v.waif->_class, v.v.waif->owner);
            break;
        case TYPE_BOOL:
            stream_printf(s, v.v.truth ? "true" : "false");
            break;
        default:
            errlog("UNPARSE_VALUE: Unknown Var type = %d\n", v.type);
            stream_add_string(s, ">>Unknown value<<");
    }
}

/* called from utils.c */
int
list_sizeof(Var *list, int depth)
{
#ifdef MEMO_SIZE
    var_metadata *metadata = ((var_metadata*)list) - 1;
#endif
    int i, len, size;

#ifdef MEMO_SIZE
    if ((size = metadata->size))
        return size;
#endif

    size = sizeof(Var); /* for the `length' element */
    len = list[0].v.num;
    for (i = 1; i <= len; i++) {
        size += value_bytes_depth(list[i], depth + 1);
    }

#ifdef MEMO_SIZE
    metadata->size = size;
#endif

    return size;
}

Var
strrangeset(Var base, int from, int to, Var value)
{
    /* base and value are free'd; `from' and `to' count characters */
    Str bs = base.v.str, vs = value.v.str;
    int chars = bs.chars();
    int left_chars = (from > 1) ? from - 1 : 0;
    int right_chars = (chars > to) ? chars - to : 0;
    int left = str_offset(bs, left_chars);
    int right_at = str_offset(bs, chars - right_chars);
    int right = bs.bytes() - right_at;
    int middle = vs.bytes();

    Var ans;
    char *s;

    ans.type = base.type;	/* a string or a bytes value */
    s = str_alloc(left + middle + right);
    memcpy(s, bs.data(), left);
    memcpy(s + left, vs.data(), middle);
    memcpy(s + left + middle, bs.data() + right_at, right);
    ans.v.str = str_seal_valid(s, left_chars + vs.chars() + right_chars);
    free_var(base);
    free_var(value);
    return ans;
}

Var
bytes_set(Var base, int i, int value)
{
    /* base is free'd */
    Var ans = bytes_new(base.v.str.data(), base.v.str.bytes());

    ((char *) ans.v.str.data())[i - 1] = (char) value;
    free_var(base);
    return ans;
}

Var
substr(Var str, int lower, int upper)
{
    /* `lower' and `upper' count characters */
    Var r;

    r.type = str.type;		/* a string or a bytes value */
    if (lower > upper)
        r.v.str = str_dup("");
    else {
	int from = str_offset(str.v.str, lower - 1);
	int to = str_offset(str.v.str, upper);
	char *s = str_alloc(to - from);

	memcpy(s, str.v.str.data() + from, to - from);
	r.v.str = str_seal_valid(s, upper - lower + 1);
    }
    free_var(str);
    return r;
}

Var
strget(Var str, int i)
{
    Var r;
    char *s;

    if (str.type == TYPE_BYTES)	/* an element of a bytes value is an integer */
	return Var::new_int((unsigned char) str.v.str.data()[i - 1]);

    int from = str_offset(str.v.str, i - 1);
    int n = utf8_char_bytes(str.v.str.data()[from]);

    r.type = TYPE_STR;
    s = str_alloc(n);
    memcpy(s, str.v.str.data() + from, n);
    r.v.str = str_seal_valid(s, 1);
    return r;
}

/**** helpers for catching overly large allocations ****/

#define TRY_STREAM enable_stream_exceptions()
#define ENDTRY_STREAM disable_stream_exceptions()

static package
make_space_pack()
{
    if (server_flag_option_cached(SVO_MAX_CONCAT_CATCHABLE))
        return make_error_pack(E_QUOTA);
    else
        return make_abort_pack(ABORT_SECONDS);
}

/**** built in functions ****/

static package
bf_length(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var r;
    switch (arglist.v.list[1].type) {
        case TYPE_LIST:
            r.type = TYPE_INT;
            r.v.num = arglist.v.list[1].v.list[0].v.num;
            break;
        case TYPE_MAP:
            r.type = TYPE_INT;
            r.v.num = maplength(arglist.v.list[1]);
            break;
        case TYPE_STR:
        case TYPE_BYTES:
            r.type = TYPE_INT;
	r.v.num = arglist.v.list[1].v.str.chars();
            break;
        default:
            free_var(arglist);
            return make_error_pack(E_TYPE);
            break;
    }

    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_setadd(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var r;
    Var lst = var_ref(arglist.v.list[1]);
    Var elt = var_ref(arglist.v.list[2]);

    free_var(arglist);

    r = setadd(lst, elt);

    if (value_bytes(r) <= server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES))
        return make_var_pack(r);
    else {
        free_var(r);
        return make_space_pack();
    }
}


static package
bf_setremove(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var r;

    r = setremove(var_ref(arglist.v.list[1]), arglist.v.list[2]);
    free_var(arglist);

    if (value_bytes(r) <= server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES))
        return make_var_pack(r);
    else {
        free_var(r);
        return make_space_pack();
    }
}


static package
insert_or_append(Var arglist, int append1)
{
    int pos;
    Var r;
    Var lst = var_ref(arglist.v.list[1]);
    Var elt = var_ref(arglist.v.list[2]);

    if (arglist.v.list[0].v.num == 2)
        pos = append1 ? lst.v.list[0].v.num + 1 : 1;
    else {
        pos = arglist.v.list[3].v.num + append1;
        if (pos <= 0)
            pos = 1;
        else if (pos > lst.v.list[0].v.num + 1)
            pos = lst.v.list[0].v.num + 1;
    }
    free_var(arglist);

    r = doinsert(lst, elt, pos);

    if (value_bytes(r) <= server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES))
        return make_var_pack(r);
    else {
        free_var(r);
        return make_space_pack();
    }
}


static package
bf_listappend(Var arglist, Byte next, void *vdata, Objid progr)
{
    return insert_or_append(arglist, 1);
}


static package
bf_listinsert(Var arglist, Byte next, void *vdata, Objid progr)
{
    return insert_or_append(arglist, 0);
}


static package
bf_listdelete(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var r;
    if (arglist.v.list[2].v.num <= 0
            || arglist.v.list[2].v.num > arglist.v.list[1].v.list[0].v.num) {
        free_var(arglist);
        return make_error_pack(E_RANGE);
    }

    r = listdelete(var_ref(arglist.v.list[1]), arglist.v.list[2].v.num);

    free_var(arglist);

    if (value_bytes(r) <= server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES))
        return make_var_pack(r);
    else {
        free_var(r);
        return make_space_pack();
    }
}


static package
bf_listset(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var r;

    Var lst = var_ref(arglist.v.list[1]);
    Var elt = var_ref(arglist.v.list[2]);
    int pos = arglist.v.list[3].v.num;

    free_var(arglist);

    if (pos <= 0 || pos > listlength(lst))
        return make_error_pack(E_RANGE);

    r = listset(lst, elt, pos);

    if (value_bytes(r) <= server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES))
        return make_var_pack(r);
    else {
        free_var(r);
        return make_space_pack();
    }
}

static package
bf_equal(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var r;

    r.type = TYPE_INT;
    r.v.num = equality(arglist.v.list[1], arglist.v.list[2], 1);
    free_var(arglist);
    return make_var_pack(r);
}

/* Return a list of substrings of an argument separated by a delimiter. */
static package
bf_explode(Var arglist, Byte next, void *vdata, Objid progr)
{
    const int nargs = arglist.v.list[0].v.num;
    const bool adjacent_delim = (nargs > 2 && is_true(arglist.v.list[3]));
    /* the delimiter is the first character of the argument, which may
     * take more than one byte; UTF-8 being what it is, its bytes cannot
     * be found in the middle of another character
     */
    StrView delim(" ", 1);
    if (nargs > 1 && arglist.v.list[2].v.str.bytes() > 0)
        delim = StrView(arglist.v.list[2].v.str.data(),
                        utf8_char_bytes(arglist.v.list[2].v.str.data()[0]));
    const char *p = arglist.v.list[1].v.str.data();
    const char *end = p + arglist.v.list[1].v.str.bytes();
    auto find = [&](const char *from) {
        return (const char *) memmem(from, end - from, delim.p, delim.len);
    };
    auto at_delim = [&](const char *at) {
        return end - at >= delim.len && !memcmp(at, delim.p, delim.len);
    };
    Var ret = new_list(0), piece;

    piece.type = TYPE_STR;
    if (adjacent_delim) {
        /* every delimiter ends a piece, so empty pieces are kept */
        while (true) {
            const char *q = find(p);

            piece.v.str = str_new(p, (q ? q : end) - p);
            ret = listappend(ret, piece);
            if (!q)
                break;
            p = q + delim.len;
        }
    } else {
        /* runs of delimiters separate the pieces, which are never empty */
        while (p < end) {
            while (at_delim(p))
                p += delim.len;
            if (p == end)
                break;
            const char *q = find(p);

            if (!q)
                q = end;
            piece.v.str = str_new(p, q - p);
            ret = listappend(ret, piece);
            p = q;
        }
    }
    free_var(arglist);
    return make_var_pack(ret);
}

static package
bf_reverse(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var ret;

    if (arglist.v.list[1].type == TYPE_LIST) {
        int elements = arglist.v.list[1].v.list[0].v.num;
        ret = new_list(elements);

        for (size_t x = elements, y = 1; x >= 1; x--, y++) {
            ret.v.list[y] = var_ref(arglist.v.list[1].v.list[x]);
        }
    } else if (arglist.v.list[1].type == TYPE_STR) {
        Str old = arglist.v.list[1].v.str;
        size_t len = old.bytes();
        if (old.chars() <= 1) {
            ret = var_ref(arglist.v.list[1]);
        } else {
            /* the characters in reverse order, each one's bytes as they
             * were */
            char *new_str = str_alloc(len);
            const char *old_str = old.data();
            for (size_t x = 0, y = len; x < len; ) {
                size_t n = utf8_char_bytes(old_str[x]);

                y -= n;
                memcpy(new_str + y, old_str + x, n);
                x += n;
            }
            ret.type = TYPE_STR;
            ret.v.str = str_seal_valid(new_str, old.chars());
        }
    } else {
        ret.type = TYPE_ERR;
        ret.v.err = E_INVARG;
    }

    free_var(arglist);
    return ret.type == TYPE_ERR ? make_error_pack(ret.v.err) : make_var_pack(ret);
}

static package
bf_slice(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var ret;
    int nargs = arglist.v.list[0].v.num;
    Var alist = arglist.v.list[1];
    Var index = (nargs < 2 ? Var::new_int(1) : arglist.v.list[2]);
    Var default_map_value = (nargs >= 3 ? arglist.v.list[3] : nothing);

    // Validate the types here since we used TYPE_ANY to allow lists and ints
    if (nargs > 1 && index.type != TYPE_LIST && index.type != TYPE_INT && index.type != TYPE_STR) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }

    // Check that that index isn't an empty list and doesn't contain negative or zeroes
    if (index.type == TYPE_LIST) {
        if (index.v.list[0].v.num == 0) {
            free_var(arglist);
            return make_error_pack(E_RANGE);
        }

        for (int x = 1; x <= index.v.list[0].v.num; x++) {
            if (index.v.list[x].type != TYPE_INT || index.v.list[x].v.num <= 0) {
                free_var(arglist);
                return make_error_pack((index.v.list[x].type != TYPE_INT ? E_INVARG : E_RANGE));
            }
        }
    } else if (index.v.num <= 0) {
        free_var(arglist);
        return make_error_pack(E_RANGE);
    }

    /* Ideally, we could allocate the list with the number of elements in our first list.
     * Unfortunately, if we need to return an error in the middle of setting elements in the return list,
     * we can't free_var the entire list because some elements haven't been set yet. So instead we do it the
     * old fashioned way unless/until somebody wants to refactor this to do all the error checking ahead of time. */
    ret = new_list(0);

    for (int x = 1; x <= alist.v.list[0].v.num; x++) {
        Var element = alist.v.list[x];
        if ((element.type != TYPE_LIST && element.type != TYPE_STR && element.type != TYPE_MAP)
                || ((element.type == TYPE_MAP && index.type != TYPE_STR) || (index.type == TYPE_STR && element.type != TYPE_MAP))) {
            free_var(arglist);
            free_var(ret);
            return make_error_pack(E_INVARG);
        }
        if (index.type == TYPE_STR) {
            if (element.type != TYPE_MAP) {
                free_var(arglist);
                free_var(ret);
                return make_error_pack(E_INVARG);
            } else {
                Var tmp;
                if (maplookup(element, index, &tmp, 0) != nullptr)
                    ret = listappend(ret, var_ref(tmp));
                else if (nargs >= 3)
                    ret = listappend(ret, var_ref(default_map_value));
            }
        } else if (index.type == TYPE_INT) {
            if (index.v.num > (element.type == TYPE_STR ? element.v.str.chars() : element.v.list[0].v.num)) {
                free_var(arglist);
                free_var(ret);
                return make_error_pack(E_RANGE);
            } else {
                ret = listappend(ret, (element.type == TYPE_STR ? substr(var_ref(element), index.v.num, index.v.num) : var_ref(element.v.list[index.v.num])));
            }
        } else if (index.type == TYPE_LIST) {
            Var tmp = new_list(0);
            for (int y = 1; y <= index.v.list[0].v.num; y++) {
                if (index.v.list[y].v.num > (element.type == TYPE_STR ? element.v.str.chars() : element.v.list[0].v.num)) {
                    free_var(arglist);
                    free_var(ret);
                    free_var(tmp);
                    return make_error_pack(E_RANGE);
                } else {
                    tmp = listappend(tmp, (element.type == TYPE_STR ? substr(var_ref(element), index.v.list[y].v.num, index.v.list[y].v.num) : var_ref(element.v.list[index.v.list[y].v.num])));
                }
            }
            ret = listappend(ret, tmp);
        }
    }
    free_var(arglist);
    return make_var_pack(ret);
}

/* Natural order, ignoring case, as strnatcasecmp() (dependencies/
 * strnatcmp.c) had it for sort(): white space is skipped, runs of digits
 * compare by value (or digit by digit after a leading zero), and other
 * characters by their codes, ASCII letters upper-cased and other
 * characters case-folded.  It works on the whole string, NULs included.
 */
static inline bool
nat_digit(StrView s, int i)
{
    return i < s.len && isdigit((unsigned char) s.p[i]);
}

static inline bool
nat_space(StrView s, int i)
{
    return i < s.len && isspace((unsigned char) s.p[i]);
}

/* Two right-aligned numbers: the longer one wins; otherwise the first
 * digit that differs. */
static int
nat_compare_right(StrView a, int i, StrView b, int j)
{
    int bias = 0;

    for (;; i++, j++) {
        bool da = nat_digit(a, i), db = nat_digit(b, j);

        if (!da && !db)
            return bias;
        if (!da)
            return -1;
        if (!db)
            return +1;
        if (!bias && a.p[i] != b.p[j])
            bias = a.p[i] < b.p[j] ? -1 : +1;
    }
}

/* Two left-aligned numbers (fractions): the first digit that differs. */
static int
nat_compare_left(StrView a, int i, StrView b, int j)
{
    for (;; i++, j++) {
        bool da = nat_digit(a, i), db = nat_digit(b, j);

        if (!da && !db)
            return 0;
        if (!da)
            return -1;
        if (!db)
            return +1;
        if (a.p[i] != b.p[j])
            return a.p[i] < b.p[j] ? -1 : +1;
    }
}

static inline unsigned
nat_char(StrView s, int i, int *len)
{
    unsigned char c = s.p[i];

    if (c < 0x80) {
        *len = 1;
        return toupper(c);
    }
    return unicode_fold(utf8_decode(s.p + i, len));
}

static int
natural_casecmp(StrView a, StrView b)
{
    int ai = 0, bi = 0;

    while (true) {
        while (nat_space(a, ai))
            ai++;
        while (nat_space(b, bi))
            bi++;

        if (nat_digit(a, ai) && nat_digit(b, bi)) {
            int r = (a.p[ai] == '0' || b.p[bi] == '0')
                ? nat_compare_left(a, ai, b, bi)
                : nat_compare_right(a, ai, b, bi);

            if (r)
                return r;
        }

        if (ai >= a.len || bi >= b.len)
            return (ai < a.len) - (bi < b.len);

        int m, n;
        unsigned ca = nat_char(a, ai, &m), cb = nat_char(b, bi, &n);

        if (ca != cb)
            return ca < cb ? -1 : +1;
        ai += m;
        bi += n;
    }
}

/* Sorts various MOO types using std::sort.
 * Args: LIST <values to sort>, [LIST <values to sort by>], [INT <natural sort ordering?>], [INT <reverse?>] */
void sort_callback(Var arglist, Var *ret, void *extra_data)
{
    const int nargs = arglist.v.list[0].v.num;
    const int list_to_sort = (nargs >= 2 && arglist.v.list[2].v.list[0].v.num > 0 ? 2 : 1);
    const bool natural = (nargs >= 3 && is_true(arglist.v.list[3]));
    const bool reverse = (nargs >= 4 && is_true(arglist.v.list[4]));

    if (arglist.v.list[list_to_sort].v.list[0].v.num == 0) {
        *ret = new_list(0);
        return;
    } else if (list_to_sort == 2 && arglist.v.list[1].v.list[0].v.num != arglist.v.list[2].v.list[0].v.num) {
        ret->type = TYPE_ERR;
        ret->v.err = E_INVARG;
        return;
    }

    // Create and sort a vector of indices rather than values. This makes it easier to sort a list by another list.
    std::vector<size_t> s(arglist.v.list[list_to_sort].v.list[0].v.num);
    const var_type type_to_sort = arglist.v.list[list_to_sort].v.list[1].type;

    const Num list_length = arglist.v.list[list_to_sort].v.list[0].v.num;
    for (int count = 1; count <= list_length; count++)
    {
        var_type type = arglist.v.list[list_to_sort].v.list[count].type;
        if (type != type_to_sort || type == TYPE_LIST || type == TYPE_MAP || type == TYPE_ANON || type == TYPE_WAIF
                || type == TYPE_COLOR)  /* colours have no order */
        {
            ret->type = TYPE_ERR;
            ret->v.err = E_TYPE;
            return;
        }
        s[count - 1] = count;
    }

    struct VarCompare {
        VarCompare(const Var *Arglist, const bool Natural) : m_Arglist(Arglist), m_Natural(Natural) {}

        bool operator()(const size_t a, const size_t b) const
        {
            const Var lhs = m_Arglist[a];
            const Var rhs = m_Arglist[b];

            switch (rhs.type) {
                case TYPE_INT:
                    return lhs.v.num < rhs.v.num;
                case TYPE_FLOAT:
                    return lhs.v.fnum < rhs.v.fnum;
                case TYPE_OBJ:
                    return lhs.v.obj < rhs.v.obj;
                case TYPE_ERR:
                    return ((int) lhs.v.err) < ((int) rhs.v.err);
                case TYPE_STR:
                    return (m_Natural ? natural_casecmp(lhs.v.str, rhs.v.str) : str_casecmp(lhs.v.str, rhs.v.str)) < 0;
                case TYPE_BYTES:
                    return compare(lhs, rhs, 1) < 0;
                default:
                    errlog("Unknown type in sort compare: %d\n", rhs.type);
                    return 0;
            }
        }
        const Var *m_Arglist;
        const bool m_Natural;
    };

    std::sort(s.begin(), s.end(), VarCompare(arglist.v.list[list_to_sort].v.list, natural));

    *ret = new_list(s.size());

    if (reverse)
        std::reverse(std::begin(s), std::end(s));

    int moo_list_pos = 0;
    for (const auto &it : s) {
        ret->v.list[++moo_list_pos] = var_ref(arglist.v.list[1].v.list[it]);

    }
}

static package
bf_sort(Var arglist, Byte next, void *vdata, Objid progr)
{
    return background_thread(sort_callback, &arglist);
}

void all_members_thread_callback(Var arglist, Var *ret, void *extra_data)
{
    *ret = new_list(0);
    Var data = arglist.v.list[1];
    Var *thelist = arglist.v.list[2].v.list;

    for (int x = 1, list_size = arglist.v.list[2].v.list[0].v.num; x <= list_size; x++)
        if (equality(data, thelist[x], 0))
            *ret = listappend(*ret, Var::new_int(x));
}

/* Return the indices of all elements of a value in a list. */
static package
bf_all_members(Var arglist, Byte next, void *vdata, Objid progr)
{
    return background_thread(all_members_thread_callback, &arglist);
}

static package
bf_strsub(Var arglist, Byte next, void *vdata, Objid progr)
{   /* (source, what, with [, case-matters]) */
    int case_matters = 0;
    Stream *s;
    package p;

    if (arglist.v.list[0].v.num == 4)
        case_matters = is_true(arglist.v.list[4]);
    if (arglist.v.list[2].v.str.bytes() == 0) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }
    s = new_stream(100);
    TRY_STREAM;
    try {
        Var r;
        stream_add_strsub(s, arglist.v.list[1].v.str, arglist.v.list[2].v.str,
                          arglist.v.list[3].v.str, case_matters);
        r.type = TYPE_STR;
        r.v.str = str_from_stream(s);
        p = make_var_pack(r);
    }
    catch (stream_too_big& exception) {
        p = make_space_pack();
    }
    ENDTRY_STREAM;
    free_stream(s);
    free_var(arglist);
    return p;
}

static int
signum(int x)
{
    return x < 0 ? -1 : (x > 0 ? 1 : 0);
}

static package
bf_strcmp(Var arglist, Byte next, void *vdata, Objid progr)
{   /* (string1, string2) */
    Var r;

    r.type = TYPE_INT;
    r.v.num = signum(str_cmp(arglist.v.list[1].v.str, arglist.v.list[2].v.str));
    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_strtr(Var arglist, Byte next, void *vdata, Objid progr)
{   /* (subject, from, to [, case_matters]) */
    Var r;
    int case_matters = 0;

    if (arglist.v.list[0].v.num > 3)
        case_matters = is_true(arglist.v.list[4]);
    r.type = TYPE_STR;
    r.v.str = str_from_stream(strtr(arglist.v.list[1].v.str,
                                    arglist.v.list[2].v.str,
                                    arglist.v.list[3].v.str,
                                    case_matters));
    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_ord(Var arglist, Byte next, void *vdata, Objid progr)
{				/* (string) */
    Str s = arglist.v.list[1].v.str;
    Var r;
    int n;

    if (s.bytes() == 0) {
	free_var(arglist);
	return make_error_pack(E_INVARG);
    }
    r = Var::new_int(utf8_decode(s.data(), &n));
    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_index(Var arglist, Byte next, void *vdata, Objid progr)
{   /* (source, what [, case-matters [, offset]]) */
    Var r;
    int case_matters = 0;
    int offset = 0;

    if (arglist.v.list[0].v.num > 2)
        case_matters = is_true(arglist.v.list[3]);
    if (arglist.v.list[0].v.num > 3)
        offset = arglist.v.list[4].v.num;
    if (offset < 0) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }
    r.type = TYPE_INT;
    {
        /* the offset counts characters */
        Str source = arglist.v.list[1].v.str;

        if (offset > source.chars())
            r.v.num = 0;
        else {
            int from = str_offset(source, offset);

            r.v.num = strindex(StrView(source.data() + from,
                                       source.bytes() - from),
                               arglist.v.list[2].v.str, case_matters);
        }
    }

    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_rindex(Var arglist, Byte next, void *vdata, Objid progr)
{   /* (source, what [, case-matters [, offset]]) */
    Var r;

    int case_matters = 0;
    int offset = 0;

    if (arglist.v.list[0].v.num > 2)
        case_matters = is_true(arglist.v.list[3]);
    if (arglist.v.list[0].v.num > 3)
        offset = arglist.v.list[4].v.num;
    if (offset > 0) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }
    r.type = TYPE_INT;
    {
        /* the offset is negative: leave out that many characters at the
         * end */
        Str source = arglist.v.list[1].v.str;

        if (-offset > source.chars())
            r.v.num = 0;
        else
            r.v.num = strrindex(StrView(source.data(),
                                        str_offset(source,
                                                   source.chars() + offset)),
                                arglist.v.list[2].v.str, case_matters);
    }

    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_tostr(Var arglist, Byte next, void *vdata, Objid progr)
{
    package p;
    Stream *s = new_stream(100);

    TRY_STREAM;
    try {
        Var r;
        int i;

        for (i = 1; i <= arglist.v.list[0].v.num; i++) {
            stream_add_tostr(s, arglist.v.list[i]);
        }
        r.type = TYPE_STR;
        r.v.str = str_from_stream(s);
        p = make_var_pack(r);
    }
    catch (stream_too_big& exception) {
        p = make_space_pack();
    }
    ENDTRY_STREAM;
    free_stream(s);
    free_var(arglist);
    return p;
}

static package
bf_toliteral(Var arglist, Byte next, void *vdata, Objid progr)
{
    package p;
    Stream *s = new_stream(100);

    TRY_STREAM;
    try {
        Var r;

        unparse_value(s, arglist.v.list[1], 1);
        r.type = TYPE_STR;
        r.v.str = str_from_stream(s);
        p = make_var_pack(r);
    }
    catch (stream_too_big& exception) {
        p = make_space_pack();
    }
    ENDTRY_STREAM;
    free_stream(s);
    free_var(arglist);
    return p;
}

struct pat_cache_entry {
    Str string;			/* null if the entry is unused */
    int case_matters;
    Pattern pattern;
    struct pat_cache_entry *next;
};

static struct pat_cache_entry *pat_cache;
static struct pat_cache_entry pat_cache_entries[PATTERN_CACHE_SIZE];

static void
setup_pattern_cache()
{
    int i;

    for (i = 0; i < PATTERN_CACHE_SIZE; i++) {
        pat_cache_entries[i].string = Str::null();
        pat_cache_entries[i].pattern.ptr = nullptr;
    }

    for (i = 0; i < PATTERN_CACHE_SIZE - 1; i++)
        pat_cache_entries[i].next = &(pat_cache_entries[i + 1]);
    pat_cache_entries[PATTERN_CACHE_SIZE - 1].next = nullptr;

    pat_cache = &(pat_cache_entries[0]);
}

static Pattern
get_pattern(Str string, int case_matters)
{
    struct pat_cache_entry *entry, **entry_ptr;

    entry = pat_cache;
    entry_ptr = &pat_cache;

    while (1) {
        if (!entry->string.is_null() && str_eq(string, entry->string)
                && case_matters == entry->case_matters) {
            /* A cache hit; move this entry to the front of the cache. */
            break;
        } else if (!entry->next) {
            /* A cache miss; this is the last entry in the cache, so reuse that
             * one for this pattern, moving it to the front of the cache iff
             * the compilation succeeds.
             */
            if (!entry->string.is_null()) {
                free_str(entry->string);
                free_pattern(entry->pattern);
            }
            entry->pattern = new_pattern(string, case_matters);
            entry->case_matters = case_matters;
            if (!entry->pattern.ptr)
                entry->string = Str::null();
            else
                entry->string = str_ref(string);
            break;
        } else {
            /* not done searching the cache... */
            entry_ptr = &(entry->next);
            entry = entry->next;
        }
    }

    *entry_ptr = entry->next;
    entry->next = pat_cache;
    pat_cache = entry;
    return entry->pattern;
}

Var
do_match(Var arglist, int reverse)
{
    Str subject, pattern;
    int i;
    Pattern pat;
    Var ans;
    Match_Indices regs[10];

    subject = arglist.v.list[1].v.str;
    pattern = arglist.v.list[2].v.str;
    pat = get_pattern(pattern, (arglist.v.list[0].v.num == 3
                                && is_true(arglist.v.list[3])));

    if (!pat.ptr) {
        ans.type = TYPE_ERR;
        ans.v.err = E_INVARG;
    } else
        switch (match_pattern(pat, subject, regs, reverse)) {
            default:
                panic_moo("do_match:  match_pattern returned unfortunate value.\n");
            /*notreached*/
            case MATCH_SUCCEEDED:
                ans = new_list(4);
                ans.v.list[1].type = TYPE_INT;
                ans.v.list[2].type = TYPE_INT;
                ans.v.list[4].type = TYPE_STR;
                ans.v.list[1].v.num = regs[0].start;
                ans.v.list[2].v.num = regs[0].end;
                ans.v.list[3] = new_list(9);
                ans.v.list[4].v.str = str_ref(arglist.v.list[1].v.str);
                for (i = 1; i <= 9; i++) {
                    ans.v.list[3].v.list[i] = new_list(2);
                    ans.v.list[3].v.list[i].v.list[1].type = TYPE_INT;
                    ans.v.list[3].v.list[i].v.list[1].v.num = regs[i].start;
                    ans.v.list[3].v.list[i].v.list[2].type = TYPE_INT;
                    ans.v.list[3].v.list[i].v.list[2].v.num = regs[i].end;
                }
                break;
            case MATCH_FAILED:
                ans = new_list(0);
                break;
            case MATCH_ABORTED:
                ans.type = TYPE_ERR;
                ans.v.err = E_QUOTA;
                break;
        }

    return ans;
}

static package
bf_match(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var ans;

    ans = do_match(arglist, 0);
    free_var(arglist);
    if (ans.type == TYPE_ERR)
        return make_error_pack(ans.v.err);
    else
        return make_var_pack(ans);
}

static package
bf_rmatch(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var ans;

    ans = do_match(arglist, 1);
    free_var(arglist);
    if (ans.type == TYPE_ERR)
        return make_error_pack(ans.v.err);
    else
        return make_var_pack(ans);
}

int
invalid_pair(int num1, int num2, int max)
{
    if ((num1 == 0 && num2 == -1)
            || (num1 > 0 && num2 >= num1 - 1 && num2 <= max))
        return 0;
    else
        return 1;
}

int
check_subs_list(Var subs)
{
    int subj_length, loop;

    if (subs.type != TYPE_LIST || subs.v.list[0].v.num != 4
            || subs.v.list[1].type != TYPE_INT
            || subs.v.list[2].type != TYPE_INT
            || subs.v.list[3].type != TYPE_LIST
            || subs.v.list[3].v.list[0].v.num != 9
            || subs.v.list[4].type != TYPE_STR)
        return 1;
    subj_length = subs.v.list[4].v.str.chars();
    if (invalid_pair(subs.v.list[1].v.num, subs.v.list[2].v.num,
                     subj_length))
        return 1;

    for (loop = 1; loop <= 9; loop++) {
        Var pair;
        pair = subs.v.list[3].v.list[loop];
        if (pair.type != TYPE_LIST
                || pair.v.list[0].v.num != 2
                || pair.v.list[1].type != TYPE_INT
                || pair.v.list[2].type != TYPE_INT
                || invalid_pair(pair.v.list[1].v.num, pair.v.list[2].v.num,
                                subj_length))
            return 1;
    }
    return 0;
}

static package
bf_substitute(Var arglist, Byte next, void *vdata, Objid progr)
{
    int template_length;
    const char *_template, *template_end, *subject;
    Var subs, ans;
    package p;
    Stream *s;
    char c = '\0';

    _template = arglist.v.list[1].v.str.data();
    template_length = arglist.v.list[1].v.str.bytes();
    template_end = _template + template_length;
    subs = arglist.v.list[2];

    if (check_subs_list(subs)) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }
    subject = subs.v.list[4].v.str.data();

    s = new_stream(template_length);
    TRY_STREAM;
    try {
        while (_template < template_end) {
            c = *(_template++);
            if (c != '%')
                stream_add_char(s, c);
            else if ((c = (_template < template_end
                           ? *(_template++) : '\0')) == '%')
                stream_add_char(s, '%');
            else {
                int start = 0, end = 0;
                if (c >= '1' && c <= '9') {
                    Var pair = subs.v.list[3].v.list[c - '0'];
                    start = pair.v.list[1].v.num - 1;
                    end = pair.v.list[2].v.num - 1;
                } else if (c == '0') {
                    start = subs.v.list[1].v.num - 1;
                    end = subs.v.list[2].v.num - 1;
                } else {
                    p = make_error_pack(E_INVARG);
                    goto oops;
                }
		if (start <= end) {
		    /* the positions count characters */
		    int from = str_offset(subs.v.list[4].v.str, start);
		    int to = str_offset(subs.v.list[4].v.str, end + 1);

		    stream_add_bytes(s, subject + from, to - from);
		}
            }
        }
        ans.type = TYPE_STR;
        ans.v.str = str_from_stream(s);
        p = make_var_pack(ans);
oops: ;
    }
    catch (stream_too_big& exception) {
        p = make_space_pack();
    }
    ENDTRY_STREAM;
    free_var(arglist);
    free_stream(s);
    return p;
}

static package
bf_value_bytes(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var r;

    r.type = TYPE_INT;
    r.v.num = value_bytes(arglist.v.list[1]);
    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_decode_binary(Var arglist, Byte next, void *vdata, Objid progr)
{
    int length;
    const char *bytes = binary_to_raw_bytes(arglist.v.list[1].v.str, &length);
    int nargs = arglist.v.list[0].v.num;
    int fully = (nargs >= 2 && is_true(arglist.v.list[2]));
    Var r;
    int i;

    free_var(arglist);
    if (!bytes)
        return make_error_pack(E_INVARG);

    if (fully) {
        r = new_list(length);
        for (i = 1; i <= length; i++) {
            r.v.list[i].type = TYPE_INT;
            r.v.list[i].v.num = (unsigned char) bytes[i - 1];
        }
    } else {
        int count, in_string;
        Stream *s = new_stream(50);

        for (count = in_string = 0, i = 0; i < length; i++) {
            unsigned char c = bytes[i];

            if (isgraph(c) || c == ' ' || c == '\t') {
                if (!in_string)
                    count++;
                in_string = 1;
            } else {
                count++;
                in_string = 0;
            }
        }

        r = new_list(count);
        for (count = 1, in_string = 0, i = 0; i < length; i++) {
            unsigned char c = bytes[i];

            if (isgraph(c) || c == ' ' || c == '\t') {
                stream_add_char(s, c);
                in_string = 1;
            } else {
                if (in_string) {
                    r.v.list[count].type = TYPE_STR;
                    r.v.list[count].v.str = str_from_stream(s);
                    count++;
                }
                r.v.list[count].type = TYPE_INT;
                r.v.list[count].v.num = c;
                count++;
                in_string = 0;
            }
        }

        if (in_string) {
            r.v.list[count].type = TYPE_STR;
            r.v.list[count].v.str = str_from_stream(s);
        }
        free_stream(s);
    }

    if (value_bytes(r) <= server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES))
        return make_var_pack(r);
    else {
        free_var(r);
        return make_space_pack();
    }
}

/* The encoding named by an optional argument; -1 if the name is unknown. */
static int
encoding_arg(Var arglist, int n)
{
    if (arglist.v.list[0].v.num < n)
        return ENC_UTF8;
    return text_encoding_by_name(arglist.v.list[n].v.str.data(),
                                 arglist.v.list[n].v.str.bytes());
}

static package
bf_encode(Var arglist, Byte next, void *vdata, Objid progr)
{   /* (string [, encoding]) => bytes */
    Str s = arglist.v.list[1].v.str;
    int enc = encoding_arg(arglist, 2);
    Var r;

    if (enc < 0) {
        free_var(arglist);
        return make_raise_pack(E_INVARG, "Unknown encoding", var_ref(zero));
    }
    if (enc == ENC_UTF8 || s.is_ascii())
        r = bytes_new(s.data(), s.bytes());
    else {
        /* every character must exist in the encoding */
        const unsigned limit = enc == ENC_LATIN1 ? 0x100 : 0x80;
        std::string out;
        int i = 0, len = s.bytes();

        out.reserve(s.chars());
        while (i < len) {
            int n;
            unsigned cp = utf8_decode(s.data() + i, &n);

            if (cp >= limit) {
                free_var(arglist);
                return make_raise_pack(E_INVARG,
                                       "Character not in the encoding",
                                       Var::new_int(cp));
            }
            out.push_back((char) cp);
            i += n;
        }
        r = bytes_new(out.data(), out.size());
    }
    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_decode(Var arglist, Byte next, void *vdata, Objid progr)
{   /* (bytes [, encoding]) => string */
    Str b = arglist.v.list[1].v.str;
    int enc = encoding_arg(arglist, 2);
    int len = b.bytes(), chars;
    Var r;

    if (enc < 0) {
        free_var(arglist);
        return make_raise_pack(E_INVARG, "Unknown encoding", var_ref(zero));
    }
    r.type = TYPE_STR;
    if (enc == ENC_LATIN1) {
        std::string out = utf8_from_latin1(b.data(), len);

        if ((int) out.size() > server_int_option_cached(SVO_MAX_STRING_CONCAT)) {
            free_var(arglist);
            return make_space_pack();
        }
        r.v.str = str_new(out.data(), out.size());
    } else if (!utf8_validate(b.data(), len, &chars)
               || (enc == ENC_ASCII && chars != len)) {
        free_var(arglist);
        return make_raise_pack(E_INVARG, "Bytes are not valid in the encoding",
                               var_ref(zero));
    } else {
        char *buf = str_alloc(len);

        memcpy(buf, b.data(), len);
        r.v.str = str_seal_valid(buf, chars);
    }
    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_binary_to_bytes(Var arglist, Byte next, void *vdata, Objid progr)
{   /* ("~XX...") => bytes */
    int len;
    const char *raw = binary_to_raw_bytes(arglist.v.list[1], &len);
    Var r;

    if (!raw) {
        package p = make_raise_pack(E_INVARG, "Invalid binary string",
                                    var_ref(arglist.v.list[1]));

        free_var(arglist);
        return p;
    }
    r = bytes_new(raw, len);
    free_var(arglist);
    return make_var_pack(r);
}

static package
bf_bytes_to_binary(Var arglist, Byte next, void *vdata, Objid progr)
{   /* (bytes) => "~XX..." */
    Str b = arglist.v.list[1].v.str;
    Var r;

    /* each byte becomes at most three characters */
    if (b.bytes() > server_int_option_cached(SVO_MAX_STRING_CONCAT) / 3) {
        free_var(arglist);
        return make_space_pack();
    }
    r.type = TYPE_STR;
    r.v.str = str_dup(raw_bytes_to_binary(b.data(), b.bytes()));
    free_var(arglist);
    return make_var_pack(r);
}

static int
encode_binary(Stream * s, Var v, int minimum, int maximum)
{
    int i;

    switch (v.type) {
        case TYPE_INT:
            if (v.v.num < minimum || v.v.num > maximum)
                return 0;
            stream_add_char(s, (char) v.v.num);
            break;
        case TYPE_STR:
        case TYPE_BYTES:
            stream_add_str(s, v.v.str);
            break;
        case TYPE_LIST:
            for (i = 1; i <= v.v.list[0].v.num; i++)
                if (!encode_binary(s, v.v.list[i], minimum, maximum))
                    return 0;
            break;
        default:
            return 0;
    }

    return 1;
}

static package
bf_encode_binary(Var arglist, Byte next, void *vdata, Objid progr)
{
    Var r;
    package p;
    Stream *s = new_stream(100);
    Stream *s2 = new_stream(100);

    TRY_STREAM;
    try {
        if (encode_binary(s, arglist, 0, 255)) {
            stream_add_raw_bytes_to_binary(
                s2, stream_contents(s), stream_length(s));
            r.type = TYPE_STR;
            r.v.str = str_from_stream(s2);
            p = make_var_pack(r);
        }
        else
            p = make_error_pack(E_INVARG);
    }
    catch (stream_too_big& exception) {
        p = make_space_pack();
    }
    ENDTRY_STREAM;
    free_stream(s2);
    free_stream(s);
    free_var(arglist);
    return p;
}

/* Adds the characters V stands for to S, the way chr() takes them: an INT
 * is the character with that code, a STR stands for itself, and a LIST
 * for its elements in turn.  Returns E_NONE, or what is wrong.
 */
static enum error
encode_chars(Stream *s, Var v)
{
    char buf[4];

    switch (v.type) {
        case TYPE_INT:
            if (v.v.num < 0 || v.v.num > 0x10FFFF
                || !utf8_is_scalar((unsigned) v.v.num))
                return E_INVARG;
            stream_add_bytes(s, buf, utf8_encode((unsigned) v.v.num, buf));
            break;
        case TYPE_STR:
            stream_add_str(s, v.v.str);
            break;
        case TYPE_LIST:
            for (int i = 1; i <= v.v.list[0].v.num; i++) {
                enum error e = encode_chars(s, v.v.list[i]);

                if (e != E_NONE)
                    return e;
            }
            break;
        default:
            return E_TYPE;
    }

    return E_NONE;
}

static package
bf_chr(Var arglist, Byte next, void *vdata, Objid progr)
{   /* (code | string | list, ...): the characters with those codes */
    Var r;
    package p;
    Stream *s = new_stream(100);

    TRY_STREAM;
    try {
        enum error e = encode_chars(s, arglist);

        if (e == E_NONE) {
            r.type = TYPE_STR;
            r.v.str = str_from_stream(s);
            p = make_var_pack(r);
        }
        else
            p = make_error_pack(e);
    }
    catch (stream_too_big& exception) {
        p = make_space_pack();
    }
    ENDTRY_STREAM;
    free_stream(s);
    free_var(arglist);
    return p;
}

/* The whole contents of a stream, which is left empty; the bytes stay
 * where they are until something is added to it again.
 */
static StrView
take_stream(Stream *s)
{
    StrView v(stream_contents(s), stream_length(s));

    reset_stream(s);
    return v;
}

static package
bf_parse_ansi(Var arglist, Byte next, void *vdata, Objid progr)
{
#define ANSI_TAG_TO_CODE(tag, code, case_matters)           \
    {                                   \
        stream_add_strsub(str, take_stream(tmp), tag, code, case_matters); \
        stream_add_str(tmp, take_stream(str));              \
    }

    Var r;
    r.type = TYPE_STR;

    Stream *str = new_stream(50);
    Stream *tmp = new_stream(50);
    const char *random_codes[] = {"\e[31m", "\e[32m", "\e[33m", "\e[34m", "\e[35m", "\e[35m", "\e[36m"};

    stream_add_str(tmp, arglist.v.list[1].v.str);
    free_var(arglist);

    ANSI_TAG_TO_CODE("[red]",        "\e[31m",   0);
    ANSI_TAG_TO_CODE("[green]",      "\e[32m",   0);
    ANSI_TAG_TO_CODE("[yellow]",     "\e[33m",   0);
    ANSI_TAG_TO_CODE("[blue]",       "\e[34m",   0);
    ANSI_TAG_TO_CODE("[purple]",     "\e[35m",   0);
    ANSI_TAG_TO_CODE("[cyan]",       "\e[36m",   0);
    ANSI_TAG_TO_CODE("[normal]",     "\e[0m",    0);
    ANSI_TAG_TO_CODE("[inverse]",    "\e[7m",    0);
    ANSI_TAG_TO_CODE("[underline]",  "\e[4m",    0);
    ANSI_TAG_TO_CODE("[bold]",       "\e[1m",    0);
    ANSI_TAG_TO_CODE("[bright]",     "\e[1m",    0);
    ANSI_TAG_TO_CODE("[unbold]",     "\e[22m",   0);
    ANSI_TAG_TO_CODE("[blink]",      "\e[5m",    0);
    ANSI_TAG_TO_CODE("[unblink]",    "\e[25m",   0);
    ANSI_TAG_TO_CODE("[magenta]",    "\e[35m",   0);
    ANSI_TAG_TO_CODE("[unbright]",   "\e[22m",   0);
    ANSI_TAG_TO_CODE("[white]",      "\e[37m",   0);
    ANSI_TAG_TO_CODE("[gray]",       "\e[1;30m", 0);
    ANSI_TAG_TO_CODE("[grey]",       "\e[1;30m", 0);
    ANSI_TAG_TO_CODE("[beep]",       "\a",       0);
    ANSI_TAG_TO_CODE("[black]",      "\e[30m",   0);
    ANSI_TAG_TO_CODE("[b:black]",   "\e[40m",   0);
    ANSI_TAG_TO_CODE("[b:red]",     "\e[41m",   0);
    ANSI_TAG_TO_CODE("[b:green]",   "\e[42m",   0);
    ANSI_TAG_TO_CODE("[b:yellow]",  "\e[43m",   0);
    ANSI_TAG_TO_CODE("[b:blue]",    "\e[44m",   0);
    ANSI_TAG_TO_CODE("[b:magenta]", "\e[45m",   0);
    ANSI_TAG_TO_CODE("[b:purple]",  "\e[45m",   0);
    ANSI_TAG_TO_CODE("[b:cyan]",    "\e[46m",   0);
    ANSI_TAG_TO_CODE("[b:white]",   "\e[47m",   0);

    StrView rest = take_stream(tmp);
    const char *t = rest.p, *t_end = rest.p + rest.len;
    while (t < t_end) {
        if (str_has_prefix(StrView(t, t_end - t), "[random]", 0)) {
            stream_add_string(str, random_codes[RANDOM() % 6]);
            t += 8;
        } else
            stream_add_char(str, *t++);
    }

    stream_add_strsub(tmp, take_stream(str), "[null]", "", 0);

    ANSI_TAG_TO_CODE("[null]", "", 0);

    r.v.str = str_from_stream(tmp);

    free_stream(tmp);
    free_stream(str);
    return make_var_pack(r);

#undef ANSI_TAG_TO_CODE
}

static package
bf_remove_ansi(Var arglist, Byte next, void *vdata, Objid progr)
{

#define MARK_FOR_REMOVAL(tag)                   \
    {                               \
        stream_add_strsub(tmp, take_stream(tmp), tag, "", 0);  \
    }
    Var r;
    Stream *tmp;

    tmp = new_stream(50);
    stream_add_str(tmp, arglist.v.list[1].v.str);
    free_var(arglist);

    MARK_FOR_REMOVAL("[red]");
    MARK_FOR_REMOVAL("[green]");
    MARK_FOR_REMOVAL("[yellow]");
    MARK_FOR_REMOVAL("[blue]");
    MARK_FOR_REMOVAL("[purple]");
    MARK_FOR_REMOVAL("[cyan]");
    MARK_FOR_REMOVAL("[normal]");
    MARK_FOR_REMOVAL("[inverse]");
    MARK_FOR_REMOVAL("[underline]");
    MARK_FOR_REMOVAL("[bold]");
    MARK_FOR_REMOVAL("[bright]");
    MARK_FOR_REMOVAL("[unbold]");
    MARK_FOR_REMOVAL("[blink]");
    MARK_FOR_REMOVAL("[unblink]");
    MARK_FOR_REMOVAL("[magenta]");
    MARK_FOR_REMOVAL("[unbright]");
    MARK_FOR_REMOVAL("[white]");
    MARK_FOR_REMOVAL("[gray]");
    MARK_FOR_REMOVAL("[grey]");
    MARK_FOR_REMOVAL("[beep]");
    MARK_FOR_REMOVAL("[black]");
    MARK_FOR_REMOVAL("[b:black]");
    MARK_FOR_REMOVAL("[b:red]");
    MARK_FOR_REMOVAL("[b:green]");
    MARK_FOR_REMOVAL("[b:yellow]");
    MARK_FOR_REMOVAL("[b:blue]");
    MARK_FOR_REMOVAL("[b:magenta]");
    MARK_FOR_REMOVAL("[b:purple]");
    MARK_FOR_REMOVAL("[b:cyan]");
    MARK_FOR_REMOVAL("[b:white]");
    MARK_FOR_REMOVAL("[random]");
    MARK_FOR_REMOVAL("[null]");

    r.type = TYPE_STR;
    r.v.str = str_from_stream(tmp);

    free_stream(tmp);
    return make_var_pack(r);

#undef MARK_FOR_REMOVAL
}

void
register_list(void)
{
    register_function("value_bytes", 1, 1, bf_value_bytes, TYPE_ANY);

    register_function("decode_binary", 1, 2, bf_decode_binary,
                      TYPE_STR, TYPE_ANY);
    register_function("encode_binary", 0, -1, bf_encode_binary);
    register_function("encode", 1, 2, bf_encode, TYPE_STR, TYPE_STR);
    register_function("decode", 1, 2, bf_decode, TYPE_BYTES, TYPE_STR);
    register_function("binary_to_bytes", 1, 1, bf_binary_to_bytes, TYPE_STR);
    register_function("bytes_to_binary", 1, 1, bf_bytes_to_binary, TYPE_BYTES);
    register_function("chr", 0, -1, bf_chr);
    register_function("ord", 1, 1, bf_ord, TYPE_STR);
    /* list */
    register_function("length", 1, 1, bf_length, TYPE_ANY);
    register_function("setadd", 2, 2, bf_setadd, TYPE_LIST, TYPE_ANY);
    register_function("setremove", 2, 2, bf_setremove, TYPE_LIST, TYPE_ANY);
    register_function("listappend", 2, 3, bf_listappend,
                      TYPE_LIST, TYPE_ANY, TYPE_INT);
    register_function("listinsert", 2, 3, bf_listinsert,
                      TYPE_LIST, TYPE_ANY, TYPE_INT);
    register_function("listdelete", 2, 2, bf_listdelete, TYPE_LIST, TYPE_INT);
    register_function("listset", 3, 3, bf_listset,
                      TYPE_LIST, TYPE_ANY, TYPE_INT);
    register_function("equal", 2, 2, bf_equal, TYPE_ANY, TYPE_ANY);
    register_function("explode", 1, 3, bf_explode, TYPE_STR, TYPE_STR, TYPE_FLAG);
    register_function("reverse", 1, 1, bf_reverse, TYPE_ANY);
    register_function("slice", 1, 3, bf_slice, TYPE_LIST, TYPE_ANY, TYPE_ANY);
    register_function("sort", 1, 4, bf_sort, TYPE_LIST, TYPE_LIST, TYPE_FLAG, TYPE_FLAG);
    register_function("all_members", 2, 2, bf_all_members, TYPE_ANY, TYPE_LIST);

    /* string */
    register_function("tostr", 0, -1, bf_tostr);
    register_function("toliteral", 1, 1, bf_toliteral, TYPE_ANY);
    setup_pattern_cache();
    register_function("match", 2, 3, bf_match, TYPE_STR, TYPE_STR, TYPE_ANY);
    register_function("rmatch", 2, 3, bf_rmatch, TYPE_STR, TYPE_STR, TYPE_ANY);
    register_function("substitute", 2, 2, bf_substitute, TYPE_STR, TYPE_LIST);
    register_function("index", 2, 4, bf_index,
                      TYPE_STR, TYPE_STR, TYPE_ANY, TYPE_INT);
    register_function("rindex", 2, 4, bf_rindex,
                      TYPE_STR, TYPE_STR, TYPE_ANY, TYPE_INT);
    register_function("strcmp", 2, 2, bf_strcmp, TYPE_STR, TYPE_STR);
    register_function("strsub", 3, 4, bf_strsub,
                      TYPE_STR, TYPE_STR, TYPE_STR, TYPE_ANY);
    register_function("strtr", 3, 4, bf_strtr,
                      TYPE_STR, TYPE_STR, TYPE_STR, TYPE_ANY);
    register_function("parse_ansi", 1, 1, bf_parse_ansi, TYPE_STR);
    register_function("remove_ansi", 1, 1, bf_remove_ansi, TYPE_STR);
}
