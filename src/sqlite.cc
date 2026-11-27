#include "options.h"

#ifdef SQLITE3_FOUND

#include <limits>
#include <map>
#include <string>
#include <unordered_map>

#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>

#include "sqlite.h"
#include "background.h"
#include "execute.h"
#include "functions.h"
#include "numbers.h"
#include "utf8.h"
#include "utils.h"
#include "list.h"
#include "storage.h"
#include "log.h"
#include "server.h"
#include "map.h"
#ifdef PCRE2_FOUND
#include "pcre_moo.h"    // SQLite regexp function
#endif

// Map of open connections
static std::unordered_map <int, sqlite_conn*> sqlite_connections;
// Next database handle. This will get reset to 1 when all connections get closed.
static int next_sqlite_handle = 1;

// Statements prepared with sqlite_prepare(), by cursor number.
static std::map <int, sqlite_cursor*> sqlite_cursors;
static int next_sqlite_cursor = 1;

static const pthread_t main_thread = pthread_self();

/* The MOO database really dislikes newlines, so we'll want to strip them.
 * I like what MOOSQL did here by replacing them with tabs, so we'll do that.
 * TODO: Check the performance impact of this being on by default with long strings. */
static void sanitize_string_for_moo(char *string)
{
    if (!string)
        return;

    char *p = string;

    while (*p)
    {
        if (*p == '\n')
            *p = '\t';

        ++p;
    }
}

/* Take a result string and convert it into a MOO type.
 * Return a Var of the appropriate MOO type for the value.
 * TODO: Try to parse strings containing MOO lists? */
static Var string_to_moo_type(char* str, bool parse_objects, bool sanitize_string)
{
    Var s;

    if (str == nullptr)
    {
        /* NULL */
        s.type = TYPE_ERR;
        s.v.err = E_NONE;
        return s;
    }

    double double_test = 0.0;
    Num int_test = 0;

    if (str[0] == '#' && parse_objects && parse_number(str + 1, &int_test, 0) == 1)
    {
        // Add one to the pointer to skip over the # and check the rest for numeracy
        s.type = TYPE_OBJ;
        s.v.obj = int_test;
    } else if (parse_number(str, &int_test, 0) == 1) {
        s.type = TYPE_INT;
        s.v.num = int_test;
    } else if (parse_float(str, &double_test) == 1)
    {
        s.type = TYPE_FLOAT;
        s.v.fnum = double_test;
    } else {
        if (sanitize_string)
            sanitize_string_for_moo(str);
        s.type = TYPE_STR;
        s.v.str = str_dup(str);
    }
    return s;
}

/* Return true if a handle is valid and active. */
static bool valid_handle(int handle)
{
    if (handle < 0 || handle >= next_sqlite_handle || sqlite_connections.count(handle) == 0)
        return false;

    return true;
}

/* Return the index of the next handle.
 * If we've exceeded our maximum connection limit, -1 will be returned.
 * Otherwise, a valid SQLite handle integer is returned. */
static int next_handle()
{
    if (sqlite_connections.size() >= server_int_option("sqlite_max_handles", SQLITE_MAX_HANDLES))
        return -1;

    return next_sqlite_handle;
}

/* Create an empty connection and add it to the open connection map. */
static int allocate_handle()
{
    int handle = next_handle();
    if (handle == -1)
        return -1;

    next_sqlite_handle++;

    sqlite_conn *connection = new sqlite_conn;
    connection->id = nullptr;
    connection->path = nullptr;
    connection->options = SQLITE_PARSE_TYPES | SQLITE_PARSE_OBJECTS;
    connection->readonly = false;
    connection->locks = 0;

    sqlite_connections[handle] = connection;

    return handle;
}

/* Free up memory and remove a handle from the connection map. */
static void deallocate_handle(int handle, bool shutdown)
{
    sqlite_conn *conn = sqlite_connections[handle];

    sqlite3_close(conn->id);
    if (conn->path != nullptr)
        free(conn->path);
    if (!shutdown) {
        delete conn;
        sqlite_connections.erase(handle);
    }

    if (sqlite_connections.size() == 0)
        next_sqlite_handle = 1;
}

/* Check if a database at 'path' is already open.
 * If so, return its handle. Otherwise, return -1. */
static int database_already_open(const char *path)
{
    for (auto &it : sqlite_connections)
    {
        if (it.second->path != nullptr && strcmp(it.second->path, path) == 0)
            return it.first;
    }

    return -1;
}

/* The callback function that sqlite will call on each row. */
static int callback(void *index, int argc, char **argv, char **azColName)
{
    sqlite_result *thread_handle = (sqlite_result*)index;
    sqlite_conn *handle = thread_handle->connection;

    Var ret = new_list(0);

    for (int i = 0; i < argc; i++)
    {
        Var s;
        if (!(handle->options & SQLITE_PARSE_TYPES))
        {
            if (argv[i] == nullptr) {
                /* NULL */
                s.type = TYPE_ERR;
                s.v.err = E_NONE;
            } else {
                s.type = TYPE_STR;

                if (handle->options & SQLITE_SANITIZE_STRINGS)
                    sanitize_string_for_moo(argv[i]);

                s.v.str = str_dup(argv[i]);
            }
        } else {
            s = string_to_moo_type(argv[i], handle->options & SQLITE_PARSE_OBJECTS, handle->options & SQLITE_SANITIZE_STRINGS);
        }

        if (thread_handle->include_headers) {
            Var tmp_value = new_list(2);
            tmp_value.v.list[1] = str_dup_to_var(azColName[i]);
            tmp_value.v.list[2] = s;
            ret = listappend(ret, tmp_value);
        } else {
            ret = listappend(ret, s);
        }
    }

    /* The result obeys the limit on list sizes; stop when it is reached. */
    thread_handle->bytes += value_bytes(ret);
    if (thread_handle->bytes > server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES)) {
        free_var(ret);
        thread_handle->too_big = true;
        return 1;
    }

    thread_handle->last_result = listappend(thread_handle->last_result, ret);

    return 0;
}

/* Converts a MOO object (supplied to a prepared statement) into a string similar to
 * tostr(#xxx) */
static char* object_to_string(Var *thing)
{
    char *objnum = nullptr;
    asprintf(&objnum, "#%" PRIdN, thing->v.num);

    return objnum;
}

/**** SQLite hooks ****/

/* ATTACH would let SQL reach any file the server can, and so would
 * VACUUM INTO, which attaches its output file.  A plain VACUUM attaches a
 * nameless temporary database, which is harmless.
 */
static int authorizer(void *, int action, const char *arg1, const char *,
                      const char *, const char *)
{
    if (action == SQLITE_ATTACH)
        return arg1 && arg1[0] == '\0' ? SQLITE_OK : SQLITE_DENY;
    if (action == SQLITE_DETACH)
        return SQLITE_DENY;
    return SQLITE_OK;
}

/* Called now and then while a statement runs: a non-zero result
 * interrupts it.  A statement that runs in the task itself (threading
 * is off for it) stops when the task is out of seconds.  A worker
 * thread's statement is not the running task's business: it can be
 * stopped with sqlite_interrupt().
 */
static int progress(void *)
{
    return pthread_equal(pthread_self(), main_thread) && task_timed_out;
}

/**** values ****/

/* Can `v' be bound to a statement parameter? */
static bool bindable(Var v)
{
    switch (v.type) {
        case TYPE_INT:
        case TYPE_FLOAT:
        case TYPE_STR:
        case TYPE_BYTES:
        case TYPE_OBJ:
        case TYPE_BOOL:
            return true;
        case TYPE_ERR:
            return v.v.err == E_NONE;   /* NULL */
        default:
            return false;
    }
}

struct bindable_check {
    enum error err;
    const char *msg;
};

static int check_named(Var key, Var value, void *data, int first)
{
    bindable_check *c = (bindable_check *) data;

    if (key.type != TYPE_STR || !str_c_text(key.v.str)) {
        c->err = E_INVARG;
        c->msg = "Parameter names must be strings";
        return 1;
    }
    if (!bindable(value)) {
        c->err = E_TYPE;
        c->msg = "Unsupported parameter type";
        return 1;
    }
    return 0;
}

/* Checks the parameters of a statement before a thread runs it: a list
 * (by position) or a map (by name) of values SQLite has a type for.
 * Returns E_NONE, or the error to raise with its message in `*msg'.
 */
static enum error check_params(Var params, const char **msg)
{
    if (params.type == TYPE_LIST) {
        for (int i = 1; i <= params.v.list[0].v.num; i++)
            if (!bindable(params.v.list[i])) {
                *msg = "Unsupported parameter type";
                return E_TYPE;
            }
        return E_NONE;
    } else if (params.type == TYPE_MAP) {
        bindable_check c = { E_NONE, "" };

        mapforeach(params, check_named, &c);
        *msg = c.msg;
        return c.err;
    }
    *msg = "Parameters must be a list or a map";
    return E_TYPE;
}

/* Bind `v' (bindable()) to parameter `i'.  Returns SQLite's result. */
static int bind_value(sqlite3_stmt *stmt, int i, Var v)
{
    switch (v.type) {
        case TYPE_INT:
            return sqlite3_bind_int64(stmt, i, v.v.num);
        case TYPE_FLOAT:
            return sqlite3_bind_double(stmt, i, v.v.fnum);
        case TYPE_STR:
            return sqlite3_bind_text64(stmt, i, v.v.str.data(), v.v.str.bytes(),
                                       SQLITE_TRANSIENT, SQLITE_UTF8);
        case TYPE_BYTES:
            if (v.v.str.bytes() == 0)
                return sqlite3_bind_zeroblob(stmt, i, 0);
            return sqlite3_bind_blob64(stmt, i, v.v.str.data(), v.v.str.bytes(),
                                       SQLITE_TRANSIENT);
        case TYPE_OBJ:
        {
            /* as text, "#123", which SQLITE_PARSE_OBJECTS reads back */
            char *to_string = object_to_string(&v);
            int rc = sqlite3_bind_text(stmt, i, to_string, -1, SQLITE_TRANSIENT);
            free(to_string);
            return rc;
        }
        case TYPE_BOOL:
            return sqlite3_bind_int64(stmt, i, v.v.truth ? 1 : 0);
        default:        /* E_NONE */
            return sqlite3_bind_null(stmt, i);
    }
}

struct bind_state {
    sqlite3_stmt *stmt;
    std::string error;
};

static int bind_named(Var key, Var value, void *data, int first)
{
    bind_state *b = (bind_state *) data;
    const char *name = key.v.str.data();       /* a string without NUL: check_params() */
    int i = 0;

    if (name[0] == ':' || name[0] == '@' || name[0] == '$')
        i = sqlite3_bind_parameter_index(b->stmt, name);
    else {
        static const char prefixes[] = ":@$";

        for (int p = 0; !i && prefixes[p]; p++)
            i = sqlite3_bind_parameter_index(b->stmt,
                                             (std::string(1, prefixes[p]) + name).c_str());
    }
    if (!i) {
        b->error = std::string("No such parameter: ") + name;
        return 1;
    }
    int rc = bind_value(b->stmt, i, value);
    if (rc != SQLITE_OK) {
        b->error = sqlite3_errstr(rc);
        return 1;
    }
    return 0;
}

/* Bind the parameters, checked by check_params().  Returns an empty
 * string, or what went wrong.  Parameters that are not given are NULL.
 */
static std::string bind_params(sqlite3_stmt *stmt, Var params)
{
    if (params.type == TYPE_LIST) {
        for (int x = 1; x <= params.v.list[0].v.num; x++) {
            int rc = bind_value(stmt, x, params.v.list[x]);

            if (rc != SQLITE_OK)
                return rc == SQLITE_RANGE ? "Too many parameters" : sqlite3_errstr(rc);
        }
        return "";
    }

    bind_state b;

    b.stmt = stmt;
    mapforeach(params, bind_named, &b);
    return b.error;
}

/* The value of column `i' of the current row, by the column's type: an
 * INTEGER is an INT, a REAL a FLOAT, TEXT a STR (or BYTES if it is not
 * UTF-8; "#123" an OBJ with SQLITE_PARSE_OBJECTS), a BLOB is BYTES and
 * NULL is E_NONE.  Without SQLITE_PARSE_TYPES every value but NULL is a
 * STR.  False if the value is larger than a string may be.
 */
static bool column_value(sqlite3_stmt *stmt, int i, unsigned char options, Var *out)
{
    int type = sqlite3_column_type(stmt, i);

    if (type == SQLITE_NULL) {
        out->type = TYPE_ERR;
        out->v.err = E_NONE;
        return true;
    }
    if (!(options & SQLITE_PARSE_TYPES) || type == SQLITE_TEXT) {
        const char *p = (const char *) sqlite3_column_text(stmt, i);
        int len = sqlite3_column_bytes(stmt, i);
        int chars;

        if (len > server_int_option_cached(SVO_MAX_STRING_CONCAT))
            return false;
        if ((options & SQLITE_PARSE_TYPES) && (options & SQLITE_PARSE_OBJECTS)
                && len > 1 && p[0] == '#') {
            Num n;

            if (parse_number(std::string(p + 1, len - 1).c_str(), &n, 0) == 1) {
                out->type = TYPE_OBJ;
                out->v.obj = n;
                return true;
            }
        }
        if (!(options & SQLITE_PARSE_TYPES)) {
            out->type = TYPE_STR;
            out->v.str = str_new(p, len);
        } else if (utf8_validate(p, len, &chars)) {
            char *buf = str_alloc(len);

            if (len)
                memcpy(buf, p, len);
            out->type = TYPE_STR;
            out->v.str = str_seal_valid(buf, chars);
        } else {
            *out = bytes_new(p, len);
            return true;
        }
        if (options & SQLITE_SANITIZE_STRINGS) {
            /* newlines become tabs, as sanitize_string_for_moo() does */
            const char *d = out->v.str.data();

            if (memchr(d, '\n', out->v.str.bytes())) {
                std::string t(d, out->v.str.bytes());

                for (char& c : t)
                    if (c == '\n')
                        c = '\t';
                free_str(out->v.str);
                out->v.str = str_new(t);
            }
        }
        return true;
    }
    switch (type) {
        case SQLITE_INTEGER:
        {
            sqlite3_int64 n = sqlite3_column_int64(stmt, i);

            if (n >= std::numeric_limits<Num>::min() && n <= std::numeric_limits<Num>::max())
                *out = Var::new_int((Num) n);
            else
                *out = Var::new_float((double) n);
            return true;
        }
        case SQLITE_FLOAT:
            *out = Var::new_float(sqlite3_column_double(stmt, i));
            return true;
        default:        /* SQLITE_BLOB */
        {
            const char *p = (const char *) sqlite3_column_blob(stmt, i);
            int len = sqlite3_column_bytes(stmt, i);

            if (len > server_int_option_cached(SVO_MAX_STRING_CONCAT))
                return false;
            *out = bytes_new(p, len);
            return true;
        }
    }
}

/* The current row as a list.  False if a value is too large. */
static bool row_value(sqlite3_stmt *stmt, unsigned char options, Var *out)
{
    int n = sqlite3_column_count(stmt);
    Var row = new_list(n);

    /* The elements of a new list are not initialized, and the list is
     * freed half filled if a value is too large. */
    for (int i = 1; i <= n; i++)
        row.v.list[i] = Var::new_int(0);
    for (int i = 0; i < n; i++) {
        Var v;

        if (!column_value(stmt, i, options, &v)) {
            free_var(row);
            return false;
        }
        row.v.list[i + 1] = v;
    }
    *out = row;
    return true;
}

static void sqlite_error_string(sqlite_conn *handle, Var *r)
{
    r->type = TYPE_STR;
    r->v.str = str_dup(sqlite3_errmsg(handle->id));
}

/**** cursors ****/

static sqlite_cursor *find_cursor(Var v)
{
    auto it = sqlite_cursors.find(v.v.num);

    return it == sqlite_cursors.end() ? nullptr : it->second;
}

/* Finalize a cursor and release its handle. */
static void drop_cursor(int id)
{
    auto it = sqlite_cursors.find(id);

    if (it == sqlite_cursors.end())
        return;

    sqlite_cursor *c = it->second;

    if (c->stmt)
        sqlite3_finalize(c->stmt);
    c->connection->locks--;
    delete c;
    sqlite_cursors.erase(it);
    if (sqlite_cursors.empty())
        next_sqlite_cursor = 1;
}

/* Clean up when the server shuts down. */
void sqlite_shutdown()
{
    while (!sqlite_cursors.empty())
        drop_cursor(sqlite_cursors.begin()->first);
    for (auto const& x : sqlite_connections)
        deallocate_handle(x.first, true);
}

/* -------------------------------------------------------- */

/* Open an SQLite database.
 * Args: STR <path to database>, [INT options], [STR mode]
 * The mode is "rwc" (read, write, and create the file if there is none;
 * the default), "rw" or "ro". */
static package
bf_sqlite_open(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    int nargs = arglist.v.list[0].v.num;
    int flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;

    if (nargs >= 3) {
        Str mode = arglist.v.list[3].v.str;

        if (str_caseeq(mode, "rwc"))
            flags = SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE;
        else if (str_caseeq(mode, "rw"))
            flags = SQLITE_OPEN_READWRITE;
        else if (str_caseeq(mode, "ro"))
            flags = SQLITE_OPEN_READONLY;
        else {
            package p = make_raise_pack(E_INVARG, "Invalid mode", var_ref(arglist.v.list[3]));
            free_var(arglist);
            return p;
        }
    }

    int index = next_handle();
    if (index == -1)
    {
        // We've exceeded SQLITE_MAX_HANDLES and the $server_options setting and didn't allocate anything.
        free_var(arglist);
        return make_raise_pack(E_QUOTA, "Too many database connections open.", var_ref(zero));
    }

    const char *unresolved_path = str_c_text(arglist.v.list[1].v.str);
    const char *path = nullptr;
    int dup_check = -1;

    if (!unresolved_path) {
        free_var(arglist);
        return make_raise_pack(E_INVARG, "Invalid database name", var_ref(zero));
    }

    // Check for :memory: or "" database
    if (strcmp(unresolved_path, ":memory:") == 0 || strcmp(unresolved_path, "") == 0)
    {
        path = unresolved_path;  // No resolution needed
    }
    else
    {
        /* NOTE: This relies on having FileIO. If you don't, you'll need
         *       a function to resolve a SAFE path. */
        path = file_resolve_path(unresolved_path);
        if (path == nullptr)
        {
            free_var(arglist);
            return make_error_pack(E_INVARG);
        }
        /* The server's own database (and the files next to it), under
         * whatever name. */
        if (db->is_own_file(path))
        {
            package p = make_raise_pack(E_PERM, "That is the server's own database", var_ref(arglist.v.list[1]));
            free_var(arglist);
            return p;
        }
        dup_check = database_already_open(path);
    }

    if (dup_check != -1)
    {
        free_var(arglist);
        char ohno[50];
        sprintf(ohno, "Database already open with handle: %i", dup_check);
        return make_raise_pack(E_INVARG, ohno, Var::new_int(dup_check));
    }

    std::string real_path = path;      /* file_resolve_path() returns a static buffer */

    index = allocate_handle();
    sqlite_conn *handle = sqlite_connections[index];

    if (nargs >= 2)
        handle->options = arglist.v.list[2].v.num;
    handle->readonly = flags == SQLITE_OPEN_READONLY;

    free_var(arglist);

    int rc = sqlite3_open_v2(real_path.c_str(), &handle->id, flags, nullptr);

    /* The file is only read on first use: read it now, so that a file
     * that is not a database fails here. */
    if (rc == SQLITE_OK)
        rc = sqlite3_exec(handle->id, "PRAGMA schema_version", nullptr, nullptr, nullptr);

    if (rc != SQLITE_OK)
    {
        /* The message belongs to the connection, which is closed now. */
        std::string err = handle->id ? sqlite3_errmsg(handle->id) : "Out of memory";
        deallocate_handle(index, false);
        return make_raise_pack(E_NONE, err.c_str(), var_ref(zero));
    }
    else
    {
#ifdef PCRE2_FOUND
        sqlite3_create_function(handle->id, "REGEXP", 2, SQLITE_UTF8 | SQLITE_DETERMINISTIC, nullptr, &sqlite_regexp, nullptr, nullptr);
#endif
        sqlite3_busy_timeout(handle->id, SQLITE_BUSY_MS);
        sqlite3_set_authorizer(handle->id, authorizer, nullptr);
        sqlite3_progress_handler(handle->id, 1000, progress, nullptr);
        handle->path = strdup(real_path.c_str());
        Var r;
        r.type = TYPE_INT;
        r.v.num = index;
        return make_var_pack(r);
    }
}

/* Close an SQLite database.
 * Args: INT <database handle> */
static package
bf_sqlite_close(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    int index = arglist.v.list[1].v.num;
    free_var(arglist);

    if (!valid_handle(index))
        return make_raise_pack(E_INVARG, "Invalid database handle", Var::new_int(index));

    sqlite_conn *handle = sqlite_connections[index];
    if (handle->locks.load() > 0)
        return make_raise_pack(E_PERM, "Handle can't be closed until all worker threads are finished and its cursors are finalized", var_ref(zero));

    deallocate_handle(index, false);

    return no_var_pack();
}

/* Return a list of open SQLite database handles. */
static package
bf_sqlite_handles(Var arglist, Byte next, void *vdata, Objid progr)
{
    free_var(arglist);

    if (!db->is_wizard(progr))
        return make_error_pack(E_PERM);

    Var r = new_list(sqlite_connections.size());

    int count = 0;
    for (auto& it : sqlite_connections)
        r.v.list[++count] = Var::new_int(it.first);

    return make_var_pack(r);
}

/* Return information about the specified SQLite database handle.
 * Args: <INT database handle> */
static package
bf_sqlite_info(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    int index = arglist.v.list[1].v.num;
    free_var(arglist);

    if (!valid_handle(index))
        return make_error_pack(E_INVARG);

    sqlite_conn *handle = sqlite_connections[index];
    int cursors = 0;

    for (auto& c : sqlite_cursors)
        if (c.second->handle == index)
            cursors++;

    Var ret = new_map();
    ret = mapinsert(ret, str_dup_to_var("path"), str_dup_to_var(handle->path));
    ret = mapinsert(ret, str_dup_to_var("mode"), str_dup_to_var(handle->readonly ? "ro" : "rw"));
    ret = mapinsert(ret, str_dup_to_var("parse_types"), Var::new_int(handle->options & SQLITE_PARSE_TYPES ? 1 : 0));
    ret = mapinsert(ret, str_dup_to_var("parse_objects"), Var::new_int(handle->options & SQLITE_PARSE_OBJECTS ? 1 : 0));
    ret = mapinsert(ret, str_dup_to_var("sanitize_strings"), Var::new_int(handle->options & SQLITE_SANITIZE_STRINGS ? 1 : 0));
    ret = mapinsert(ret, str_dup_to_var("locks"), Var::new_int(handle->locks.load()));
    ret = mapinsert(ret, str_dup_to_var("cursors"), Var::new_int(cursors));
    ret = mapinsert(ret, str_dup_to_var("changes"), Var::new_int(sqlite3_changes(handle->id)));
    ret = mapinsert(ret, str_dup_to_var("total_changes"), Var::new_int(sqlite3_total_changes(handle->id)));
    ret = mapinsert(ret, str_dup_to_var("last_insert_rowid"), Var::new_int(sqlite3_last_insert_rowid(handle->id)));

    return make_var_pack(ret);
}

/* Cleanup callback for threaded sqlite operations.
 * Decrements the lock count after the thread completes. */
static void sqlite_thread_cleanup(void *extra_data)
{
    sqlite_conn *handle = (sqlite_conn*)extra_data;
    handle->locks--;
}

/* The function responsible for the actual execute call. */
static void sqlite_execute_thread_callback(Var args, Var *r, void *extra_data)
{
    sqlite_conn *handle = (sqlite_conn*)extra_data;
    const char *query = args.v.list[2].v.str.data();	/* no NUL: see bf_sqlite_execute */
    sqlite3_stmt *stmt;

    int rc = sqlite3_prepare_v2(handle->id, query, args.v.list[2].v.str.bytes(), &stmt, nullptr);
    if (rc != SQLITE_OK)
    {
        sqlite_error_string(handle, r);
        return;
    }
    if (!stmt)
    {
        /* nothing but white space and comments */
        *r = new_list(0);
        return;
    }

    /* Take args[3] and bind it into the appropriate locations for SQLite:
     * a list by position (e.g. in the query values (?, ?, ?) args[3]
     * would be {5, "oh", "hello"}) or a map by name (values (:a, :b)
     * with ["a" -> 5, "b" -> "oh"]). */
    std::string bind_error = bind_params(stmt, args.v.list[3]);
    if (!bind_error.empty())
    {
        sqlite3_finalize(stmt);
        r->type = TYPE_STR;
        r->v.str = str_dup(bind_error.c_str());
        return;
    }

    long total = 0;
    bool too_big = false;

    *r = new_list(0);
    while ((rc = sqlite3_step(stmt)) == SQLITE_ROW)
    {
        Var row;

        if (!row_value(stmt, handle->options, &row))
        {
            too_big = true;
            break;
        }
        total += value_bytes(row);
        *r = listappend(*r, row);
        if (total > server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES))
        {
            too_big = true;
            break;
        }
    }

    if (too_big || rc != SQLITE_DONE)
    {
        free_var(*r);
        if (too_big)
        {
            r->type = TYPE_STR;
            r->v.str = str_dup("Result too large");
        } else
            sqlite_error_string(handle, r);
    }

    sqlite3_finalize(stmt);
}

/* Creates and executes a prepared statement.
 * Args: INT <database handle>, STR <SQL query>, LIST | MAP <values>
 * e.g. sqlite_execute(0, 'INSERT INTO test VALUES (?, ?);', {5, #5})
 *      sqlite_execute(0, 'INSERT INTO test VALUES (:n, :o);', ["n" -> 5, "o" -> #5])
 * TODO: Cache prepared statements? */
static package
bf_sqlite_execute(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    int index = arglist.v.list[1].v.num;
    if (!valid_handle(index))
    {
        free_var(arglist);
        Var r;
        r.type = TYPE_ERR;
        r.v.err = E_INVARG;
        return make_var_pack(r);
    }

    /* SQLite would stop reading the statement at a NUL */
    if (!str_c_text(arglist.v.list[2].v.str)) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }

    const char *msg;
    enum error e = check_params(arglist.v.list[3], &msg);
    if (e != E_NONE) {
        free_var(arglist);
        return make_raise_pack(e, msg, var_ref(zero));
    }

    sqlite_conn *handle = sqlite_connections[index];
    handle->locks++;

    return background_thread(sqlite_execute_thread_callback, &arglist,
                            (void*)handle, sqlite_thread_cleanup);
}

/* The function responsible for the actual query call. */
static void sqlite_query_thread_callback(Var args, Var *r, void *extra_data)
{
    sqlite_conn *handle = (sqlite_conn*)extra_data;
    const char *query = args.v.list[2].v.str.data();	/* no NUL: see bf_sqlite_query */
    char *err_msg = nullptr;

    sqlite_result *thread_handle = (sqlite_result*)mymalloc(sizeof(sqlite_result), M_STRUCT);
    thread_handle->connection = handle;
    thread_handle->last_result = new_list(0);
    thread_handle->include_headers = args.v.list[0].v.num > 2 && is_true(args.v.list[3]);
    thread_handle->bytes = 0;
    thread_handle->too_big = false;

    int rc = sqlite3_exec(handle->id, query, callback, thread_handle, &err_msg);

    if (thread_handle->too_big)
    {
        r->type = TYPE_STR;
        r->v.str = str_dup("Result too large");
        free_var(thread_handle->last_result);
        sqlite3_free(err_msg);
    } else if (rc != SQLITE_OK)
    {
        r->type = TYPE_STR;
        r->v.str = str_dup(err_msg ? err_msg : sqlite3_errstr(rc));
        sqlite3_free(err_msg);
        free_var(thread_handle->last_result);
    } else {
        *r = thread_handle->last_result;
    }
    myfree(thread_handle, M_STRUCT);
}

/* Execute an SQL command.
 * Args: INT <database handle>, STR <query> */
static package
bf_sqlite_query(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    int index = arglist.v.list[1].v.num;
    if (!valid_handle(index))
    {
        free_var(arglist);
        Var r;
        r.type = TYPE_ERR;
        r.v.err = E_INVARG;
        return make_var_pack(r);
    }

    /* SQLite would stop reading the statement at a NUL */
    if (!str_c_text(arglist.v.list[2].v.str)) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }

    sqlite_conn *handle = sqlite_connections[index];
    handle->locks++;

    return background_thread(sqlite_query_thread_callback, &arglist,
                            (void*)handle, sqlite_thread_cleanup);
}

/* Cleanup for a thread working on a cursor: the thread is finished. */
static void sqlite_cursor_thread_cleanup(void *extra_data)
{
    sqlite_cursor *c = (sqlite_cursor*)extra_data;

    c->connection->locks--;
    c->busy--;
    if (c->done) {
        for (auto& it : sqlite_cursors)
            if (it.second == c) {
                drop_cursor(it.first);
                break;
            }
    }
}

/* The thread of sqlite_prepare(): prepare the statement and bind its
 * parameters.  The result is the cursor's number, or a string saying
 * what went wrong (the cursor is then dropped). */
static void sqlite_prepare_thread_callback(Var args, Var *r, void *extra_data)
{
    sqlite_cursor *c = (sqlite_cursor*)extra_data;
    sqlite_conn *handle = c->connection;
    const char *sql = args.v.list[2].v.str.data();	/* no NUL: see bf_sqlite_prepare */
    const char *tail = nullptr;
    sqlite3_stmt *stmt = nullptr;

    if (sqlite3_prepare_v2(handle->id, sql, args.v.list[2].v.str.bytes(), &stmt, &tail) != SQLITE_OK)
    {
        sqlite_error_string(handle, r);
        c->done = true;
        return;
    }
    if (!stmt)
    {
        r->type = TYPE_STR;
        r->v.str = str_dup("No SQL statement");
        c->done = true;
        return;
    }
    for (; tail && *tail; tail++)
        if (*tail != ' ' && *tail != '\t' && *tail != '\n' && *tail != '\r' && *tail != ';')
        {
            sqlite3_finalize(stmt);
            r->type = TYPE_STR;
            r->v.str = str_dup("Only one SQL statement per cursor");
            c->done = true;
            return;
        }

    std::string bind_error = args.v.list[0].v.num >= 3
                             ? bind_params(stmt, args.v.list[3]) : "";
    if (!bind_error.empty())
    {
        sqlite3_finalize(stmt);
        r->type = TYPE_STR;
        r->v.str = str_dup(bind_error.c_str());
        c->done = true;
        return;
    }

    for (int i = 0; i < sqlite3_column_count(stmt); i++)
    {
        const char *name = sqlite3_column_name(stmt, i);
        c->columns.push_back(name ? name : "");
    }
    c->stmt = stmt;
    *r = Var::new_int(args.v.list[4].v.num);   /* the cursor's number */
}

/* Prepare one SQL statement, to be read a row at a time.
 * Args: INT <database handle>, STR <SQL statement>, [LIST | MAP <values>]
 * Returns a cursor for sqlite_next_row(), sqlite_column_names() and
 * sqlite_finalize(), or a string saying what is wrong with the statement. */
static package
bf_sqlite_prepare(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    int index = arglist.v.list[1].v.num;
    if (!valid_handle(index))
    {
        free_var(arglist);
        return make_raise_pack(E_INVARG, "Invalid database handle", Var::new_int(index));
    }
    if (sqlite_cursors.size() >= SQLITE_MAX_CURSORS)
    {
        free_var(arglist);
        return make_raise_pack(E_QUOTA, "Too many SQLite cursors open", var_ref(zero));
    }
    if (!str_c_text(arglist.v.list[2].v.str))
    {
        free_var(arglist);
        return make_raise_pack(E_INVARG, "SQL text contains a NUL", var_ref(zero));
    }
    if (arglist.v.list[0].v.num >= 3)
    {
        const char *msg;
        enum error e = check_params(arglist.v.list[3], &msg);

        if (e != E_NONE) {
            free_var(arglist);
            return make_raise_pack(e, msg, var_ref(zero));
        }
    }

    sqlite_conn *handle = sqlite_connections[index];
    sqlite_cursor *c = new sqlite_cursor;
    int id = next_sqlite_cursor++;

    c->stmt = nullptr;
    c->handle = index;
    c->connection = handle;
    c->options = handle->options;
    c->busy = 1;
    c->done = false;
    sqlite_cursors[id] = c;
    handle->locks += 2;         /* one for the cursor, one for the thread */

    /* The thread is told the cursor's number as args[4]. */
    if (arglist.v.list[0].v.num < 3)
        arglist = listappend(arglist, new_list(0));
    arglist = listappend(arglist, Var::new_int(id));

    return background_thread(sqlite_prepare_thread_callback, &arglist,
                            (void*)c, sqlite_cursor_thread_cleanup);
}

/* The thread of sqlite_next_row(): step the statement once. */
static void sqlite_next_row_thread_callback(Var args, Var *r, void *extra_data)
{
    sqlite_cursor *c = (sqlite_cursor*)extra_data;
    int rc = sqlite3_step(c->stmt);

    if (rc == SQLITE_ROW)
    {
        if (!row_value(c->stmt, c->options, r)
                || value_bytes(*r) > server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES))
        {
            if (r->type == TYPE_LIST)
                free_var(*r);
            r->type = TYPE_STR;
            r->v.str = str_dup("Result too large");
            c->done = true;
        }
    } else {
        /* The end, or an error: either way the cursor is finished. */
        if (rc == SQLITE_DONE)
            *r = Var::new_int(0);
        else
            sqlite_error_string(c->connection, r);
        c->done = true;
    }
}

/* The next row of a cursor's result.
 * Args: INT <cursor>
 * Returns the row as a list, 0 after the last one, or a string saying
 * what went wrong.  The cursor is finalized after the last row and after
 * an error. */
static package
bf_sqlite_next_row(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    sqlite_cursor *c = find_cursor(arglist.v.list[1]);
    if (!c)
    {
        package p = make_raise_pack(E_INVARG, "Invalid cursor", var_ref(arglist.v.list[1]));
        free_var(arglist);
        return p;
    }
    if (c->busy.load() > 0)
    {
        free_var(arglist);
        return make_raise_pack(E_PERM, "Cursor is in use by another task", var_ref(zero));
    }

    c->busy++;
    c->connection->locks++;

    return background_thread(sqlite_next_row_thread_callback, &arglist,
                            (void*)c, sqlite_cursor_thread_cleanup);
}

/* The names of the columns of a cursor's result.
 * Args: INT <cursor> */
static package
bf_sqlite_column_names(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    sqlite_cursor *c = find_cursor(arglist.v.list[1]);
    if (!c || !c->stmt)
    {
        package p = make_raise_pack(E_INVARG, "Invalid cursor", var_ref(arglist.v.list[1]));
        free_var(arglist);
        return p;
    }
    free_var(arglist);

    Var names = new_list(c->columns.size());

    for (size_t i = 0; i < c->columns.size(); i++)
        names.v.list[i + 1] = str_dup_to_var(c->columns[i].c_str());
    return make_var_pack(names);
}

/* Finalize a cursor before its last row.
 * Args: INT <cursor> */
static package
bf_sqlite_finalize(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    sqlite_cursor *c = find_cursor(arglist.v.list[1]);
    if (!c)
    {
        package p = make_raise_pack(E_INVARG, "Invalid cursor", var_ref(arglist.v.list[1]));
        free_var(arglist);
        return p;
    }
    if (c->busy.load() > 0)
    {
        free_var(arglist);
        return make_raise_pack(E_PERM, "Cursor is in use by another task", var_ref(zero));
    }

    drop_cursor(arglist.v.list[1].v.num);
    free_var(arglist);
    return no_var_pack();
}

static bool same_file(const char *a, const char *b)
{
    struct stat sa, sb;

    return stat(a, &sa) == 0 && stat(b, &sb) == 0
           && sa.st_dev == sb.st_dev && sa.st_ino == sb.st_ino;
}

/* Delete an SQLite database file that is not open, with the files
 * SQLite keeps next to it.
 * Args: STR <path to database> */
static package
bf_sqlite_delete(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    const char *name = str_c_text(arglist.v.list[1].v.str);
    const char *resolved = name && *name ? file_resolve_path(name) : nullptr;
    std::string path = resolved ? resolved : "";
    struct stat st;
    bool is_open = false;
    package p;

    for (auto& it : sqlite_connections)
        if (!path.empty() && it.second->path && same_file(it.second->path, path.c_str()))
            is_open = true;

    if (path.empty())
        p = make_raise_pack(E_INVARG, "Invalid pathname", var_ref(arglist.v.list[1]));
    else if (db->is_own_file(path.c_str()))
        p = make_raise_pack(E_PERM, "That is the server's own database", var_ref(arglist.v.list[1]));
    else if (is_open)
        p = make_raise_pack(E_INVARG, "That database is open", var_ref(arglist.v.list[1]));
    else if (stat(path.c_str(), &st) != 0)
        p = file_raise_errno(name);
    else if (!S_ISREG(st.st_mode))
        p = make_raise_pack(E_INVARG, "Not a file", var_ref(arglist.v.list[1]));
    else if (remove(path.c_str()) != 0)
        p = file_raise_errno(name);
    else {
        static const char *const suffixes[] = { "-wal", "-shm", "-journal" };

        for (const char *suffix : suffixes) {
            std::string side = path + suffix;

            if (!db->is_own_file(side.c_str()))
                remove(side.c_str());
        }
        p = no_var_pack();
    }
    free_var(arglist);
    return p;
}

/* Identifies the row ID of the last insert command.
 * (this was an early API test, I don't really see the usefulness) */
static package
bf_sqlite_last_insert_row_id(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    int index = arglist.v.list[1].v.num;
    free_var(arglist);

    if (!valid_handle(index))
        return make_error_pack(E_INVARG);

    sqlite_conn *handle = sqlite_connections[index];

    Var r;
    r.type = TYPE_INT;
    r.v.num = sqlite3_last_insert_rowid(handle->id);

    return make_var_pack(r);
}

/* Set run-time limits */
static package
bf_sqlite_limit(Var arglist, Byte next, void *vdata, Objid progr)
{
    static const struct {
        const char *str;
        int value;
    } categories[] = {
        {"LIMIT_LENGTH", 0},
        {"LIMIT_SQL_LENGTH", 1},
        {"LIMIT_COLUMN", 2},
        {"LIMIT_EXPR_DEPTH", 3},
        {"LIMIT_COMPOUND_SELECT", 4},
        {"LIMIT_VDBE_OP", 5},
        {"LIMIT_FUNCTION_ARG", 6},
        {"LIMIT_ATTACHED", 7},
        {"LIMIT_LIKE_PATTERN_LENGTH", 8},
        {"LIMIT_VARIABLE_NUMBER", 9},
        {"LIMIT_TRIGGER_DEPTH", 10},
        {"LIMIT_WORKER_THREADS", 11}
    };

    static const int max_categories = sizeof(categories) / sizeof(categories[0]);

    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    int index = arglist.v.list[1].v.num;
    if (!valid_handle(index)) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }

    int category = -1;
    int new_value = arglist.v.list[3].v.num;

    if (arglist.v.list[2].type == TYPE_STR) {
        const char *player_category = str_c_text(arglist.v.list[2].v.str);
        if (!player_category)
            player_category = "";	/* names no category */
        for (auto category_name : categories)
            if (!strcmp(player_category, category_name.str)) {
                category = category_name.value;
                break;
            }
    } else if (arglist.v.list[2].type == TYPE_INT) {
        category = arglist.v.list[2].v.num;
    }

    free_var(arglist);

    if (category < 0 || category > max_categories - 1)
        return make_error_pack(E_INVARG);

    sqlite_conn *handle = sqlite_connections[index];

    Var r;
    r.type = TYPE_INT;
    r.v.num = sqlite3_limit(handle->id, category, new_value);

    return make_var_pack(r);
}

/* Interrupt a long-running SQLite query.
 * Args: INT <database handle> */
static package
bf_sqlite_interrupt(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr))
    {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    int index = arglist.v.list[1].v.num;
    free_var(arglist);

    if (!valid_handle(index))
        return make_raise_pack(E_INVARG, "Invalid database handle", Var::new_int(index));

    sqlite_conn *handle = sqlite_connections[index];

    sqlite3_interrupt(handle->id);

    return no_var_pack();
}

void
register_sqlite() {
    oklog("REGISTER_SQLITE: Using SQLite Library v%s\n", sqlite3_libversion());
    if (sqlite3_threadsafe() > 0) {
        int retCode = sqlite3_config(SQLITE_CONFIG_SERIALIZED);
        if (retCode != SQLITE_OK) {
            errlog("SQLite couldn't be set to serialized.\n");
        }
    } else {
        applog(LOG_WARNING, "SQLite is not compiled to be thread-safe. BEWARE!");
    }

    register_function("sqlite_open", 1, 3, bf_sqlite_open, TYPE_STR, TYPE_INT, TYPE_STR);
    register_function("sqlite_close", 1, 1, bf_sqlite_close, TYPE_INT);
    register_function("sqlite_handles", 0, 0, bf_sqlite_handles);
    register_function("sqlite_info", 1, 1, bf_sqlite_info, TYPE_INT);
    register_function("sqlite_status", 1, 1, bf_sqlite_info, TYPE_INT);
    register_function("sqlite_query", 2, 3, bf_sqlite_query, TYPE_INT, TYPE_STR, TYPE_ANY);
    register_function("sqlite_execute", 3, 3, bf_sqlite_execute, TYPE_INT, TYPE_STR, TYPE_ANY);
    register_function("sqlite_prepare", 2, 3, bf_sqlite_prepare, TYPE_INT, TYPE_STR, TYPE_ANY);
    register_function("sqlite_next_row", 1, 1, bf_sqlite_next_row, TYPE_INT);
    register_function("sqlite_column_names", 1, 1, bf_sqlite_column_names, TYPE_INT);
    register_function("sqlite_finalize", 1, 1, bf_sqlite_finalize, TYPE_INT);
    register_function("sqlite_delete", 1, 1, bf_sqlite_delete, TYPE_STR);
    register_function("sqlite_last_insert_row_id", 1, 1, bf_sqlite_last_insert_row_id, TYPE_INT);
    register_function("sqlite_limit", 3, 3, bf_sqlite_limit, TYPE_INT, TYPE_ANY, TYPE_INT);
    register_function("sqlite_interrupt", 1, 1, bf_sqlite_interrupt, TYPE_INT);
}

#else /* SQLITE3_FOUND */
void register_sqlite(void) { }
void sqlite_shutdown(void) { }
#endif
