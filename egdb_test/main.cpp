/*
 * egdb_test, the endgame database driver regression test.
 *
 * The database paths and the choice of tests come from command-line options, usually
 * given in an options file: egdb_test @egdb_test/intl.ini. Run with no options for a list.
 * All output goes to a log file. The console gets one line per test, or everything
 * with --verbose. Each test starts with a banner in the log. The run stops at the first
 * error, and the last line is "Tests complete, no errors" when every test passed.
 *
 * Builds on Windows (Visual Studio) and Linux (CMake, gcc or clang); keep it portable.
 */
#include "builddb/indexing.h"
#include "egdb/dtw_search.h"
#include "egdb/egdb_intl.h"
#include "egdb/mtc_probe.h"
#include "egdb/slice.h"
#include "egdb/wld_search.h"
#include "engine/bicoef.h"
#include "engine/bitcount.h"
#include "engine/board.h"
#include "engine/fen.h"
#include "engine/lock.h"
#include "engine/move_api.h"
#include "engine/project.h"	// ARRAY_SIZE
#include "engine/reverse.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <string>
#include <vector>

#ifdef USE_MULTI_THREADING
	#include <thread>
#endif

#ifdef _MSC_VER
	#include <direct.h>		/* _mkdir, _rmdir */
#else
	#include <sys/stat.h>	/* mkdir */
	#include <unistd.h>		/* rmdir */
#endif

using namespace egdb_interface;

#define DEFAULT_LOG "egdb_test.log"
#define DEFAULT_MTC_POSITIONS "egdb_test/10x10 HighMtc.txt"

#if INTPTR_MAX == INT64_MAX
#define PLATFORM "64-bit"
#define DEFAULT_CACHEMEM 3000
#else
#define PLATFORM "32-bit"
#define DEFAULT_CACHEMEM 1500
#endif

namespace egdb_interface {
	extern LOCK_TYPE *get_tun_v1_lock();
	extern LOCK_TYPE *get_tun_v2_lock();
	extern LOCK_TYPE *get_mtc_lock();
	extern LOCK_TYPE *get_dtw_lock();
}

/* Options. */
int speedup = 1;				/* 1 for the most thorough tests, 5 or 10 for fast testing. */
int cachemem = DEFAULT_CACHEMEM;	/* Driver cache in MB for the WLD databases. */
int nthreads = 4;				/* For the multi-threaded test. */
bool verbose = false;
const char *logname = DEFAULT_LOG;
const char *mtc_positions = DEFAULT_MTC_POSITIONS;

/*
 * The databases. The name is also the option that gives its path. A database with
 * no path is not tested.
 */
struct DATABASE {
	const char *name;
	const char *path;
	EGDB_TYPE type;
	const char *description;
	bool has_crcs;		/* The driver has a list of file CRCs for the CRC test. */
};

DATABASE dbs[] = {
	{"wld-v2", nullptr, EGDB_WLD_TUN_V2, "WLD Tunstall v2, 8 pieces", true},
	{"wld-v1", nullptr, EGDB_WLD_TUN_V1, "WLD Tunstall v1, 7 pieces", true},
	{"wld-runlen", nullptr, EGDB_WLD_RUNLEN, "WLD runlen, 6 pieces (legacy, no CRC list)", false},
	{"mtc", nullptr, EGDB_MTC_RUNLEN, "MTC runlen, 8 pieces", true},
	{"dtw", nullptr, EGDB_DTW, "DTW, 7 pieces", true},
};


/* Seconds since start. */
double elapsed_secs(std::chrono::steady_clock::time_point start)
{
	return(std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
}


/*
 * Output. out() writes to the log file, and to the console in verbose mode.
 * console() writes to the console only. report() writes to both.
 */
FILE *logfp;
std::mutex out_lock;


void vformat(std::string &text, const char *fmt, va_list args)
{
	va_list args2;
	char buf[1000];
	int len;

	va_copy(args2, args);
	len = std::vsnprintf(buf, sizeof(buf), fmt, args);
	if (len < 0)
		text = fmt;
	else if (len < (int)sizeof(buf))
		text = buf;
	else {
		std::vector<char> big(len + 1);
		std::vsnprintf(big.data(), big.size(), fmt, args2);
		text = big.data();
	}
	va_end(args2);
}


void out_text(const std::string &text, bool to_log, bool to_console)
{
	std::lock_guard<std::mutex> guard(out_lock);
	if (to_log && logfp) {
		std::fputs(text.c_str(), logfp);
		std::fflush(logfp);
	}
	if (to_console) {
		std::fputs(text.c_str(), stdout);
		std::fflush(stdout);
	}
}


void out(const char *fmt, ...)
{
	va_list args;
	std::string text;

	va_start(args, fmt);
	vformat(text, fmt, args);
	va_end(args);
	out_text(text, true, verbose || !logfp);
}


void console(const char *fmt, ...)
{
	va_list args;
	std::string text;

	va_start(args, fmt);
	vformat(text, fmt, args);
	va_end(args);
	out_text(text, false, true);
}


void report(const char *fmt, ...)
{
	va_list args;
	std::string text;

	va_start(args, fmt);
	vformat(text, fmt, args);
	va_end(args);
	out_text(text, true, true);
}


/* Driver message function. */
void msg_fn(char const *msg)
{
	out("%s", msg);
}


void print_banner(const char *title)
{
	char timestr[20];
	time_t now = time(nullptr);
	const char *dashes = "------------------------------------------------------------------------";

	std::strftime(timestr, sizeof(timestr), "%H:%M:%S", std::localtime(&now));
	out("\n%s\n%s, started %s\n%s\n", dashes, title, timestr, dashes);
}


/*
 * Test results.
 */
enum Test_status {NOT_RUN, PASSED, FAILED, SKIPPED};

struct TEST {
	const char *name;		/* For --tests. */
	const char *title;
	void (*fn)(void);
	bool in_all;			/* Part of the default set, --tests all. */
	bool selected;
	Test_status status;
	double secs;
	std::string note;
};

TEST *current_test;
TEST *test_list;
int num_tests;
void print_summary(void);


void skip_test(const char *fmt, ...)
{
	va_list args;
	std::string text;

	va_start(args, fmt);
	vformat(text, fmt, args);
	va_end(args);
	current_test->status = SKIPPED;
	current_test->note = text;
	out("Skipped: %s\n", text.c_str());
}


/* Add text to the current test's note in the summary. */
void add_note(const char *fmt, ...)
{
	va_list args;
	std::string text;

	va_start(args, fmt);
	vformat(text, fmt, args);
	va_end(args);
	if (current_test->note.size())
		current_test->note += "; ";
	current_test->note += text;
}


/*
 * Report an error and end the run. Safe to call from any thread; the first caller wins,
 * and output from other threads stops when it takes the output lock for the last time.
 */
[[noreturn]] void fail(const char *fmt, ...)
{
	static std::mutex fail_lock;
	va_list args;
	std::string text;

	fail_lock.lock();
	va_start(args, fmt);
	vformat(text, fmt, args);
	va_end(args);
	if (!verbose)
		console("FAILED\n");
	out_text("ERROR: " + text + "\n", true, true);
	if (current_test)
		current_test->status = FAILED;
	print_summary();

	/* Hold the output lock so other threads cannot write, then exit without running destructors. */
	out_lock.lock();
	if (logfp)
		std::fflush(logfp);
	std::fflush(stdout);
	std::_Exit(1);
}


DATABASE *find_db(const char *name)
{
	for (size_t i = 0; i < ARRAY_SIZE(dbs); ++i)
		if (!std::strcmp(dbs[i].name, name))
			return(dbs + i);
	return(nullptr);
}


/* Return the path of a database, or nullptr if it was not given. */
const char *db_path(const char *name)
{
	DATABASE *db = find_db(name);

	if (db)
		return(db->path);
	return(nullptr);
}


/*
 * Check that the database at a path is the expected type, and return its number of pieces.
 * The --options name is used in the messages.
 */
int identify(const char *name)
{
	int max_pieces;
	EGDB_TYPE type;
	DATABASE *db = find_db(name);

	if (egdb_identify(db->path, &type, &max_pieces))
		fail("No database found at --%s %s", name, db->path);
	if (type != db->type)
		fail("The database at --%s %s is type %d, expected %d", name, db->path, (int)type, (int)db->type);
	return(max_pieces);
}


EGDB_DRIVER *open_db(const char *name, int maxpieces, int cache_mb)
{
	char options[40];
	EGDB_DRIVER *handle;
	const char *path = db_path(name);

	if (maxpieces)
		std::snprintf(options, sizeof(options), "maxpieces=%d", maxpieces);
	else
		options[0] = 0;
	out("Opening %s, %s, %s, cache %d MB\n", name, path, maxpieces ? options : "all pieces", cache_mb);
	handle = egdb_open(options, cache_mb, path, msg_fn);
	if (!handle)
		fail("Cannot open db at --%s %s", name, path);
	return(handle);
}


std::string slice_name(Slice const &slice)
{
	char buf[30];

	std::snprintf(buf, sizeof(buf), "db%d-%d%d%d%d", slice.npieces(), slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
	return(buf);
}


/* Step through a slice to make about max_lookups lookups. */
int64_t slice_incr(int64_t size, int64_t max_lookups)
{
	return((std::max)(size / (std::max)(max_lookups, (int64_t)1), (int64_t)1));
}


const char *colorstr(int color)
{
	return(color == BLACK ? "black" : "white");
}


/*
 * Bitboard indexing.
 */
void bb_test(uint32_t index, int num_squares, int num_pieces, int offset, BITBOARD occupied, bool pext)
{
	uint32_t return_index;
	BITBOARD bb, rev_bb, rev_occupied_bb;

	force_pext(pext);

	/* First test index2bitboard_rev() to bitboard2index(). */
	bb = index2bitboard_rev(index, num_squares, num_pieces, offset, occupied);
	rev_bb = reverse_bitboard(bb);
	if (occupied == 0)
		return_index = bitboard2index(rev_bb, offset);
	else {
		rev_occupied_bb = reverse_bitboard(occupied);
		return_index = bitboard2index(rev_bb, offset, rev_occupied_bb);
	}
	if (index != return_index)
		fail("Part 1 bitboard index round trip error, got %u, expected %u, pext %d, num_pieces %d, offset %d, occupied 0x%" PRIx64,
				return_index, index, pext, num_pieces, offset, (uint64_t)occupied);

	/* Test index2bitboard() to bitboard2index_rev(). */
	if (occupied == 0)
		bb = index2bitboard(index, num_squares, num_pieces, offset);
	else
		bb = index2bitboard(index, num_squares, num_pieces, offset, occupied);
	rev_bb = reverse_bitboard(bb);
	rev_occupied_bb = reverse_bitboard(occupied);
	return_index = bitboard2index_rev(rev_bb, offset, rev_occupied_bb);
	if (index != return_index)
		fail("Part 2 bitboard index round trip error, got %u, expected %u, pext %d, num_pieces %d, offset %d, occupied 0x%" PRIx64,
				return_index, index, pext, num_pieces, offset, (uint64_t)occupied);
}


void bitboard_test(void)
{
	int num_squares, num_pieces, offset;
	uint32_t index, range;
	bool saved_pext_state;
	const BITBOARD occupied[] = {0, S1, S15, S4 | S14 | S25 | S26 | S40, S50};

	/* Test the pext path only where it is used: 64-bit builds on a CPU with fast pext. */
	saved_pext_state = cpu_has_pext();
	if (!saved_pext_state)
		add_note("pext not used here, tested without it");
	for (num_pieces = 1; num_pieces <= 6; ++num_pieces) {
		out("bitboard index test, pieces %d\n", num_pieces);
		for (offset = 0; offset < 25; offset = 2 * offset + 1) {
			for (size_t i = 0; i < ARRAY_SIZE(occupied); ++i) {
				num_squares = NUMSQUARES - offset - bitcount64(occupied[i]);
				range = choose(num_squares, num_pieces);
				for (index = 0; index < range; index += (num_pieces < 4 ? 1 :  1 + range / 100)) {
					for (int use_pext = saved_pext_state ? 1 : 0; use_pext >= 0; --use_pext)
						bb_test(index, num_squares, num_pieces, offset, occupied[i], use_pext != 0);
				}
			}
		}
	}
	force_pext(saved_pext_state);		/* Restore normal pext functionality. */
}


/*
 * Slice indexing round trip.
 */
void verify_indexing(Slice const &slice, int64_t max_tests)
{
	int64_t size, index, return_index, incr;
	EGDB_POSITION pos;

	size = getdatabasesize_slice(slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
	incr = slice_incr(size, max_tests);
	for (index = 0; index < size; index += incr) {
		indextoposition_slice(index, &pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
		return_index = position_to_index_slice(&pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
		if (return_index != index)
			fail("index verify error in %s, index %" PRId64 ", return index %" PRId64,
					slice_name(slice).c_str(), index, return_index);
	}
}


void indexing_test(void)
{
	for (Slice slice(2), last(10); slice != last; slice.increment()) {
		out("%s\n", slice_name(slice).c_str());
		verify_indexing(slice, 100000);
	}
}


/*
 * Open options: a db opened with maxpieces=6 has its 6-piece slices but not the 7-piece slices.
 */
void options_test(void)
{
	int value1, value2;
	EGDB_POSITION pos;

	if (!db_path("wld-v2")) {
		skip_test("needs --wld-v2");
		return;
	}
	identify("wld-v2");
	EGDB_DRIVER *db = open_db("wld-v2", 6, 500);
	indextoposition_slice(0, &pos, 2, 1, 3, 0);
	value1 = egdb_lookup(db, &pos, BLACK, 0);
	value2 = egdb_lookup(db, &pos, WHITE, 0);
	out("db6-2130 index 0: black %d, white %d\n", value1, value2);
	if (value1 != EGDB_WIN && value1 != EGDB_LOSS && value1 != EGDB_DRAW)
		fail("No win, loss or draw value for a 6-piece position with maxpieces=6, black to move, got %d", value1);

	indextoposition_slice(0, &pos, 4, 0, 3, 0);
	value1 = egdb_lookup(db, &pos, BLACK, 0);
	value2 = egdb_lookup(db, &pos, WHITE, 0);
	out("db7-4030 index 0: black %d, white %d\n", value1, value2);
	if (value1 != EGDB_SUBDB_UNAVAILABLE || value2 != EGDB_SUBDB_UNAVAILABLE)
		fail("A 7-piece lookup with maxpieces=6 returned black %d, white %d, expected %d (EGDB_SUBDB_UNAVAILABLE)",
				value1, value2, EGDB_SUBDB_UNAVAILABLE);
	egdb_close(db);
}


/*
 * CRC verify of every database given, up to 6 pieces, or 7 pieces in the thorough test.
 * The legacy runlen db has no list of CRCs and is left out.
 */
void crc_test(void)
{
	int tested, abort, max_pieces;
	EGDB_VERIFY_MSGS verify_msgs = {
		"crc failed",
		"ok",
		"errors",
		"no errors"
	};

	tested = 0;
	for (size_t i = 0; i < ARRAY_SIZE(dbs); ++i) {
		if (!dbs[i].path)
			continue;
		if (!dbs[i].has_crcs) {
			add_note("%s has no CRC list", dbs[i].name);
			continue;
		}

		max_pieces = (std::min)(identify(dbs[i].name), speedup >= 5 ? 6 : 7);
		out("\nCRC verify of %s, %s, up to %d pieces\n", dbs[i].name, dbs[i].path, max_pieces);
		EGDB_DRIVER *db = open_db(dbs[i].name, max_pieces, 100);
		abort = 0;
		if (egdb_verify(db, msg_fn, &abort, &verify_msgs))
			fail("CRC verify error in db at --%s %s", dbs[i].name, dbs[i].path);
		egdb_close(db);
		++tested;
	}
	if (!tested)
		skip_test("no database paths");
}


/*
 * Failed open: a directory that egdb_identify() accepts but whose files are incomplete must
 * make egdb_open() return NULL, not crash. The directory gets only the index file that
 * egdb_identify() checks, so the open fails on the missing 2 to 5-piece files. MTC is left
 * out: its driver treats missing files as normal and opens with no data.
 */
const char *badopen_dir = "egdb_test_badopen";

struct BADOPEN_FILE {
	const char *dbname;
	const char *filename;
};

BADOPEN_FILE badopen_files[] = {
	{"wld-v2", "db6-3030.idx1"},
	{"wld-v1", "db6-3030.idx"},
	{"wld-runlen", "db6-3030.idx"},
	{"dtw", "db6-3030.idx_dtw"},
};


int make_dir(const char *path)
{
#ifdef _MSC_VER
	return(_mkdir(path));
#else
	return(mkdir(path, 0777));
#endif
}


int remove_dir(const char *path)
{
#ifdef _MSC_VER
	return(_rmdir(path));
#else
	return(rmdir(path));
#endif
}


/* Return true on error. */
bool copy_file(const char *from, const char *to)
{
	FILE *in, *out;
	char buf[16384];
	size_t count;
	bool error;

	in = std::fopen(from, "rb");
	if (!in)
		return(true);
	out = std::fopen(to, "wb");
	if (!out) {
		std::fclose(in);
		return(true);
	}
	error = false;
	while ((count = std::fread(buf, 1, sizeof(buf), in)) > 0) {
		if (std::fwrite(buf, 1, count, out) != count) {
			error = true;
			break;
		}
	}
	std::fclose(in);
	if (std::fclose(out))
		error = true;
	return(error);
}


void badopen_test(void)
{
	int tested, max_pieces;
	EGDB_TYPE type;
	std::string from, to;
	EGDB_DRIVER *handle;

	make_dir(badopen_dir);		/* It may be left over from an earlier run. */
	tested = 0;
	for (size_t i = 0; i < ARRAY_SIZE(badopen_files); ++i) {
		DATABASE *db = find_db(badopen_files[i].dbname);
		if (!db->path) {
			add_note("no path for %s", db->name);
			continue;
		}
		identify(db->name);
		from = std::string(db->path) + "/" + badopen_files[i].filename;
		to = std::string(badopen_dir) + "/" + badopen_files[i].filename;
		if (copy_file(from.c_str(), to.c_str()))
			fail("Cannot copy %s to %s", from.c_str(), to.c_str());

		out("\n%s: %s with only %s\n", db->name, badopen_dir, badopen_files[i].filename);
		if (egdb_identify(badopen_dir, &type, &max_pieces) || type != db->type)
			fail("egdb_identify() does not see %s as a %s db", badopen_dir, db->name);
		handle = egdb_open("", 100, badopen_dir, msg_fn);
		if (handle) {
			egdb_close(handle);
			fail("egdb_open() of an incomplete %s db returned a handle, expected NULL", db->name);
		}
		out("egdb_open() returned NULL, as expected\n");
		std::remove(to.c_str());
		++tested;
	}
	remove_dir(badopen_dir);
	if (!tested)
		skip_test("needs --wld-v2, --wld-v1, --wld-runlen or --dtw");
}


/*
 * Mutual exclusion: while the test holds a driver's lock, a lookup in another thread must wait.
 */
#ifdef USE_MULTI_THREADING

void parallel_read(EGDB_DRIVER *db, Slice slice, std::atomic<bool> &done)
{
	EGDB_POSITION pos;

	indextoposition_slice(0, &pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
	egdb_lookup(db, &pos, EGDB_BLACK, 0);
	done = true;
}


/* The lookup is in a 6-piece slice that the db has data for, so that it reaches the lock. */
void test_mutual_exclusion(const char *name, LOCK_TYPE *m, Slice slice)
{
	std::atomic<bool> done(false);

	out("\nTesting mutual exclusion, %s, %s, lookup in %s\n", name, db_path(name), slice_name(slice).c_str());
	identify(name);

	/* Open with minimum cache memory, so that all lookups will have to go to disk. */
	EGDB_DRIVER *db = open_db(name, 6, 0);
	std::chrono::milliseconds delay_time(2000);
	m->lock();
	std::thread threadobj(parallel_read, db, slice, std::ref(done));
	std::this_thread::sleep_for(delay_time);
	if (done) {
		m->unlock();
		threadobj.join();
		fail("Lock did not enforce mutual exclusion in %s.", name);
	}
	m->unlock();
	threadobj.join();
	if (!done)
		fail("Releasing the lock did not end mutual exclusion in %s.", name);
	egdb_close(db);
}

#endif


void mutex_test(void)
{
#ifdef USE_MULTI_THREADING
	struct {
		const char *name;
		LOCK_TYPE *lock;
		Slice slice;
	} locks[] = {
		{"wld-v1", get_tun_v1_lock(), Slice(2, 1, 2, 1)},
		{"wld-v2", get_tun_v2_lock(), Slice(2, 1, 2, 1)},
		{"mtc", get_mtc_lock(), Slice(2, 2, 1, 1)},		/* There is no db6-2121 mtc file. */
		{"dtw", get_dtw_lock(), Slice(2, 1, 2, 1)},
	};
	int tested = 0;

	for (size_t i = 0; i < ARRAY_SIZE(locks); ++i) {
		if (db_path(locks[i].name)) {
			test_mutual_exclusion(locks[i].name, locks[i].lock, locks[i].slice);
			++tested;
		}
		else
			add_note("no path for %s", locks[i].name);
	}
	if (!tested)
		skip_test("needs --wld-v1, --wld-v2, --mtc or --dtw");
#else
	skip_test("built without USE_MULTI_THREADING");
#endif
}


/*
 * Compare two databases over the slices they both have. If either one excludes some
 * positions with captures for the side not to move, positions with a capture for either
 * side are left out. In the 7 and 8-piece slices, a db may have only one side to move.
 */
struct DB_INFO {
	EGDB_DRIVER *handle;
	bool excludes_some_nonside_captures;
	bool excludes_some_sidetomove_colors;
};


void compare_slice(DB_INFO *db1, DB_INFO *db2, Slice const &slice, int64_t max_lookups)
{
	int64_t size, index, incr;
	int value1, value2;
	bool black_ok, white_ok;
	EGDB_POSITION pos;

	out("Comparing %s\n", slice_name(slice).c_str());
	size = getdatabasesize_slice(slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
	incr = slice_incr(size, max_lookups);

	black_ok = true;
	white_ok = true;
	if (slice.npieces() >= 7) {
		indextoposition_slice(0, &pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
		DB_INFO *both[] = {db1, db2};
		for (int k = 0; k < 2; ++k) {
			if (!both[k]->excludes_some_sidetomove_colors)
				continue;
			if (egdb_lookup(both[k]->handle, &pos, BLACK, 0) == EGDB_UNKNOWN)
				black_ok = false;
			if (egdb_lookup(both[k]->handle, &pos, WHITE, 0) == EGDB_UNKNOWN)
				white_ok = false;
		}
		if (!black_ok && !white_ok)
			fail("Between the two dbs, neither black nor white can be probed in %s.", slice_name(slice).c_str());
	}

	for (index = 0; index < size; index += incr) {
		indextoposition_slice(index, &pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
		if (slice.npieces() >= 7) {
			if (db1->excludes_some_nonside_captures || db2->excludes_some_nonside_captures) {
				if (canjump((BOARD *)&pos, BLACK))
					continue;
				if (canjump((BOARD *)&pos, WHITE))
					continue;
			}
		}
		for (int color = BLACK; color <= WHITE; ++color) {
			if ((color == BLACK && !black_ok) || (color == WHITE && !white_ok))
				continue;
			if (canjump((BOARD *)&pos, color))
				continue;
			value1 = egdb_lookup(db1->handle, &pos, color, 0);
			value2 = egdb_lookup(db2->handle, &pos, color, 0);
			if (value1 != value2)
				fail("Compare error in %s, index %" PRId64 ", %s to move, values %d and %d",
						slice_name(slice).c_str(), index, colorstr(color), value1, value2);
		}
	}
}


void set_db_info(DB_INFO &info, EGDB_TYPE type)
{
	info.excludes_some_nonside_captures = (type == EGDB_WLD_TUN_V2);
	info.excludes_some_sidetomove_colors = (type == EGDB_WLD_TUN_V2);
}


/* Compare a database with wld-v2, up to maxpieces. */
void compare_with_v2(const char *name, int maxpieces)
{
	DB_INFO db1, db2;
	auto t0 = std::chrono::steady_clock::now();

	if (!db_path(name) || !db_path("wld-v2")) {
		skip_test("needs --%s and --wld-v2", name);
		return;
	}
	maxpieces = (std::min)(maxpieces, (std::min)(identify(name), identify("wld-v2")));
	out("Compare %s, %s with wld-v2, %s, up to %d pieces\n", name, db_path(name), db_path("wld-v2"), maxpieces);
	db1.handle = open_db("wld-v2", maxpieces, cachemem / 2);
	set_db_info(db1, EGDB_WLD_TUN_V2);
	db2.handle = open_db(name, maxpieces, cachemem / 2);
	set_db_info(db2, find_db(name)->type);
	for (Slice slice(2), last(maxpieces + 1); slice != last; slice.increment()) {
		if (slice.nb() > 5)
			continue;
		out("%.2fsec: ", elapsed_secs(t0));
		compare_slice(&db1, &db2, slice, 50000 / speedup);
	}
	egdb_close(db2.handle);
	egdb_close(db1.handle);
}


void compare_v1_test(void)
{
	compare_with_v2("wld-v1", 7);
}


void compare_runlen_test(void)
{
	compare_with_v2("wld-runlen", 6);
}


/*
 * Self-verify: compare each db value with the value from a search of the successors.
 */
void self_verify_slice(wld_search *db, Slice const &slice, int64_t max_lookups)
{
	int64_t size, index, incr;
	int value1, value2;
	bool black_ok, white_ok;
	EGDB_POSITION pos;

	out("self verifying %s\n", slice_name(slice).c_str());
	size = getdatabasesize_slice(slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
	incr = slice_incr(size, max_lookups);

	/* If npieces >= 7, some slices do not have positions for both colors. */
	black_ok = true;
	white_ok = true;
	if (slice.npieces() >= 7 && db->egdb_excludes_some_nonside_caps) {
		indextoposition_slice(0, &pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
		if (egdb_lookup(db->handle, &pos, BLACK, 0) == EGDB_UNKNOWN)
			black_ok = false;
		if (egdb_lookup(db->handle, &pos, WHITE, 0) == EGDB_UNKNOWN)
			white_ok = false;
		if (!black_ok && !white_ok)
			fail("Neither black nor white can be probed in %s.", slice_name(slice).c_str());
	}

	for (index = 0; index < size; index += incr) {
		indextoposition_slice(index, &pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
		if (db->requires_nonside_capture_test((BOARD *)&pos)) {
			if (canjump((BOARD *)&pos, BLACK))
				continue;
			if (canjump((BOARD *)&pos, WHITE))
				continue;
		}
		for (int color = BLACK; color <= WHITE; ++color) {
			if ((color == BLACK && !black_ok) || (color == WHITE && !white_ok))
				continue;
			if (canjump((BOARD *)&pos, color))
				continue;
			value1 = egdb_lookup(db->handle, &pos, color, 0);
			value2 = db->lookup_with_search((BOARD *)&pos, color, true);
			if (value1 != value2 && value2 != EGDB_UNKNOWN)
				fail("Self-verify error in %s, index %" PRId64 ", %s to move, db value %d, search value %d",
						slice_name(slice).c_str(), index, colorstr(color), value1, value2);
		}
	}
}


/* Self-verify wld-v2 with a given cache size. */
void self_verify(int cache_mb)
{
	int maxpieces;
	auto t0 = std::chrono::steady_clock::now();

	maxpieces = identify("wld-v2");
	EGDB_DRIVER *handle = open_db("wld-v2", maxpieces, cache_mb);
	wld_search db(handle);
	db.set_msg_fn(msg_fn);	/* search limit notes go to the log */
	db.set_search_timeout(5000);
	for (Slice slice(2), last(db.dbpieces + 1); slice != last; slice.increment()) {
		if (slice.nb() > db.dbpieces_1side)
			continue;
		out("%.2fsec: ", elapsed_secs(t0));
		self_verify_slice(&db, slice, (std::max)(10000 / speedup, 20));
	}
	egdb_close(handle);
}


void self_verify_test(void)
{
	if (!db_path("wld-v2")) {
		skip_test("needs --wld-v2");
		return;
	}
	self_verify(cachemem);
}


/* The same, with the driver's minimum cache, so that most lookups read from disk. */
void min_cache_test(void)
{
	if (!db_path("wld-v2")) {
		skip_test("needs --wld-v2");
		return;
	}
	self_verify(0);
}


/*
 * Search statistics: the nodes and time of wld_search::lookup_with_search() on the positions that
 * need a search. It samples each slice the same way as self-verify, and makes two kinds of calls:
 *   forced: the root searched even when it could be looked up, as in self-verify;
 *   normal: force_root_search false (captures, non-side captures, side to move not in the db),
 *           counted only when the call searched (more than 1 node).
 * The node limit, not a time limit, ends the long searches, so the node counts do not depend on
 * the cache or the machine and can be compared between versions of the search.
 */
#define SEARCH_STATS_MAXNODES 10000000
#define SEARCH_STATS_WORST 30

struct SEARCH_CALL {
	int npieces;
	bool forced;
	bool limit_hit;
	int color;
	int value;
	int nodes;
	double msec;
	EGDB_POSITION pos;
};


const char *valuestr(int value)
{
	switch (value) {
	case EGDB_WIN:
		return("win");
	case EGDB_LOSS:
		return("loss");
	case EGDB_DRAW:
		return("draw");
	case EGDB_WIN_OR_DRAW:
		return("win/draw");
	case EGDB_DRAW_OR_LOSS:
		return("draw/loss");
	case EGDB_UNKNOWN:
		return("unknown");
	default:
		return("other");
	}
}


/* --search-values FILE: write the value of every search-stats call, to compare versions of the search. */
const char *search_values_name;
int search_tt_bits = 18;		/* --search-tt-bits: wld_search hashtable size, 0 for none. */
FILE *search_values_fp;


void search_call(wld_search *db, EGDB_POSITION &pos, int color, int npieces, bool forced, std::vector<SEARCH_CALL> &calls)
{
	SEARCH_CALL call;
	auto t0 = std::chrono::steady_clock::now();

	call.value = db->lookup_with_search((BOARD *)&pos, color, forced);
	call.msec = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
	call.nodes = db->get_nodes();
	if (search_values_fp) {
		char fen[150];

		print_fen((BOARD *)&pos, color, fen);
		std::fprintf(search_values_fp, "%s %s %s\n", forced ? "forced" : "normal",
				db->get_limit_hit() ? "limit" : valuestr(call.value), fen);
	}
	if (!forced && call.nodes <= 1)
		return;
	call.limit_hit = db->get_limit_hit();
	if (forced && !call.limit_hit && call.value != egdb_lookup(db->handle, &pos, color, 0)) {
		char fen[150];

		print_fen((BOARD *)&pos, color, fen);
		fail("Search value %s is not the db value %s: %s", valuestr(call.value),
				valuestr(egdb_lookup(db->handle, &pos, color, 0)), fen);
	}
	call.npieces = npieces;
	call.forced = forced;
	call.color = color;
	call.pos = pos;
	calls.push_back(call);
}


void search_stats_slice(wld_search *db, Slice const &slice, int64_t max_lookups, std::vector<SEARCH_CALL> &calls)
{
	int64_t size, index, incr;
	bool black_ok, white_ok, nonside_caps;
	EGDB_POSITION pos;

	out("search stats %s\n", slice_name(slice).c_str());
	size = getdatabasesize_slice(slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
	incr = slice_incr(size, max_lookups);

	/* If npieces >= 7, some slices do not have positions for both colors. */
	black_ok = true;
	white_ok = true;
	if (slice.npieces() >= 7 && db->egdb_excludes_some_nonside_caps) {
		indextoposition_slice(0, &pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
		if (egdb_lookup(db->handle, &pos, BLACK, 0) == EGDB_UNKNOWN)
			black_ok = false;
		if (egdb_lookup(db->handle, &pos, WHITE, 0) == EGDB_UNKNOWN)
			white_ok = false;
	}

	for (index = 0; index < size; index += incr) {
		indextoposition_slice(index, &pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
		nonside_caps = false;
		if (db->requires_nonside_capture_test((BOARD *)&pos))
			if (canjump((BOARD *)&pos, BLACK) || canjump((BOARD *)&pos, WHITE))
				nonside_caps = true;
		for (int color = BLACK; color <= WHITE; ++color) {
			search_call(db, pos, color, slice.npieces(), false, calls);

			/* The forced searches of self-verify. */
			if (nonside_caps)
				continue;
			if ((color == BLACK && !black_ok) || (color == WHITE && !white_ok))
				continue;
			if (canjump((BOARD *)&pos, color))
				continue;
			search_call(db, pos, color, slice.npieces(), true, calls);
		}
	}
}


/* Print the statistics of the calls with a given number of pieces (0 for all) and kind. */
void print_search_stats(std::vector<SEARCH_CALL> const &calls, int npieces, bool forced)
{
	int count, limits, buckets[5];
	int64_t nodes;
	double msec, maxmsec;
	std::vector<double> times;

	count = 0;
	limits = 0;
	nodes = 0;
	msec = 0;
	maxmsec = 0;
	std::memset(buckets, 0, sizeof(buckets));
	for (auto const &c : calls) {
		if (c.forced != forced || (npieces && c.npieces != npieces))
			continue;
		++count;
		nodes += c.nodes;
		msec += c.msec;
		maxmsec = (std::max)(maxmsec, c.msec);
		times.push_back(c.msec);
		if (c.limit_hit)
			++limits;
		if (c.msec < 1)
			++buckets[0];
		else if (c.msec < 10)
			++buckets[1];
		else if (c.msec < 100)
			++buckets[2];
		else if (c.msec < 1000)
			++buckets[3];
		else
			++buckets[4];
	}
	if (count == 0)
		return;

	std::sort(times.begin(), times.end());
	report("%-6s %-2s %7d %13" PRId64 " %9.0f %8.3f %8.3f %8.3f %9.1f %7d %6d %6d %5d %5d %5d\n",
			forced ? "forced" : "normal", npieces ? std::to_string(npieces).c_str() : "all",
			count, nodes, (double)nodes / count, msec / count, times[count / 2], times[(count * 99) / 100], maxmsec,
			buckets[0], buckets[1], buckets[2], buckets[3], buckets[4], limits);
}


void search_stats_test(void)
{
	int maxpieces;
	char fen[150];
	std::vector<SEARCH_CALL> calls;
	auto t0 = std::chrono::steady_clock::now();

	if (!db_path("wld-v2")) {
		skip_test("needs --wld-v2");
		return;
	}
	if (search_values_name) {
		search_values_fp = std::fopen(search_values_name, "w");
		if (!search_values_fp)
			fail("Cannot write %s", search_values_name);
	}
	maxpieces = identify("wld-v2");
	EGDB_DRIVER *handle = open_db("wld-v2", maxpieces, cachemem);
	wld_search db(handle);
	db.set_search_timeout(0);
	db.set_maxnodes(SEARCH_STATS_MAXNODES);
	db.set_hashtable_bits(search_tt_bits);
	for (Slice slice(2), last(db.dbpieces + 1); slice != last; slice.increment()) {
		if (slice.nb() > db.dbpieces_1side)
			continue;
		out("%.2fsec: ", elapsed_secs(t0));
		search_stats_slice(&db, slice, (std::max)(10000 / speedup, 20), calls);
	}
	if (search_values_fp) {
		std::fclose(search_values_fp);
		search_values_fp = nullptr;
	}

	/* Some hard positions, searched with an empty hashtable. */
	struct {
		const char *fen;
		bool forced;
	} hard[] = {
		{"B:W10,K14,41,46:BK7,K29,K33,K34", true},		/* Over 5 sec in the multi-threaded verify. */
		{"W:W7,K14,38,41:BK2,K8,K31,K35", false},
		{"W:W17,K23,K28,46:BK4,K30,K35,45", true},
	};
	out("\nHard positions:\n");
	for (size_t i = 0; i < ARRAY_SIZE(hard); ++i) {
		int color;
		BOARD board;

		parse_fen(hard[i].fen, &board, &color);
		db.set_hashtable_bits(search_tt_bits);
		auto t1 = std::chrono::steady_clock::now();
		int value = db.lookup_with_search(&board, color, hard[i].forced);
		report("%-6s %9d nodes %9.1f msec %-9s %s\n", hard[i].forced ? "forced" : "normal", db.get_nodes(),
				std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t1).count(),
				db.get_limit_hit() ? "limit" : valuestr(value), hard[i].fen);
	}
	egdb_close(handle);

	report("\nwld search statistics, node limit %d, hashtable bits %d; times in msec\n", SEARCH_STATS_MAXNODES, search_tt_bits);
	report("%-6s %-2s %7s %13s %9s %8s %8s %8s %9s %7s %6s %6s %5s %5s %5s\n",
			"kind", "pc", "calls", "nodes", "mean", "mean", "median", "99%", "max",
			"<1", "<10", "<100", "<1s", ">=1s", "limit");
	for (int forced = 0; forced <= 1; ++forced) {
		for (int npieces = 2; npieces <= maxpieces; ++npieces)
			print_search_stats(calls, npieces, forced != 0);
		print_search_stats(calls, 0, forced != 0);
	}

	std::sort(calls.begin(), calls.end(), [](SEARCH_CALL const &a, SEARCH_CALL const &b) {return(a.nodes > b.nodes);});
	out("\nThe %d searches with the most nodes:\n", SEARCH_STATS_WORST);
	for (size_t i = 0; i < calls.size() && i < SEARCH_STATS_WORST; ++i) {
		SEARCH_CALL &c = calls[i];
		print_fen((BOARD *)&c.pos, c.color, fen);
		out("%-6s %9d nodes %9.1f msec %-9s %s\n", c.forced ? "forced" : "normal", c.nodes, c.msec,
				c.limit_hit ? "limit" : valuestr(c.value), fen);
	}
}


/*
 * MTC.
 * Read a file of the highest MTC positions in each db subdivision.
 * Lookup the MTC value of that position, and then descend into one of the
 * best successor positions. Keep going until there are no successors with
 * MTC values >= 12. Make sure that each position has a successor with either
 * the same MTC value or a value that is smaller by 2. MTC values are always even
 * because the db stores the real MTC value divided by 2.
 */

/* Return true if mtc_probe timed out. */
bool test_best_mtc_successor(wld_search *wld, EGDB_DRIVER *mtc, BOARD &pos, int color)
{
	int status;
	int wld_value, plies;
	MOVELIST movelist;
	std::vector<move_distance> dists;

	build_movelist(&pos, color, &movelist);
	status = mtc_probe(*wld, mtc, &pos, color, &movelist, &wld_value, dists);
	if (!status || !dists.size()) {
		out("mtc_probe timed out (not a bug)\n");
		return(true);
	}

	plies = dists[0].distance;
	while (plies > 10) {

		/* Lookup dtc of the first best move. */
		pos = movelist.board[dists[0].move];
		color = OTHER_COLOR(color);
		build_movelist(&pos, color, &movelist);
		status = mtc_probe(*wld, mtc, &pos, color, &movelist, &wld_value, dists);
		if (!status || !dists.size()) {
			out("mtc_probe timed out (not a bug)\n");
			return(true);
		}
		if (dists[0].distance != plies - 1) {
			std::string fen;
			print_fen(&pos, color, fen);
			fail("DTC depth error, expected %d, got %d, %s", plies - 1, dists[0].distance, fen.c_str());
		}
		--plies;
	}
	return(false);
}


void mtc_test(void)
{
	int color, max_pieces, value, timeouts, tested, step;
	FILE *fp;
	char linebuf[120];
	BOARD pos;

	if (!db_path("mtc") || !db_path("wld-v2")) {
		skip_test("needs --mtc and --wld-v2");
		return;
	}
	max_pieces = (std::min)(identify("mtc"), identify("wld-v2"));
	out("MTC test of %s, using %s, up to %d pieces, positions from %s\n", db_path("mtc"), db_path("wld-v2"),
			max_pieces, mtc_positions);

	fp = std::fopen(mtc_positions, "r");
	if (!fp)
		fail("Cannot open %s for reading (run from the repo root, or give --mtc-positions)", mtc_positions);

	/* Open the endgame db drivers. */
	EGDB_DRIVER *wld_handle = open_db("wld-v2", max_pieces, cachemem);
	wld_search wld(wld_handle);
	wld.set_msg_fn(msg_fn);	/* search limit notes go to the log */
	wld.set_search_timeout(5000);
	EGDB_DRIVER *mtc = open_db("mtc", max_pieces, 100);

	/* For 7 and 8 pieces, test only some of the positions; every 32nd at speedup 5. */
	step = (std::max)(32 * speedup / 5, 1);
	timeouts = 0;
	tested = 0;
	for (int count = 0; ; ) {
		if (!std::fgets(linebuf, sizeof(linebuf), fp))
			break;
		if (parse_fen(linebuf, &pos, &color))
			continue;

		int npieces = bitcount64(pos.black | pos.white);
		if (npieces > max_pieces)
			continue;
		++count;
		if ((count % step) != 0 && npieces >= 7)
			continue;

		print_fen(&pos, color, linebuf);
		out("%s ", linebuf);
		value = egdb_lookup(mtc, (EGDB_POSITION *)&pos, color, 0);
		if (value >= 12) {
			if (test_best_mtc_successor(&wld, mtc, pos, color))
				++timeouts;
		}
		out("mtc %d\n", value);
		++tested;
	}
	std::fclose(fp);
	if (!tested)
		fail("No positions read from %s", mtc_positions);
	add_note("%d positions", tested);
	if (timeouts)
		add_note("%d mtc_probe timeouts", timeouts);
	egdb_close(mtc);
	egdb_close(wld_handle);
}


/*
 * DTW. From positions spread through each slice, follow a best move down to the win,
 * checking that the distance goes down by 1 each move.
 */
struct DTW_STATS {
	double sum_times;
	int64_t sum_nodes;
	int64_t nsamples;
	int max_nodes;
	int max_time;
	int timeouts;
};


void dtw_slice(Slice const &slice, wld_search &wld, dtw_search &dtw, DTW_STATS &stats)
{
	int64_t size, index, incr;
	int color;
	BOARD pos;
	std::vector<move_distance> dists;

	size = getdatabasesize_slice(slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
	incr = slice_incr(size, 50 / speedup);

	out("Testing slice %s\n", slice_name(slice).c_str());
	color = BLACK;
	for (index = 0; index < size; index += incr) {
		int plies;
		int value;
		int64_t sidx;

		/* Find the next closest position that is a win or loss. */
		for (sidx = index; sidx < size; ++sidx) {
			indextoposition_slice(sidx, (EGDB_POSITION *)&pos, slice.nbm(), slice.nbk(), slice.nwm(), slice.nwk());
			value = wld.lookup_with_search(&pos, color, false);
			if (value == EGDB_WIN || value == EGDB_LOSS)
				break;
		}
		if (sidx >= size)
			break;

		value = dtw.lookup_with_search(&pos, color, dists);
		if (value < 0) {
			std::string fen;
			print_fen(&pos, color, fen);
			out("dtw lookup timed out, time %.3f sec (not a bug); %s\n", dtw.get_time() / 1000.0, fen.c_str());
			++stats.timeouts;
			continue;
		}

		if (value < 2)
			continue;

		plies = dists[0].distance;
		while (plies > 1) {
			MOVELIST movelist;

			stats.sum_nodes += dtw.get_nodes();
			stats.sum_times += dtw.get_time();
			stats.max_time = (std::max)(stats.max_time, dtw.get_time());
			stats.max_nodes = (std::max)(stats.max_nodes, dtw.get_nodes());
			++stats.nsamples;

			build_movelist(&pos, color, &movelist);

			/* Lookup dtw of the first best move. */
			pos = movelist.board[dists[0].move];
			color = OTHER_COLOR(color);
			value = dtw.lookup_with_search(&pos, color, dists);
			if (value == dtw_search::dtw_draw) {
				std::string fen;
				print_fen(&pos, color, fen);
				fail("Unexpected draw value %d from dtw lookup, %s", value, fen.c_str());
			}
			if (value < 0) {
				out("dtw lookup timed out, time %.3f sec (not a bug)\n", dtw.get_time() / 1000.0);
				++stats.timeouts;
				break;
			}
			if (dists[0].distance != plies - 1) {
				std::string fen;
				print_fen(&pos, color, fen);
				fail("DTW depth error, expected %d, got %d, %s", plies - 1, dists[0].distance, fen.c_str());
			}
			--plies;
		}
	}
}


void dtw_test(void)
{
	int max_pieces;
	DTW_STATS stats = {};

	if (!db_path("dtw") || !db_path("wld-v2")) {
		skip_test("needs --dtw and --wld-v2");
		return;
	}
	max_pieces = (std::min)(identify("dtw"), identify("wld-v2"));
	out("DTW test of %s, using %s, up to %d pieces\n", db_path("dtw"), db_path("wld-v2"), max_pieces);

	/* Open the endgame db drivers. */
	EGDB_DRIVER *wld_handle = open_db("wld-v2", max_pieces, (std::min)(cachemem, 1500));
	wld_search wld(wld_handle);
	wld.set_msg_fn(msg_fn);	/* search limit notes go to the log */
	EGDB_DRIVER *dtw_handle = open_db("dtw", max_pieces, 10);
	dtw_search dtw(wld, dtw_handle);
	dtw.set_search_timeout(8000);
	for (Slice slice(2), last(max_pieces + 1); slice != last; slice.increment()) {
		if (slice.nb() > 5)
			continue;
		dtw_slice(slice, wld, dtw, stats);
	}

	out("max time %d msec, max nodes %d, nlookups %" PRId64 "\n", stats.max_time, stats.max_nodes, stats.nsamples);
	if (stats.nsamples)
		out("avg time %.2f msec, avg nodes %" PRId64 "\n", stats.sum_times / stats.nsamples, stats.sum_nodes / stats.nsamples);
	add_note("max lookup %d msec", stats.max_time);
	if (stats.timeouts)
		add_note("%d dtw timeouts", stats.timeouts);
	egdb_close(dtw_handle);
	egdb_close(wld_handle);
}


/*
 * Multi-threaded self-verify: several threads share one driver handle.
 */
#ifdef USE_MULTI_THREADING

void self_verify_mt(wld_search &search)
{
	for (Slice slice(2), last(search.dbpieces + 1); slice != last; slice.increment()) {
		if (slice.nb() > search.dbpieces_1side)
			continue;
		self_verify_slice(&search, slice, (std::max)(10000 / speedup, 20));
	}
}


void multi_threaded_test(const char *name, int maxpieces)
{
	struct Threads {
		wld_search search;
		std::thread handle;
	};
	std::vector<Threads> threads(nthreads);
	EGDB_DRIVER *handle;

	maxpieces = (std::min)(maxpieces, identify(name));
	out("\nMulti-threaded test of %s, %s, %d threads\n", name, db_path(name), nthreads);
	handle = open_db(name, maxpieces, cachemem);
	for (int k = 0; k < nthreads; ++k) {
		threads[k].search = wld_search(handle);
		threads[k].search.set_msg_fn(msg_fn);	/* search limit notes go to the log */
		threads[k].search.set_search_timeout(5000);
		threads[k].handle = std::thread(self_verify_mt, std::ref(threads[k].search));
	}
	for (int k = 0; k < nthreads; ++k)
		threads[k].handle.join();

	egdb_close(handle);
}

#endif


void mt_test(void)
{
#ifdef USE_MULTI_THREADING
	int tested = 0;

	if (db_path("wld-v1")) {
		multi_threaded_test("wld-v1", 7);
		++tested;
	}
	else
		add_note("no path for wld-v1");
	if (db_path("wld-v2")) {
		multi_threaded_test("wld-v2", 8);
		++tested;
	}
	else
		add_note("no path for wld-v2");
	if (!tested)
		skip_test("needs --wld-v1 or --wld-v2");
#else
	skip_test("built without USE_MULTI_THREADING");
#endif
}


/* The tests, in the order they run. */
TEST tests[] = {
	{"bitboard", "Bitboard indexing", bitboard_test, true},
	{"indexing", "Slice indexing round trip", indexing_test, true},
	{"options", "Open options", options_test, true},
	{"crc", "CRC verify", crc_test, true},
	{"badopen", "Failed open", badopen_test, true},
	{"mutex", "Mutual exclusion", mutex_test, true},
	{"compare-v1", "Compare wld-v1 with wld-v2", compare_v1_test, true},
	{"compare-runlen", "Compare runlen with wld-v2", compare_runlen_test, true},
	{"verify", "Self-verify wld-v2", self_verify_test, true},
	{"mincache", "Self-verify, minimum cache", min_cache_test, false},
	{"search-stats", "wld search statistics", search_stats_test, false},
	{"mtc", "MTC", mtc_test, true},
	{"dtw", "DTW", dtw_test, true},
	{"mt", "Multi-threaded verify", mt_test, true},
};


void print_summary(void)
{
	int failed, skipped;
	const char *dashes = "------------------------------------------------------------------------";
	const char *status_names[] = {"", "passed", "FAILED", "skipped"};

	report("\n%s\nSummary\n%s\n", dashes, dashes);
	failed = 0;
	skipped = 0;
	for (int i = 0; i < num_tests; ++i) {
		TEST &t = test_list[i];
		if (t.status == NOT_RUN)
			continue;
		if (t.status == FAILED)
			++failed;
		if (t.status == SKIPPED) {
			++skipped;
			report("%-28s %-8s %10s   %s\n", t.title, status_names[t.status], "", t.note.c_str());
		}
		else if (t.status == FAILED)
			report("%-28s %-8s %10s   %s\n", t.title, status_names[t.status], "", t.note.c_str());
		else
			report("%-28s %-8s %9.1fs   %s\n", t.title, status_names[t.status], t.secs, t.note.c_str());
	}
	report("\n");
	if (failed)
		report("Tests stopped, error in %s\n", current_test->title);
	else if (skipped)
		report("Tests complete, no errors (%d skipped)\n", skipped);
	else
		report("Tests complete, no errors\n");
}


void run_test(TEST &test)
{
	current_test = &test;
	if (!verbose)
		console("%-28s ", test.title);
	print_banner(test.title);
	auto t0 = std::chrono::steady_clock::now();
	test.fn();
	test.secs = elapsed_secs(t0);
	if (test.status == SKIPPED) {
		if (!verbose)
			console("skipped   %s\n", test.note.c_str());
		return;
	}
	test.status = PASSED;
	out("\n%s passed, %.1f sec\n", test.title, test.secs);
	if (!verbose)
		console("passed  %8.1fs   %s\n", test.secs, test.note.c_str());
}


/*
 * Options files.
 * Arguments are separated by spaces and line breaks. Double quotes group text that contains
 * spaces and are removed. Backslashes are ordinary characters. A line whose first non-blank
 * character is # or ; is a comment. A # that starts an argument, outside quotes, starts a comment
 * that runs to the end of the line.
 */
void split_options_text(const char *text, std::vector<std::string> &args)
{
	const char *p;
	bool line_start, in_quotes, have_arg;
	std::string arg;

	line_start = true;
	in_quotes = false;
	have_arg = false;
	for (p = text; *p; ++p) {
		if (!in_quotes && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) {
			if (have_arg) {
				args.push_back(arg);
				arg.clear();
				have_arg = false;
			}
			if (*p == '\n')
				line_start = true;
			continue;
		}
		if ((!have_arg && !in_quotes && *p == '#') || (line_start && *p == ';')) {
			while (p[1] && p[1] != '\n')
				++p;
			continue;
		}
		line_start = false;
		have_arg = true;
		if (*p == '"')
			in_quotes = !in_quotes;
		else
			arg += *p;
	}
	if (have_arg)
		args.push_back(arg);
}


/*
 * Replace each @file argument with the options in the file. An options file cannot name
 * another options file. Return true on error.
 */
bool expand_options_files(int argc, char *argv[], std::vector<std::string> &args)
{
	FILE *fp;
	std::string text;
	std::vector<std::string> file_args;
	char buf[4096];
	size_t count;

	for (int i = 1; i < argc; ++i) {
		if (argv[i][0] != '@') {
			args.push_back(argv[i]);
			continue;
		}
		fp = std::fopen(argv[i] + 1, "r");
		if (fp == nullptr) {
			std::printf("Cannot open options file %s\n", argv[i] + 1);
			return(true);
		}
		text.clear();
		while ((count = std::fread(buf, 1, sizeof(buf), fp)) > 0)
			text.append(buf, count);
		std::fclose(fp);

		file_args.clear();
		split_options_text(text.c_str(), file_args);
		for (size_t j = 0; j < file_args.size(); ++j) {
			if (file_args[j].size() && file_args[j][0] == '@') {
				std::printf("Options file %s names another options file, %s\n", argv[i] + 1, file_args[j].c_str());
				return(true);
			}
			args.push_back(file_args[j]);
		}
	}
	return(false);
}


void usage(void)
{
	std::printf("egdb_test, " PLATFORM ", international draughts endgame database driver regression test.\n\n");
	std::printf("Usage: egdb_test [options] [@optionsfile ...]\n\n");
	std::printf("Database paths (a database with no path is not tested):\n");
	for (size_t i = 0; i < ARRAY_SIZE(dbs); ++i)
		std::printf("  --%-12s PATH  %s\n", dbs[i].name, dbs[i].description);
	std::printf("\nOptions:\n");
	std::printf("  --tests LIST          Comma-separated list of tests, or 'all' (the default).\n");
	std::printf("                        'all' is every test except mincache and search-stats.\n");
	std::printf("  --speedup N           1 for the most thorough test (the default), 5 or 10 for fast testing.\n");
	std::printf("  --cachemem MB         Driver cache for the WLD databases, default %d.\n", DEFAULT_CACHEMEM);
	std::printf("  --threads N           Threads for the multi-threaded test, default 4.\n");
	std::printf("  --mtc-positions FILE  MTC test positions, default \"%s\".\n", DEFAULT_MTC_POSITIONS);
	std::printf("  --log FILE            Log file, default %s.\n", DEFAULT_LOG);
	std::printf("  --search-values FILE  Write the value of each search-stats search, to compare versions.\n");
	std::printf("  --search-tt-bits N    Hashtable of the search-stats searches, 2^N entries (default 18), 0 for none.\n");
	std::printf("  --verbose             Copy all of the log to the console.\n");
	std::printf("\nTests:\n");
	for (size_t i = 0; i < ARRAY_SIZE(tests); ++i)
		std::printf("  %-15s %s\n", tests[i].name, tests[i].title);
	std::printf("\nLater options override earlier ones, so a command line can change an options file.\n");
}


/* Return true on error. */
bool parse_tests(const char *list)
{
	std::string name;
	const char *p;

	for (size_t i = 0; i < ARRAY_SIZE(tests); ++i)
		tests[i].selected = false;
	for (p = list; ; ++p) {
		if (*p && *p != ',') {
			name += *p;
			continue;
		}
		if (name == "all") {
			for (size_t i = 0; i < ARRAY_SIZE(tests); ++i)
				if (tests[i].in_all)
					tests[i].selected = true;
		}
		else {
			size_t i;
			for (i = 0; i < ARRAY_SIZE(tests); ++i) {
				if (name == tests[i].name) {
					tests[i].selected = true;
					break;
				}
			}
			if (i == ARRAY_SIZE(tests)) {
				std::printf("Unknown test '%s' in --tests\n", name.c_str());
				return(true);
			}
		}
		name.clear();
		if (!*p)
			break;
	}
	return(false);
}


/* Return true on error. */
bool parse_options(std::vector<std::string> &args)
{
	const char *arg, *value;
	DATABASE *db;

	parse_tests("all");
	for (size_t i = 0; i < args.size(); ++i) {
		arg = args[i].c_str();
		if (!std::strcmp(arg, "--verbose")) {
			verbose = true;
			continue;
		}
		if (std::strncmp(arg, "--", 2)) {
			std::printf("Unknown argument %s\n", arg);
			return(true);
		}
		if (i + 1 >= args.size()) {
			std::printf("Option %s needs a value\n", arg);
			return(true);
		}
		value = args[++i].c_str();
		if ((db = find_db(arg + 2)) != nullptr)
			db->path = value;
		else if (!std::strcmp(arg, "--tests")) {
			if (parse_tests(value))
				return(true);
		}
		else if (!std::strcmp(arg, "--speedup"))
			speedup = (std::max)(std::atoi(value), 1);
		else if (!std::strcmp(arg, "--cachemem"))
			cachemem = (std::max)(std::atoi(value), 0);
		else if (!std::strcmp(arg, "--threads"))
			nthreads = (std::max)(std::atoi(value), 1);
		else if (!std::strcmp(arg, "--mtc-positions"))
			mtc_positions = value;
		else if (!std::strcmp(arg, "--log"))
			logname = value;
		else if (!std::strcmp(arg, "--search-values"))
			search_values_name = value;
		else if (!std::strcmp(arg, "--search-tt-bits"))
			search_tt_bits = (std::max)((std::min)(std::atoi(value), 30), 0);
		else {
			std::printf("Unknown option %s\n", arg);
			return(true);
		}
	}
	return(false);
}


int main(int argc, char *argv[])
{
	char timestr[40];
	time_t now;
	static std::vector<std::string> args;

	if (expand_options_files(argc, argv, args))
		return(1);
	if (args.empty()) {
		usage();
		return(1);
	}
	if (parse_options(args))
		return(1);
	logfp = std::fopen(logname, "w");
	if (!logfp) {
		std::printf("Cannot open log file %s\n", logname);
		return(1);
	}

	test_list = tests;
	num_tests = (int)ARRAY_SIZE(tests);
	now = time(nullptr);
	std::strftime(timestr, sizeof(timestr), "%Y-%m-%d %H:%M:%S", std::localtime(&now));
	report("egdb_test, %s, %s, log %s\n", PLATFORM, timestr, logname);
	out("Options:");
	for (size_t i = 0; i < args.size(); ++i)
		out(" %s", args[i].c_str());
	out("\n");
	report("speedup %d, cachemem %d MB, %d threads\n", speedup, cachemem, nthreads);
	for (size_t i = 0; i < ARRAY_SIZE(dbs); ++i)
		out("%-12s %s\n", dbs[i].name, dbs[i].path ? dbs[i].path : "(no path, not tested)");
	if (!verbose)
		console("\n");

	/* The drivers do these at open, but the indexing tests run before any db is opened. */
	init_bitcount();
	initbicoef();
	build_man_index_by_rank0_base();
	init_reverse();
	for (size_t i = 0; i < ARRAY_SIZE(tests); ++i)
		if (tests[i].selected)
			run_test(tests[i]);

	print_summary();
	std::fclose(logfp);
	logfp = nullptr;
	return(0);
}
