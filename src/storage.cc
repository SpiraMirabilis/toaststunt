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

#include <stdlib.h>
#include <string.h>
#include <mutex>
#include <pthread.h>

#include "config.h"
#include "list.h"
#include "options.h"
#include "server.h"
#include "storage.h"
#include "structures.h"
#include "utf8.h"
#include "utils.h"

static inline int
refcount_overhead(Memory_Type type)
{
    /* These are the only allocation types that are addref()'d.
     * As long as we're living on the wild side, avoid getting the
     * refcount slot for allocations that won't need it.
     */
    int total = 0;
    switch (type) {
        /* deal with systems with picky alignment issues */
        case M_LIST:
        case M_TREE:
        case M_TRAV:
        case M_ANON:
        case M_WAIF:
        case M_STRING:
            total = sizeof(var_metadata);
            break;
        default:
            total = 0;
    }

    return total;
}

void *
mymalloc(unsigned size, Memory_Type type)
{
    char *memptr;
    char msg[100];
    int offs;

    if (size == 0)      /* For queasy systems */
        size = 1;

    offs = refcount_overhead(type);
    memptr = (char *) malloc(offs + size);
    if (!memptr) {
        sprintf(msg, "memory allocation (size %u) failed!", size);
        panic_moo(msg);
    }

    if (offs) {
        memptr += offs;
        var_metadata *metadata = (var_metadata *)(memptr - sizeof(var_metadata));

        metadata->refcount = 1;

#ifdef ENABLE_GC
        if (type == M_LIST || type == M_TREE || type == M_ANON) {
            metadata->buffered = 0;
            metadata->color = (type == M_ANON) ? GC_BLACK : GC_GREEN;
        }
#endif /* ENABLE_GC */

        if (type == M_STRING)
            metadata->size = size - 1;	/* see `Str' */

#ifdef MEMO_SIZE
        if (type == M_LIST || type == M_TREE)
            metadata->size = 0;
#endif /* MEMO_SIZE */

    }
    return memptr;
}

char *
str_alloc(int len)
{
    char *r = (char *) mymalloc(len + 1, M_STRING);

    r[len] = '\0';
    return r;
}

Str
str_seal(char *buffer)
{
    int len = (int) (((var_metadata *) buffer) - 1)->size;
    int chars;

    if (utf8_validate(buffer, len, &chars))
	return str_seal_valid(buffer, chars);

    /* not UTF-8: every byte is the character with that code */
    std::string text = utf8_from_latin1(buffer, len);
    char *r = str_alloc(text.size());

    memcpy(r, text.data(), text.size());
    myfree(buffer, M_STRING);
    return str_seal_valid(r, len);
}

/* Where the last index into a string that is not ASCII ended up.  Code
 * that walks such a string by index asks for neighbouring characters, and
 * continues from here instead of counting from the start each time.
 *
 * Only the main thread uses it; background threads count from the start
 * or the end.  A string can be freed on any thread, though, and then
 * must not be found here when its memory is reused, so the pointer is
 * atomic.
 */
static std::atomic<const char *> last_offset_p(nullptr);
static int last_offset_index, last_offset_offset;
static const pthread_t main_thread = pthread_self();

int
str_offset_slow(Str s, int n)
{
    int index = 0, offset = 0;
    int chars = s.chars(), bytes = s.bytes();
    bool cached = pthread_equal(pthread_self(), main_thread);

    if (n >= chars)
	return bytes;
    /* start from the nearest known place: the start, the end or the
     * last answer
     */
    if (chars - n < n) {
	index = chars;
	offset = bytes;
    }
    if (cached && last_offset_p.load(std::memory_order_relaxed) == s.p
	&& abs(n - last_offset_index) < abs(n - index)) {
	index = last_offset_index;
	offset = last_offset_offset;
    }
    if (n >= index)
	offset += utf8_offset(s.p + offset, bytes - offset, n - index);
    else
	for (; index > n; index--)
	    do
		offset--;
	    while (!utf8_is_start(s.p[offset]));
    if (cached) {
	last_offset_index = n;
	last_offset_offset = offset;
	last_offset_p.store(s.p, std::memory_order_relaxed);
    }
    return offset;
}

void
str_destroy(Str s)
{
    const char *p = s.p;

    if (last_offset_p.load(std::memory_order_relaxed) == p)
	last_offset_p.compare_exchange_strong(p, nullptr,
					      std::memory_order_relaxed);
    myfree((void *) s.p, M_STRING);
}

Str
str_new(const char *p, int len)
{
    if (len == 0) {
        static Str emptystring;
        static std::once_flag emptystring_init;

        std::call_once(emptystring_init, []() {
            emptystring = str_seal(str_alloc(0));
        });
        return str_ref(emptystring);
    } else {
        char *r = str_alloc(len);

        memcpy(r, p, len);
        return str_seal(r);
    }
}

Str
str_dup(const char *s)
{
    return str_new(s, s ? strlen(s) : 0);
}

void *
myrealloc(void *ptr, unsigned size, Memory_Type type)
{
    int offs = refcount_overhead(type);
    static char msg[100];

    ptr = realloc((char *) ptr - offs, size + offs);
    if (!ptr) {
        sprintf(msg, "memory re-allocation (size %u) failed!", size);
        panic_moo(msg);
    }

    return (char *) ptr + offs;
}

void
myfree(void *ptr, Memory_Type type)
{
    free((char *) ptr - refcount_overhead(type));
}
