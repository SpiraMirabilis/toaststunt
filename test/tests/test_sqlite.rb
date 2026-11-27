require 'test_helper'

# The SQLite client built-ins: sqlite_open() and friends.  Databases live
# in the FileIO directory, `files/'.  sqlite_query(), sqlite_execute(),
# sqlite_prepare() and sqlite_next_row() run in a background thread, and
# report an SQL error by returning its message.

class TestSqlite < Test::Unit::TestCase

  DB = 'test_sqlite_client.tmp'

  def setup
    cleanup
  end

  def teardown
    cleanup
  end

  def cleanup
    Dir.glob("files/test_sqlite_client*").each { |f| File.delete(f) }
  end

  # What a value looks like through this test harness, which gives back a
  # list of one element as that element.
  def as_returned(v)
    if v.is_a?(Array)
      v.length == 1 ? as_returned(v[0]) : v.map { |x| as_returned(x) }
    else
      v
    end
  end

  # Code run with a handle `h' on DB, which is closed afterwards.
  def with_db(code, open_args = '')
    eval(%Q|h = sqlite_open("#{DB}"#{open_args}); try r = (#{code}); finally sqlite_close(h); endtry return r;|)
  end

  def test_that_the_functions_fail_for_non_wizards
    run_test_as('programmer') do
      %w[sqlite_open("x") sqlite_close(1) sqlite_handles() sqlite_info(1) sqlite_status(1)
         sqlite_query(1,"select\ 1") sqlite_execute(1,"select\ 1",{}) sqlite_prepare(1,"select\ 1")
         sqlite_next_row(1) sqlite_column_names(1) sqlite_finalize(1) sqlite_delete("x")
         sqlite_last_insert_row_id(1) sqlite_interrupt(1)].each do |call|
        assert_equal E_PERM, eval("return #{call.gsub('\\ ', ' ')};"), call
      end
    end
    assert !File.exist?('files/x')
  end

  def test_that_a_database_can_be_created_opened_and_deleted
    run_test_as('wizard') do
      # "rw" does not create the file
      assert_equal E_NONE, eval(%Q|try sqlite_open("#{DB}", 0, "rw"); except e (ANY) return e[1]; endtry|)
      assert !File.exist?("files/#{DB}")
      assert_equal E_INVARG, eval(%Q|return `sqlite_open("#{DB}", 0, "w") ! ANY';|)
      # creating is the default
      assert_equal 1, eval(%Q|h = sqlite_open("#{DB}"); r = typeof(h) == INT && h in sqlite_handles(); sqlite_query(h, "create table t (a, b)"); sqlite_close(h); return r && !(h in sqlite_handles());|)
      assert File.exist?("files/#{DB}")
      assert_equal as_returned([[1, 'one']]), with_db(%q|sqlite_execute(h, "insert into t values (1, 'one')", {}) \|\| sqlite_execute(h, "select * from t", {})|, ', 6, "rw"')
      # the same file cannot be opened twice
      assert_equal E_INVARG, eval(%Q|h = sqlite_open("#{DB}"); r = `sqlite_open("#{DB}") ! ANY'; sqlite_close(h); return r;|)
      # nor can a file that is not a database
      File.write("files/#{DB}.txt", "hello")
      assert_equal E_NONE, eval(%Q|try sqlite_open("#{DB}.txt"); except e (ANY) return e[1]; endtry|)
      assert_equal 0, eval(%Q|return sqlite_delete("#{DB}");|)
      assert !File.exist?("files/#{DB}")
      assert_equal E_FILE, eval(%Q|return `sqlite_delete("#{DB}") ! ANY';|)
    end
  end

  def test_that_a_read_only_database_refuses_changes
    run_test_as('wizard') do
      with_db(%q|sqlite_query(h, "create table t (a)")|)
      assert_equal ['ro', 'attempt to write a readonly database'],
                   with_db(%q|{sqlite_info(h)["mode"], sqlite_execute(h, "insert into t values (1)", {})}|, ', 6, "ro"')
      assert_equal 'rw', with_db(%q|sqlite_info(h)["mode"]|)
    end
  end

  def test_that_a_closed_handle_is_invalid
    run_test_as('wizard') do
      assert_equal E_INVARG, eval(%q|return `sqlite_close(987654) ! ANY';|)
      assert_equal E_INVARG, eval(%q|return sqlite_query(987654, "select 1");|)
      assert_equal E_INVARG, eval(%q|return sqlite_execute(987654, "select 1", {});|)
      assert_equal E_INVARG, eval(%q|return `sqlite_prepare(987654, "select 1") ! ANY';|)
      assert_equal E_INVARG, eval(%q|return `sqlite_info(987654) ! ANY';|)
    end
  end

  def test_that_values_of_every_type_go_in_and_come_out
    run_test_as('wizard') do
      with_db(%q|sqlite_query(h, "create table t (a, b, c, d, e, f, g, i)")|)
      assert_equal 1, with_db(%q|(s = "h\u{e9}llo\0x\u{1F600}") && (row = {-7, 2.5, s, b"\x00\xffz", E_NONE, "", #5, 9223372036854775807}) && sqlite_execute(h, "insert into t values (?, ?, ?, ?, ?, ?, ?, ?)", row) == {} && sqlite_execute(h, "select * from t", {}) == {row}|)
      # the types as SQLite sees them
      assert_equal as_returned([['integer', 'real', 'text', 'blob', 'null', 'text', 'text', 'integer']]),
                   with_db(%q|sqlite_execute(h, "select typeof(a), typeof(b), typeof(c), typeof(d), typeof(e), typeof(f), typeof(g), typeof(i) from t", {})|)
      # text is stored as UTF-8, NUL included; an object as "#5"
      assert_equal as_returned([[12, 3, '#5']]), with_db(%q|sqlite_execute(h, "select length(cast(c as blob)), length(d), g from t", {})[1][1..2] + {sqlite_execute(h, "select g from t", {})[1][1] == #5 ? "#5" \| "?"}|)
      # booleans are 1 and 0
      assert_equal as_returned([[1, 0]]), with_db(%q|sqlite_execute(h, "select ?, ?", {true, false})|)
      # text that is not UTF-8 comes back as bytes
      assert_equal 'b"\\xFFA"', with_db(%q|toliteral(sqlite_execute(h, "select cast(x'ff41' as text)", {})[1][1])|)
      # no rows
      assert_equal [], with_db(%q|sqlite_execute(h, "select 1 where 0", {})|)
    end
  end

  def test_that_the_options_still_apply
    run_test_as('wizard') do
      # without SQLITE_PARSE_TYPES (2) everything but NULL is a string
      assert_equal as_returned([['5', '2.5', 'x', '#5']]), with_db(%q|sqlite_execute(h, "select ?, ?, ?, ?", {5, 2.5, "x", #5})|, ', 0')
      assert_equal 1, with_db(%q|sqlite_execute(h, "select null", {}) == {{E_NONE}}|, ', 0')
      # without SQLITE_PARSE_OBJECTS (4) "#5" stays a string
      assert_equal '#5', with_db(%q|sqlite_execute(h, "select ?", {#5})[1][1]|, ', 2')
      # SQLITE_SANITIZE_STRINGS (8) turns newlines into tabs
      assert_equal "a\tb", with_db(%q|sqlite_execute(h, "select ?", {"a\nb"})[1][1]|, ', 14')
      assert_equal "a\tb", with_db(%q|sqlite_query(h, "select 'a' \|\| char(10) \|\| 'b'")[1][1]|, ', 14')
    end
  end

  def test_that_parameters_are_checked
    run_test_as('wizard') do
      assert_equal E_TYPE, with_db(%q|`sqlite_execute(h, "select ?", {{}}) ! ANY'|)
      assert_equal E_TYPE, with_db(%q|`sqlite_execute(h, "select ?", {E_PERM}) ! ANY'|)
      assert_equal E_TYPE, with_db(%q|`sqlite_execute(h, "select ?", 1) ! ANY'|)
      assert_equal E_INVARG, with_db(%q|`sqlite_execute(h, "select :a", [1 -> 1]) ! ANY'|)
      # what the statement makes of them is reported, like an SQL error
      assert_equal 'Too many parameters', with_db(%q|sqlite_execute(h, "select ?", {1, 2})|)
      assert_equal 'No such parameter: b', with_db(%q|sqlite_execute(h, "select :a", ["b" -> 1])|)
      # a parameter that is not given is NULL
      assert_equal 1, with_db(%q|sqlite_execute(h, "select ?, ?", {1}) == {{1, E_NONE}}|)
    end
  end

  def test_that_parameters_can_be_named
    run_test_as('wizard') do
      assert_equal as_returned([[1, 'two', 3, 1]]), with_db(%q|sqlite_execute(h, "select :a, @b, $c, :a", ["a" -> 1, "@b" -> "two", "c" -> 3])|)
      assert_equal as_returned([[1, 'x']]), with_db(%q|sqlite_execute(h, "create table t (a, b)", {}) \|\| sqlite_execute(h, "insert into t values (:a, :b)", ["b" -> "x", "a" -> 1]) \|\| sqlite_execute(h, "select * from t", {})|)
    end
  end

  def test_that_a_parameter_is_never_read_as_sql
    run_test_as('wizard') do
      assert_equal as_returned([["x'); drop table t; --"]]), with_db(%q|sqlite_execute(h, "create table t (a)", {}) \|\| sqlite_execute(h, "insert into t values (?)", {"x'); drop table t; --"}) \|\| sqlite_execute(h, "select a from t", {})|)
    end
  end

  def test_that_sql_errors_are_returned_as_strings
    run_test_as('wizard') do
      assert_equal 'incomplete input', with_db(%q|sqlite_execute(h, "select nonsense from", {})|)
      assert_equal 'no such table: nowhere', with_db(%q|sqlite_execute(h, "select * from nowhere", {})|)
      assert_equal 'no such table: nowhere', with_db(%q|sqlite_query(h, "select * from nowhere")|)
      assert_equal E_INVARG, with_db(%q|sqlite_query(h, "select 1\0")|)
    end
  end

  def test_that_sqlite_query_runs_several_statements_and_parses_text
    run_test_as('wizard') do
      assert_equal as_returned([[1, 2.5, 'a', 'NULL is gone']]), with_db(%q|sqlite_query(h, "create table t (a, b, c, d); insert into t values (1, 2.5, 'a', null)") \|\| {{@sqlite_query(h, "select a, b, c from t")[1], sqlite_query(h, "select d from t")[1][1] == E_NONE ? "NULL is gone" \| "?"}}|)
      assert_equal as_returned([[['a', 1], ['b', 'x']]]), with_db(%q|sqlite_query(h, "select 1 as a, 'x' as b", 1)|)
    end
  end

  def test_that_a_cursor_reads_one_row_at_a_time
    run_test_as('wizard') do
      assert_equal [['n', 's'], [1, 'one'], [2, 'two'], 0, E_INVARG],
                   with_db(%q|sqlite_execute(h, "create table t (n, s)", {}) \|\| sqlite_execute(h, "insert into t values (1, 'one'), (2, 'two'), (3, 'three')", {}) \|\| (c = sqlite_prepare(h, "select n, s from t where n < ? order by n", {3})) && {sqlite_column_names(c), sqlite_next_row(c), sqlite_next_row(c), sqlite_next_row(c), `sqlite_next_row(c) ! ANY'}|)
      # named parameters, and a cursor finalized early
      assert_equal as_returned([[5], 0]), with_db(%q|(c = sqlite_prepare(h, "select :x", ["x" -> 5])) && {sqlite_next_row(c), sqlite_finalize(c)}|)
      # an error is a string, and the cursor is gone
      assert_equal ['no such table: nowhere', 0], with_db(%q|{sqlite_prepare(h, "select * from nowhere"), sqlite_info(h)["cursors"]}|)
      assert_equal 'Only one SQL statement per cursor', with_db(%q|sqlite_prepare(h, "select 1; select 2")|)
    end
  end

  def test_that_a_handle_with_cursors_cannot_be_closed
    run_test_as('wizard') do
      assert_equal [E_PERM, 1, 0, 0], eval(%Q|h = sqlite_open("#{DB}"); c = sqlite_prepare(h, "select 1"); r = {`sqlite_close(h) ! ANY', sqlite_info(h)["cursors"], sqlite_finalize(c), sqlite_close(h)}; return r;|)
    end
  end

  def test_that_status_is_info
    run_test_as('wizard') do
      assert_equal 1, with_db(%q|sqlite_status(h) == sqlite_info(h)|)
      assert_equal [1, 1, 1], with_db(%q|sqlite_execute(h, "create table t (a)", {}) \|\| sqlite_execute(h, "insert into t values (7)", {}) \|\| {(i = sqlite_info(h))["changes"], i["last_insert_rowid"], i["total_changes"]}|)
    end
  end

  def test_that_other_files_cannot_be_attached
    run_test_as('wizard') do
      assert_equal 'not authorized', with_db(%q|sqlite_query(h, "attach 'test_sqlite_client_other.tmp' as o")|)
      assert_equal 'authorization denied', with_db(%q|sqlite_execute(h, "vacuum into 'test_sqlite_client_other.tmp'", {})|)
      # a relative name in SQL is relative to the server's directory
      assert !File.exist?('test_sqlite_client_other.tmp')
      assert !File.exist?('files/test_sqlite_client_other.tmp')
      assert_equal [], with_db(%q|sqlite_execute(h, "vacuum", {})|)
    end
  end

  def test_that_the_servers_own_database_cannot_be_opened_or_deleted
    # the database the server runs on (TEST_DB when the harness that
    # starts it names another)
    own = File.expand_path(ENV['TEST_DB'] || 'Test.db')
    File.symlink(own, 'files/test_sqlite_client_own.db')
    # and the lock file that a libmdbx database has next to it
    File.symlink(own + '-lck', 'files/test_sqlite_client_own.lck')
    run_test_as('wizard') do
      assert_equal E_PERM, eval(%q|return `sqlite_open("test_sqlite_client_own.db") ! ANY';|)
      assert_equal E_PERM, eval(%q|return `sqlite_delete("test_sqlite_client_own.db") ! ANY';|)
      assert_equal E_PERM, eval(%q|return `sqlite_open("test_sqlite_client_own.lck") ! ANY';|)
      assert_equal E_PERM, eval(%q|return `sqlite_delete("test_sqlite_client_own.lck") ! ANY';|)
    end
    assert File.symlink?('files/test_sqlite_client_own.db')
    assert File.symlink?('files/test_sqlite_client_own.lck')
  end

  def test_that_an_open_database_cannot_be_deleted
    run_test_as('wizard') do
      assert_equal E_INVARG, eval(%Q|h = sqlite_open("#{DB}"); r = `sqlite_delete("#{DB}") ! ANY'; sqlite_close(h); return r;|)
      assert File.exist?("files/#{DB}")
    end
  end

  def test_that_results_obey_the_size_limits
    run_test_as('wizard') do
      evaluate('add_property($server_options, "max_list_value_bytes", 2000, {player, "r"})')
      evaluate('load_server_options()')
      begin
        assert_equal 'Result too large', with_db(%q|sqlite_execute(h, "with recursive n(i) as (select 1 union all select i + 1 from n where i < 1000) select i from n", {})|)
        assert_equal 'Result too large', with_db(%q|sqlite_query(h, "with recursive n(i) as (select 1 union all select i + 1 from n where i < 1000) select i from n")|)
        assert_equal 3, with_db(%q|length(sqlite_execute(h, "select 1 union all select 2 union all select 3", {}))|)
      ensure
        evaluate('delete_property($server_options, "max_list_value_bytes")')
        evaluate('load_server_options()')
      end
    end
  end

  SLOW = 'with recursive n(i) as (select 1 union all select i + 1 from n where i < 3000000) select count(*) from n'

  def test_that_a_busy_cursor_and_its_handle_are_left_alone
    run_test_as('wizard') do
      evaluate('add_property(#0, "sqlite_test_row", 0, {player, "rw"})')
      begin
        # while one task waits on its row, the cursor and the handle are
        # not for others
        assert_equal [E_PERM, E_PERM, E_PERM, 3000000, 0, 0],
                     eval(%Q|h = sqlite_open("#{DB}"); c = sqlite_prepare(h, "#{SLOW}"); fork (0) #0.sqlite_test_row = sqlite_next_row(c); endfork suspend(0); r = {`sqlite_next_row(c) ! ANY', `sqlite_finalize(c) ! ANY', `sqlite_close(h) ! ANY'}; while (#0.sqlite_test_row == 0) suspend(0.1); endwhile return {@r, #0.sqlite_test_row[1], sqlite_finalize(c), sqlite_close(h)};|)
      ensure
        evaluate('delete_property(#0, "sqlite_test_row")')
      end
    end
  end

  def test_that_a_task_killed_while_its_thread_runs_releases_the_handle
    run_test_as('wizard') do
      # the thread finishes on its own; then the handle is free again
      assert_equal [1, 0, 0],
                   eval(%Q|h = sqlite_open("#{DB}"); c = sqlite_prepare(h, "#{SLOW}"); fork t (0) sqlite_next_row(c); endfork suspend(0); kill_task(t); for i in [1..100] if (sqlite_info(h)["locks"] == 1) break; endif suspend(0.1); endfor return {sqlite_info(h)["locks"], sqlite_finalize(c), sqlite_close(h)};|)
    end
  end

end
