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
        # NULL is "", a BIGINT beyond 64 bits becomes a FLOAT, newlines become tabs
        assert_equal 1, simplify(command(%Q|; return mysql_query(#{c}, "SELECT NULL, 9223372036854775807, CAST('a\\\\nb' AS CHAR)"); |))
        row = simplify(command(%Q|; return mysql_next_row(#{c}); |))
        assert_equal '', row[0]
        assert_equal 9223372036854775807, row[1]
        assert_equal "a\tb", row[2]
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

end
