# Verb code as it was written

A verb keeps the text it was programmed with. `verb_code()` returns that
text exactly: comments, blank lines, spacing, and the spelling of names
and literals. Line numbers in tracebacks and in `callers()`,
`task_stack()` and `queued_tasks()` are lines of that text.

Before this, the server kept only the compiled program and rebuilt a
listing from it whenever the code was asked for. That listing is still
available, and it is what you get for a verb that has no text of its own.

## Which verbs have source

A verb has source once this server programs it: with `set_verb_code()`,
with the `.program` command, or with `program` in emergency mode. Verbs
loaded from a database written by an earlier server have none until they
are programmed again. For them, `verb_code()` gives the rebuilt listing,
and their line numbers are lines of that listing, as before. Nothing
changes for such a database until a verb is programmed.

The code given to `eval()` is not kept.

## The functions

`verb_code(object, verb [, fully-paren [, indent]])`
: The source of the verb, one string for each line. For a verb without
  source, the rebuilt listing; the two optional arguments ask for all
  parentheses and for indentation (on by default). They have no effect
  on source.

`decompiled_verb_code(object, verb [, fully-paren [, indent]])`
: Always the rebuilt listing, which is what `verb_code()` used to return.
  It is the way to see badly laid out code in a regular style:

  ```
  set_verb_code(o, v, decompiled_verb_code(o, v));
  ```

  replaces a verb's source with that listing (and drops its comments,
  which the program does not hold).

`set_verb_code(object, verb, lines)`
: As before. The lines are kept as they are. A string that contains a
  newline counts as that many lines, and `verb_code()` returns them as
  separate strings.

## Line numbers

A statement is on the line where it starts. If it continues on further
lines, an error anywhere in it is reported for the first. The first line
is 1, and comment lines and blank lines count. A compile error's
"Line N:" counts the lines of a comment too.

For some shapes of code the server may not be able to tell which line of
the source a statement of the program came from. Such a verb is numbered
by its rebuilt listing, as a verb without source is. (This has not been
seen to happen; it is how the server stays safe if it does.)

A task that is running or suspended keeps the program it started with,
source and line numbers included, when its verb is programmed again.

## Stored databases

**Text format.** A program with source is written as

```
.src <number of lines>
```

followed by its lines, each written as a string value is. That makes the
dump format version 19, which earlier servers cannot read. (Colours need
version 19 too; see [color.md](color.md).) The version is
only as high as the contents need: a database in which no verb has
source is written as 17 (or 18, see [unicode.md](unicode.md)) exactly as
before. Programs without source are written as their listing, ended by a
line with a single dot, in every version.

The tasks in a dump follow the same rule. A suspended task of a verb with
source carries that source ("language version 19"). A task waiting in a
`fork` of such a verb carries the whole source too, and the first number
of its header says which part of the program it runs (1 for the program
itself, 2 and up for its `fork` statements). For other forked tasks that
number is 0, and the body of the `fork` statement is written as a program
of its own, as before.

**JSONL.** A verb has either `"code"` (the lines of the listing) or
`"source"` (the lines as written). The header says `"db_version": 19`;
files that say 17 or 18 are read as before.

**SQLite.** `verbs.code` holds either form, and the column `written` is 1
when it is the text as written. `db_version` in `meta` is 19. An earlier
database gets the column added when it is first opened for use in place;
it is not rewritten.

## Switching it off

With `MOO_KEEP_SOURCE=0` in the environment the server behaves as before:
no source is kept for verbs programmed from then on, and `verb_code()`
returns the rebuilt listing for them. Source that is already stored
stays. This exists for testing against servers that do not keep source.
