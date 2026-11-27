require 'test_helper'

# Tests for the mysql_*() built-ins.  Tests that need a MySQL/MariaDB
# server run only when MOO_TEST_MYSQL is set to "host:port:user:password:database".
class TestMysql < Test::Unit::TestCase

  def setup
    run_test_as('wizard') do
      @available = simplify(command(%Q|; return function_info("mysql_connect"); |)) != E_INVARG
    end
  end

  def mysql_args
    host, port, user, password, database = ENV['MOO_TEST_MYSQL'].split(':', 5)
    %Q|"#{host}", #{port.to_i}, "#{user}", "#{password}", "#{database}"|
  end

  def test_that_mysql_builtins_require_wizard_permissions
    omit('built without MySQL') unless @available
    run_test_as('programmer') do
      assert_equal E_PERM, simplify(command(%Q|; return mysql_connections(); |))
      assert_equal E_PERM, simplify(command(%Q|; return mysql_connect("localhost", 3306, "u", "p", "d"); |))
      assert_equal E_PERM, simplify(command(%Q|; return mysql_query(#-2, "SELECT 1"); |))
      assert_equal E_PERM, simplify(command(%Q|; return mysql_next_row(#-2); |))
      assert_equal E_PERM, simplify(command(%Q|; return mysql_close(#-2); |))
    end
  end

  def test_that_unknown_connections_are_handled
    omit('built without MySQL') unless @available
    run_test_as('wizard') do
      assert_equal [], simplify(command(%Q|; return mysql_connections(); |))
      assert_equal 0, simplify(command(%Q|; return mysql_ping(#-12345); |))
      assert_equal 0, simplify(command(%Q|; return mysql_close(#-12345); |))
      assert_equal E_INVARG, simplify(command(%Q|; return mysql_query(#-12345, "SELECT 1"); |))
      assert_equal E_INVARG, simplify(command(%Q|; return mysql_status(#-12345); |))
      assert_equal E_INVARG, simplify(command(%Q|; return mysql_field_names(#-12345); |))
      assert_equal E_INVARG, simplify(command(%Q|; return mysql_next_row(#-12345); |))
    end
  end

  def test_that_escape_string_escapes_without_a_connection
    omit('built without MySQL') unless @available
    run_test_as('wizard') do
      assert_equal "it\\'s", simplify(command(%Q|; return mysql_escape_string("it's"); |))
      assert_equal "a\\\\b", simplify(command(%Q|; return mysql_escape_string("a\\\\b"); |))
      assert_equal E_TYPE, simplify(command(%Q|; return mysql_escape_string(1); |))
    end
  end

  def test_that_a_failed_connect_returns_a_string
    omit('built without MySQL') unless @available
    run_test_as('wizard') do
      r = simplify(command(%Q|; return mysql_connect("127.0.0.1", 1, "u", "p", "d"); |))
      if r == E_PERM
        omit('outbound network connections are disabled')
      end
      assert_kind_of String, r
      assert_match(/^Error /, r)
      assert_equal [], simplify(command(%Q|; return mysql_connections(); |))
    end
  end

  def test_a_round_trip_through_a_real_server
    omit('set MOO_TEST_MYSQL to run') unless @available && ENV['MOO_TEST_MYSQL']
    run_test_as('wizard') do
      c = simplify(command(%Q|; return mysql_connect(#{mysql_args}); |))
      assert_kind_of MooObj, c
      begin
        assert_equal 1, simplify(command(%Q|; return mysql_query(#{c}, "SELECT 1 AS a, 'x' AS b, 2.5 AS c"); |))
        assert_equal ['a', 'b', 'c'], simplify(command(%Q|; return mysql_field_names(#{c}); |))
        assert_equal({'a' => 1, 'b' => 'x', 'c' => 2.5}, simplify(command(%Q|; return mysql_next_row(#{c}); |)))
        assert_equal 0, simplify(command(%Q|; return mysql_next_row(#{c}); |))
        simplify(command(%Q|; mysql_set_options(#{c}, ["row-type" -> "value-list"]); |))
        assert_equal 1, simplify(command(%Q|; return mysql_query(#{c}, "SELECT 1, 'y'"); |))
        assert_equal [1, 'y'], simplify(command(%Q|; return mysql_next_row(#{c}); |))
        assert_equal E_NONE, simplify(command(%Q|; return mysql_query(#{c}, "SELECT 1 FROM DUAL WHERE 1 = 0"); |))
        assert_equal 1, simplify(command(%Q|; return mysql_ping(#{c}); |))
        status = simplify(command(%Q|; return mysql_status(#{c}); |))
        assert_equal 'moo_test', status['database'] if ENV['MOO_TEST_MYSQL'].end_with?(':moo_test')
        assert_equal 'value-list', status['row-type']
      ensure
        simplify(command(%Q|; return mysql_close(#{c}); |))
      end
    end
  end

  def test_types_json_and_multiple_statements_on_a_real_server
    omit('set MOO_TEST_MYSQL to run') unless @available && ENV['MOO_TEST_MYSQL']
    run_test_as('wizard') do
      c = simplify(command(%Q|; return mysql_connect(#{mysql_args}); |))
      assert_kind_of MooObj, c
      begin
        simplify(command(%Q|; mysql_set_options(#{c}, ["row-type" -> "value-list"]); |))
        assert_equal "it\\'s", simplify(command(%Q|; return mysql_escape_string(#{c}, "it's"); |))
        # NULL is E_NONE, a BIGINT keeps its 64 bits, newlines stay
        assert_equal 1, simplify(command(%Q|; return mysql_query(#{c}, "SELECT NULL, 9223372036854775807, CAST('a\\\\nb' AS CHAR)"); |))
        row = simplify(command(%Q|; return mysql_next_row(#{c}); |))
        assert_equal E_NONE, row[0]
        assert_equal 9223372036854775807, row[1]
        assert_equal "a\nb", row[2]
        # auto-json parses text columns that hold JSON
        simplify(command(%Q|; mysql_set_options(#{c}, ["auto-json" -> "yes", "json-mode" -> "common-subset"]); |))
        simplify(command(%Q|; return mysql_query(#{c}, "DROP TABLE IF EXISTS moo_t; CREATE TABLE moo_t (j TEXT); INSERT INTO moo_t VALUES ('[1, 2, {\\"a\\": 3}]'), ('not json')"); |))
        # drain the results of the statements above
        5.times { simplify(command(%Q|; return mysql_next_row(#{c}); |)) }
        assert_equal 2, simplify(command(%Q|; return mysql_query(#{c}, "SELECT j, 0 FROM moo_t"); |))
        # (only TEXT and BLOB columns are candidates for auto-json)
        assert_equal [[1, 2, {'a' => 3}], 0], simplify(command(%Q|; return mysql_next_row(#{c}); |))
        assert_equal ['not json', 0], simplify(command(%Q|; return mysql_next_row(#{c}); |))
        simplify(command(%Q|; return mysql_query(#{c}, "DROP TABLE moo_t"); |))
      ensure
        simplify(command(%Q|; return mysql_close(#{c}); |))
      end
    end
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

  # Code run with a connection `c' to the test server, closed afterwards.
  def with_mysql(code)
    eval(%Q|c = mysql_connect(#{mysql_args}); try r = (#{code}); finally mysql_close(c); endtry return r;|)
  end

  def test_that_values_go_in_as_parameters_and_come_out_typed
    omit('set MOO_TEST_MYSQL to run') unless @available && ENV['MOO_TEST_MYSQL']
    run_test_as('wizard') do
      setup_sql = %q|mysql_execute(c, "DROP TABLE IF EXISTS moo_p") \|\| mysql_execute(c, "CREATE TABLE moo_p (i BIGINT, f DOUBLE, s TEXT, b BLOB, n INT, v VARBINARY(4))")|
      assert_equal 2, with_mysql(%Q|#{setup_sql} \|\| mysql_execute(c, "INSERT INTO moo_p VALUES (?, ?, ?, ?, ?, ?), (?, ?, ?, ?, ?, ?)", {9223372036854775807, 2.5, "h\\u{e9}\\nl'o\\0x\\"\\\\\\\\", b"\\x00\\xff'", E_NONE, b"ab", -1, 1e20, "two", b"", true, b""})|)
      # every value as it went in
      assert_equal 1, with_mysql(%q|mysql_set_options(c, ["row-type" -> "value-list"]) && mysql_execute(c, "SELECT * FROM moo_p ORDER BY i DESC") == {{9223372036854775807, 2.5, "h\u{e9}\nl'o\0x\"\\\\\\\\", b"\x00\xff'", E_NONE, b"ab"}, {-1, 1e20, "two", b"", 1, b""}}|)
      # a parameter is never read as SQL
      assert_equal 1, with_mysql(%q|mysql_execute(c, "SELECT COUNT(*) FROM moo_p WHERE s = ?", {"x' OR '1' = '1"}) == {["COUNT(*)" -> 0]}|)
      # a ? in a literal, a quoted name or a comment is not a parameter
      assert_equal 1, with_mysql(%q|mysql_execute(c, "SELECT '?' AS a, ? AS b -- ?\n, `x?`.y FROM (SELECT 1 AS y) AS `x?` /* ? */", {"q"}) == {["a" -> "?", "b" -> "q", "y" -> 1]}|)
      assert_equal E_INVARG, with_mysql(%q|`mysql_execute(c, "SELECT ?, ?", {1}) ! ANY'|)
      assert_equal E_INVARG, with_mysql(%q|`mysql_execute(c, "SELECT ?", {1, 2}) ! ANY'|)
      assert_equal E_TYPE, with_mysql(%q|`mysql_execute(c, "SELECT ?", {{}}) ! ANY'|)
      assert_equal E_TYPE, with_mysql(%q|`mysql_execute(c, "SELECT ?", 1) ! ANY'|)
      with_mysql(%q|mysql_execute(c, "DROP TABLE moo_p")|)
    end
  end

  def test_that_mysql_execute_returns_all_rows_counts_and_errors
    omit('set MOO_TEST_MYSQL to run') unless @available && ENV['MOO_TEST_MYSQL']
    run_test_as('wizard') do
      assert_equal [{'a' => 1}, {'a' => 2}], with_mysql(%q|mysql_execute(c, "SELECT 1 AS a UNION SELECT 2")|)
      assert_equal [], with_mysql(%q|mysql_execute(c, "SELECT 1 FROM DUAL WHERE 0")|)
      assert_equal "Table 'moo_test.nowhere' doesn't exist", with_mysql(%q|mysql_execute(c, "SELECT * FROM nowhere")|) if ENV['MOO_TEST_MYSQL'].end_with?(':moo_test')
      # several statements: the last one's result, or the first error
      assert_equal as_returned([{'3' => 3}]), with_mysql(%q|mysql_execute(c, "DO 1; SELECT 3")|)
      assert_kind_of String, with_mysql(%q|mysql_execute(c, "SELECT 1; SELECT x FROM nowhere; SELECT 2")|)
      # rows read with mysql_next_row() stay readable
      assert_equal as_returned([2, [{'4' => 4}], {'1' => 1}]), with_mysql(%q|{mysql_query(c, "SELECT 1 UNION SELECT 2"), mysql_execute(c, "SELECT 4"), mysql_next_row(c)}|)
    end
  end

  def test_that_the_statements_of_a_query_are_read_in_turn
    omit('set MOO_TEST_MYSQL to run') unless @available && ENV['MOO_TEST_MYSQL']
    run_test_as('wizard') do
      assert_equal [2, 1, 2, '0 rows affected.', E_NONE, 'ERR', 0, 0],
                   with_mysql(%q|mysql_set_options(c, ["row-type" -> "value-list"]) && {mysql_query(c, "SELECT ? UNION SELECT 2; DO 1; SELECT 'x' FROM DUAL WHERE 0; SELECT nonsense FROM nowhere; SELECT 3", {1}), mysql_next_row(c)[1], mysql_next_row(c)[1], mysql_next_row(c), mysql_next_row(c), mysql_next_row(c)[1..3], mysql_next_row(c), mysql_next_row(c)}|)
      # an earlier result that has not been read
      assert_equal E_QUOTA, with_mysql(%q|mysql_query(c, "SELECT 1 UNION SELECT 2") && `mysql_query(c, "SELECT 3") ! ANY'|)
    end
  end

  def test_that_the_legacy_option_gives_the_old_results
    omit('set MOO_TEST_MYSQL to run') unless @available && ENV['MOO_TEST_MYSQL']
    run_test_as('wizard') do
      assert_equal ['', "a\tb", '', 'yes'], with_mysql(%q|mysql_set_options(c, ["row-type" -> "value-list", "legacy" -> "yes"]) && {@mysql_execute(c, "SELECT NULL, CAST('a\\nb' AS CHAR), CAST(x'0041' AS BINARY)")[1], mysql_status(c)["legacy"]}|)
      evaluate('add_property($server_options, "default_mysql_options", ["legacy" -> "yes"], {player, "r"})')
      begin
        assert_equal 'yes', with_mysql(%q|mysql_status(c)["legacy"]|)
      ensure
        evaluate('delete_property($server_options, "default_mysql_options")')
      end
    end
  end

  def test_that_a_busy_connection_is_left_alone
    omit('set MOO_TEST_MYSQL to run') unless @available && ENV['MOO_TEST_MYSQL']
    run_test_as('wizard') do
      evaluate('add_property(#0, "mysql_test_result", 0, {player, "rw"})')
      begin
        # while one task waits on a slow query, the connection is not
        # for others, and not to be closed
        assert_equal as_returned([E_PERM, E_PERM, E_PERM, E_PERM, 2, 1, [{'SLEEP(1)' => 0}], 1, 1]),
                     eval(%Q|c = mysql_connect(#{mysql_args}); fork (0) #0.mysql_test_result = mysql_execute(c, "SELECT SLEEP(1)"); endfork suspend(0); r = {`mysql_execute(c, "SELECT 1") ! ANY', `mysql_query(c, "SELECT 1") ! ANY', `mysql_next_row(c) ! ANY', `mysql_close(c) ! ANY', mysql_ping(c), mysql_status(c)["busy"]}; while (#0.mysql_test_result == 0) suspend(0.1); endwhile return {@r, #0.mysql_test_result, mysql_ping(c), mysql_close(c)};|)
      ensure
        evaluate('delete_property(#0, "mysql_test_result")')
      end
    end
  end

  def test_that_connecting_gives_up_after_the_connect_timeout
    omit('set MOO_TEST_MYSQL to run') unless @available && ENV['MOO_TEST_MYSQL']
    run_test_as('wizard') do
      evaluate('add_property($server_options, "mysql_connect_timeout", 1, {player, "r"})')
      begin
        # an address nothing answers on: a string within a few seconds
        r = eval(%q|t = time(); r = mysql_connect("10.255.255.1", 3306, "u", "p", "d"); return {typeof(r) == STR, time() - t <= 4, mysql_connections()};|)
        assert_equal [1, 1, []], r
      ensure
        evaluate('delete_property($server_options, "mysql_connect_timeout")')
      end
    end
  end

end
