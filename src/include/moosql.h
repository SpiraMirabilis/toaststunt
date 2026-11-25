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

#ifndef MOOSQL_H
#define MOOSQL_H 1

#define MOOSQL_MAX_FIELDS      100   /* maximum columns in one result set */
#define MOOSQL_SANITIZED_NEWLINE '\t' /* newlines in results are replaced by this */
#define MOOSQL_ERROR_LEN       512   /* maximum length of a MySQL error message */
#define MOOSQL_MAX_CON         10    /* default for $server_options.max_mysql_connections */
#define MOOSQL_STRING_LEN      256

#endif /* MOOSQL_H */
