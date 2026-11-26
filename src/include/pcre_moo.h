#ifndef EXTENSION_PCRE_H
#define EXTENSION_PCRE_H

#define PCRE2_CODE_UNIT_WIDTH 8
#include <pcre2.h>

#include "structures.h"

#define DEFAULT_LOOPS       1000
#define RETURN_INDEXES      2
#define RETURN_GROUPS       4
#define FIND_ALL            8

struct pcre_cache_entry {
    char *error;
    pcre2_code *re;
    uint32_t captures;
    unsigned int cache_hits;
    std::atomic_uint refcount;
};

typedef std::pair<const char*, unsigned char> cache_type;

static void free_entry(pcre_cache_entry *);
static void delete_cache_entry(const char *pattern, unsigned char options);
/* Character positions of byte offsets into a subject (see pcre_moo.cc). */
struct CharPositions {
    CharPositions(Str subject);
    int at(PCRE2_SIZE offset);

private:
    const char *subject;
    bool ascii;
    PCRE2_SIZE byte = 0;
    int chars = 0;
};

static Var result_indices(PCRE2_SIZE ovector[], int n, CharPositions& pos_of);
extern void pcre_shutdown(void);

#ifdef SQLITE3_FOUND
#include <sqlite3.h>
extern void sqlite_regexp(sqlite3_context *ctx, int argc, sqlite3_value **argv);
#endif

#endif /* EXTENSION_PCRE_H */
