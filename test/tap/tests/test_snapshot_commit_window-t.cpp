/* test_snapshot_commit_window-t
 *
 * MySQL's SHOW BINARY LOG STATUS reads gtid_executed before File/Position. A
 * transaction waiting for its semi-sync ACK is already in the binlog (before
 * Position) but not yet in gtid_executed. The reader must still report it.
 *
 *   1. enable semi-sync on the source, with no replica and a long timeout;
 *   2. from a second connection, commit a known GTID: it waits for the ACK;
 *   3. start the reader during that wait (its snapshot misses that GTID);
 *   4. disable semi-sync: the commit completes, and the reader must report it,
 *      in ST= or in the next message.
 *
 * Needs MySQL 8.0.26+ (rpl_semi_sync_source) and spawn mode. Restores the
 * semi-sync settings it changed.
 */

#include <chrono>
#include <limits>
#include <string>
#include <thread>

#include <mysql.h>

#include "binlog_reader_client.h"
#include "binlog_reader_process.h"
#include "command_line.h"
#include "mysql_client.h"
#include "tap.h"
#include "tap_utils.h"

namespace {

std::string query_value(MySQLClient& db, const std::string& sql) {
	std::string out;
	if (mysql_query(db.raw(), sql.c_str()) != 0)
		return out;
	MYSQL_RES* r = mysql_store_result(db.raw());
	if (!r)
		return out;
	MYSQL_ROW row = mysql_fetch_row(r);
	if (row && row[0])
		out = row[0];
	mysql_free_result(r);
	return out;
}

}  // namespace

int main() {
	CommandLine cli;
	if (cli.reader_bin.empty())
		skip_all("snapshot_commit_window-t requires spawn mode");

	MySQLClient db;
	if (!db.connect(cli))
		BAIL_OUT("cannot connect to MySQL: %s", db.last_error().c_str());

	const bool was_installed =
	    query_value(db, "SELECT COUNT(*) FROM information_schema.PLUGINS "
	                    "WHERE PLUGIN_NAME = 'rpl_semi_sync_source'") == "1";
	if (!was_installed &&
	    !db.exec("INSTALL PLUGIN rpl_semi_sync_source SONAME 'semisync_source.so'"))
		skip_all("rpl_semi_sync_source unavailable (%s)", db.last_error().c_str());

	plan(3);

	const std::string old_timeout =
	    query_value(db, "SELECT @@GLOBAL.rpl_semi_sync_source_timeout");
	const std::string old_wait_point =
	    query_value(db, "SELECT @@GLOBAL.rpl_semi_sync_source_wait_point");
	auto restore = [&]() {
		db.exec("SET GLOBAL rpl_semi_sync_source_enabled = OFF");
		db.exec("SET GLOBAL rpl_semi_sync_source_timeout = " + old_timeout);
		db.exec("SET GLOBAL rpl_semi_sync_source_wait_point = '" + old_wait_point + "'");
		if (!was_installed)
			db.exec("UNINSTALL PLUGIN rpl_semi_sync_source");
	};

	if (!db.exec("CREATE DATABASE IF NOT EXISTS binlog_reader_test") ||
	    !db.exec("CREATE TABLE IF NOT EXISTS binlog_reader_test.commit_window_t "
	             "(id INT PRIMARY KEY AUTO_INCREMENT)")) {
		restore();
		BAIL_OUT("cannot create test fixture: %s", db.last_error().c_str());
	}

	const std::string uuid = query_value(db, "SELECT @@server_uuid");
	trxid_t max_trxid = 0;
	{
		// Highest trxid of this server's UUID in gtid_executed.
		const std::string executed = db.gtid_executed();
		size_t pos = executed.find(uuid);
		if (pos != std::string::npos) {
			pos += uuid.size();
			while (pos < executed.size() && executed[pos] == ':') {
				size_t end = executed.find_first_of(":,", pos + 1);
				const std::string iv = executed.substr(pos + 1, end - pos - 1);
				const size_t dash = iv.find('-');
				max_trxid = std::stoull(dash == std::string::npos ? iv : iv.substr(dash + 1));
				pos = end == std::string::npos ? executed.size() : end;
			}
		}
	}
	const trxid_t expected = max_trxid + 1000;
	const std::string expected_gtid = uuid + ":" + std::to_string(expected);

	if (!db.exec("SET GLOBAL rpl_semi_sync_source_wait_point = 'AFTER_SYNC'") ||
	    !db.exec("SET GLOBAL rpl_semi_sync_source_timeout = 30000") ||
	    !db.exec("SET GLOBAL rpl_semi_sync_source_enabled = ON")) {
		restore();
		BAIL_OUT("cannot enable semi-sync: %s", db.last_error().c_str());
	}

	// The commit waits for an ACK that no replica sends.
	MySQLClient writer;
	if (!writer.connect(cli)) {
		restore();
		BAIL_OUT("cannot open the writer connection: %s", writer.last_error().c_str());
	}
	bool committed = false;
	std::thread commit([&]() {
		committed = writer.exec("SET GTID_NEXT = '" + expected_gtid + "'") &&
		            writer.exec("INSERT INTO binlog_reader_test.commit_window_t VALUES ()") &&
		            writer.exec("SET GTID_NEXT = 'AUTOMATIC'");
	});

	bool waiting = false;
	for (int i = 0; i < 100 && !waiting; i++) {
		waiting = query_value(db, "SELECT COUNT(*) FROM performance_schema.threads "
		                          "WHERE PROCESSLIST_STATE LIKE '%semi-sync%'") != "0";
		if (!waiting)
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
	}
	if (!waiting) {
		restore();
		commit.join();
		BAIL_OUT("the commit did not wait for a semi-sync ACK");
	}

	BinlogReaderProcess reader;
	const std::string reader_host = setup_reader(cli, reader);
	BinlogReaderClient client;
	const bool connected = !reader_host.empty() &&
	                       client.connect(reader_host, cli.reader_port, 2000);
	const BinlogReaderMsg st = connected ? client.read_line(5000) : BinlogReaderMsg();

	// Release the commit.
	db.exec("SET GLOBAL rpl_semi_sync_source_enabled = OFF");
	commit.join();
	if (!connected) {
		restore();
		BAIL_OUT("cannot start or reach the reader");
	}

	ok(st.valid() && st.kind == "ST", "ST= received (raw='%s')", st.raw.c_str());
	ok(committed, "the waiting transaction commits once semi-sync is off (%s)",
	   writer.last_error().c_str());

	// ST= is sent when the client connects, with every GTID the reader knows
	// by then: the transaction may already be in it, or come as I1 later.
	bool in_st = false;
	for (const auto& iv : st.intervals)
		in_st = in_st || (iv.start <= expected && expected <= iv.end);
	BinlogReaderMsg update;
	if (!in_st)
		update = client.read_line(8000);
	const bool in_update = update.valid() && update.kind == "I1" &&
	                       update.intervals.size() == 1 &&
	                       update.uuid == strip_dashes(uuid) &&
	                       update.intervals[0].start == expected &&
	                       update.intervals[0].end == expected;
	ok(in_st || in_update,
	   "reader reports the transaction committed during its snapshot, %s "
	   "(in ST=: %d, next message raw='%s', error='%s')",
	   expected_gtid.c_str(), in_st, update.raw.c_str(), update.error.c_str());

	restore();
	return exit_status();
}
