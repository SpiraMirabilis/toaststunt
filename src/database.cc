/******************************************************************************
  Copyright (c) 1995, 1996 Xerox Corporation.  All rights reserved.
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

/*****************************************************************************
 * The global database instance and the backend factory.
 *****************************************************************************/

#include <stdint.h>
#include <string.h>

#include "database.h"
#include "flatfile_db.h"
#include "list.h"
#if defined(SQLITE3_FOUND) || defined(MDBX_FOUND)
#include "paged_db.h"
#endif
#ifdef SQLITE3_FOUND
#include "sqlite_store.h"
#endif
#ifdef MDBX_FOUND
#include "mdbx_store.h"
#endif

Database *db = nullptr;

#if defined(SQLITE3_FOUND) || defined(MDBX_FOUND)
/* The storage engine of the incremental backend for FORMAT, or null if
 * this server was built without it.
 */
DbStore *
create_db_store(const char *format)
{
#ifdef SQLITE3_FOUND
    if (!strcmp(format, "sqlite"))
	return new SqliteStore();
#endif
#ifdef MDBX_FOUND
    if (!strcmp(format, "mdbx"))
	return new MdbxStore();
#endif

    return nullptr;
}
#endif

Database *
create_database(const char *backend)
{
    if (!strcmp(backend, "flatfile"))
	return new FlatFileDatabase();
#ifdef SQLITE3_FOUND
    if (!strcmp(backend, "sqlite"))
	return new PagedDatabase("sqlite");
#endif
#ifdef MDBX_FOUND
    if (!strcmp(backend, "mdbx"))
	return new PagedDatabase("mdbx");
#endif

    return nullptr;
}

const char *
detect_db_format(const char *input_db)
{
    static const char sqlite_magic[16] = "SQLite format 3";	/* with NUL */
    unsigned char header[32];
    size_t n = 0;
    FILE *f;

    if (input_db && (f = fopen(input_db, "rb"))) {
	n = fread(header, 1, sizeof(header), f);
	fclose(f);
    }
    if (n >= sizeof(sqlite_magic)
	&& !memcmp(header, sqlite_magic, sizeof(sqlite_magic)))
	return "sqlite";

    /* A libmdbx database starts with a meta page: after the page header,
     * whose flags (16 bits at offset 10) say that it is one, come 56 bits
     * of libmdbx's magic number above 8 bits of format version.
     */
    static const uint64_t mdbx_magic = 0x59659DBDEF4C11ULL;
    uint16_t flags;
    uint64_t magic_and_version;

    if (n >= 28) {
	memcpy(&flags, header + 10, sizeof(flags));
	memcpy(&magic_and_version, header + 20, sizeof(magic_and_version));
	if (flags == 0x08 && (magic_and_version >> 8) == mdbx_magic)
	    return "mdbx";
    }

    return "flatfile";
}

const char *
select_backend(const char *input_db, const char *dump_format)
{
    if (dump_format && (!strcmp(dump_format, "sqlite")
			|| !strcmp(dump_format, "mdbx")))
	return dump_format;

    /* A database that isn't text or JSONL is read by its own backend,
     * whatever is written.
     */
    return detect_db_format(input_db);
}

Var
Database::verb_cache_stats(void)
{
    return new_list(0);
}
