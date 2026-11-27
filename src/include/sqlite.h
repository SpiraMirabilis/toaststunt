#ifndef EXTENSION_SQLITE_H
#define EXTENSION_SQLITE_H

#include <sqlite3.h>
#include <atomic>
#include <string>
#include <vector>

#include "functions.h"
#include "structures.h"

#define SQLITE_MAX_HANDLES      20  /* Maximum number of SQLite databases that can be open
                                     * at a single time. Can be overridden with an INT in
                                     * $server_options.sqlite_max_handles */
#define SQLITE_MAX_CURSORS      64  /* Maximum number of statements open with
                                     * sqlite_prepare() at a single time. */
#define SQLITE_BUSY_MS        1000  /* How long a statement waits for a lock held
                                     * by another connection to the same file. */

#define SQLITE_PARSE_TYPES      2   // Return all strings if unset
#define SQLITE_PARSE_OBJECTS    4   // Turn "#100" into OBJ
#define SQLITE_SANITIZE_STRINGS 8   // Strip newlines from returned strings.

typedef struct sqlite_conn
{
    sqlite3 *id;
    char *path;
    unsigned char options;
    bool readonly;
    std::atomic_uint locks;         /* worker threads using it, and its open cursors */
} sqlite_conn;

/* A statement prepared with sqlite_prepare() and read one row at a time.
 * Only the main thread changes the table of cursors.  A worker thread
 * that prepares or steps one marks it `done' when it fails or reaches the
 * end, and the cursor is finalized once that thread has finished.
 */
typedef struct sqlite_cursor
{
    sqlite3_stmt *stmt;             /* null until its sqlite_prepare() thread prepared it */
    int handle;
    sqlite_conn *connection;
    unsigned char options;          /* the handle's, when it was prepared */
    std::vector<std::string> columns;
    std::atomic_uint busy;          /* a worker thread is using it */
    std::atomic_bool done;
} sqlite_cursor;

/* In order to ensure thread safety, the last result should be unique
 * to each running thread. So we pass this temporary struct around instead
 * of the connection itself. */
typedef struct sqlite_result
{
    sqlite_conn *connection;
    Var last_result;
    bool include_headers;
    long bytes;                     /* the size of last_result so far */
    bool too_big;
} sqlite_result;

// Forward declarations
extern const char *file_resolve_path(const char *);             // from fileio.cc
extern package file_make_error(const char *, const char *);     // from fileio.cc
extern package file_raise_errno(const char *);                  // from fileio.cc
extern int parse_float(const char *, double *);                 // from numbers.cc

#endif /* EXTENSION_SQLITE_H */
