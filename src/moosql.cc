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
 * counting down from #-2); mysql_query() runs a query and mysql_next_row()
 * fetches its rows one at a time.  All calls are synchronous and are
 * restricted to wizards.
 */

#include "config.h"
#include "options.h"

#ifdef MYSQL_FOUND

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <map>

#include <mysql.h>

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
#include "utils.h"

#if !defined(MYSQL_VERSION_ID) || MYSQL_VERSION_ID < 32224
#define mysql_field_count mysql_num_fields
#endif

typedef enum {
    MODE_KEY_VALUE_PAIR, MODE_VALUE_LIST
} row_mode;

struct MYSQL_CONN {
    time_t connect_time;
    time_t last_query_time;
    int active;
    int inQuery;
    int numRows;
    int port;
    Objid id;
    char server[MOOSQL_STRING_LEN];
    char username[MOOSQL_STRING_LEN];
    char database[MOOSQL_STRING_LEN];
    char *field_names[MOOSQL_MAX_FIELDS];
    enum enum_field_types field_types[MOOSQL_MAX_FIELDS];
    int field_names_len;
    unsigned int field_flags[MOOSQL_MAX_FIELDS];
    int auto_json;
    row_mode row_type;
    int json_embedded_types;
    int convert_types;

    MYSQL_RES *result;
    MYSQL *conn;
};

extern int parse_float(const char *, double *);  /* from numbers.cc */

static std::map<Objid, MYSQL_CONN *> sql_connections;
static Objid next_mysql_connection = NOTHING - 1;

static void do_mysql_disconnect(MYSQL_CONN *conn);
static bool connection_alive(MYSQL_CONN *wrapper);

static Var
err_none(void)
{
    Var v;
    v.type = TYPE_ERR;
    v.v.err = E_NONE;
    return v;
}

static MYSQL_CONN *
resolve_mysql_connection(Objid id)
{
    auto it = sql_connections.find(id);
    return it == sql_connections.end() ? nullptr : it->second;
}

static MYSQL_CONN *
new_sql_conn(Objid cid)
{
    int max_conn = server_int_option("max_mysql_connections", MOOSQL_MAX_CON);

    MYSQL_CONN *w = resolve_mysql_connection(cid);
    if (w != nullptr) {
        if (!connection_alive(w))
            do_mysql_disconnect(w);
        else
            return w;
    }

    if (max_conn <= (int)sql_connections.size())
        return nullptr;

    MYSQL_CONN *wrapper = (MYSQL_CONN *)calloc(1, sizeof(MYSQL_CONN));
    wrapper->id = cid;
    sql_connections[cid] = wrapper;
    return wrapper;
}

static void
destroy_sql_conn(MYSQL_CONN *wrapper)
{
    sql_connections.erase(wrapper->id);
    free(wrapper);
}

/* The LambdaMOO text database format cannot hold newlines in strings,
 * so they are replaced with MOOSQL_SANITIZED_NEWLINE.  Returns a new
 * malloc()ed copy. */
static char *
sanitized_copy(const char *string)
{
    char *copy = strdup(string);
    for (char *p = copy; *p; p++)
        if (*p == '\n')
            *p = MOOSQL_SANITIZED_NEWLINE;
    return copy;
}

static Var
sanitized_str(const char *string)
{
    char *copy = sanitized_copy(string);
    Var v = str_dup_to_var(copy);
    free(copy);
    return v;
}

static int
do_mysql_connect(MYSQL_CONN *wrapper, const char *host_name, const char *user_name,
                 const char *password, const char *db_name, unsigned int port_num,
                 const char *socket_name, unsigned int flags, char *error_string)
{
    MYSQL *conn = mysql_init(nullptr);
    if (conn == nullptr) {
        snprintf(error_string, MOOSQL_ERROR_LEN, "mysql_init failed");
        destroy_sql_conn(wrapper);
        return 0;
    }
    if (mysql_real_connect(conn, host_name, user_name, password,
                           db_name, port_num, socket_name, flags) == nullptr) {
        snprintf(error_string, MOOSQL_ERROR_LEN, "Error %u (%s)",
                 mysql_errno(conn), mysql_error(conn));
        mysql_close(conn);
        destroy_sql_conn(wrapper);
        return 0;
    }
    wrapper->active = 1;
    wrapper->port = port_num;
    wrapper->connect_time = time(nullptr);
    wrapper->last_query_time = time(nullptr);
    wrapper->json_embedded_types = 1;
    wrapper->auto_json = 0;
    wrapper->inQuery = -1;
    wrapper->numRows = 0;
    wrapper->row_type = MODE_KEY_VALUE_PAIR;
    wrapper->convert_types = 1;
    snprintf(wrapper->server, MOOSQL_STRING_LEN, "%s", host_name);
    snprintf(wrapper->username, MOOSQL_STRING_LEN, "%s", user_name);
    snprintf(wrapper->database, MOOSQL_STRING_LEN, "%s", db_name);
    wrapper->conn = conn;
    next_mysql_connection--;

    return 1;
}

static void
clear_field_names(MYSQL_CONN *wrapper)
{
    for (int i = 0; i < wrapper->field_names_len; i++) {
        free(wrapper->field_names[i]);
        wrapper->field_names[i] = nullptr;
        wrapper->field_types[i] = static_cast<enum_field_types>(0);
        wrapper->field_flags[i] = 0;
    }
    wrapper->field_names_len = 0;
}

/* Tear down a connection and free its wrapper. */
static void
do_mysql_disconnect(MYSQL_CONN *wrapper)
{
    clear_field_names(wrapper);
    if (wrapper->result != nullptr) {
        mysql_free_result(wrapper->result);
        wrapper->result = nullptr;
    }
    wrapper->active = 0;
    if (wrapper->conn)
        mysql_close(wrapper->conn);
    wrapper->conn = nullptr;
    destroy_sql_conn(wrapper);
}

/* A field can only be fetched once, so the names, flags and types of
 * each column are saved when the query is made, and freed after the
 * last row is fetched. */
static void
assign_field_names(MYSQL_CONN *wrapper)
{
    for (int i = 0; i < wrapper->field_names_len; i++) {
        MYSQL_FIELD *field = mysql_fetch_field(wrapper->result);
        wrapper->field_names[i] = strdup(field->name);
        wrapper->field_types[i] = field->type;
        wrapper->field_flags[i] = field->flags;
    }
}

static char *
escape_string(MYSQL_CONN *wrapper, const char *start, size_t len)
{
    /* the worst case is every character escaped, plus a NUL */
    char *buf = (char *)calloc(len * 2 + 1, 1);
    if (wrapper == nullptr)
        mysql_escape_string(buf, start, len);
    else
        mysql_real_escape_string(wrapper->conn, buf, start, len);
    return buf;
}

/* Convert column `i' of `row' to a MOO value, according to its field
 * type.  A text or blob column is parsed as JSON first when auto-json
 * is on; if that fails it is returned as a string. */
static Var
produce_row_value(MYSQL_CONN *wrapper, const MYSQL_ROW row, int i)
{
    const char *str = (const char *)row[i];
    unsigned int flg = wrapper->field_flags[i];
    int type = wrapper->field_types[i];

    if (str == nullptr)
        return str_dup_to_var("");

    if ((flg & NUM_FLAG) && wrapper->convert_types) {
        if (type == MYSQL_TYPE_FLOAT || type == MYSQL_TYPE_DOUBLE
                || type == MYSQL_TYPE_DECIMAL || type == MYSQL_TYPE_NEWDECIMAL) {
            double d;
            if (parse_float(str, &d))
                return Var::new_float(d);
            return sanitized_str(str);
        }
        /* integers that do not fit in a MOO integer become floats,
         * as parse_json() does */
        char *end;
        errno = 0;
        long long n = strtoll(str, &end, 10);
        if (end != str && *end == '\0' && errno == 0
                && n >= MININT && n <= MAXINT)
            return Var::new_int((Num)n);
        double d;
        if (parse_float(str, &d))
            return Var::new_float(d);
        return sanitized_str(str);
    }

    char *clean = sanitized_copy(str);
    Var v;
    if (wrapper->auto_json && type == MYSQL_TYPE_BLOB
            && json_parse_string(clean, strlen(clean), wrapper->json_embedded_types,
                                 server_int_option("json_max_parse_depth", JSON_MAX_PARSE_DEPTH),
                                 1, &v)) {
        free(clean);
        return v;
    }
    v = str_dup_to_var(clean);
    free(clean);
    return v;
}

static Var
process_row_list(MYSQL_CONN *wrapper, const MYSQL_ROW row)
{
    Var r = new_list(wrapper->field_names_len);
    for (int i = 0; i < wrapper->field_names_len; i++)
        r.v.list[i + 1] = produce_row_value(wrapper, row, i);
    return r;
}

static Var
process_row_map(MYSQL_CONN *wrapper, const MYSQL_ROW row)
{
    Var ret = new_map();
    for (int i = 0; i < wrapper->field_names_len; i++) {
        Var key = str_dup_to_var(wrapper->field_names[i]);
        ret = mapinsert(ret, key, produce_row_value(wrapper, row, i));
    }
    return ret;
}

static int
process_mysql_query(MYSQL_CONN *conn, char *res_string)
{
    MYSQL_RES *res_set = mysql_store_result(conn->conn);
    if (res_set == nullptr) {
        /* either an error, or a query with no result set */
        if (mysql_field_count(conn->conn) > 0)
            snprintf(res_string, MOOSQL_ERROR_LEN, "Error processing SQL result set");
        else
            snprintf(res_string, MOOSQL_ERROR_LEN, "%lu rows affected.",
                     (unsigned long)mysql_affected_rows(conn->conn));
        return 0;
    }
    conn->result = res_set;
    return 1;
}

static int
mysql_connection_status(MYSQL_CONN *wrapper)
{
    if (wrapper == nullptr || wrapper->conn == nullptr)
        return 0;
    return connection_alive(wrapper);
}

static bool
str_is(Var v, const char *s)
{
    return v.type == TYPE_STR && !str_cmp(v.v.str, s);
}

/* mapforeach() callback that sets connection options. */
static int
compare_options(Var key, Var value, void *sptr, int first)
{
    MYSQL_CONN *wrapper = (MYSQL_CONN *)sptr;
    if (str_is(key, "auto-json")) {
        if (str_is(value, "yes"))
            wrapper->auto_json = 1;
        else if (str_is(value, "no"))
            wrapper->auto_json = 0;
    } else if (str_is(key, "json-mode")) {
        if (str_is(value, "embedded-types"))
            wrapper->json_embedded_types = 1;
        else if (str_is(value, "common-subset"))
            wrapper->json_embedded_types = 0;
    } else if (str_is(key, "row-type")) {
        if (str_is(value, "key-value-pair"))
            wrapper->row_type = MODE_KEY_VALUE_PAIR;
        else if (str_is(value, "value-list"))
            wrapper->row_type = MODE_VALUE_LIST;
    } else if (str_is(key, "convert-types")) {
        if (str_is(value, "yes"))
            wrapper->convert_types = 1;
        else if (str_is(value, "no"))
            wrapper->convert_types = 0;
    }
    return 0;
}

/* Whether the server is still there.  A ping is a command, so it
 * cannot be sent while a multi-statement query still has results
 * waiting to be read; the connection is in use then, so it is alive. */
static bool
connection_alive(MYSQL_CONN *wrapper)
{
    if (mysql_more_results(wrapper->conn))
        return true;
    return mysql_ping(wrapper->conn) == 0;
}

/* Discard results left over from an earlier multi-statement query. */
static void
discard_pending_results(MYSQL_CONN *wrapper)
{
    while (mysql_more_results(wrapper->conn) && mysql_next_result(wrapper->conn) == 0) {
        MYSQL_RES *res = mysql_store_result(wrapper->conn);
        if (res)
            mysql_free_result(res);
    }
}

/* Look up a live connection for a built-in.  Returns nullptr (after
 * dropping a dead connection) if there is none. */
static MYSQL_CONN *
live_connection(Objid oid)
{
    MYSQL_CONN *wrapper = resolve_mysql_connection(oid);
    if (wrapper == nullptr || wrapper->conn == nullptr || wrapper->active == 0)
        return nullptr;
    if (!connection_alive(wrapper)) {
        do_mysql_disconnect(wrapper);
        return nullptr;
    }
    return wrapper;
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
    MYSQL_CONN *wrapper = live_connection(oid);
    if (wrapper == nullptr)
        return make_error_pack(E_INVARG);

    if (wrapper->field_names_len == 0)
        return make_var_pack(err_none());

    Var r = new_list(wrapper->field_names_len);
    for (int i = 1; i <= wrapper->field_names_len; i++)
        r.v.list[i] = str_dup_to_var(wrapper->field_names[i - 1]);
    return make_var_pack(r);
}

static Var
current_mysql_vars(MYSQL_CONN *wrapper, int only_options)
{
    Var r = new_map();
    r = mapinsert(r, str_dup_to_var("hostname"), str_dup_to_var(wrapper->server));
    r = mapinsert(r, str_dup_to_var("port"),
                  wrapper->port == 0 ? str_dup_to_var("default") : Var::new_int(wrapper->port));
    r = mapinsert(r, str_dup_to_var("username"), str_dup_to_var(wrapper->username));
    r = mapinsert(r, str_dup_to_var("database"), str_dup_to_var(wrapper->database));
    r = mapinsert(r, str_dup_to_var("auto-json"),
                  str_dup_to_var(wrapper->auto_json ? "yes" : "no"));
    r = mapinsert(r, str_dup_to_var("row-type"),
                  str_dup_to_var(wrapper->row_type == MODE_VALUE_LIST ? "value-list" : "key-value-pair"));
    r = mapinsert(r, str_dup_to_var("json-mode"),
                  str_dup_to_var(wrapper->json_embedded_types ? "embedded-types" : "common-subset"));
    r = mapinsert(r, str_dup_to_var("convert-types"),
                  str_dup_to_var(wrapper->convert_types ? "yes" : "no"));

    if (!only_options) {
        r = mapinsert(r, str_dup_to_var("connect_time"), Var::new_int(wrapper->connect_time));
        r = mapinsert(r, str_dup_to_var("last_query_time"), Var::new_int(wrapper->last_query_time));
        r = mapinsert(r, str_dup_to_var("server_version"),
                      Var::new_int(mysql_get_server_version(wrapper->conn)));
    }
    return r;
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
    MYSQL_CONN *wrapper = live_connection(oid);
    if (wrapper == nullptr) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }
    mapforeach(arglist.v.list[2], compare_options, (void *)wrapper);
    free_var(arglist);
    return make_var_pack(current_mysql_vars(wrapper, 1));
}

/* mysql_status(OBJ conn) => MAP describing the connection */
static package
bf_mysql_status(Var arglist, Byte next, void *vdata, Objid progr)
{
    Objid oid = arglist.v.list[1].v.obj;
    free_var(arglist);
    if (!db->is_wizard(progr))
        return make_error_pack(E_PERM);
    MYSQL_CONN *wrapper = live_connection(oid);
    if (wrapper == nullptr)
        return make_error_pack(E_INVARG);
    return make_var_pack(current_mysql_vars(wrapper, 0));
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
    MYSQL_CONN *wrapper = resolve_mysql_connection(oid);
    if (wrapper == nullptr)
        return make_var_pack(Var::new_int(0));
    /* always tear down, even if the server already dropped the link */
    do_mysql_disconnect(wrapper);
    return make_var_pack(Var::new_int(1));
}

static int
finish_result(MYSQL_CONN *wrapper)
{
    if (wrapper->result == nullptr)
        return 0;
    mysql_free_result(wrapper->result);
    wrapper->result = nullptr;
    clear_field_names(wrapper);
    wrapper->inQuery = -1;
    wrapper->numRows = 0;
    return 1;
}

static package
next_sql_result(MYSQL_CONN *wrapper)
{
    char error_string[MOOSQL_ERROR_LEN];
    int ok = process_mysql_query(wrapper, error_string);
    if (wrapper->result == nullptr || !ok) {
        finish_result(wrapper);
        return make_var_pack(str_dup_to_var(error_string));
    }

    unsigned int num_fields = mysql_num_fields(wrapper->result);
    if (num_fields > MOOSQL_MAX_FIELDS) {
        finish_result(wrapper);
        snprintf(error_string, MOOSQL_ERROR_LEN,
                 "ERR: query returned %u columns; the maximum is %d",
                 num_fields, MOOSQL_MAX_FIELDS);
        return make_var_pack(str_dup_to_var(error_string));
    }
    wrapper->field_names_len = num_fields;
    assign_field_names(wrapper);
    int num_rows = mysql_num_rows(wrapper->result);
    if (num_rows < 1) {
        finish_result(wrapper);
        return make_var_pack(err_none());
    }
    wrapper->inQuery = 0;
    wrapper->numRows = num_rows;
    return make_var_pack(Var::new_int(num_rows));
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

    MYSQL_CONN *wrapper = live_connection(oid);
    if (wrapper == nullptr)
        return make_error_pack(E_INVARG);

    MYSQL_ROW row;
    if (wrapper->result == nullptr) {
        if (mysql_more_results(wrapper->conn)) {
            mysql_next_result(wrapper->conn);
            return next_sql_result(wrapper);
        }
        row = nullptr;
    } else
        row = mysql_fetch_row(wrapper->result);

    if (row == nullptr) {
        finish_result(wrapper);
        return make_var_pack(Var::new_int(0));
    }

    Var r = wrapper->row_type == MODE_VALUE_LIST
            ? process_row_list(wrapper, row)
            : process_row_map(wrapper, row);
    wrapper->inQuery++;
    if (wrapper->inQuery >= wrapper->numRows)
        finish_result(wrapper);
    return make_var_pack(r);
}

/* mysql_query(OBJ conn, STR query) => the number of rows in the result,
 * E_NONE if the result is empty, or a STR describing the outcome of a
 * statement with no result set (or "ERR: ..." on error). */
static package
bf_mysql_query(Var arglist, Byte next, void *vdata, Objid progr)
{
    if (!db->is_wizard(progr)) {
        free_var(arglist);
        return make_error_pack(E_PERM);
    }
    Objid oid = arglist.v.list[1].v.obj;
    MYSQL_CONN *wrapper = resolve_mysql_connection(oid);

    if (wrapper == nullptr || wrapper->conn == nullptr || wrapper->active == 0) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }
    /* a result from an earlier query is still being read */
    if (wrapper->result != nullptr) {
        free_var(arglist);
        return make_error_pack(E_QUOTA);
    }
    discard_pending_results(wrapper);
    if (mysql_ping(wrapper->conn) != 0) {
        do_mysql_disconnect(wrapper);
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }

    Str query = arglist.v.list[2].v.str;
    int failed = mysql_real_query(wrapper->conn, query.data(), query.bytes()) != 0;
    free_var(arglist);
    if (failed) {
        char error_string[MOOSQL_ERROR_LEN];
        snprintf(error_string, MOOSQL_ERROR_LEN, "ERR: %s", mysql_error(wrapper->conn));
        return make_var_pack(str_dup_to_var(error_string));
    }
    wrapper->last_query_time = time(nullptr);
    return next_sql_result(wrapper);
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
    Objid cid = next_mysql_connection - 1;
    const char *hostname = str_c_text(arglist.v.list[1].v.str);
    const int port = arglist.v.list[2].v.num;
    const char *username = str_c_text(arglist.v.list[3].v.str);
    const char *password = str_c_text(arglist.v.list[4].v.str);
    const char *dbname = str_c_text(arglist.v.list[5].v.str);
    if (!hostname || !username || !password || !dbname) {
        free_var(arglist);
        return make_error_pack(E_INVARG);
    }
    if (arglist.v.list[0].v.num == 6)
        cid = arglist.v.list[6].v.obj;

    MYSQL_CONN *wrapper = new_sql_conn(cid);
    if (wrapper == nullptr) {
        free_var(arglist);
        return make_error_pack(E_QUOTA);
    }
    char error_string[MOOSQL_ERROR_LEN];
    int connected = do_mysql_connect(wrapper, hostname, username, password, dbname,
                                     port, nullptr, CLIENT_MULTI_STATEMENTS, error_string);
    free_var(arglist);
    /* on failure, do_mysql_connect() frees wrapper */
    if (!connected)
        return make_var_pack(str_dup_to_var(error_string));

    /* $server_options.default_mysql_options may hold a MAP of options */
    Var serv_opts = get_system_property("server_options");
    if (serv_opts.type == TYPE_OBJ && db->valid(serv_opts.v.obj)) {
        Var value;
        if (db->find_property(serv_opts, "default_mysql_options", &value)) {
            if (value.type == TYPE_MAP)
                mapforeach(value, compare_options, (void *)wrapper);
            free_var(value);
        }
    }
    free_var(serv_opts);
    return make_var_pack(Var::new_obj(wrapper->id));
#else
    free_var(arglist);
    return make_error_pack(E_PERM);
#endif
}

/* mysql_escape_string(STR text) or mysql_escape_string(OBJ conn, STR text)
 * => text escaped for use in a query, using the connection's character
 * set if one is given. */
static package
bf_mysql_escape_str(Var arglist, Byte next, void *vdata, Objid progr)
{
    MYSQL_CONN *wrapper = nullptr;
    Str string;
    if (arglist.v.list[0].v.num == 2) {
        if (arglist.v.list[1].type != TYPE_OBJ) {
            free_var(arglist);
            return make_error_pack(E_TYPE);
        }
        wrapper = live_connection(arglist.v.list[1].v.obj);
        if (wrapper == nullptr) {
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

    char *escaped = escape_string(wrapper, string.data(), string.bytes());
    Var r = str_dup_to_var(escaped);
    free(escaped);
    free_var(arglist);
    return make_var_pack(r);
}

/* mysql_ping(OBJ conn) => 1 if the connection is up, 2 if it is up and
 * a result is being read, or 0. */
static package
bf_mysql_ping(Var arglist, Byte next, void *vdata, Objid progr)
{
    Objid oid = arglist.v.list[1].v.obj;
    free_var(arglist);
    if (!db->is_wizard(progr))
        return make_error_pack(E_PERM);
    MYSQL_CONN *wrapper = resolve_mysql_connection(oid);
    int status = mysql_connection_status(wrapper);
    if (status && wrapper->inQuery != -1)
        status = 2;
    return make_var_pack(Var::new_int(status));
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
    register_function("mysql_query", 2, 2, bf_mysql_query, TYPE_OBJ, TYPE_STR);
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
