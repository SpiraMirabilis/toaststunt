# Database formats and the SQLite and libmdbx backends

The server can keep its database in four formats:

- **text**, the traditional format;
- **JSONL**, one JSON object per line, for reading and processing with
  other tools;
- **SQLite**, a database file the server works on in place;
- **libmdbx**, likewise, in a memory-mapped key-value store.

All four hold exactly the same thing and behave the same. With SQLite
and libmdbx the server saves only what changed, and the database need
not fit in memory. What is said below under [SQLite](#sqlite) about
saving and memory goes for both; [libmdbx](#libmdbx) says where that one
differs.

This is separate from the `sqlite_*()` built-ins, with which MOO code
keeps data in SQLite databases of its own (see [sqlite.md](sqlite.md)).

## Command line

```
moo [-J|-M|-S|-T] ... input-db output-db [port]
```

The format of the input database is detected. The options choose the
format of the output database:

| Option | Output |
|---|---|
| `-S`, `--sqlite` | SQLite |
| `-M`, `--mdbx` | libmdbx |
| `-T`, `--text` | text |
| `-J`, `--jsonl` | JSONL |

Without an option, an SQLite or libmdbx input is written in its own
format and anything else as text. Any format converts to any other. So:

```
moo -S Minimal.db minimal.sqlite 7777    convert text to SQLite and run
moo minimal.sqlite minimal.sqlite 7777   run on an SQLite database
moo -T minimal.sqlite minimal.db 7777    convert SQLite back to text
moo -M minimal.sqlite minimal.mdbx 7777  convert SQLite to libmdbx and run
```

To convert without starting the server (or running
`#0:server_started()`), use emergency mode and quit:

```
echo quit | moo -e -S Minimal.db minimal.sqlite 0
```

When the input and output are the same SQLite or libmdbx file, the server
works on it in place. Otherwise, if they are in the same format, the
input is first copied to the output (through `output-db.#new#`, renamed
into place once it has been loaded), and the input is left alone: it is
only read, and need not be writable. A text or JSONL input, or a
database of the other of the two, is loaded in full and written out as a
new database, which needs the memory to hold all of it once. An SQLite
or libmdbx output must be a regular file.

The SQLite backend is built when the SQLite library is found, as are the
`sqlite_*()` built-ins. The libmdbx backend is built unless the server
is configured with `-DWITH_MDBX=OFF`: from the copy of libmdbx in
`src/dependencies/mdbx`, or with a system libmdbx if there is one with
the C++ interface of version 0.15 (`-DUSE_SYSTEM_MDBX=OFF` always uses
the copy). A server built without a backend says so and exits when asked
to read or write its databases.

## Text format versions

Stock ToastStunt writes text databases as format version 17. This server
writes a newer version only when the database holds something version 17 cannot
express, so that a database that uses nothing new can still be read by
stock ToastStunt:

| Version | Written when the database has |
|---|---|
| 17 | nothing new: the dump is byte for byte what stock ToastStunt writes |
| 18 | a string with a character outside ASCII, a newline or a NUL; a bytes value; verb code that uses the new string escapes or bytes (see [unicode.md](unicode.md)) |
| 19 | a verb with its source as written (see [verb_source.md](verb_source.md)); a colour value or literal (see [color.md](color.md)) |

Earlier servers refuse versions 18 and 19. A verb keeps its source as
soon as it is programmed, so a database that is edited on this server
soon becomes version 19. With `MOO_KEEP_SOURCE=0` in the environment,
verbs programmed from then on keep no source, so a database with no
source in it stays readable by stock ToastStunt as long as nothing else
needs a newer version.

JSONL and SQLite databases record version 19 in all cases.

## JSONL

A JSONL database starts with a header line,

```
{"t":"header","format":"stunt-jsonl","version":2,"db_version":19,"users":[...]}
```

followed by one line for the queued tasks and other runtime state, one
for each object number (`"t":"object"`, or `"t":"recycled"`), one for
each anonymous object, and `{"t":"end"}`. An object's line holds its
attributes, its verbs (the code as `"code"`, the lines of the rebuilt
listing, or `"source"`, the lines as written), the names of the
properties it defines, and its property values by definer and name.

Values are JSON where JSON has a type for them (integers, strings, lists,
`true` and `false`); the rest are tagged by name: `{"obj":5}`,
`{"err":"E_PERM"}`, `{"float":1.5}`, `{"map":[[key, value], ...]}`,
`{"anon":1}`, `{"b64":"..."}` (bytes), `{"color":"FFFF00"}`, and so on.
A waif is written in full where it first appears and as
`{"waif":{"ref":N}}` after that, so that values that share a waif still
share it when they are read back.

`src/flatfile_db_json.cc` describes the format completely. The runtime
line holds the task queue and connections in the text format.

## SQLite

### Saving

Instead of writing a complete new file at each checkpoint, the server
writes just the changes into the database, in a transaction, from a
background thread:

- Changes are committed at most once per commit interval (1 second, or
  the number of seconds in `MOO_DB_COMMIT_INTERVAL`; 0 commits as
  often as possible). Between tasks, the server takes a snapshot of what
  changed, including the queue of forked and suspended tasks, so each
  commit is a consistent state of the database. The background thread
  writes it while the server carries on. Only one commit is written at a
  time; changes made meanwhile go into the next one. A crash loses only
  the last second or so.
- The server itself spends time in proportion to the number of changed
  objects and properties. Writing takes time in proportion to the size
  of the changed values, since a changed property value is rewritten as a
  whole: appending to a very large list is cheap for the server, but each
  commit still writes the whole list.
- A checkpoint (`dump_database()`, or the periodic checkpoint) starts a
  commit right away, or as soon as the one being written is done. It
  does not fork the server. `#0:checkpoint_started()` and
  `#0:checkpoint_finished()` are called as with a text database.
- Shutdown waits for the last commit and closes the database.
- A panic does not write possibly inconsistent state into the database.
  It writes a text dump to `output-db.PANIC` instead, and leaves the
  database at its last commit.
- `db_disk_size()` returns the size of the SQLite file and its `-wal`
  file.
- A commit that writes for 0.25 seconds or more, takes the server 0.05
  seconds or more, or writes 4 MB or more, is logged with those times.

The database is in WAL mode, so while the server runs there are also
`-wal` and `-shm` files next to it. Copy the database only while the
server is stopped, or use the `sqlite3` tool's `.backup` command.

The environment variables here and below were called `MOO_SQLITE_...`
when SQLite was the only such backend, and the server options
`sqlite_cache_mb` and `sqlite_cache_seconds`. Those names still work,
for both backends, where the new one is not set.

### Memory

Always in memory are every object's name, flags, owner, location,
`last_move`, contents, parents and children; the names of the
properties it defines; its verbs' names, owners, flags and argument
specifiers; every anonymous object in full; and every waif a stored
value refers to. Read on first use are each object's property values
(all of them together, except large ones) and each verb's program.
Starting the server reads only what is always in memory.

A large value is a string, bytes value, list or map stored in more than
16 KB. It is read on its own when that property is first read. Reading
another property of the object, reading this one's owner or permissions,
or assigning to it, does not read it. A value that refers to an
anonymous object or a waif is never treated as large.

By default nothing is dropped again. To set a limit, give
`$server_options.db_cache_mb` a number of megabytes (and call
`load_server_options()`); 0 or no such property means no limit.
`MOO_DB_CACHE_MB` in the environment sets the limit used when the
property does not exist. While loaded property values and programs take
more than the limit, the server drops, between tasks, those of objects
not used recently and single large values not read recently. It only
drops what is unchanged since it was read or committed, so nothing is
lost; the cost is reading it again on next use.

If the limit is too low for what the server keeps using, it reads the
same values over and over. The log then says so, at most once an hour,
when within a minute a quarter of the limit's worth was read again less
than a minute after the limit dropped it.

The alternative to a memory limit is an idle time: give
`$server_options.db_cache_seconds` a number of seconds (the default
comes from `MOO_DB_CACHE_SECONDS`), and the server drops the property
values and programs of objects, and single large values, that have not
been used for about that long, however much or little is loaded. It is
one or the other: if both are set, the memory limit is used and the idle
time ignored (the log says so). The server looks about eight times per
idle time, at most once a second, so something may stay a little longer
than asked.

Things to know:

- The limit covers property values and verb programs, measured as by
  `object_bytes()`. The always-loaded part comes on top (about 350 bytes
  per object, more for objects with many verbs, properties, children or
  contents), as do the SQLite page cache and whatever tasks hold. The C
  library may also keep freed memory rather than return it to the system.
- Values are dropped only between tasks: one task that reads a great many
  objects holds them all until it suspends or ends.
- A single value is loaded as a whole. A value larger than the limit
  exceeds it while in use, and a changed value is written as a whole.
- Operations that must see every stored value load everything they need
  first: adding, deleting or renaming a property loads the values of all
  descendants, as does `chparents()`; `renumber()` loads the whole
  database.
- Writing a text or JSONL database (`-T`, `-J`, or a panic) reads the
  whole database; a panic dump drops values again as it goes.
- The numbers of values and programs read and dropped are in the commit
  log lines and at shutdown ("loads" and "evictions").

### Schema

The file can be inspected with the `sqlite3` command-line tool.

```
meta(key, value)          schema_version, codec, db_version, server,
                          last_used_objid, users, next_anon, next_waif
runtime(id = 1, pending_finalization, task_queue, connections)
                          in the text format
objects(id, name, flags, owner, location, last_move, contents, parents,
        children)
propdefs(object, idx, name)
verbs(object, idx, names, owner, flags, dobj, prep, iobj, code, written)
propvals(object, definer, name, owner, perms, type, value, has_anon,
         has_waif)
waifs(id, class, owner, props)
```

`objects.id` is the object number. Anonymous objects are stored with
negative ids (-1, -2, ...), numbered when a stored value first refers to
them. The rows of anonymous objects that have become invalid, or that
nothing refers to any more, are removed, but references to them keep
their numbers; a number without a row loads as an invalid object.
`contents`, `parents`, `children` and `last_move` are JSON, with values
encoded as in JSONL (`{"obj":5}`).

`verbs.code` is the verb's code as it was written if `verbs.written` is
1, and otherwise the listing rebuilt from its program (see
[verb_source.md](verb_source.md)). It is compiled when the verb is
first used.

Waifs are numbered the same way when a stored value first refers to
them. A waif's row holds its class, its owner, and its property values by
name: a list of alternating names and values, in the encoding of lists
below. It is rewritten when its values change and deleted when the waif
is freed.

`has_anon` is 1 if the value refers to an anonymous object, and
`has_waif` if it refers to a waif. The server uses them to keep the
anonymous objects and waifs that only values still on disk refer to.

Names and strings are BLOBs, so compare them with CAST, as in

```
SELECT * FROM propvals WHERE object = 0 AND CAST(name AS TEXT) = 'foo';
```

A property value's `type` is its type code in the text format, and its
`value` is

| Type | Code | `value` |
|---|---|---|
| integer, object, error | 0, 1, 3 | INTEGER |
| string | 2 | BLOB (UTF-8) |
| list, map | 4, 10 | BLOB: a compact binary encoding (see `bin_get()` in `sqlite_store.cc`), whose first byte is 0x01 |
| clear | 5 | NULL |
| float | 9 | REAL |
| anonymous object | 12 | INTEGER: its number n (its row has id -n), or -1 if it was invalid when first stored |
| waif | 13 | INTEGER: the id of its row in `waifs` |
| boolean | 14 | INTEGER, 1 or 0 |
| bytes | 15 | BLOB (the bytes) |
| colour | 16 | INTEGER, as in the text format (see [color.md](color.md)) |

To look at values, convert the database to JSONL:

```
echo quit | moo -e -J db.sqlite db.jsonl 0
```

### Older databases

This is schema version 4, with `meta.server` = `toaststunt`. Earlier
builds of this backend wrote versions 1 and 3; such a database is loaded
in full and rewritten in the current schema when it is opened. So is a
database whose `db_version` is below 18, written before strings were
UTF-8: its strings are converted as [unicode.md](unicode.md) describes.
A database of `db_version` 18 is used as it is; it gets the column
`verbs.written` and `db_version` 19 when it is first opened for use in
place.

A database the stunt fork wrote (schema version 2) is loaded in full
and rewritten too; see [Databases from the stunt
fork](#databases-from-the-stunt-fork).

### Testing switches

`MOO_DB_AUDIT=1` makes the server wait for every commit and then
compare the database with a complete rewrite of the in-memory database
(into a scratch database: in memory for SQLite, in `output-db.#audit#`
for libmdbx), logging any difference. `MOO_DB_AUDIT=final` lets commits
run in the background as usual and makes that comparison once, at
shutdown. Both are slow and meant for testing. The comparison loads
what is not in memory and drops it again.

`MOO_DB_EVICT=all` makes the server drop everything it can from
memory between tasks, whatever the limit, so that everything is
constantly read back; `MOO_DB_EVICT=random` (or `random:SEED`) drops
a random half, and of some objects only the large values.
`MOO_DB_LARGE_VALUE=BYTES` changes what counts as a large value (0:
every string, bytes value, list and map).

## libmdbx

A libmdbx database (`-M`) is one file that the server maps into memory,
with a lock file `output-db-lck` next to it. It is saved, loaded on
demand and dropped from memory as described for SQLite above, with the
same options and environment variables, and these differences:

- An object is stored in a few records rather than a row for each
  verb, property name and property value: one with all of it but its
  property values and verb code, one with all its property values, and
  one for each verb. Starting the server reads one record per object.
- Since an object's property values are one record, changing one of
  them writes them all again. The exception is large values, which are
  stored on their own and left alone unless they change themselves.
  Here a large value is a string, bytes value, list or map that takes
  more than 4 KB as it is stored (`MOO_DB_LARGE_VALUE`), which may be
  much less than it takes in memory.
- Large values are compressed with LZ4, if the server was built with it
  and it saves a quarter or more. `$server_options.db_compress` turns
  that on (1) or off (0); without the property, `MOO_MDBX_COMPRESS` in
  the environment decides, and without that they are compressed. After
  a change (and `load_server_options()`), the next commit rewrites the
  stored values the other way, in the background.
- With each verb's source the compiled program is stored, and used
  instead of compiling the source when the verb is first called, if it
  was compiled by a server with the same built-in functions, database
  version and integer size. Otherwise the source is compiled, as with
  SQLite; nothing needs converting after an upgrade.
- A commit is written to the file but not forced to disk
  (`fsync()`), so a crash of the server loses nothing committed, while a
  crash of the machine may lose the last commits, never the database. A
  checkpoint and a shutdown force everything to disk.
  `MOO_MDBX_SYNC=durable` forces every commit, which is much slower;
  `nometasync` is in between.
- The database grows and shrinks in steps of 4 MB, to at most 16 GB, of
  which only the address space is reserved. `MOO_MDBX_MAX_MB` sets
  another maximum, in megabytes.
- `db_disk_size()` returns the size of the file.
- Copy the database only while the server is stopped. The lock file
  need not be copied.
- A database is in the byte order and for the word size of the machine
  that wrote it, and only little-endian machines are supported; to move
  one elsewhere, convert it to text or JSONL. A server built with
  `ONLY_32_BITS` reads the databases of one built without it unless
  they hold numbers it has no room for, and says so when they do.

The layout is format version 2 with `server` = `toaststunt` in its
`meta` map; `src/mdbx_store.cc` describes it. A database of an earlier
`db_version` that this format can hold is used as it is.

## Databases from the stunt fork

The stunt fork, where this server's database formats, Unicode strings,
bytes, colours and verb source came from, writes the same formats with
other numbers. Its database version 14 is version 18 here and its 15 is
19, and its type codes 13 (bytes) and 14 (colours) are 15 and 16 here.
Its databases have nothing of what ToastStunt added in its versions 14
to 17: waifs, booleans, `last_move` and the thread mode of tasks.

- **SQLite** databases (schema version 2), **libmdbx** databases
  (format version 1) and **JSONL** files (format version 1) say that
  the fork wrote them, and are read as such. An SQLite or libmdbx
  database is loaded in full and written in this server's layout (the
  fork's libmdbx format has 32-bit object numbers and no waifs, and the
  compiled programs in it are for that server, so the verbs are
  compiled from their source). If it is converted in place (as both
  input and output), the fork's file is kept as `input-db.stunt-fork`,
  which the fork can still run; if that file exists already, the server
  stops rather than replace the database.
- **Text** dumps cannot be told apart by their header. Give
  `--stunt-fork-db` for every text database the fork wrote, whatever its
  version:

  ```
  moo --stunt-fork-db fork.db new.db 7777
  ```

  Without it, a dump the fork wrote as version 14 or 15 fails to load
  with a reminder.

Objects get an empty `last_move`. Verbs keep their code, and the ones
with source keep it as written.

### Tasks

The fork's forked and suspended tasks resume where they were. That
takes some work: a suspended task is saved with positions in its
program's code, and the same program compiles to code of other lengths
here (this server has four more built-in variables, so a program's own
variables get other slots, and calls of built-in functions numbered
past 255 here are longer). The server compiles each task's program as
the fork did, and moves its program counter, and the places its
`except`, `catch` and `finally` handlers go, to the same instructions in
this server's code. The log says how many it moved.

The fork wrote a suspended task as the earliest version its program
needed, also when the program had been compiled as a later one, whose
code is laid out differently. Such a task fails to load in the fork
itself ("Bad PC for suspended task"). Here the later versions are tried
too, and the log names each task found that way. A task that fits none
of them is dropped, and the log says so.

Their variables `BYTES` and `COLOR` get this server's type codes, and
`WAIF`, `BOOL`, `true` and `false` their values. Values that hold one of
the fork's type codes as a number (say, a result of `typeof()` kept in a
property) are not changed.

### Built-in functions

The fork's `tonum()` and `connection_option()` exist here too.
`file_version()` and `process_id()` do not: as with any unknown
function, calls to them compile to `call_function()` and fail when they
run.
