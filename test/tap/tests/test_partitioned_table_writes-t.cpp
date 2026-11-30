/* test_partitioned_table_writes-t
 *
 * Regression test: row events on a partitioned table must not crash the
 * reader.
 *
 * MySQL 8.0.16+ writes the partition id into the extra_data field of
 * WRITE/UPDATE/DELETE_ROWS_EVENT (v2) for partitioned tables. Connector/C
 * 3.4.8 copied that payload through a NULL pointer inside
 * mariadb_rpl_fetch(), killing the reader with SIGSEGV on the first such
 * event (see patches/mariadb_rpl_rows_extra_data.patch).
 *
 *   1. Reset GTID state.
 *   2. Start reader (streaming mode).
 *   3. Open client, drain ST=.
 *   4. INSERT, UPDATE and DELETE on a HASH-partitioned table
 *      (one transaction each).
 *   5. Assert the reader emits one line per transaction with strictly
 *      consecutive trxids, i.e. it survived every row event.
 *
 * On MySQL 5.7 rows events carry no partition info; the test still passes
 * there and simply exercises the plain path.
 */

#include <string>
#include <vector>

#include "binlog_reader_client.h"
#include "binlog_reader_process.h"
#include "command_line.h"
#include "mysql_client.h"
#include "proxysql_gtid.h"
#include "tap.h"
#include "tap_utils.h"

int main() {
	plan(2);

	const std::vector<std::string> statements = {
		"INSERT INTO binlog_reader_test.partitioned_t VALUES (1, 1), (2, 2), (3, 3)",
		"UPDATE binlog_reader_test.partitioned_t SET v = v + 1",
		"DELETE FROM binlog_reader_test.partitioned_t",
	};
	const int expected_lines = (int)statements.size();

	CommandLine cli;
	diag("target MySQL %s:%d (version=%s)", cli.mysql_host.c_str(),
	     cli.mysql_port, cli.mysql_version.empty() ? "?" : cli.mysql_version.c_str());

	MySQLClient db;
	if (!db.connect(cli)) {
		BAIL_OUT("cannot connect to MySQL: %s", db.last_error().c_str());
	}

	if (!cli.reader_bin.empty())  // reset gtid only in spawn mode
		db.reset_gtid_set();

	db.exec("CREATE DATABASE IF NOT EXISTS binlog_reader_test");
	db.exec("DROP TABLE IF EXISTS binlog_reader_test.partitioned_t");
	if (!db.exec("CREATE TABLE binlog_reader_test.partitioned_t "
	             "(id INT PRIMARY KEY, v INT) "
	             "PARTITION BY HASH(id) PARTITIONS 4")) {
		BAIL_OUT("CREATE TABLE failed: %s", db.last_error().c_str());
	}

	BinlogReaderProcess reader;
	auto reader_host = setup_reader(cli, reader);
	if (reader_host.empty()) {
		BAIL_OUT("failed to start reader");
	}

	BinlogReaderClient client;
	if (!client.connect(reader_host, cli.reader_port, 2000)) {
		BAIL_OUT("client connect failed");
	}
	BinlogReaderMsg st = client.read_line(5000);
	if (!st.valid() || st.kind != "ST") {
		BAIL_OUT("no ST (error='%s')", st.error.c_str());
	}

	for (const std::string& statement : statements) {
		if (!db.exec(statement)) {
			BAIL_OUT("'%s' failed: %s", statement.c_str(), db.last_error().c_str());
		}
	}

	std::vector<trxid_t> trxids;
	for (int i = 0; i < expected_lines; ++i) {
		BinlogReaderMsg m = client.read_line(5000);
		if (!m.valid() || (m.kind != "I1" && m.kind != "I2") ||
		    m.intervals.size() != 1) {
			diag("line %d: kind='%s' error='%s' raw='%s'",
			     i, m.kind.c_str(), m.error.c_str(), m.raw.c_str());
			break;
		}
		trxids.push_back(m.intervals[0].start);
	}

	ok((int)trxids.size() == expected_lines,
	   "reader survived partitioned-table row events: received %zu/%d lines",
	   trxids.size(), expected_lines);

	bool consecutive = !trxids.empty();
	for (size_t i = 1; i < trxids.size(); ++i) {
		if (trxids[i] != trxids[i - 1] + 1) {
			consecutive = false;
			diag("non-consecutive at i=%zu: %lld -> %lld",
			     i, (long long)trxids[i - 1], (long long)trxids[i]);
			break;
		}
	}
	ok(consecutive, "%d trxids are strictly consecutive", expected_lines);

	return exit_status();
}
