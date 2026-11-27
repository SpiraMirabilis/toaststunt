/******************************************************************************
  Copyright (c) 1992, 1995, 1996 Xerox Corporation.  All rights reserved.
  Portions of this code were written by Stephen White, aka ghond.
  Use and copying of this software and preparation of derivative works based
  upon this software are permitted.  Any distribution of this software or
  derivative works must comply with all applicable United States export
  control laws.  This software is made available AS IS, and Xerox Corporation
  makes no warranty about the software, its performance or its conformity to
  any specification.  Any person obtaining a copy of this software is requested
  to send their name and post office or electronic mail address to:
    Pavel Curtis
    Xerox PARC
    3333 Coyote Hill Rd.
    Palo Alto, CA 94304
    Pavel@Xerox.Com
 *****************************************************************************/

#ifndef Parser_h
#define Parser_h 1

#include "config.h"
#include "program.h"
#include "version.h"

typedef struct {
    void (*error) (void *, const char *);
    void (*warning) (void *, const char *);
    int (*getch) (void *);
} Parser_Client;

extern Program *parse_program(DB_Version, Parser_Client, void *);
extern Program *parse_list_as_program(Var code, Var * errors);

/* The same two, for text that someone wrote: the program keeps the text
 * (every character the parser was given) as its source, and its line
 * numbers are lines of that text.
 */
extern Program *parse_program_with_source(DB_Version, Parser_Client, void *);
extern Program *parse_list_as_source(Var code, Var * errors);

/* Compiles a program as the stunt fork did, for finding the places in
 * its code that the program counters of the fork's tasks refer to (see
 * stunt_fork.cc).  Its built-in variables are Stunt's and then BYTES, if
 * EXTRA_SLOTS is 1 or 2, and COLOR, if it is 2: the fork's versions 13,
 * 14 and 15.  Every call of a built-in function takes two bytes, as there
 * were fewer than 256.  The result is only for comparing code; it is not
 * to be run.
 */
extern Program *parse_program_stunt_fork(DB_Version, unsigned extra_slots,
					 Parser_Client, void *);

#endif
