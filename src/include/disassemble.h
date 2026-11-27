/******************************************************************************
  Copyright (c) 1995, 1996 Xerox Corporation.  All rights reserved.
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

#include <stdio.h>

#include "program.h"

extern void disassemble_to_file(FILE * fp, Program * program);
extern void disassemble_to_stderr(Program * program);

/* One instruction of a code vector, as next_insn() reads it. */
struct Insn {
    unsigned kind;	/* the opcode, or 256 + the extended opcode; a
			 * variable given in the opcode itself (PUSH_n,
			 * PUT_n, PUSH_CLEAR_n) as the G_ form, and
			 * EOP_BI_FUNC_CALL_2 as OP_BI_FUNC_CALL: the
			 * same for the same instruction whatever the
			 * slots of variables and numbers of functions */
    unsigned label;	/* the label of EOP_TRY_FINALLY, EOP_EXIT and
			 * EOP_EXIT_ID; otherwise 0 */
};

/* Reads the instruction of BC at PC into *INSN and returns the position
 * of the next one, or 0 if PC is not inside BC or the instruction does
 * not end inside it.  (It follows disassemble().)
 */
extern unsigned next_insn(const Bytecodes& bc, unsigned pc, Insn *insn);
