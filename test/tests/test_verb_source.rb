require 'test_helper'

# Verbs keep the text they were programmed with: verb_code() returns it,
# and line numbers are lines of that text.

class TestVerbSource < Test::Unit::TestCase

  # What a value looks like through this test harness, which gives back a
  # list of one element as that element.
  def as_returned(v)
    if v.is_a?(Array)
      v.length == 1 ? as_returned(v[0]) : v.map { |x| as_returned(x) }
    else
      v
    end
  end

  def assert_moo(expected, actual, message = nil)
    assert_equal as_returned(expected), actual, message
  end

  # A MOO list literal of strings.
  def moo_list(lines)
    '{' + lines.map { |l| '"' + l.gsub('\\', '\\\\\\\\').gsub('"', '\\"') + '"' }.join(', ') + '}'
  end

  def make_verb(name = 'v')
    o = create(:nothing)
    add_verb(o, [player, 'xd', name], ['this', 'none', 'this'])
    o
  end

  def program(o, lines, name = 'v')
    eval(%Q|return set_verb_code(#{o}, "#{name}", #{moo_list(lines)});|)
  end

  def code(o, name = 'v')
    eval(%Q|return verb_code(#{o}, "#{name}");|)
  end

  def decompiled(o, name = 'v')
    eval(%Q|return decompiled_verb_code(#{o}, "#{name}");|)
  end

  # The line the traceback gives when the verb is called and fails.
  def failing_line(o, args = '', name = 'v')
    eval(%Q|try #{o}:#{name}(#{args}); except e (ANY) return e[4][1][6]; endtry return "no error";|)
  end

  def test_that_verb_code_returns_the_code_as_written
    run_test_as('programmer') do
      o = make_verb
      lines = [
        '/* What this verb does,',
        '   in a comment. */',
        '',
        'x   =   1 ;      /* odd spacing */',
        '    if (x)   return   (x + (2));   endif',
        '',
        '',
      ]
      assert_moo [], program(o, lines)
      assert_moo lines, code(o)
      assert_moo 3, eval(%Q|return #{o}:v();|)
      assert_moo ['x = 1;', 'if (x)', '  return x + 2;', 'endif'], decompiled(o)
      # and again, with what came out
      assert_moo [], eval(%Q|return set_verb_code(#{o}, "v", verb_code(#{o}, "v"));|)
      assert_moo lines, code(o)
    end
  end

  def test_that_spellings_are_kept
    run_test_as('wizard') do
      o = make_verb
      lines = ['RETURN {#0.name == $NAME, 1.50, "\\x41\\u{e9}", b"\\x0a", E_perm};']
      assert_moo [], program(o, lines)
      assert_moo lines, code(o)
      assert_not_equal lines, decompiled(o)
    end
  end

  def test_that_empty_code_stays_empty
    run_test_as('programmer') do
      o = make_verb
      assert_moo [], program(o, [])
      assert_moo [], code(o)
      assert_moo [], program(o, ['', ''])
      assert_moo ['', ''], code(o)
      assert_moo [], program(o, ['/* nothing */'])
      assert_moo ['/* nothing */'], code(o)
      assert_moo [], decompiled(o)
    end
  end

  def test_that_lines_may_start_with_a_dot
    run_test_as('programmer') do
      o = make_verb
      lines = ['x = "abc"', '.', 'name;', '/*', '.', '..', '.src 3', '*/', 'return .5 +', '.5;']
      # (`x = "abc".name' fails when run, but it compiles)
      assert_moo [], program(o, lines)
      assert_moo lines, code(o)
    end
  end

  def test_that_any_character_is_kept
    run_test_as('programmer') do
      o = make_verb
      assert_moo 1, eval(%Q|code = {"/* " + chr(233) + chr(128512) + chr(0) + chr(27) + chr(9) + " */", "return 1;"}; set_verb_code(#{o}, "v", code); return verb_code(#{o}, "v") == code;|)
      assert_moo 1, eval(%Q|return #{o}:v();|)
    end
  end

  def test_that_a_newline_in_a_line_makes_two_lines
    run_test_as('programmer') do
      o = make_verb
      assert_moo ['x = 1;', 'return x;'], eval(%Q|set_verb_code(#{o}, "v", {"x = 1;" + chr(10) + "return x;"}); return verb_code(#{o}, "v");|)
      assert_moo ['x = 1;', '', 'return x;'], eval(%Q|set_verb_code(#{o}, "v", {"x = 1;" + chr(10), "return x;"}); return verb_code(#{o}, "v");|)
    end
  end

  def test_that_code_with_errors_changes_nothing
    run_test_as('programmer') do
      o = make_verb
      assert_moo [], program(o, ['return   1;'])
      assert_moo ['Line 2:  syntax error'], program(o, ['x = 1;', 'return +;'])
      assert_moo ['return   1;'], code(o)
    end
  end

  def test_that_a_verb_without_source_is_decompiled
    run_test_as('wizard') do
      # the verbs of the database the server was started with
      assert_moo 1, eval(%q|return verb_code(#0, "do_login_command") == decompiled_verb_code(#0, "do_login_command") && length(verb_code(#0, "do_login_command")) > 0;|)
      # the arguments of decompiled_verb_code() have no meaning for source
      o = make_verb
      assert_moo [], program(o, ['if (1) return 1+2*3; endif'])
      assert_moo ['if (1) return 1+2*3; endif'], eval(%Q|return verb_code(#{o}, "v", 1, 1);|)
      assert_moo ['if (1)', 'return 1 + (2 * 3);', 'endif'], eval(%Q|return decompiled_verb_code(#{o}, "v", 1, 0);|)
    end
  end

  def test_that_a_traceback_gives_the_line_as_written
    run_test_as('programmer') do
      o = make_verb
      assert_moo [], program(o, [
        '/* a comment',                       # 1
        '   of two lines */',                 # 2
        '',                                   # 3
        'x = 1;',                             # 4
        'if (x)',                             # 5
        '  y = {1,',                          # 6
        '       2}[3];',                      # 7
        'endif',                              # 8
      ])
      assert_moo 6, failing_line(o)
      assert_moo 3, decompiled(o).index('  y = {1, 2}[3];') + 1
    end
  end

  def test_that_each_kind_of_statement_gives_its_line
    run_test_as('programmer') do
      o = make_verb
      src = [
        '{n} = args;',                                    # 1
        '',                                               # 2
        'if (n == 1) raise(E_INVARG);',                   # 3
        'elseif (n == 2 && 1/0)',                         # 4
        'elseif (n == 3)',                                # 5
        '',                                               # 6
        '  raise(E_INVARG);',                             # 7
        'else',                                           # 8
        '  /* nothing */',                                # 9
        '  if (n == 4) raise(E_INVARG); endif',           # 10
        'endif',                                          # 11
        'for x in ({1, 2})  /* list loop */',             # 12
        '  if (n == 5 && x == 2) raise(E_INVARG); endif', # 13
        'endfor',                                         # 14
        'for x in (n == 6 ? 1 | {})',                     # 15
        'endfor',                                         # 16
        'for x in [1..n == 7 ? "a" | 1]',                 # 17
        'endfor',                                         # 18
        'while (n == 8 ? 1/0 | 0)',                       # 19
        'endwhile',                                       # 20
        'try',                                            # 21
        '  if (n == 9) raise(E_PERM); endif',             # 22
        'except (E_PERM)',                                # 23
        '',                                               # 24
        '  1/0;',                                         # 25
        'endtry',                                         # 26
        'try',                                            # 27
        '  if (n == 10) return 1/0; endif',               # 28
        'finally',                                        # 29
        '  if (n == 11)',                                 # 30
        '    1/0;',                                       # 31
        '  endif',                                        # 32
        'endtry',                                         # 33
        'return n == 12 ? 1/0 | `1/0 ! ANY => 7\';',      # 34
        '',                                               # 35
      ]
      assert_moo [], program(o, src)
      assert_moo src, code(o)
      expected = { 1 => 3, 2 => 4, 3 => 7, 4 => 10, 5 => 13, 6 => 15, 7 => 17, 8 => 19,
                   9 => 25, 10 => 28, 11 => 31, 12 => 34 }
      expected.each do |n, line|
        assert_moo line, failing_line(o, n.to_s), "case #{n}"
      end
      assert_moo 7, eval(%Q|return #{o}:v(0);|)
    end
  end

  def test_that_callers_and_task_stack_give_lines_as_written
    run_test_as('programmer') do
      o = create(:nothing)
      add_verb(o, [player, 'xd', 'outer'], ['this', 'none', 'this'])
      add_verb(o, [player, 'xd', 'inner'], ['this', 'none', 'this'])
      add_verb(o, [player, 'xd', 'waiter'], ['this', 'none', 'this'])
      assert_moo [], program(o, ['', '/* x */', '', '    return', '  this:inner();'], 'outer')
      assert_moo [], program(o, ['return callers(1)[1][6];'], 'inner')
      assert_moo 4, eval(%Q|return #{o}:outer();|)

      assert_moo [], program(o, ['/* one', 'two */', 'suspend();', 'return 1;'], 'waiter')
      assert_moo [3, 3], eval(%Q|fork t (0) #{o}:waiter(); endfork suspend(0); r = {task_stack(t, 1)[1][6]}; for q in (queued_tasks()) if (q[1] == t) r = {@r, q[8]}; endif endfor kill_task(t); return r;|)
    end
  end

  def test_that_a_forked_task_gives_lines_as_written
    run_test_as('programmer') do
      o = make_verb
      assert_moo [], program(o, [
        '/* comment */',                      # 1
        'fork t (1000)',                      # 2
        '',                                   # 3
        '  /* more */ 1/0;',                  # 4
        'endfork',                            # 5
        'for q in (queued_tasks())',          # 6
        '  if (q[1] == t) kill_task(t); return q[8]; endif',
        'endfor',
      ])
      assert_moo 4, eval(%Q|return #{o}:v();|)
    end
  end

  def test_that_a_running_task_keeps_the_code_it_started_with
    run_test_as('programmer') do
      o = make_verb
      assert_moo [], program(o, ['', '', 'suspend();', 'return 1/0;'])
      t = eval(%Q|fork t (0) #{o}:v(); endfork suspend(0); return t;|)
      assert_moo 3, eval(%Q|return task_stack(#{t}, 1)[1][6];|)
      assert_moo [], program(o, ['return 2;'])
      assert_moo ['return 2;'], code(o)
      # the suspended task still runs the old code, with its lines
      assert_moo 3, eval(%Q|return task_stack(#{t}, 1)[1][6];|)
      eval(%Q|kill_task(#{t});|)
    end
  end

  def test_that_eval_is_numbered_as_before
    run_test_as('programmer') do
      assert_moo 3, eval(%q|x = 1; /* a */ try 1/0; except e (ANY) return e[4][1][6]; endtry|)
    end
  end

  def test_that_the_program_command_keeps_the_code_as_written
    run_test_as('programmer') do
      o = make_verb
      send_string ".program #{o}:v"
      send_string '  /* typed in */'
      send_string 'return    17;'
      send_string '.'
      assert_moo ['  /* typed in */', 'return    17;'], code(o)
      assert_moo 17, eval(%Q|return #{o}:v();|)
    end
  end

end
