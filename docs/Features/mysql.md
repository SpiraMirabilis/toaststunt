# MySQL / MariaDB built-ins

The `mysql_*()` built-ins are compiled in when CMake finds a MySQL or
MariaDB client library (`libmysqlclient-dev` or `libmariadb-dev`). Pass
`-DWITH_MYSQL=OFF` to leave them out.

All of them except `mysql_escape_string()` are wizard-only and raise
`E_PERM` otherwise. `mysql_connect()`, `mysql_query()`, `mysql_execute()`
and `mysql_ping()` talk to the server, so they run in a background thread
like `sqlite_query()`. The task waits and the server goes on with others,
unless threading is off for the task (`set_thread_mode(0)`). The other
built-ins work on what the client already has and return at once. A query
reads every result of every statement it sends before it returns, so
`mysql_next_row()` never waits for the server.

A connection is named by an object number. By default this is a negative
number counting down from `#-2`. One task at a time can use a connection:
while a thread works on it, the built-ins that would touch it raise
`E_PERM`. When a call finds that the server has gone away, it returns the
error and the connection is closed; later calls raise `E_INVARG`.

| Built-in | Returns |
|---|---|
| `mysql_connect(STR host, INT port, STR user, STR password, STR database [, OBJ id])` | The connection's id, or a STR describing why the connection failed. `id` names the connection; an existing connection with that id is returned as it is. Raises `E_QUOTA` past `$server_options.max_mysql_connections` (default 10), and `E_PERM` if outbound network connections are disabled. |
| `mysql_query(OBJ conn, STR query [, LIST params])` | The number of rows in the result, `E_NONE` for an empty result, `"N rows affected."` for a statement with no result set, or `"ERR: ..."` on error. Several statements may be sent at once. Raises `E_QUOTA` while an earlier result is still being read. |
| `mysql_next_row(OBJ conn)` | The next row of the current result, as a MAP of column name → value or a LIST of values (see `row-type`), or `0` when there are no more rows. After the last row of one statement's result, it moves on to the next statement and returns as `mysql_query()` would. |
| `mysql_execute(OBJ conn, STR query [, LIST params])` | Every row of the result of the last statement, as a LIST of rows. For a statement with no result set, the number of rows it affected. If a statement fails, its error message (a STR). The rows of an earlier `mysql_query()` stay readable. |
| `mysql_field_names(OBJ conn)` | The current result's column names, or `E_NONE`. |
| `mysql_set_options(OBJ conn, MAP options)` | Sets options and returns the current options. |
| `mysql_status(OBJ conn)` | A MAP of the options plus `hostname`, `port`, `username`, `database`, `connect_time`, `last_query_time`, `server_version`, `busy` (1 while a thread uses the connection) and, when it is not busy, `last_insert_id`. |
| `mysql_ping(OBJ conn)` | `1` if the connection is up, `2` if it is up and a result is being read (or a thread is using it), `0` otherwise (the connection is then closed). |
| `mysql_close(OBJ conn)` | `1` if a connection was closed, `0` if there was none. |
| `mysql_connections()` | A LIST of open connection ids. |
| `mysql_escape_string([OBJ conn,] STR text)` | `text` escaped for use inside a quoted SQL string, using the connection's character set if one is given. |

## Parameters

With `params`, each `?` in the query (outside string literals, quoted
names and comments) is replaced by the SQL literal for the next value, so
values never become SQL text:

| Value | Literal |
|---|---|
| INT, OBJ (its number) | the number |
| FLOAT (finite) | the number, as a DOUBLE |
| STR | a quoted string, escaped in the connection's character set |
| BYTES | `X'...'` |
| BOOL | `1` or `0` |
| `E_NONE` | `NULL` |

Any other value raises `E_TYPE`. A number of values that does not match
the number of `?`s raises `E_INVARG`.

```
mysql_execute(conn, "INSERT INTO notes (who, text) VALUES (?, ?)", {player, text});
mysql_execute(conn, "SELECT text FROM notes WHERE who = ?", {player});
```

## Results

Connections use UTF-8 (`utf8mb4`). A text column comes back as a STR,
newlines and all (or as BYTES if what the server sends is not UTF-8). A
binary column (BLOB, BINARY, VARBINARY, BIT) comes back as BYTES, and SQL
`NULL` as `E_NONE`. With `convert-types`, numeric columns come back as
INTs or FLOATs.

## Options

Options are set per connection with `mysql_set_options()`. A MAP in
`$server_options.default_mysql_options` is applied to each new connection.

| Option | Values | Default |
|---|---|---|
| `row-type` | `"key-value-pair"` (MAP rows), `"value-list"` (LIST rows) | `"key-value-pair"` |
| `convert-types` | `"yes"`: numeric columns become INT or FLOAT (an integer too large for a MOO INT becomes a FLOAT); `"no"`: they come back as STRs | `"yes"` |
| `auto-json` | `"yes"`: TEXT, BLOB and JSON columns that hold valid JSON are parsed into MOO values | `"no"` |
| `json-mode` | `"embedded-types"` or `"common-subset"`, as for `parse_json()` | `"embedded-types"` |
| `legacy` | `"yes"`: results as this extension gave them before Unicode strings: `NULL` is `""`, newlines become tabs, and every column is a STR (cut at a NUL) | `"no"` |

Code written for the old results can keep them for every connection with
`$server_options.default_mysql_options = ["legacy" -> "yes"]`.

## Server options

| Option | Meaning | Default |
|---|---|---|
| `max_mysql_connections` | the most connections open at a time | 10 |
| `mysql_connect_timeout` | seconds `mysql_connect()` waits for the server | 10 |
| `mysql_read_timeout`, `mysql_write_timeout` | seconds a call waits for the server to send or take data; 0 for no limit | 0 |

The server cannot ask for the MOO's files (`LOAD DATA LOCAL INFILE` is
refused).

## Tests

`test/tests/test_mysql.rb` checks permissions, unknown connections, escaping
and a failed connect without a server. To also run the tests that need one,
set `MOO_TEST_MYSQL=host:port:user:password:database` (the user needs
`CREATE` and `DROP` on that database).
