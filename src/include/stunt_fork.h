/******************************************************************************
  Reading what the stunt fork wrote.
 *****************************************************************************/

#ifndef StuntFork_h
#define StuntFork_h 1

#include "execute.h"
#include "program.h"

/* Turns the program counters of activation A of a task the stunt fork
 * wrote, which are positions in the fork's code, into positions in the
 * code of A->prog, the same program as compiled here.  The two differ in
 * length where a variable's slot crosses 32 or a built-in function's
 * number 256 (see parse_program_stunt_fork()).  So do the positions of
 * handlers kept on A's stack (TYPE_FINALLY, the labels under TYPE_CATCH,
 * and the target of a `break' or `continue' going through a `finally'),
 * which are translated too.  WHICH_VECTOR is the code vector A runs, and
 * FORK_VERSION the language version the fork wrote for it.
 *
 * The fork wrote a task as the earliest version that has what its
 * program uses, but did not take its variables' slots into account, so
 * the version written is not always the one the program was running as:
 * the versions are tried from the one written on, and the first whose
 * code the counters fit is taken.  Returns false if none fits.
 */
extern bool translate_stunt_fork_activ(activation *a, int which_vector,
				       unsigned fork_version);
extern int stunt_fork_moved_activs;
				/* how many it has had to move */

/* Brings the built-in variables in RT_ENV, the variables of a task of
 * PROG that the stunt fork wrote, to this server's values: BYTES and
 * COLOR held the fork's type codes 13 and 14, and the fork had no WAIF,
 * BOOL, true or false.
 */
extern void fix_stunt_fork_rt_env(Var *rt_env, Program *prog);

#endif
