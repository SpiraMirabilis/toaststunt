require 'fileutils'
require 'open3'
require 'tmpdir'

require 'test_helper'

# The libmdbx database backend (-M).  The tests start servers of their
# own: in emergency mode, which needs no network port, or with a
# #0:server_started that does the work, logs it and shuts down.

class TestMdbxDb < Test::Unit::TestCase

  private

  def omit_without(lines)
    omit('built without libmdbx') if lines.any? { |l| l =~ /built without the mdbx database backend/ }
    omit('built without SQLite') if lines.any? { |l| l =~ /built without the sqlite database backend/ }
  end

  # Runs the server in emergency mode on the given databases, feeding it
  # the given commands.  Returns the evaluation results and the log lines.
  def emergency(args, commands = [], env = {})
    out, status = Open3.capture2e(env, "./moo -e #{args} 0", :stdin_data => (commands + ['quit']).join("\n") + "\n")
    lines = out.lines.map(&:chomp)
    omit_without(lines)
    assert status.success?, out
    [lines.select { |l| l.start_with?('=> ') }.map { |l| l[3..-1] }, lines]
  end

  # Runs the server on the given databases until it shuts itself down.
  def run_moo(args, env = {})
    out, status = Open3.capture2e(env, "timeout 120 ./moo #{args} 9899")
    lines = out.lines.map(&:chomp)
    omit_without(lines)
    assert status.success?, out
    lines
  end

  def results(log)
    log.map { |l| l[/> RESULT (.*)$/, 1] }.compact
  end

  # Gives #0 in the database a verb `server_started' with the given code
  # (lines), which runs when a server next starts on it.
  def at_start(db, code)
    emergency("#{db} #{db}", [
      %q|;add_verb(#0, {player, "xd", "server_started"}, {"this", "none", "this"})|,
      %Q|;set_verb_code(#0, "server_started", {#{code.map(&:inspect).join(', ')}})|
    ])
  end

  public

  def test_that_a_database_survives_conversion_to_libmdbx_and_back
    Dir.mktmpdir('moo-test') do |dir|
      emergency("-T Test.db #{dir}/direct.db")
      emergency("-M Test.db #{dir}/a.mdbx")
      assert_equal "\0\0\0\0", File.binread("#{dir}/a.mdbx", 4)
      # in place, written again by its own backend
      emergency("#{dir}/a.mdbx #{dir}/a.mdbx")
      # copied
      emergency("#{dir}/a.mdbx #{dir}/b.mdbx")
      emergency("-T #{dir}/b.mdbx #{dir}/from_mdbx.db")
      assert FileUtils.compare_file("#{dir}/direct.db", "#{dir}/from_mdbx.db")
    end
  end

  def test_that_libmdbx_and_sqlite_databases_convert_into_each_other
    Dir.mktmpdir('moo-test') do |dir|
      emergency("-T Test.db #{dir}/direct.db")
      emergency("-M Test.db #{dir}/a.mdbx")
      emergency("-S #{dir}/a.mdbx #{dir}/b.sqlite")
      assert_equal 'SQLite format 3', File.binread("#{dir}/b.sqlite", 15)
      FileUtils.cp("#{dir}/b.sqlite", "#{dir}/b.copy")
      emergency("-M #{dir}/b.sqlite #{dir}/c.mdbx")
      emergency("-T #{dir}/c.mdbx #{dir}/back.db")
      assert FileUtils.compare_file("#{dir}/direct.db", "#{dir}/back.db")
      # the input was only read
      assert FileUtils.compare_file("#{dir}/b.copy", "#{dir}/b.sqlite")
    end
  end

  def test_that_values_of_every_type_are_stored
    Dir.mktmpdir('moo-test') do |dir|
      db = "#{dir}/v.mdbx"
      value = %q|{0, 61, 62, -1, 127, -129, 32768, 2147483647, 2147483648, -9223372036854775807, #-1, #100, #70000, 1.5, -0.0, "", "abc", "\u{e9}t\u{e9}", b"\x00\xff", $#red, $#00FF7F, E_PERM, true, false, {}, {1, {2, {3}}}, [], ["a" -> 1, 2 -> {3}, #4 -> ["b" -> 2.5], 1.5 -> true, E_ARGS -> b"x"]}|
      before, _ = emergency("-M Test.db #{db}", [
        %q|;add_property(#0, "vals", 0, {player, "rw"})|,
        %Q|;#0.vals = #{value}|,
        %q|;toliteral(#0.vals)|
      ])
      after, _ = emergency("#{db} #{db}", [
        %q|;toliteral(#0.vals)|,
        %q|;#0.vals[10] + 1 - 1 == -9223372036854775807 && typeof(#0.vals[23]) == BOOL|,
        %q|;#0.vals[28]["a"] + #0.vals[28][2][1] + length(mapkeys(#0.vals[28]))|
      ])
      assert_equal before[2], after[0]
      assert_equal '1', after[1]
      assert_equal '9', after[2]
    end
  end

  def test_that_waifs_and_anonymous_objects_keep_their_identity
    Dir.mktmpdir('moo-test') do |dir|
      db = "#{dir}/w.mdbx"
      made, _ = emergency("-M Test.db #{db}", [
        %q|;add_property(#0, "keep", 0, {player, "rw"})|,
        %q|;add_property(#1, ":wp", 0, {player, "rw"})|,
        %q|;add_verb(#1, {player, "xd", "mkwaif"}, {"this", "none", "this"})|,
        %q|;set_verb_code(#1, "mkwaif", {"return new_waif();"})|,
        %q|;;w = #1:mkwaif(); w.wp = {1, "two"}; a = create(#1, 1); #0.keep = {w, {w}, a, ["k" -> a]}; return typeof(w) == WAIF && typeof(a) == ANON;|
      ])
      assert_equal '1', made.last
      2.times do
        kept, _ = emergency("#{db} #{db}", [
          %q|;;k = #0.keep; return {typeof(k[1]) == WAIF, k[1] == k[2][1], k[1].wp, typeof(k[3]) == ANON, valid(k[3]), k[3] == k[4]["k"]};|,
          # changed in place: the next start must see it
          %q|;;w = #0.keep[1]; w.wp = {@w.wp[1..2], "more"}; return 1;|,
          %q|;#0.keep[2][1].wp|
        ])
        assert_equal '{1, 1, {1, "two"}, 1, 1, 1}', kept[0].sub(', "more"', '')
        assert_equal '{1, "two", "more"}', kept[2]
      end
    end
  end

  # A value that is large in memory need not be large as it is stored.
  # Here a list is unloaded on its own for being large in memory, while
  # its object stays in use, though it is stored with the object's other
  # values; a string is stored on its own.  When another value of the
  # object then changes, all of them are written again: the list must be
  # read back for that (it is not stored anywhere else), the string left
  # where it is.
  def test_that_an_unloaded_value_survives_a_change_to_another_value
    Dir.mktmpdir('moo-test') do |dir|
      db = "#{dir}/u.mdbx"
      emergency("-M Test.db #{db}", [
        %q|;add_property(#0, "big", 0, {player, "rw"})|,
        %q|;add_property(#0, "huge", 0, {player, "rw"})|,
        %q|;add_property(#0, "other", 0, {player, "rw"})|
      ])
      at_start(db, [
        'fork (0)',
        '  l = {};',
        '  for i in [1..400] l = {@l, i}; endfor',
        '  #0.big = l;',
        '  s = "";',
        '  for i in [1..2000] s = s + "0123456789"; endfor',
        '  #0.huge = s;',
        '  l = s = 0;',
        '  for i in [1..15] suspend(0.2); x = #0.other; endfor',
        '  #0.other = 1;',
        '  for i in [1..10] suspend(0.2); x = #0.other; endfor',
        '  #0.other = 2;',
        '  suspend(1);',
        '  server_log(tostr("RESULT ", length(#0.big), " ", #0.big[400], " ", length(#0.huge), " ", #0.other));',
        '  shutdown();',
        'endfork'
      ])
      # unload what was not used for a second
      env = { 'MOO_DB_CACHE_SECONDS' => '1', 'MOO_DB_COMMIT_INTERVAL' => '0', 'MOO_DB_AUDIT' => 'final' }
      log = run_moo("#{db} #{db}", env)
      assert_equal ['400 400 20000 2'], results(log)
      assert log.any? { |l| l =~ /MDBX: audit passed/ }
      assert log.any? { |l| l =~ /MDBX: [1-9]\d* loads from and [1-9]\d* evictions/ }
      stored, _ = emergency("#{db} #{db}", [%q|;{length(#0.big), #0.big[400], length(#0.huge), #0.huge[19991..20000]}|])
      assert_equal '{400, 400, 20000, "0123456789"}', stored[0]
    end
  end

  def test_that_large_values_are_compressed_on_request
    Dir.mktmpdir('moo-test') do |dir|
      sizes = [0, 1].map do |compress|
        db = "#{dir}/c#{compress}.mdbx"
        made, _ = emergency("-M Test.db #{db}", [
          %q|;add_property(#0, "text", 0, {player, "rw"})|,
          %q|;;s = "abcdefghij"; for i in [1..16] s = s + s; endfor #0.text = s; return length(s);|
        ], { 'MOO_MDBX_COMPRESS' => compress.to_s })
        assert_equal '655360', made[1]
        read, _ = emergency("-T #{db} #{dir}/c#{compress}.db", [%q|;{length(#0.text), #0.text[655351..655360]}|])
        assert_equal '{655360, "abcdefghij"}', read[0]
        File.size(db)
      end
      assert FileUtils.compare_file("#{dir}/c0.db", "#{dir}/c1.db")
      # the string compresses to next to nothing
      assert sizes[0] > 655360
      omit('built without LZ4') if sizes[1] == sizes[0]
      assert sizes[1] < 655360
    end
  end

  def test_that_a_stored_compiled_program_runs_like_its_source
    Dir.mktmpdir('moo-test') do |dir|
      db = "#{dir}/p.mdbx"
      code = ['x = 0;', 'for i in [1..10]', '  x = x + i;', 'endfor', 'try', '  return {x, tostr(args[1], "!"), length(verbs(this)) > 0};', 'except (E_RANGE)', '  return "no argument";', 'endtry']
      emergency("-M Test.db #{db}", [
        %q|;add_verb(#0, {player, "xd", "compiled"}, {"this", "none", "this"})|,
        %Q|;set_verb_code(#0, "compiled", {#{code.map(&:inspect).join(', ')}})|
      ])
      2.times do
        ran, _ = emergency("#{db} #{db}", [
          %q|;#0:compiled("hi")|,
          %q|;#0:compiled()|,
          %q|;verb_code(#0, "compiled")|
        ])
        assert_equal '{55, "hi!", 1}', ran[0]
        assert_equal '"no argument"', ran[1]
        assert_equal "{#{code.map(&:inspect).join(', ')}}", ran[2]
      end
    end
  end

  # The compiled program stored next to a verb's source is what the server
  # that stored it runs: with the source changed behind its back, the verb
  # still does what it was compiled to do.
  def test_that_a_stored_compiled_program_is_used
    Dir.mktmpdir('moo-test') do |dir|
      db = "#{dir}/b.mdbx"
      emergency("-M Test.db #{db}", [
        %q|;add_verb(#0, {player, "xd", "compiled"}, {"this", "none", "this"})|,
        %q|;set_verb_code(#0, "compiled", {"return 1700017;"})|
      ])
      bytes = File.binread(db)
      assert bytes.include?('return 1700017;')
      File.binwrite(db, bytes.gsub('return 1700017;', 'return 7100071;'))
      ran, _ = emergency("#{db} #{db}", [
        %q|;#0:compiled()|,
        %q|;verb_code(#0, "compiled")|
      ])
      assert_equal '1700017', ran[0]
      assert_equal '{"return 7100071;"}', ran[1]
    end
  end

end
