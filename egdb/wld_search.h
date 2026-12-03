#pragma once
#include "egdb/egdb_intl.h"
#include "engine/board.h"
#include <chrono>
#include <csetjmp>
#include <cstdint>
#include <vector>

namespace egdb_interface {

struct egdb_info {
	EGDB_DRIVER *handle;
	int max_pieces;
	EGDB_TYPE dbtype;
	egdb_info() {clear();}
	void clear(void) {
		max_pieces = 0;
		handle = nullptr;
	}
};

typedef struct {
	short int og;
	short int eg;
	short int val;
	short int og_mir;
	short int eg_mir;
	short int val_mir;
	int index;
	int index_mir;
} LRSC;

typedef struct {
	int nbm;
	int nbk;
	int nwm;
	int nwk;
	int nb;
	int nw;
	int npieces;
	int npieces_1_side;
	BITBOARD blackmen;
	BITBOARD blackkings;
	BITBOARD whitemen;
	BITBOARD whitekings;
	int phase;
	LRSC patscores[4];
	LRSC lrbal;
	LRSC tempo;
	LRSC men;
	LRSC first_king;
	LRSC multi_kings;
	int value;
} MATERIAL;

class wld_search {

public:
	wld_search(void) { clear(); }
	wld_search(EGDB_DRIVER *handle_)
	{
		clear();
		handle = handle_;
		type = egdb_get_type(handle);
		if (type == EGDB_WLD_TUN_V2)
			egdb_excludes_some_nonside_caps = true;
		else
			egdb_excludes_some_nonside_caps = false;
		egdb_get_pieces(handle, &dbpieces, &dbpieces_1side);
	}
	void clear(void) {
		handle = 0;
		dbpieces = 0;
		dbpieces_1side = 5;
		egdb_excludes_some_nonside_caps = true;		/* Set false for db version 1. */
		maxdepth_reached = 0;
		nodes = 0;
		limit_hit = false;
		tt_hits = 0;
		hashtable_bits = 18;
		hashtable.clear();
		tt_handle = nullptr;
		timeout = 5000;			/* msec, 0 means no limit. */
		maxnodes = 0;			/* 0 means no limit. */
		msg_fn = nullptr;
	}
	bool requires_nonside_capture_test(BOARD *p);
	bool is_lookup_possible_pieces(MATERIAL *mat);
	bool is_lookup_possible_with_nonside_caps(MATERIAL *mat);
	bool is_lookup_possible(BOARD *board, int color, MATERIAL *mat);
	int lookup_with_search(BOARD *p, int color, bool force_root_search);
	int get_maxdepth() { return(maxdepth_reached); }
	int get_nodes() { return(nodes); }					/* Nodes in the last lookup_with_search(). */
	bool get_limit_hit() { return(limit_hit); }			/* The last lookup_with_search() hit the node or time limit. */
	int get_tt_hits() { return(tt_hits); }				/* Hashtable hits in the last lookup_with_search(). */

	/* Hashtable size, 2^bits entries of 32 bytes (default 18, 8 MB), 0 for none. Allocated at the first search. */
	void set_hashtable_bits(int bits) { hashtable_bits = bits; hashtable.clear(); }
	void set_maxnodes(int maxnodes_) { maxnodes = maxnodes_; }
	void reset_maxdepth() { maxdepth_reached = 0; }
	void set_search_timeout(int msec) { timeout = msec; }

	/* Where to report a search that hit the node or time limit. nullptr (the default) reports nothing;
	 * the library does not write to stdout, which kr_hub uses for the Hub protocol.
	 */
	void set_msg_fn(void (*fn)(char const *msg)) { msg_fn = fn; }

	EGDB_DRIVER *handle;
	EGDB_TYPE type;
	int dbpieces;
	int dbpieces_1side;
	bool egdb_excludes_some_nonside_caps;

private:
	static const int maxrepdepth = 64;
	int timeout;
	std::chrono::steady_clock::time_point t0;
	int maxnodes;
	int nodes;
	bool limit_hit;
	int tt_hits;
	int maxdepth_reached;

	enum {TT_NONE, TT_EXACT, TT_LOWER, TT_UPPER};
	struct TT_ENTRY {
		BITBOARD black;
		BITBOARD white;
		BITBOARD king;
		char color;
		char value;
		char bound;
		TT_ENTRY() : black(0), white(0), king(0), color(0), value(0), bound(TT_NONE) {}
	};
	int hashtable_bits;
	std::vector<TT_ENTRY> hashtable;
	EGDB_DRIVER *tt_handle;		/* The db whose values the hashtable holds. */
	TT_ENTRY *tt_probe(BOARD *p, int color);
	void tt_store(BOARD *p, int color, int value, int bound);
	bool direct_value(BOARD *p, int color, int depth, int *value);
	int lookup_with_rep_check(BOARD *p, int color, int depth, int maxdepth, int alpha, int beta, bool force_root_search, bool *tainted);
	int negate(int value);
	bool is_greater_or_equal(int left, int right);
	bool is_greater(int left, int right);
	int bestvalue_improve(int value, int bestvalue);
	void log_tree(int value, int depth, int color);
	jmp_buf env;
	BOARD rep_check_positions[maxrepdepth + 1];
	void (*msg_fn)(char const *msg);

	/* Wall-clock time since the search started. clock() is CPU time on Linux, with 1,000,000 ticks per second. */
	int elapsed_msec(void) {
		return((int)std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
	}

};

bool is_repetition(BOARD *history, BOARD *p, int depth);

}	// namespace
