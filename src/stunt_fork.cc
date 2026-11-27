/******************************************************************************
  Reading what the stunt fork wrote: the program counters of its tasks.

  A task is written with its program, as source or as a listing, and the
  positions in that program's code where each activation is (its program
  counter and error pc) or will go (handlers on its stack).  Read back,
  the program is compiled again, and the positions are used as they are,
  which works only if the code is the same.  Here it is not: this server
  has four more built-in variables than the fork in the versions that
  correspond (WAIF, BOOL, true and false), so a program's own variables
  get other slots, and a reference to a variable in a slot below 32 is
  one byte and to any other more.  And a built-in function numbered 256
  or more is called in four bytes instead of two; the fork had fewer.

  So the program is compiled once more as the fork compiled it (see
  parse_program_stunt_fork()), and the two codes are walked side by side,
  instruction by instruction, to find where each position of the fork's
  code is in this server's.
 *****************************************************************************/

#include <map>
#include <set>
#include <string>
#include <vector>

#include "disassemble.h"
#include "eval_env.h"
#include "log.h"
#include "opcode.h"
#include "parser.h"
#include "storage.h"
#include "structures.h"
#include "stunt_fork.h"
#include "sym_table.h"
#include "unparse.h"
#include "utils.h"
#include "version.h"

/* The reasons for running a `finally' handler that execute.cc keeps on
 * the stack while it runs (Finally_Reason): FIN_EXIT is a `break' or
 * `continue', with the place to go after the handler.
 */
static const int FIN_EXIT_REASON = 5;

/*********** Compiling as the fork did ***********/

struct text_source {
    const char *p, *end;
};

static int
text_getch(void *data)
{
    text_source *s = (text_source *) data;

    return s->p < s->end ? (unsigned char) *s->p++ : EOF;
}

static void
ignore_message(void *, const char *)
{
}

static void
add_line(void *data, const char *line)
{
    std::string *text = (std::string *) data;

    *text += line;
    *text += '\n';
}

/* The text PROG was compiled from: its source, or its listing. */
static std::string
program_text(Program *prog)
{
    std::string text;

    if (prog->has_source)
	text.assign(prog->source.data(), prog->source.bytes());
    else
	unparse_program(prog, add_line, &text, 1, 0, MAIN_VECTOR);
    return text;
}

static Program *
compile_as_fork(const std::string& text, DB_Version version,
		unsigned extra_slots)
{
    Parser_Client client = {ignore_message, ignore_message, text_getch};
    text_source src = {text.data(), text.data() + text.size()};

    return parse_program_stunt_fork(version, extra_slots, client, &src);
}

static const Bytecodes *
code_vector(Program *prog, int which_vector)
{
    if (which_vector == MAIN_VECTOR)
	return &prog->main_vector;
    if (which_vector < 0 || (unsigned) which_vector >= prog->fork_vectors_size)
	return nullptr;
    return &prog->fork_vectors[which_vector];
}

/*********** Walking two codes side by side ***********/

/* The instructions of the fork's code and where each is in ours. */
struct code_map {
    std::map<unsigned, unsigned> at;	/* start of each instruction, and
					 * the end of the code */
    std::map<unsigned, Insn> insn;	/* the fork's instructions by start */
    std::set<unsigned> exit_labels;	/* where `break' and `continue' go */
};

/* Walks FROM (the fork's code) and TO (ours) together.  Returns false
 * if they are not the same instructions.
 */
static bool
map_code(const Bytecodes& from, const Bytecodes& to, code_map& m)
{
    unsigned pf = 0, pt = 0;

    while (pf < from.size && pt < to.size) {
	Insn a, b;
	unsigned nf = next_insn(from, pf, &a), nt = next_insn(to, pt, &b);

	if (!nf || !nt || a.kind != b.kind)
	    return false;
	m.at[pf] = pt;
	m.insn[pf] = a;
	if (a.kind == 256 + EOP_EXIT || a.kind == 256 + EOP_EXIT_ID)
	    m.exit_labels.insert(a.label);
	pf = nf;
	pt = nt;
    }
    if (pf != from.size || pt != to.size)
	return false;
    m.at[pf] = pt;
    return true;
}

/* Is PC just after a call, as a suspended activation's is? */
static bool
after_call(const code_map& m, unsigned pc)
{
    auto it = m.at.find(pc);

    if (it == m.at.end() || it == m.at.begin())
	return false;
    --it;

    unsigned kind = m.insn.at(it->first).kind;

    return kind == OP_CALL_VERB || kind == OP_BI_FUNC_CALL;
}

/* Is PC inside the handler of a `finally' (between its label and the
 * EOP_CONTINUE that ends it)?
 */
static bool
in_finally_handler(const code_map& m, unsigned pc)
{
    for (const auto& i : m.insn) {
	if (i.second.kind != 256 + EOP_TRY_FINALLY)
	    continue;

	unsigned start = i.second.label;
	int depth = 0;

	for (auto j = m.insn.lower_bound(start); j != m.insn.end(); ++j) {
	    if (j->second.kind == 256 + EOP_TRY_FINALLY)
		depth++;
	    else if (j->second.kind == 256 + EOP_CONTINUE && depth-- == 0) {
		if (pc > start && pc <= j->first)
		    return true;
		break;
	    }
	}
    }
    return false;
}

static bool
translate(const code_map& m, Num *pos)
{
    auto it = m.at.find((unsigned) *pos);

    if (it == m.at.end())
	return false;
    *pos = it->second;
    return true;
}

/* Translates the positions on A's stack, all of them or none. */
static bool
translate_stack(const code_map& m, activation *a)
{
    std::vector<Num *> positions;
    Var *base = a->base_rt_stack, *top = a->top_rt_stack;
    bool finally = in_finally_handler(m, a->pc);

    for (Var *v = base; v < top; v++) {
	if (v->type == TYPE_FINALLY)
	    positions.push_back(&v->v.num);
	else if (v->type == TYPE_CATCH) {
	    /* N pairs of codes and handler label below the marker. */
	    Var *p = v - 2 * v->v.num;

	    if (p < base)
		return false;
	    for (; p < v; p += 2) {
		if (p[1].type != TYPE_INT)
		    return false;
		positions.push_back(&p[1].v.num);
	    }
	} else if (finally && v->type == TYPE_INT
		   && v->v.num == FIN_EXIT_REASON && v + 1 < top
		   && v[1].type == TYPE_LIST && v[1].v.list[0].v.num == 2
		   && v[1].v.list[1].type == TYPE_INT
		   && v[1].v.list[2].type == TYPE_INT
		   && m.exit_labels.count((unsigned) v[1].v.list[2].v.num)) {
	    /* {stack level, label} of a `break' or `continue' that is
	     * running a `finally' handler on its way out.  (The list is
	     * the stack's own.)
	     */
	    positions.push_back(&v[1].v.list[2].v.num);
	}
    }

    std::vector<Num> translated;
    for (Num *p : positions) {
	Num n = *p;

	if (!translate(m, &n))
	    return false;
	translated.push_back(n);
    }
    for (size_t i = 0; i < positions.size(); i++)
	*positions[i] = translated[i];
    return true;
}

int stunt_fork_moved_activs = 0;

bool
translate_stunt_fork_activ(activation *a, int which_vector,
			   unsigned fork_version)
{
    const Bytecodes *to = code_vector(a->prog, which_vector);

    if (!to)
	return false;

    /* The built-in variables the fork had after Stunt's: none in its
     * version 13, BYTES in 14, and COLOR too in 15. */
    unsigned written = fork_version >= 15 ? 2 : fork_version == 14 ? 1 : 0;
    unsigned tries[3] = {written, 2, 1};
    std::string text = program_text(a->prog);

    if (written == 2)
	tries[1] = 1, tries[2] = 0;
    else if (written == 1)
	tries[1] = 2, tries[2] = 0;

    for (unsigned t = 0; t < 3; t++) {
	Program *fork_prog = compile_as_fork(text, a->prog->version,
					     tries[t]);
	const Bytecodes *from;
	code_map m;
	Num pc = a->pc, error_pc = a->error_pc;
	bool ok;

	if (!fork_prog)
	    return false;
	from = code_vector(fork_prog, which_vector);
	ok = from && map_code(*from, *to, m) && after_call(m, a->pc)
	     && translate(m, &pc) && translate(m, &error_pc)
	     && translate_stack(m, a);
	free_program(fork_prog);
	if (ok) {
	    if (pc != a->pc || error_pc != a->error_pc)
		stunt_fork_moved_activs++;
	    if (tries[t] != written)
		oklog("LOADING: A task in %s was written by the stunt fork "
		      "as language version %u, but it ran as version %u\n",
		      a->verbname.c_trunc(), fork_version, 13 + tries[t]);
	    a->pc = (unsigned) pc;
	    a->error_pc = (unsigned) error_pc;
	    return true;
	}
    }
    return false;
}

void
fix_stunt_fork_rt_env(Var *rt_env, Program *prog)
{
    DB_Version version = prog->version;

    if (version < DBV_Waif)
	return;

    Var *values = new_rt_env(first_user_slot(version));
    int slots[] = {SLOT_WAIF, SLOT_BOOL, SLOT_TRUE, SLOT_FALSE};

    fill_in_rt_consts(values, version);
    for (int slot : slots)
	if (slot < first_user_slot(version) && rt_env[slot].type == TYPE_NONE) {
	    free_var(rt_env[slot]);
	    rt_env[slot] = var_ref(values[slot]);
	}
    if (version >= DBV_Unicode && rt_env[SLOT_BYTES].type == TYPE_INT
	&& rt_env[SLOT_BYTES].v.num == 13)
	rt_env[SLOT_BYTES].v.num = _TYPE_BYTES;
    if (version >= DBV_Source && rt_env[SLOT_COLOR].type == TYPE_INT
	&& rt_env[SLOT_COLOR].v.num == 14)
	rt_env[SLOT_COLOR].v.num = TYPE_COLOR;
    free_rt_env(values, first_user_slot(version));
}
