/*  Copyright (c) 2012, Michael Munson
 * All rights reserved.
 * Permission to use, copy, modify, and/or distribute this software for any purpose
 * with or without fee is hereby granted, provided that the above copyright notice
 * and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES WITH REGARD
 * TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY SPECIAL, DIRECT, INDIRECT, OR
 * CONSEQUENTIAL DAMAGES OR ANY DAMAGES WHATSOEVER RESULTING FROM LOSS OF USE,
 * DATA OR PROFITS, WHETHER IN AN ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION,
 * ARISING OUT OF OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE. */

/* MySQL/MariaDB client built-in functions.
 *
 * A connection is named by an object number (by default a negative one
 * counting down from #-2).  mysql_connect(), mysql_query(),
 * mysql_execute() and mysql_ping() talk to the server, and run in a
 * background thread unless threading is off for the task; the other
 * built-ins work on what the client already has and return at once.  All
 * but mysql_escape_string() are for wizards.
 *
 * A query reads every result of every statement it sends before it
 * returns, so mysql_next_row() never waits for the server.  Only one
 * thread uses a connection at a time: while one does, the built-ins that
 * would touch the same connection raise E_PERM.  Only the main thread
 * changes the table of connections; a thread that finds the server gone,
 * or fails to connect, marks the connection and it is dropped once the
 * thread has finished.
 */

#include "config.h"
#include "options.h"

#ifdef MYSQL_FOUND

#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <atomic>
#include <deque>
#include <map>
#include <string>
#include <vector>

#include <mysql.h>
#include <errmsg.h>

#include "background.h"
#include "database.h"
#include "functions.h"
#include "json.h"
#include "list.h"
#include "log.h"
#include "map.h"
#include "moosql.h"
#include "network.h"
#include "numbers.h"
#include "server.h"
#include "storage.h"
#include "utf8.h"
#include "utils.h"

extern int parse_float(const char *, double *);  /* from numbers.cc */

typedef enum {
    MODE_KEY_VALUE_PAIR, MODE_VALUE_LIST
} row_mode;

/* How results become MOO values; set with mysql_set_options().  A thread
 * works with a copy, taken when its call starts. */
struct MysqlOptions {
    bool auto_json = false;
    bool json_embedded_types = true;
    bool convert_types = true;
    bool legacy = false;        /* NULL as "", newlines as tabs, every
                                 * column as a string, as it used to be */
    row_mode row_type = MODE_KEY_VALUE_PAIR;
    int json_max_depth = JSON_MAX_PARSE_DEPTH;  /* from $server_options */
};

struct MysqlColumn {
    std::string name;
    enum enum_field_types type;
    unsigned int flags;
    unsigned int charsetnr;
};

/* What one statement did. */
struct MysqlOutcome {
    MYSQL_RES *res = nullptr;   /* its result set, if it has one */
    std::vector<MysqlColumn> columns;
    my_ulonglong rows = 0;      /* in res */
    my_ulonglong affected = 0;  /* without a result set */
    bool failed = false;
    std::string error;
};

struct MysqlConn {
    Objid id;
    MYSQL *conn = nullptr;      /* null until connected */
    std::string server, username, database;
    unsigned int port = 0;
    time_t connect_time = 0, last_query_time = 0;
    my_ulonglong last_insert_id = 0;
    MysqlOptions options;

    /* The statements of the last mysql_query() that mysql_next_row() has
     * not got to, the first one (`current') being read. */
    MysqlOutcome current;
    my_ulonglong row_index = 0;
    std::deque<MysqlOutcome> pending;

    std::atomic_uint busy{0};   /* a thread is using the connection */
    std::atomic_bool connected{false};
                                /* its connect thread succeeded: `conn',
                                 * `connect_time' and the server's details
                                 * may be read */
    bool failed = false;        /* its connect thread failed */
    bool dead = false;          /* a thread found the server gone */
};

/* What a thread needs, besides the connection. */
struct MysqlJob {
    MysqlConn *c;
    MysqlOptions options;       /* a copy */
    std::string sql, host, user, password, database;
    unsigned int port = 0;
    unsigned int connect_timeout = 0, read_timeout = 0, write_timeout = 0;
};

static std::map<Objid, MysqlConn *> sql_connections;
static Objid next_mysql_connection = NOTHING - 1;

static Var
err_none(void)
{
    Var v;
    v.type = TYPE_ERR;
    v.v.err = E_NONE;
    return v;
}

static MysqlConn *
find_connection(Objid id)
{
    auto it = sql_connections.find(id);
    return it == sql_connections.end() ? nullptr : it->second;
}

static void
free_outcome(MysqlOutcome& o)
{
    if (o.res)
        mysql_free_result(o.res);
    o = MysqlOutcome();
}

static void
free_results(MysqlConn *c)
{
    free_outcome(c->current);
    c->row_index = 0;
    for (auto& o : c->pending)
        free_outcome(o);
    c->pending.clear();
}

/* Close a connection and forget it. */
static void
drop_connection(MysqlConn *c)
{
    free_results(c);
    if (c->conn)
        mysql_close(c->conn);
    sql_connections.erase(c->id);
    delete c;
}

/* Every thread that uses the client library says so first. */
static void
thread_uses_mysql(void)
{
    static thread_local bool done = false;

    if (!done) {
        mysql_thread_init();
        done = true;
    }
}

/* The connection is gone if the last call failed for want of a server. */
static void
note_lost(MysqlConn *c)
{
    unsigned int e = mysql_errno(c->conn);

    if (e == CR_SERVER_GONE_ERROR || e == CR_SERVER_LOST)
        c->dead = true;
}

/* Run the SQL (one or more statements) and read every outcome.  On a
 * worker thread; the connection is the thread's. */
static void
run_statements(MysqlConn *c, const std::string& sql, std::vector<MysqlOutcome>& out)
{
    if (mysql_real_query(c->conn, sql.data(), sql.size()) != 0) {
        MysqlOutcome o;

        o.failed = true;
        o.error = mysql_error(c->conn);
        note_lost(c);
        out.push_back(o);
        return;
    }
    while (true) {
        MysqlOutcome o;
        MYSQL_RES *res = mysql_store_result(c->conn);

        if (res) {
            MYSQL_FIELD *fields = mysql_fetch_fields(res);
            unsigned int n = mysql_num_fields(res);

            o.res = res;
            o.rows = mysql_num_rows(res);
            for (unsigned int i = 0; i < n; i++)
                o.columns.push_back({ fields[i].name ? fields[i].name : "",
                                      fields[i].type, fields[i].flags,
                                      fields[i].charsetnr });
        } else if (mysql_field_count(c->conn) == 0) {
            o.affected = mysql_affected_rows(c->conn);
            c->last_insert_id = mysql_insert_id(c->conn);
        } else {
            o.failed = true;
            o.error = mysql_error(c->conn);
            note_lost(c);
        }
        out.push_back(o);
        if (o.failed)
            break;

        int more = mysql_next_result(c->conn);  /* 0: another, -1: done */
        if (more > 0) {
            MysqlOutcome e;

            /* a later statement failed; the server stops there */
            e.failed = true;
            e.error = mysql_error(c->conn);
            note_lost(c);
            out.push_back(e);
            break;
        }
        if (more < 0)
            break;
    }
}

/* What mysql_query() returns for an outcome: the number of rows, E_NONE
 * for no rows, "N rows affected." without a result set, or "ERR: ..." */
static Var
outcome_value(const MysqlOutcome& o)
{
    if (o.failed)
        return str_dup_to_var(("ERR: " + o.error).c_str());
    if (o.res)
        return o.rows > 0 ? Var::new_int((Num) o.rows) : err_none();

    char buf[64];
    snprintf(buf, sizeof(buf), "%llu rows affected.", (unsigned long long) o.affected);
    return str_dup_to_var(buf);
}

/**** values ****/

static bool
is_string_type(enum enum_field_types t)
{
    switch (t) {
        case MYSQL_TYPE_STRING:
        case MYSQL_TYPE_VAR_STRING:
        case MYSQL_TYPE_VARCHAR:
        case MYSQL_TYPE_TINY_BLOB:
        case MYSQL_TYPE_MEDIUM_BLOB:
        case MYSQL_TYPE_LONG_BLOB:
        case MYSQL_TYPE_BLOB:
        case MYSQL_TYPE_BIT:
        case MYSQL_TYPE_GEOMETRY:
            return true;
        default:
            return false;
    }
}

static bool
is_json_candidate(enum enum_field_types t)
{
    return t == MYSQL_TYPE_TINY_BLOB || t == MYSQL_TYPE_MEDIUM_BLOB
           || t == MYSQL_TYPE_LONG_BLOB || t == MYSQL_TYPE_BLOB
           || t == MYSQL_TYPE_JSON;
}

/* A text value, as a string (or bytes, if it is not UTF-8). */
static Var
text_value(const char *p, unsigned long len, const MysqlOptions& opt)
{
    if (opt.legacy) {
        /* a C string, cut at a NUL, with newlines as tabs */
        std::string t(p, strnlen(p, len));

        for (char& ch : t)
            if (ch == '\n')
                ch = MOOSQL_SANITIZED_NEWLINE;
        return str_dup_to_var(t.c_str());
    }

    int chars;

    if (!utf8_validate(p, (int) len, &chars))
        return bytes_new(p, (int) len);

    Var v;
    char *buf = str_alloc((int) len);

    if (len)
        memcpy(buf, p, len);
    v.type = TYPE_STR;
    v.v.str = str_seal_valid(buf, chars);
    return v;
}

/* Column `i' of a row as a MOO value.  False if it is larger than a
 * string may be.  Safe on a worker thread. */
static bool
column_value(const MysqlColumn& col, const char *p, unsigned long len,
             const MysqlOptions& opt, Var *out)
{
    if (p == nullptr) {         /* NULL */
        *out = opt.legacy ? str_dup_to_var("") : err_none();
        return true;
    }
    if (len > (unsigned long) server_int_option_cached(SVO_MAX_STRING_CONCAT))
        return false;

    if ((col.flags & NUM_FLAG) && opt.convert_types) {
        std::string s(p, len);

        if (col.type == MYSQL_TYPE_FLOAT || col.type == MYSQL_TYPE_DOUBLE
                || col.type == MYSQL_TYPE_DECIMAL || col.type == MYSQL_TYPE_NEWDECIMAL) {
            double d;

            if (parse_float(s.c_str(), &d)) {
                *out = Var::new_float(d);
                return true;
            }
        } else {
            /* an integer that does not fit in a MOO integer becomes a
             * float, as parse_json() does */
            char *end;
            errno = 0;
            long long n = strtoll(s.c_str(), &end, 10);
            double d;

            if (end != s.c_str() && *end == '\0' && errno == 0
                    && n >= MININT && n <= MAXINT) {
                *out = Var::new_int((Num) n);
                return true;
            }
            if (parse_float(s.c_str(), &d)) {
                *out = Var::new_float(d);
                return true;
            }
        }
        *out = text_value(p, len, opt);
        return true;
    }

    if (opt.auto_json && is_json_candidate(col.type)
            && json_parse_string(p, len, opt.json_embedded_types, opt.json_max_depth, 1, out))
        return true;

    /* binary data: BLOB, BINARY, VARBINARY and the like (numbers and
     * dates have the binary character set too, but are text) */
    if (!opt.legacy && col.charsetnr == 63 && is_string_type(col.type)
            && col.type != MYSQL_TYPE_JSON) {
        *out = bytes_new(p, (int) len);
        return true;
    }
    *out = text_value(p, len, opt);
    return true;
}

/* The next row of a result, as a MAP or a LIST.  False if a value is too
 * large; nothing is returned then. */
static bool
row_value(MysqlOutcome& o, const MysqlOptions& opt, Var *out)
{
    MYSQL_ROW row = mysql_fetch_row(o.res);
    unsigned long *lengths = mysql_fetch_lengths(o.res);
    size_t n = o.columns.size();
    bool as_list = opt.row_type == MODE_VALUE_LIST;
    Var r = as_list ? new_list(n) : new_map();

    if (as_list)
        for (size_t i = 1; i <= n; i++)
            r.v.list[i] = Var::new_int(0);
    for (size_t i = 0; i < n; i++) {
        Var v;

        if (!row || !column_value(o.columns[i], row[i], lengths ? lengths[i] : 0, opt, &v)) {
            free_var(r);
            return false;
        }
        if (as_list)
            r.v.list[i + 1] = v;
        else
            r = mapinsert(r, str_dup_to_var(o.columns[i].name.c_str()), v);
    }
    *out = r;
    return true;
}

/**** parameters ****/

/* The SQL with each `?' outside string literals, quoted names and
 * comments replaced by the literal for the next parameter.  Returns
 * E_NONE, or the error to raise with its message in `*msg'.  The
 * connection is not in use (for its character set). */
static enum error
substitute_params(MYSQL *conn, StrView sql, Var params, std::string& out, const char **msg)
{
    const char *p = sql.p, *end = sql.p + sql.len;
    int next = 1, n = params.v.list[0].v.num;

    out.clear();
    out.reserve(sql.len + 16 * n);
    while (p < end) {
        char ch = *p;

        if (ch == '\'' || ch == '"' || ch == '`') {
            /* a literal or a quoted name: to its closing quote; a quote
             * doubled, or after a backslash (not in a name), is part of it */
            const char *q = p + 1;

            while (q < end) {
                if (*q == '\\' && ch != '`' && q + 1 < end)
                    q += 2;
                else if (*q == ch && q + 1 < end && q[1] == ch)
                    q += 2;
                else if (*q == ch) {
                    q++;
                    break;
                } else
                    q++;
            }
            out.append(p, q - p);
            p = q;
        } else if ((ch == '-' && p + 1 < end && p[1] == '-'
                    && (p + 2 == end || (unsigned char) p[2] <= ' '))
                   || ch == '#') {
            const char *q = (const char *) memchr(p, '\n', end - p);

            q = q ? q + 1 : end;
            out.append(p, q - p);
            p = q;
        } else if (ch == '/' && p + 1 < end && p[1] == '*') {
            const char *q = p + 2;

            while (q + 1 < end && !(q[0] == '*' && q[1] == '/'))
                q++;
            q = q + 1 < end ? q + 2 : end;
            out.append(p, q - p);
            p = q;
        } else if (ch == '?') {
            if (next > n) {
                *msg = "Wrong number of parameters";
                return E_INVARG;
            }

            Var v = params.v.list[next++];
            char buf[64];

            switch (v.type) {
                case TYPE_INT:
                    snprintf(buf, sizeof(buf), "%" PRIdN, v.v.num);
                    out += buf;
                    break;
                case TYPE_OBJ:
                    snprintf(buf, sizeof(buf), "%" PRIdN, v.v.obj);
                    out += buf;
                    break;
                case TYPE_BOOL:
                    out += v.v.truth ? "1" : "0";
                    break;
                case TYPE_FLOAT:
                    if (!isfinite(v.v.fnum)) {
                        *msg = "Parameter is not a finite number";
                        return E_INVARG;
                    }
                    snprintf(buf, sizeof(buf), "%.17g", v.v.fnum);
                    out += buf;
                    if (!strpbrk(buf, "e"))
                        out += "e0";    /* a DOUBLE, not a DECIMAL */
                    break;
                case TYPE_STR:
                {
                    std::string esc(v.v.str.bytes() * 2 + 1, '\0');
                    unsigned long len = mysql_real_escape_string(conn, &esc[0], v.v.str.data(),
                                                                 v.v.str.bytes());

                    if (len == (unsigned long) -1) {
                        *msg = "String cannot be escaped";
                        return E_INVARG;
                    }
                    out += '\'';
                    out.append(esc.data(), len);
                    out += '\'';
                    break;
                }
                case TYPE_BYTES:
                {
                    static const char hex[] = "0123456789ABCDEF";
                    const unsigned char *b = (const unsigned char *) v.v.str.data();

                    out += "X'";
                    for (int i = 0; i < v.v.str.bytes(); i++) {
                        out += hex[b[i] >> 4];
                        out += hex[b[i] & 0xF];
                    }
                    out += '\'';
                    break;
                }
                case TYPE_ERR:
                    if (v.v.err == E_NONE) {
                        out += "NULL";
                        break;
                    }
                    /* fall through */
                default:
                    *msg = "Unsupported parameter type";
                    return E_TYPE;
            }
            p++;
        } else {
            out += ch;
            p++;
        }
    }
    if (next <= n) {
        *msg = "Wrong number of parameters";
        return E_INVARG;
    }
    return E_NONE;
}

/**** options ****/

static bool
str_is(Var v, const char *s)
{
    return v.type == TYPE_STR && !str_cmp(v.v.str, s);
}

/* mapforeach() callback that sets connection options. */
static int
compare_options(Var key, Var value, void *sptr, int first)
{
    MysqlOptions *o = (MysqlOptions *)sptr;

    if (str_is(key, "auto-json")) {
        if (str_is(value, "yes"))
            o->auto_json = true;
        else if (str_is(value, "no"))
            o->auto_json = false;
    } else if (str_is(key, "json-mode")) {
        if (str_is(value, "embedded-types"))
            o->json_embedded_types = true;
        else if (str_is(value, "common-subset"))
            o->json_embedded_types = false;
    } else if (str_is(key, "row-type")) {
        if (str_is(value, "key-value-pair"))
            o->row_type = MODE_KEY_VALUE_PAIR;
        else if (str_is(value, "value-list"))
            o->row_type = MODE_VALUE_LIST;
    } else if (str_is(key, "convert-types")) {
        if (str_is(value, "yes"))
            o->convert_types = true;
        else if (str_is(value, "no"))
            o->convert_types = false;
    } else if (str_is(key, "legacy")) {
        if (str_is(value, "yes"))
            o->legacy = true;
        else if (str_is(value, "no"))
            o->legacy = false;
    }
    return 0;
}

static Var
current_mysql_vars(MysqlConn *c, int only_options)
{
    const MysqlOptions& o = c->options;
    Var r = new_map();

    r = mapinsert(r, str_dup_to_var("hostname"), str_dup_to_var(c->server.c_str()));
    r = mapinsert(r, str_dup_to_var("port"),
                  c->port == 0 ? str_dup_to_var("default") : Var::new_int(c->port));
    r = mapinsert(r, str_dup_to_var("username"), str_dup_to_var(c->username.c_str()));
    r = mapinsert(r, str_dup_to_var("database"), str_dup_to_var(c->database.c_str()));
    r = mapinsert(r, str_dup_to_var("auto-json"), str_dup_to_var(o.auto_json ? "yes" : "no"));
    r = mapinsert(r, str_dup_to_var("row-type"),
                  str_dup_to_var(o.row_type == MODE_VALUE_LIST ? "value-list" : "key-value-pair"));
    r = mapinsert(r, str_dup_to_var("json-mode"),
                  str_dup_to_var(o.json_embedded_types ? "embedded-types" : "common-subset"));
    r = mapinsert(r, str_dup_to_var("convert-types"), str_dup_to_var(o.convert_types ? "yes" : "no"));
    r = mapinsert(r, str_dup_to_var("legacy"), str_dup_to_var(o.legacy ? "yes" : "no"));

    if (!only_options) {
        r = mapinsert(r, str_dup_to_var("connect_time"), Var::new_int(c->connect_time));
        r = mapinsert(r, str_dup_to_var("last_query_time"), Var::new_int(c->last_query_time));
        r = mapinsert(r, str_dup_to_var("server_version"),
                      Var::new_int(mysql_get_server_version(c->conn)));
        r = mapinsert(r, str_dup_to_var("busy"), Var::new_int(c->busy.load() > 0));
        if (c->busy.load() == 0)
            r = mapinsert(r, str_dup_to_var("last_insert_id"), Var::new_int((Num) c->last_insert_id));
    }
    return r;
}

/* The options of a new connection: the defaults, then
 * $server_options.default_mysql_options.  On the main thread. */
static MysqlOptions
default_options(void)
{
    MysqlOptions o;
    Var serv_opts = get_system_property("server_options");

    if (serv_opts.type == TYPE_OBJ && db->valid(serv_opts.v.obj)) {
        Var value;

        if (db->find_property(serv_opts, "default_mysql_options", &value)) {
            if (value.type == TYPE_MAP)
                mapforeach(value, compare_options, (void *)&o);
            free_var(value);
        }
    }
    free_var(serv_opts);
    return o;
}

/* The options a thread works with: the connection's, and the current
 * JSON depth limit (which only the main thread may read). */
static MysqlOptions
options_for_thread(MysqlConn *c)
{
    MysqlOptions o = c->options;

    o.json_max_depth = server_int_option("json_max_parse_depth", JSON_MAX_PARSE_DEPTH);
    return o;
}

/**** threads ****/

/* Cleanup of every thread: the connection is free again, and dropped if
 * the thread found it gone or could not connect.  On the main thread. */
static void
mysql_thread_cleanup(void *data)
{
    MysqlJob *job = (MysqlJob *)data;
    MysqlConn *c = job->c;

    c->busy--;
    if (c->failed) {
        /* an id the connect took from the counter is given back */
        if (c->id == next_mysql_connection + 1)
            next_mysql_connection++;
        drop_connection(c);
    } else if (c->dead)
        drop_connection(c);
    delete job;
}

static void
mysql_connect_thread(Var args, Var *r, void *data)
{
    MysqlJob *job = (MysqlJob *)data;
    MysqlConn *c = job->c;

    thread_uses_mysql();

    MYSQL *conn = mysql_init(nullptr);
    if (conn == nullptr) {
        c->failed = true;
        *r = str_dup_to_var("mysql_init failed");
        return;
    }
    unsigned int t, no = 0;

    if ((t = job->connect_timeout))
        mysql_options(conn, MYSQL_OPT_CONNECT_TIMEOUT, &t);
    if ((t = job->read_timeout))
        mysql_options(conn, MYSQL_OPT_READ_TIMEOUT, &t);
    if ((t = job->write_timeout))
        mysql_options(conn, MYSQL_OPT_WRITE_TIMEOUT, &t);
    /* MOO strings are UTF-8 */
    mysql_options(conn, MYSQL_SET_CHARSET_NAME, "utf8mb4");
    /* a server must not be able to ask for the MOO's files */
    mysql_options(conn, MYSQL_OPT_LOCAL_INFILE, &no);

    if (mysql_real_connect(conn, job->host.c_str(), job->user.c_str(), job->password.c_str(),
                           job->database.c_str(), job->port, nullptr,
                           CLIENT_MULTI_STATEMENTS) == nullptr) {
        char buf[600];

        snprintf(buf, sizeof(buf), "Error %u (%s)", mysql_errno(conn), mysql_error(conn));
        mysql_close(conn);
        c->failed = true;
        *r = str_dup_to_var(buf);
        return;
    }
    c->conn = conn;
    c->connect_time = c->last_query_time = time(nullptr);
    c->connected = true;
    *r = Var::new_obj(c->id);
}

static void
mysql_query_thread(Var args, Var *r, void *data)
{
    MysqlJob *job = (MysqlJob *)data;
    MysqlConn *c = job->c;
    std::vector<MysqlOutcome> outcomes;

    thread_uses_mysql();
    run_statements(c, job->sql, outcomes);

    /* the first is mysql_query()'s; mysql_next_row() reads the rest */
    *r = outcome_value(outcomes[0]);
    if (outcomes[0].res && outcomes[0].rows > 0) {
        c->current = outcomes[0];
        c->row_index = 0;
    } else
        free_outcome(outcomes[0]);
    for (size_t i = 1; i < outcomes.size(); i++)
        c->pending.push_back(outcomes[i]);
}

static void
mysql_execute_thread(Var args, Var *r, void *data)
{
    MysqlJob *job = (MysqlJob *)data;
    MysqlConn *c = job->c;
    std::vector<MysqlOutcome> outcomes;

    thread_uses_mysql();
    run_statements(c, job->sql, outcomes);

    /* the error of a statement that failed, or what the last one did */
    MysqlOutcome *last = &outcomes.back();

    if (last->failed)
        *r = str_dup_to_var(last->error.c_str());
    else if (!last->res)
        *r = Var::new_int((Num) last->affected);
    else {
        Var rows = new_list(0);
        long total = 0;
        bool too_big = false;

        for (my_ulonglong i = 0; i < last->rows; i++) {
            Var row;

            if (!row_value(*last, job->options, &row)) {
                too_big = true;
                break;
            }
            total += value_bytes(row);
            rows = listappend(rows, row);
            if (total > server_int_option_cached(SVO_MAX_LIST_VALUE_BYTES)) {
                too_big = true;
                break;
            }
        }
        if (too_big) {
            free_var(rows);
            *r = str_dup_to_var("Result too large");
        } else
            *r = rows;
    }
    for (auto& o : outcomes)
        free_outcome(o);
}

static void
mysql_ping_thread(Var args, Var *r, void *data)
{
    MysqlJob *job = (MysqlJob *)data;
    MysqlConn *c = job->c;

    thread_uses_mysql();
    if (mysql_ping(c->conn) != 0) {
        note_lost(c);
        c->dead = true;
        *r = Var::new_int(0);
    } else
        *r = Var::new_int(c->current.res ? 2 : 1);
}

/* Start a thread on a connection, which is then busy until it finishes. */
static package
start_thread(void (*fn)(Var, Var *, void *), MysqlJob *job)
{
    Var data = new_list(0);

    job->c->busy++;
    return background_thread(fn, &data, (void *)job, mysql_thread_cleanup);
}

/**** built-in functions ****/

/* A connection a built-in may use now: E_INVARG if there is none, E_PERM
 * while a thread is using it (or still connecting it). */
static enum error
usable_connection(Objid oid, MysqlConn **out)
{
    MysqlConn *c = find_connection(oid);

    if (c == nullptr)
        return E_INVARG;
    if (c->busy.load() > 0 || !c->connected)
        return E_PERM;
    *out = c;
    return E_NONE;
}

static package
connection_error(enum error e)
{
    if (e == E_PERM)
        return make_raise_pack(E_PERM, "The connection is in use by another task", var_ref(zero));
    return make_error_pack(e);
}

/* mysql_connect(STR host, INT port, STR user, STR password, STR database [, OBJ id])
 * => the connection id, or a STR describing why the connection failed. */
static package
bf_mysql_connect(Var arglist, Byte next, void *vdata, Objid progr)
{
#ifdef OUTBOUND_NETWORK
    if (!db->is_wizard(progr) || !outbound_network_enabled) {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }
    const char *hostname = str_c_text(arglist.v.list[1].v.str);
    const int port = arglist.v.list[2].v.num;
    const char *username = str_c_text(arglist.v.list[3].v.str);
    const char *password = str_c_text(arglist.v.list[4].v.str);
    const char *dbname = str_c_text(arglist.v.list[5].v.str);
    if (!hostname || !username || !password || !dbname || port < 0 || port > 65535) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }

    Objid cid = arglist.v.list[0].v.num == 6 ? arglist.v.list[6].v.obj : next_mysql_connection;

    /* an existing connection with that id is used as it is */
    if (find_connection(cid)) {
        free_var(arglist);
        return make_var_pack(Var::new_obj(cid));
    }
    if (server_int_option("max_mysql_connections", MOOSQL_MAX_CON) <= (int) sql_connections.size()) {
        free_var(arglist);
        return make_error_pack(E_QUOTA);
    }
    if (cid == next_mysql_connection)
        next_mysql_connection--;

    MysqlConn *c = new MysqlConn;
    MysqlJob *job = new MysqlJob;

    c->id = cid;
    c->server = hostname;
    c->username = username;
    c->database = dbname;
    c->port = port;
    c->options = default_options();
    sql_connections[cid] = c;

    job->c = c;
    job->host = hostname;
    job->user = username;
    job->password = password;
    job->database = dbname;
    job->port = port;
    job->connect_timeout = server_int_option("mysql_connect_timeout", MOOSQL_CONNECT_TIMEOUT);
    job->read_timeout = server_int_option("mysql_read_timeout", 0);
    job->write_timeout = server_int_option("mysql_write_timeout", 0);
    free_var(arglist);

    return start_thread(mysql_connect_thread, job);
#else
    free_var(arglist);
    return make_error_pack(E_PERM);
#endif
}

/* Start a query: the SQL with its parameters (if given) in place. */
static package
start_query(Var arglist, Objid progr, bool all_rows)
{
    if (!db->is_wizard(progr)) {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }

    MysqlConn *c;
    enum error e = usable_connection(arglist.v.list[1].v.obj, &c);
    if (e != E_NONE) {
        free_var(arglist);
        return connection_error(e);
    }
    /* mysql_query(): an earlier result is still being read */
    if (!all_rows && c->current.res) {
        free_var(arglist);
        return make_error_pack(E_QUOTA);
    }

    MysqlJob *job = new MysqlJob;
    StrView sql = arglist.v.list[2].v.str;

    if (arglist.v.list[0].v.num >= 3) {
        const char *msg;

        if (arglist.v.list[3].type != TYPE_LIST) {
            delete job;
            free_var(arglist);
            return make_raise_pack(E_TYPE, "Parameters must be a list", var_ref(zero));
        }
        e = substitute_params(c->conn, sql, arglist.v.list[3], job->sql, &msg);
        if (e != E_NONE) {
            delete job;
            free_var(arglist);
            return make_raise_pack(e, msg, var_ref(zero));
        }
    } else
        job->sql.assign(sql.p, sql.len);
    free_var(arglist);

    if (!all_rows)
        free_results(c);       /* statements of an earlier query not got to */
    job->c = c;
    job->options = options_for_thread(c);
    c->last_query_time = time(nullptr);

    return start_thread(all_rows ? mysql_execute_thread : mysql_query_thread, job);
}

/* mysql_query(OBJ conn, STR query [, LIST params]) => the number of rows
 * in the result, E_NONE if the result is empty, or a STR describing the
 * outcome of a statement with no result set (or "ERR: ..." on error).
 * Each `?' in the query is replaced by the SQL literal for the next of
 * the parameters. */
static package
bf_mysql_query(Var arglist, Byte next, void *vdata, Objid progr)
{
    return start_query(arglist, progr, false);
}

/* mysql_execute(OBJ conn, STR query [, LIST params]) => every row of the
 * result of the last statement (a LIST of MAPs or LISTs, according to
 * the row-type option), the number of rows affected by a statement with
 * no result set, or the error of the statement that failed (a STR). */
static package
bf_mysql_execute(Var arglist, Byte next, void *vdata, Objid progr)
{
    return start_query(arglist, progr, true);
}

/* mysql_next_row(OBJ conn) => the next row (MAP or LIST, according to
 * the row-type option), or 0 when there are no more rows.  If the
 * query had several statements, moving past the last row of one result
 * starts the next and returns as mysql_query() does. */
static package
bf_mysql_next_row(Var arglist, Byte next, void *vdata, Objid progr)
{
    Objid oid = arglist.v.list[1].v.obj;
    free_var(arglist);
    if (!db->is_wizard(progr))
        return make_error_pack(E_PERM);

    MysqlConn *c;
    enum error e = usable_connection(oid, &c);
    if (e != E_NONE)
        return connection_error(e);

    if (c->current.res && c->row_index < c->current.rows) {
        Var row;

        if (!row_value(c->current, options_for_thread(c), &row))
            return make_raise_pack(E_QUOTA, "Row too large", var_ref(zero));
        if (++c->row_index >= c->current.rows)
            free_outcome(c->current);
        return make_var_pack(row);
    }
    free_outcome(c->current);
    if (c->pending.empty())
        return make_var_pack(Var::new_int(0));

    MysqlOutcome o = c->pending.front();
    Var r = outcome_value(o);

    c->pending.pop_front();
    if (o.res && o.rows > 0) {
        c->current = o;
        c->row_index = 0;
    } else
        free_outcome(o);
    return make_var_pack(r);
}

/* mysql_field_names(OBJ conn) => LIST of the current result's column
 * names, or E_NONE if there is no current result. */
static package
bf_mysql_fields(Var arglist, Byte next, void *vdata, Objid progr)
{
    Objid oid = arglist.v.list[1].v.obj;
    free_var(arglist);
    if (!db->is_wizard(progr))
        return make_error_pack(E_PERM);

    MysqlConn *c;
    enum error e = usable_connection(oid, &c);
    if (e != E_NONE)
        return connection_error(e);
    if (!c->current.res)
        return make_var_pack(err_none());

    Var r = new_list(c->current.columns.size());
    for (size_t i = 0; i < c->current.columns.size(); i++)
        r.v.list[i + 1] = str_dup_to_var(c->current.columns[i].name.c_str());
    return make_var_pack(r);
}

/* mysql_set_options(OBJ conn, MAP options) => MAP of the current options */
static package
bf_mysql_set_options(Var arglist, Byte next, void *vdata, Objid progr)
{
    Objid oid = arglist.v.list[1].v.obj;
    if (!db->is_wizard(progr)) {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }
    /* a thread works with a copy of the options, so this is safe even
     * while one runs */
    MysqlConn *c = find_connection(oid);
    if (c == nullptr) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }
    mapforeach(arglist.v.list[2], compare_options, (void *)&c->options);
    free_var(arglist);
    return make_var_pack(current_mysql_vars(c, 1));
}

/* mysql_status(OBJ conn) => MAP describing the connection */
static package
bf_mysql_status(Var arglist, Byte next, void *vdata, Objid progr)
{
    Objid oid = arglist.v.list[1].v.obj;
    free_var(arglist);
    if (!db->is_wizard(progr))
        return make_error_pack(E_PERM);
    MysqlConn *c = find_connection(oid);
    if (c == nullptr)
        return make_error_pack(E_INVARG);
    if (!c->connected)
        return connection_error(E_PERM);       /* still connecting */
    return make_var_pack(current_mysql_vars(c, 0));
}

/* mysql_connections() => LIST of open connection ids */
static package
bf_mysql_connections(Var arglist, Byte next, void *vdata, Objid progr)
{
    free_var(arglist);
    if (!db->is_wizard(progr))
        return make_error_pack(E_PERM);
    Var r = new_list(sql_connections.size());
    int count = 0;
    for (auto &kv : sql_connections)
        r.v.list[++count] = Var::new_obj(kv.first);
    return make_var_pack(r);
}

/* mysql_close(OBJ conn) => 1 if a connection was closed, else 0 */
static package
bf_mysql_close(Var arglist, Byte next, void *vdata, Objid progr)
{
    Objid oid = arglist.v.list[1].v.obj;
    free_var(arglist);
    if (!db->is_wizard(progr))
        return make_error_pack(E_PERM);
    MysqlConn *c = find_connection(oid);
    if (c == nullptr)
        return make_var_pack(Var::new_int(0));
    if (c->busy.load() > 0)
        return connection_error(E_PERM);
    drop_connection(c);
    return make_var_pack(Var::new_int(1));
}

/* mysql_escape_string(STR text) or mysql_escape_string(OBJ conn, STR text)
 * => text escaped for use in a query, using the connection's character
 * set if one is given. */
static package
bf_mysql_escape_str(Var arglist, Byte next, void *vdata, Objid progr)
{
    MysqlConn *c = nullptr;
    Str string;

    if (arglist.v.list[0].v.num == 2) {
        if (arglist.v.list[1].type != TYPE_OBJ) {
            free_var(arglist);
            return make_error_pack(E_TYPE);
        }
        c = find_connection(arglist.v.list[1].v.obj);
        if (c == nullptr || !c->connected) {
            free_var(arglist);
            return make_error_pack(E_INVARG);
        }
        string = arglist.v.list[2].v.str;
    } else {
        if (arglist.v.list[1].type != TYPE_STR) {
            free_var(arglist);
            return make_error_pack(E_TYPE);
        }
        string = arglist.v.list[1].v.str;
    }

    /* the worst case is every character escaped */
    std::string buf(string.bytes() * 2 + 1, '\0');
    unsigned long len = c ? mysql_real_escape_string(c->conn, &buf[0], string.data(), string.bytes())
                          : mysql_escape_string(&buf[0], string.data(), string.bytes());
    Var r;

    if (len == (unsigned long) -1)
        len = 0;
    r.type = TYPE_STR;
    r.v.str = str_new(buf.data(), len);
    free_var(arglist);
    return make_var_pack(r);
}

/* mysql_ping(OBJ conn) => 1 if the connection is up, 2 if it is up and
 * a result is being read (or a thread is using it), or 0 (the connection
 * is then closed). */
static package
bf_mysql_ping(Var arglist, Byte next, void *vdata, Objid progr)
{
    Objid oid = arglist.v.list[1].v.obj;
    free_var(arglist);
    if (!db->is_wizard(progr))
        return make_error_pack(E_PERM);
    MysqlConn *c = find_connection(oid);
    if (c == nullptr)
        return make_var_pack(Var::new_int(0));
    if (c->busy.load() > 0 || !c->connected)
        return make_var_pack(Var::new_int(2));

    MysqlJob *job = new MysqlJob;

    job->c = c;
    return start_thread(mysql_ping_thread, job);
}

void
register_mysql(void)
{
    /* The client library must be set up before anything else uses it
     * (mysql_escape_string() without a connection included), and before
     * there are other threads. */
    if (mysql_library_init(0, nullptr, nullptr) != 0)
        errlog("MYSQL: Cannot initialize the client library\n");

    register_function("mysql_connect", 5, 6, bf_mysql_connect,
                      TYPE_STR, TYPE_INT, TYPE_STR, TYPE_STR, TYPE_STR, TYPE_OBJ);
    register_function("mysql_close", 1, 1, bf_mysql_close, TYPE_OBJ);
    register_function("mysql_status", 1, 1, bf_mysql_status, TYPE_OBJ);
    register_function("mysql_query", 2, 3, bf_mysql_query, TYPE_OBJ, TYPE_STR, TYPE_ANY);
    register_function("mysql_execute", 2, 3, bf_mysql_execute, TYPE_OBJ, TYPE_STR, TYPE_ANY);
    register_function("mysql_connections", 0, 0, bf_mysql_connections);
    register_function("mysql_next_row", 1, 1, bf_mysql_next_row, TYPE_OBJ);
    register_function("mysql_ping", 1, 1, bf_mysql_ping, TYPE_OBJ);
    register_function("mysql_field_names", 1, 1, bf_mysql_fields, TYPE_OBJ);
    register_function("mysql_set_options", 2, 2, bf_mysql_set_options, TYPE_OBJ, TYPE_MAP);
    register_function("mysql_escape_string", 1, 2, bf_mysql_escape_str, TYPE_ANY, TYPE_STR);
}

#else /* MYSQL_FOUND */
void register_mysql(void) { }
#endif /* MYSQL_FOUND */
