/* transaction_compression-t
 *
 * With binlog_transaction_compression=ON (MySQL 8.0.20+), a transaction is a
 * GTID_LOG_EVENT followed by one TRANSACTION_PAYLOAD_EVENT (type 40) as large
 * as the compressed transaction. The reader must report its GTID and keep
 * streaming, without holding the whole event in memory.
 *
 *   1. Skip unless the session can enable compression and the binlog is ROW.
 *   2. Two small compressed INSERTs: I1=<uuid>:<n>, then I2=<n+1>.
 *   3. One ~48 MB compressed transaction (random bytes do not compress), read
 *      as 3+ protocol packets: I2=<n+2>, and the reader's peak RSS stays
 *      below the event size.
 *   4. One more INSERT: I2=<n+3>, the stream goes on.
 */

#include <fstream>
#include <string>

#include <mysql.h>

#include "binlog_reader_client.h"
#include "binlog_reader_process.h"
#include "command_line.h"
#include "mysql_client.h"
#include "proxysql_gtid.h"
#include "tap.h"
#include "tap_utils.h"

namespace {

const int kTests = 6;
const int kBigRows = 48000;  // 1 KiB each
// The event alone is ~48 MB; reassembling it without copying it would still
// add ~48 MB to the ~11 MB baseline.
const long kMaxPeakKiB = 40 * 1024;

std::string query_value(MySQLClient& db, const char* sql) {
	std::string out;
	if (mysql_query(db.raw(), sql) != 0)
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

// Peak RSS of a process in KiB (VmHWM), or -1.
long peak_rss_kib(pid_t pid) {
	std::ifstream status("/proc/" + std::to_string(pid) + "/status");
	std::string key;
	while (status >> key) {
		long value;
		if (key == "VmHWM:" && status >> value)
			return value;
	}
	return -1;
}

}  // namespace

int main() {
	plan(kTests);

	CommandLine cli;
	MySQLClient db;
	if (!db.connect(cli)) {
		BAIL_OUT("cannot connect to MySQL: %s", db.last_error().c_str());
	}

	if (!db.exec("SET SESSION binlog_transaction_compression = ON")) {
		skip(kTests, "binlog_transaction_compression unavailable (%s)",
		     db.last_error().c_str());
		return exit_status();
	}
	if (query_value(db, "SELECT @@binlog_format") != "ROW") {
		skip(kTests, "binlog_format is not ROW");
		return exit_status();
	}

	db.exec("CREATE DATABASE IF NOT EXISTS binlog_reader_test");
	db.exec("CREATE TABLE IF NOT EXISTS binlog_reader_test.compression_t "
	        "(id INT PRIMARY KEY AUTO_INCREMENT, v INT) ENGINE=InnoDB");
	db.exec("CREATE TABLE IF NOT EXISTS binlog_reader_test.compression_big "
	        "(id INT PRIMARY KEY, b VARBINARY(1024)) ENGINE=InnoDB");
	db.exec("TRUNCATE TABLE binlog_reader_test.compression_big");

	BinlogReaderProcess reader;
	auto reader_host = setup_reader(cli, reader);
	if (reader_host.empty()) {
		BAIL_OUT("failed to start reader");
	}

	BinlogReaderClient client;
	if (!client.connect(reader_host, cli.reader_port, 2000)) {
		BAIL_OUT("cannot connect to reader at %s:%d", reader_host.c_str(),
		         cli.reader_port);
	}

	BinlogReaderMsg st = client.read_line(10000);
	ok(st.valid() && st.kind == "ST" && !st.uuid.empty() && !st.intervals.empty(),
	   "ST= received (raw='%s')", st.raw.c_str());
	if (!st.valid() || st.kind != "ST") {
		return exit_status();
	}
	const std::string expected_uuid = strip_dashes(st.uuid);

	if (!db.exec("INSERT INTO binlog_reader_test.compression_t (v) VALUES (1)")) {
		BAIL_OUT("INSERT failed: %s", db.last_error().c_str());
	}
	BinlogReaderMsg m1 = client.read_line(5000);
	const trxid_t got1 = m1.intervals.empty() ? 0 : m1.intervals[0].start;
	ok(m1.valid() && m1.kind == "I1" && m1.uuid == expected_uuid &&
	       m1.intervals.size() == 1 && got1 > 0,
	   "compressed transaction emits I1=%s:%lld (raw='%s', error='%s')",
	   m1.uuid.c_str(), (long long)got1, m1.raw.c_str(), m1.error.c_str());

	if (!db.exec("INSERT INTO binlog_reader_test.compression_t (v) VALUES (2)")) {
		BAIL_OUT("INSERT failed: %s", db.last_error().c_str());
	}
	BinlogReaderMsg m2 = client.read_line(5000);
	const trxid_t got2 = m2.intervals.empty() ? 0 : m2.intervals[0].start;
	ok(m2.valid() && m2.kind == "I2" && m2.intervals.size() == 1 &&
	       got2 == got1 + 1,
	   "next compressed transaction emits I2=%lld (expected %lld, raw='%s')",
	   (long long)got2, (long long)(got1 + 1), m2.raw.c_str());

	const long rss_before = reader.running() ? peak_rss_kib(reader.pid()) : -1;
	db.exec("SET SESSION cte_max_recursion_depth = " + std::to_string(kBigRows));
	if (!db.exec("INSERT INTO binlog_reader_test.compression_big (id, b) "
	             "WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < " +
	             std::to_string(kBigRows) + ") SELECT n, RANDOM_BYTES(1024) FROM s")) {
		BAIL_OUT("big INSERT failed: %s", db.last_error().c_str());
	}
	BinlogReaderMsg m3 = client.read_line(60000);
	const trxid_t got3 = m3.intervals.empty() ? 0 : m3.intervals[0].start;
	ok(m3.valid() && m3.kind == "I2" && m3.intervals.size() == 1 &&
	       got3 == got1 + 2,
	   "~48 MB compressed transaction emits I2=%lld (expected %lld, raw='%s', error='%s')",
	   (long long)got3, (long long)(got1 + 2), m3.raw.c_str(), m3.error.c_str());

	if (!db.exec("INSERT INTO binlog_reader_test.compression_t (v) VALUES (3)")) {
		BAIL_OUT("INSERT failed: %s", db.last_error().c_str());
	}
	BinlogReaderMsg m4 = client.read_line(5000);
	const trxid_t got4 = m4.intervals.empty() ? 0 : m4.intervals[0].start;
	ok(m4.valid() && m4.kind == "I2" && m4.intervals.size() == 1 &&
	       got4 == got1 + 3,
	   "the stream goes on after it: I2=%lld (expected %lld, raw='%s')",
	   (long long)got4, (long long)(got1 + 3), m4.raw.c_str());

	// I2 for the big transaction comes from its GTID event, before its payload:
	// measure once the next transaction shows the payload was read. Absolute
	// peak, as the reader may also have read such an event at startup.
	if (rss_before > 0) {
		const long peak = peak_rss_kib(reader.pid());
		ok(peak > 0 && peak < kMaxPeakKiB,
		   "reader peak RSS %ld KiB (limit %ld KiB, %ld KiB before): the event is not held whole",
		   peak, kMaxPeakKiB, rss_before);
	} else {
		skip(1, "reader not spawned by the test: its memory cannot be read");
	}

	return exit_status();
}
