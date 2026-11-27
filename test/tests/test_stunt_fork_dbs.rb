require 'fileutils'
require 'open3'
require 'tmpdir'

require 'test_helper'

# Databases written by the stunt fork (StuntFork.db, .jsonl and .sqlite,
# made by its server from its Test.db): tasks suspended in verbs whose
# code is laid out differently here (many variables; built-in functions
# numbered past 255 here), inside try/except, a catch expression, a
# finally handler entered by `break', a fork body and a nested call,
# with bytes and colours in their variables; tasks forked from eval(),
# one of which the fork wrote as the wrong language version; and a
# #0:server_started that logs what each task recorded and shuts down.
class TestStuntForkDbs < Test::Unit::TestCase

  RESULTS = {
    'r_many' => '{1, 7, 12, b"ab", $#red, 7, 1, 1, 15, 16}',
    'r_try' => '{"body", "except", 10}',
    'r_catch' => '{"caught", 10}',
    'r_finexit' => '{{"body", "finally", 9}, 10}',
    'r_fork' => '{1, 10, 11}',
    'r_later' => '{2, 9}',
    'r_nested' => '{{9, 11}, 1, 9}',
    'r_eval' => '{1, 12, $#00FF7F, "x\\ny", 1}',
    'r_eval2' => '{1, 12}'
  }

  private

  def run_moo(*args)
    log, status = Open3.capture2e('timeout', '120', './moo', *args, '9899')
    [log.lines.map(&:chomp), status]
  end

  def results(log)
    log.map { |l| l[/> RESULT (\w+) (.*)$/] && [$1, $2] }.compact.to_h
  end

  def omit_without_sqlite(log)
    omit('built without SQLite') if log.any? { |l| l =~ /built without the sqlite database backend/ }
  end

  def assert_tasks_resumed(log)
    assert_equal RESULTS, results(log)
    assert log.any? { |l| l =~ /LOADING: \(written by the stunt fork, as its version 15\)/ }
    assert log.any? { |l| l =~ /Moved the program counters of \d+ activations/ }
    assert log.any? { |l| l =~ /written by the stunt fork as language version 13, but it ran as version 15/ }
    assert log.none? { |l| l =~ /READ_ACTIV|Dropping/ }
  end

  public

  def test_that_tasks_in_a_stunt_fork_text_database_resume
    Dir.mktmpdir do |dir|
      log, status = run_moo('--stunt-fork-db', 'tests/StuntFork.db', "#{dir}/out.db")
      assert status.success?
      assert_tasks_resumed(log)
      assert_match(/Format Version 19/, File.open("#{dir}/out.db", &:readline))
    end
  end

  def test_that_a_stunt_fork_text_database_is_refused_without_the_option
    Dir.mktmpdir do |dir|
      log, status = run_moo('tests/StuntFork.db', "#{dir}/out.db")
      assert !status.success?
      assert log.any? { |l| l =~ /load it with --stunt-fork-db/ }
    end
  end

  def test_that_tasks_in_a_stunt_fork_jsonl_database_resume
    Dir.mktmpdir do |dir|
      log, status = run_moo('tests/StuntFork.jsonl', "#{dir}/out.db")
      assert status.success?
      assert_tasks_resumed(log)
    end
  end

  def test_that_tasks_in_a_stunt_fork_sqlite_database_resume
    Dir.mktmpdir do |dir|
      # (SQLite opens even a database it only reads for writing.)
      FileUtils.cp('tests/StuntFork.sqlite', "#{dir}/fork.sqlite")
      log, status = run_moo("#{dir}/fork.sqlite", "#{dir}/out.sqlite")
      omit_without_sqlite(log)
      assert status.success?
      assert_tasks_resumed(log)
      assert FileUtils.compare_file('tests/StuntFork.sqlite', "#{dir}/fork.sqlite")
      assert !File.exist?("#{dir}/fork.sqlite.stunt-fork")
    end
  end

  def test_that_a_stunt_fork_sqlite_database_converted_in_place_is_kept
    Dir.mktmpdir do |dir|
      db = "#{dir}/fork.sqlite"
      FileUtils.cp('tests/StuntFork.sqlite', db)
      log, status = run_moo(db, db)
      omit_without_sqlite(log)
      assert status.success?
      assert_tasks_resumed(log)
      assert FileUtils.compare_file('tests/StuntFork.sqlite', "#{db}.stunt-fork")

      # A second conversion does not replace the first one's copy.
      FileUtils.cp('tests/StuntFork.sqlite', db)
      FileUtils.rm_f(["#{db}-wal", "#{db}-shm"])
      log, status = run_moo(db, db)
      assert !status.success?
      assert log.any? { |l| l =~ /Not replacing .*fork\.sqlite\.stunt-fork exists/ }
      assert FileUtils.compare_file('tests/StuntFork.sqlite', db)
    end
  end

end
