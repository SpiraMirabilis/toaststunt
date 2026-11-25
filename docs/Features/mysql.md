# MySQL / MariaDB built-ins

The `mysql_*()` built-ins are compiled in when CMake finds a MySQL or
MariaDB client library (`libmysqlclient-dev` or `libmariadb-dev`). Pass
`-DWITH_MYSQL=OFF` to leave them out.

All of them except `mysql_escape_string()` are wizard-only and raise
`E_PERM` otherwise. They run synchronously in the main thread.

A connection is named by an object number. By default this is a negative
number counting down from `#-2`. A connection whose server has gone away is
closed the next time it is used, and the call raises `E_INVARG`.

| Built-in | Returns |
|---|---|
| `mysql_connect(STR host, INT port, STR user, STR password, STR database [, OBJ id])` | The connection's id, or a STR describing why the connection failed. `id` reuses that id (an existing live connection with that id is returned as is). Raises `E_QUOTA` past `$server_options.max_mysql_connections` (default 10). Raises `E_PERM` if outbound network connections are disabled. |
| `mysql_query(OBJ conn, STR query)` | The number of rows in the result, `E_NONE` for an empty result, `"N rows affected."` for a statement with no result set, or `"ERR: ..."` on error. Several statements may be sent at once. Raises `E_QUOTA` while an earlier result is still being read. |
| `mysql_next_row(OBJ conn)` | The next row, as a MAP of column name → value or a LIST of values (see `row-type`), or `0` when there are no more rows. After the last row of one statement's result, it moves on to the next statement and returns as `mysql_query()` would. |
| `mysql_field_names(OBJ conn)` | The current result's column names, or `E_NONE`. |
| `mysql_set_options(OBJ conn, MAP options)` | Sets options and returns the current options. |
| `mysql_status(OBJ conn)` | A MAP of the options plus `hostname`, `port`, `username`, `database`, `connect_time`, `last_query_time` and `server_version`. |
| `mysql_ping(OBJ conn)` | `1` if the connection is up, `2` if it is up and a result is being read, `0` otherwise. |
| `mysql_close(OBJ conn)` | `1` if a connection was closed, `0` if there was none. |
| `mysql_connections()` | A LIST of open connection ids. |
| `mysql_escape_string([OBJ conn,] STR text)` | `text` escaped for use inside a quoted SQL string, using the connection's character set if one is given. |

## Options

Options are set per connection with `mysql_set_options()`. A MAP in
`$server_options.default_mysql_options` is applied to each new connection.

| Option | Values | Default |
|---|---|---|
| `row-type` | `"key-value-pair"` (MAP rows), `"value-list"` (LIST rows) | `"key-value-pair"` |
| `convert-types` | `"yes"`: numeric columns become INT or FLOAT (an integer too large for a MOO INT becomes a FLOAT); `"no"`: every value is a STR | `"yes"` |
| `auto-json` | `"yes"`: text and blob columns that hold valid JSON are parsed into MOO values | `"no"` |
| `json-mode` | `"embedded-types"` or `"common-subset"`, as for `parse_json()` | `"embedded-types"` |

SQL `NULL` comes back as `""`. Newlines in returned strings are replaced
by tabs. A result may have at most 100 columns.

## Tests

`test/tests/test_mysql.rb` checks permissions, unknown connections, escaping
and a failed connect without a server. To also run the tests that need one,
set `MOO_TEST_MYSQL=host:port:user:password:database` (the user needs
`CREATE` and `DROP` on that database).
