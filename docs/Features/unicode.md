# Unicode strings and the bytes type

A MOO string is Unicode text. It can hold any character, including newline, NUL and the other control characters. Raw bytes that are not text have a type of their own, bytes.

## Strings

`length()`, indexing, ranges and every position a built-in takes or returns count characters, that is Unicode code points. That covers `index()`, `rindex()`, `match()`, `rmatch()`, `substitute()`, `strsub()`, `strtr()`, `pcre_match()`, `slice()` and `for c in (str)`:

```
length("héllo")            => 5
"héllo"[2]                 => "é"
index("héllo", "l")        => 3
reverse("aé€")             => "€éa"
```

A character built from several code points (a letter followed by a combining accent, some emoji) counts as several. The server does not normalize: "é" as one code point and as "e" plus a combining accent are different strings.

Inside the server strings are UTF-8. The size limits (`$server_options.max_string_concat` and friends) and `value_bytes()` count bytes, as before. Strings of ASCII characters behave and perform as they always did.

| Built-in | Result |
|---|---|
| `chr(code \| string \| list, ...)` | The string made of the characters with those codes (0 to 0x10FFFF, not the surrogates). Strings stand for themselves and lists for their elements, as before; `chr()` with no arguments is `""`. E_INVARG for a code that is not a character, E_TYPE for anything else. |
| `ord(str)` | The code of the string's first character; E_INVARG for the empty string. |

`chr()` used to make bytes, and kept the control characters and 255 for wizards. Anyone can now write those characters as string escapes, and character 255 is no longer the telnet IAC byte on its own (see Connections), so `chr()` has no such limit.

`explode()` splits at the first character of its delimiter, however many bytes that character takes. `sort()` with natural ordering compares characters by code and ignores case for all of Unicode, as plain `sort()` does.

`pcre_match()` and `pcre_replace()` work in UTF mode with Unicode properties: `.` is one character, and `\w`, `\d`, `\b` and the POSIX classes know characters outside ASCII. Positions count characters. `pcre_replace()` keeps characters outside ASCII and turns control characters into spaces, as it did for ASCII. `spellcheck()` gives aspell UTF-8.

## Case

Comparison ignores case as before, now for all of Unicode. That applies to `==` and `<` on strings, `in`, map keys, property and verb names, object matching, `sort()`, and `index()`, `strsub()`, `strtr()`, `match()` and `pcre_match()` without their case-matters argument. The server uses Unicode's simple case folding (Unicode 16), which maps one character to one character, so "STRASSE" and "straße" are different. `equal()` and `strcmp()` stay exact.

Maps keep their keys in this order too, so keys outside ASCII sort by character code.

## String literals

| Escape | Meaning |
|---|---|
| `\"` `\\` | a quote, a backslash |
| `\n` `\r` `\t` | newline, carriage return, tab |
| `\e` | escape (27) |
| `\0` | NUL |
| `\xHH` | the character with that code, two hexadecimal digits |
| `\u{H...}` | the character with that code, one to six digits |

Any other character after a backslash stands for itself, as before. This changes old code in one way: `"\n"` used to mean the letter n. The server itself never wrote that form, so stored verbs are not affected.

`toliteral()` and `verb_code()` write control characters as these escapes, so every string has a literal on one line that evaluates to it.

## Connections

A connection has a text encoding. Input is converted from it and output to it:

```
set_connection_option(conn, "encoding", "utf-8" | "latin-1" | "ascii")
connection_options(conn, "encoding")
```

The default is "utf-8", or `$server_options.default_encoding` if that names an encoding. The option is looked up for the listener first, like the connection messages. "utf8", "latin1", "iso-8859-1" and "us-ascii" are accepted too.

On input, bytes that are not valid in the encoding are dropped, and so are control characters other than tab, as always. A UTF-8 character may arrive split over several packets, or around a telnet command. Backspace and delete remove one whole character. On output, a character the encoding lacks is sent as "?".

A "latin-1" connection sends the characters 128 to 254 as those bytes, and character 255 as 0xFF 0xFF. That is telnet's escaped IAC, which a client shows as the character, so text can never become a telnet command. Telnet sequences are sent through a binary connection, or as bytes. On input, IAC IAC is character 255. On a "utf-8" connection the characters 128 to 255 are sent as two bytes each.

Binary connections (the "binary" option) are not affected: they read and write "~XX" binary strings, or bytes values, byte for byte.

## Files and other text

Files opened in text mode are UTF-8: bytes that are not valid UTF-8, and control characters, are dropped when reading. (ToastStunt used to drop every byte above 126.) The same goes for the scripts given with `-c` and `-f`. Emergency mode and the log use UTF-8.

## The bytes type

A bytes value is a sequence of bytes, each an integer from 0 to 255. `typeof()` gives BYTES (15). The literal is `b"..."`, with the escapes above. `\xHH` is the byte HH, `\u` is not allowed, and bytes outside printable ASCII must be written as escapes.

```
b"abc"[1]                  => 97
b"abcd"[2..3]              => b"bc"
x = b"abc"; x[1] = 255;    x is b"\xFFbc"
x[2..3] = b"";             x is b"\xFF"
b"ab" + b"cd"              => b"abcd"
for c in (b"ab") ...       c is 97, then 98
length(b"\xC3\xA9")        => 2
```

BYTES is a built-in variable like STR and LIST, and like them it can be assigned. Code written earlier that has a variable called "bytes" therefore runs as before, and keeps its spelling of the name.

Comparison (`==`, `<`, `in`, map keys, `sort()`) is exact, byte by byte. Bytes and strings never compare equal and cannot be added. Convert first:

| Built-in | Result |
|---|---|
| `encode(str [, encoding])` | the bytes of the string; E_INVARG if the string has a character the encoding lacks |
| `decode(bytes [, encoding])` | the string for the bytes; E_INVARG if they are not valid in the encoding |
| `binary_to_bytes("~XX...")` | the bytes a binary string stands for |
| `bytes_to_binary(bytes)` | the binary string for the bytes |

The encodings are those of connections, "utf-8" by default.

The built-ins that take a "~XX" binary string take bytes as well:

- `notify()` on a binary connection (bytes to any other connection are E_INVARG)
- `encode_base64()` and `binary_hash()`
- `binary_hmac()` (data and key), and the keys of `string_hmac()` and `value_hmac()`
- `encode_binary()`
- `file_write()` and `file_writeline()` on a file opened in binary mode
- the input of `exec()`, which may also hold NUL bytes now
- the "body" option of `curl()`

What they return is still a binary string.

`tostr()` of a bytes value is "[bytes]"; `toliteral()` gives the literal. `generate_json()` writes bytes as a string of base64 (see JSON below).

## JSON

`parse_json()` turns the escapes in a JSON string into the characters they name: `\n` is a newline and `é` is "é". (It used to give "~0A" and "~C3~A9".) `𝄞`, a surrogate pair, is one character, and half a pair is U+FFFD. `generate_json()` escapes control characters and writes everything else as it is, so any string survives `generate_json()` followed by `parse_json()`. It no longer reads "~0A" in a string as a newline. Its third argument, which turned that off, is still accepted and changes nothing.

A bytes value is written as a string of base64. In "embedded-types" mode, which marks object numbers and errors so that they come back as what they were, it is marked too:

```
generate_json(b"abc")                           => "\"YWJj\""
generate_json(b"abc", "embedded-types")         => "\"YWJj|bytes\""
parse_json("\"YWJj|bytes\"", "embedded-types")  => b"abc"
```

So a value with bytes in it, also as keys of a map, survives `generate_json()` and `parse_json()` in that mode. In the default mode the base64 comes back as a string, as "#1" does for an object number. A string that itself ends in "|bytes" is written with "|str" after it in "embedded-types" mode, as strings ending in "|obj" and the others always were. JSON written by an earlier server from such a string has no "|str", and now reads as bytes if what is before the mark is base64.

## Databases

Text databases written by this server are format version 17 (`DBV_Bool`), as before, unless the database holds something version 17 cannot express. Then they are version 18 (`DBV_Unicode`). That is the case for:

- a string with a character outside ASCII, a newline or a NUL;
- a bytes value;
- verb code, or a suspended task's program, that uses the new string escapes, a bytes literal or the value of BYTES. A verb that assigns to a variable of that name does not count.

A version 17 dump is byte for byte what stock ToastStunt writes and reads. Stock ToastStunt refuses version 18.

A dump holding a verb's code as it was written is version 19 (`DBV_Source`), which includes everything in version 18; see [verb_source.md](verb_source.md).

In version 18 a newline inside a string is written as the bytes C0 8A and a NUL as C0 80, so a string still takes one line. Neither sequence occurs in UTF-8. A bytes value has the type code 15 and one line of base64.

Strings in older databases that contain bytes above 127 are read as UTF-8 when they are valid UTF-8, and as Latin-1 otherwise. So a one-character string holding the byte 255 becomes the character 255, and on any connection it is now sent as text, not as that byte. Telnet code that sends such strings needs a binary connection or bytes.

JSONL dumps and SQLite databases store UTF-8. A bytes value is `{"b64":"<base64>"}` in JSONL and a BLOB with type 15 in SQLite. An SQLite database recorded as an older format is loaded in full and rewritten once when it is first opened.

A verb whose stored code cannot be parsed, which can happen only when a database file was edited by hand, raises E_VERBNF ("Verb code could not be loaded") when it is called.
