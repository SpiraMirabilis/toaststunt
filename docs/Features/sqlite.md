# SQLite client built-ins

MOO code can keep data in SQLite databases of its own, in the FileIO directory (`files/`). (This has nothing to do with the server's own database, which can also be kept in SQLite; see [database.md](database.md).) The functions are for wizards only. `sqlite_query()`, `sqlite_execute()`, `sqlite_prepare()` and `sqlite_next_row()` run in a background thread, unless threading is off for the task; the others return at once.

| Function | Result |
|---|---|
| `sqlite_open(path [, options [, mode]])` | A handle. `path` is in `files/`, or `":memory:"`. The `options` are the flags below (default 6). The `mode` is `"rwc"` (the default: read, write, and create the file if there is none), `"rw"` or `"ro"`. |
| `sqlite_close(handle)` | E_PERM while a worker thread or a cursor is using the handle. |
| `sqlite_handles()` | The open handles. |
| `sqlite_info(handle)`, `sqlite_status(handle)` | A map: `path`, `mode`, the three options, `locks`, `cursors`, `changes`, `total_changes` and `last_insert_rowid`. |
| `sqlite_query(handle, sql [, headers])` | All the rows of one or more statements, through SQLite's text interface: values are guessed from their text (with `SQLITE_PARSE_TYPES`). With `headers` each value is `{column name, value}`. |
| `sqlite_execute(handle, sql, params)` | All the rows of one statement, with values by their SQLite type. `params` is a list (by position, `?`) or a map (by name, `:name`, `@name` or `$name`; the key may leave out the prefix). |
| `sqlite_prepare(handle, sql [, params])` | A cursor for one statement, to read a row at a time. |
| `sqlite_next_row(cursor)` | The next row as a list, or 0 after the last one. The cursor is finalized after the last row and after an error. |
| `sqlite_column_names(cursor)` | The names of the result's columns. |
| `sqlite_finalize(cursor)` | Finalizes a cursor before its last row. |
| `sqlite_delete(path)` | Deletes a database that is not open, with SQLite's `-wal`, `-shm` and `-journal` files. |
| `sqlite_last_insert_row_id(handle)`, `sqlite_limit(handle, category, value)`, `sqlite_interrupt(handle)` | As SQLite's functions of those names. `sqlite_interrupt()` stops a statement running in a worker thread. |

The options of a handle:

| Option | Meaning |
|---|---|
| `SQLITE_PARSE_TYPES` (2) | Values come back as the MOO type that fits; without it every value but NULL is a string. |
| `SQLITE_PARSE_OBJECTS` (4) | Text such as `"#123"` comes back as an object. |
| `SQLITE_SANITIZE_STRINGS` (8) | Newlines in strings come back as tabs. |

## Values

Parameters are bound, never put into the SQL text. An integer, a float, a string (TEXT), bytes (a BLOB), a boolean (1 or 0) and E_NONE (NULL) go in as themselves. An object goes in as the text `"#123"`, which `SQLITE_PARSE_OBJECTS` reads back. Any other value raises E_TYPE, and so does `params` that is not a list or a map. A parameter that is not given is NULL.

`sqlite_execute()` and `sqlite_next_row()` give each value by its SQLite type: an INTEGER is an integer, a REAL a float, TEXT a string (bytes if it is not UTF-8), a BLOB bytes and NULL E_NONE. `sqlite_query()` only sees text; there NULL is E_NONE too.

## Errors

An SQL error, including a parameter the statement has no place for, is returned as SQLite's message, a string, as `sqlite_query()` and `sqlite_execute()` always did. A result larger than `$server_options.max_list_value_bytes`, or with a string longer than `max_string_concat`, is returned as `"Result too large"`.

The server's own database and the files next to it cannot be opened or deleted, under any name: a symbolic link does not help (E_PERM). ATTACH, DETACH and VACUUM INTO are refused, as they would reach files outside the FileIO directory. A statement that runs in the task itself (with threading off) stops when the task runs out of seconds.
