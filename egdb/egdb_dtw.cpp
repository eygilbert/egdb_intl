#include "builddb/rle_tables.h"
#include "builddb/indexing.h"
#include "builddb/tunstall_decompress.h"
#include "egdb/crc.h"
#include "egdb/egdb_common.h"
#include "egdb/egdb_intl.h"
#include "egdb/platform.h"
#include "engine/bicoef.h"
#include "engine/bitcount.h"
#include "engine/board.h"
#include "engine/bool.h"
#include "engine/project.h"
#include "engine/reverse.h"
#include "engine/timer.h"
#include "Huffman/huffman.h"
#include "Packed_array/Packed_array.h"
#include "Re-pair/repair.h"
#include <algorithm>
#include <cassert>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <mutex>
#include <utility>

namespace egdb_interface {

#define CACHE_MINIBLOCK_LENGTHS 0
const int miniblock_packed_bitlength = 17;

#define MAXPIECES 7
#define MAXPIECE 5

#define LOG_HITS 0

#define SAME_PIECES_ONE_FILE 5

#define IDX_BLOCKSIZE 4096
#define CACHE_BLOCKSIZE IDX_BLOCKSIZE

#define MAXLINE 256

#define MIN_CACHE_BUF_BYTES (10 * ONE_MB)

/* Allocate cache buffers CACHE_ALLOC_COUNT at a time. */
#define CACHE_ALLOC_COUNT 512

/* Use this macro to do the equivalent of multi-dimension array indexing.
 * We need to do this manually because we are dynamically
 * allocating the database table.
 */
#define DBOFFSET(bm, bk, wm, wk, color) \
	((color) + \
	 ((wk) * NUMBEROFCOLORS) + \
	 ((wm) * NUMBEROFCOLORS * (MAXPIECE + 1)) + \
	 ((bk) * NUMBEROFCOLORS * (MAXPIECE + 1) * (MAXPIECE + 1)) + \
	 ((bm) * NUMBEROFCOLORS * (MAXPIECE + 1) * (MAXPIECE + 1) * (MAXPIECE + 1)))

/* The number of pointers in the cprsubdatabase array. */
#define DBSIZE ((MAXPIECE + 1) * (MAXPIECE + 1) * (MAXPIECE + 1) * \
			(MAXPIECE + 1) * NUMBEROFCOLORS)


/* Having types with the same name as types in other files confuses the debugger. */
#define DBHANDLE SLICE32_DATA_DTW
#define DBFILE DBFILE_DTW
#define CPRSUBDB CPRSUBDB_DTW
#define DBP DBP_DTW
#define CCB CCB_DTW

typedef uint32_t INDEX;

typedef struct {
	char is_present;
	char pieces;			/* number of pieces in this db file. */
	char name[20];			/* db filename prefix. */
	int num_cacheblocks;	/* number of cache blocks in this db file. */
	FILE_HANDLE fp;
	int *cache_bufferi;		/* An array of indices into ccbs[], indexed by block number. */
#if !CACHE_MINIBLOCK_LENGTHS
	FILE *fp_idx;			/* handle to index file. */
#endif
#if LOG_HITS
	int hits;
#endif
} DBFILE;

// definition of a structure for compressed databases
struct CPRSUBDB {
	CPRSUBDB() {
		num_idx_blocks = 0;
		first_idx_block = 0;
		first_miniblock = 0;
		file = nullptr;		/* nullptr means the index file did not list this subslice. */
#if !CACHE_MINIBLOCK_LENGTHS
		miniblock_lengths_offset = 0;
		miniblock_lengths_size = 0;
#endif
	}
	~CPRSUBDB() {}
	std::vector<Repair::Rule> repair_syms;
	std::vector<uint16_t> repair_lengths;
	std::vector<Huffcode> huffcodes;
	std::vector<Huffman::Lengthtable> lengthtable;
	std::vector<uint32_t> indices;
	Packed_array miniblock_lengths;
	int num_idx_blocks;				/* number of index blocks in this subdb. */
	int first_idx_block;			/* index block containing the first data value. */
	uint16_t first_miniblock;		/* number of first miniblock within first_idx_block. */
	DBFILE *file;					/* file info for this subdb */
#if !CACHE_MINIBLOCK_LENGTHS
	int miniblock_lengths_offset;	/* offset in the .idx file of the raw packed length data. */
	uint32_t miniblock_lengths_size;
#endif
#if LOG_HITS
	int hits;
#endif
};

struct DBP {
	CPRSUBDB *subdb;		/* an array of subdb pointers indexed by subslicenum. */
	int num_subslices;
};

/* L3 cache control block type. */
struct CCB {
	int next;				/* index of next node */
	int prev;				/* index of previous node */
	int blocknum;			/* the cache block number within database file. */
	CPRSUBDB *subdb;		/* which subdb the block is for; there may be more than 1. */
	unsigned char *data;	/* data of this block. */
};

struct DBHANDLE {
	DBHANDLE() {
		db_type = EGDB_DTW;
		db_filepath[0] = 0;
		dbpieces = 0;
		cacheblocks = 0;
		log_msg_fn = nullptr;
		cprsubdatabase = nullptr;
		ccbs = nullptr;
		ccbs_top = 0;
	}

	EGDB_TYPE db_type;
	char db_filepath[MAXFILENAME];	/* Path to database files. */
	uint8_t dbpieces;
	int cacheblocks;				/* Total number of db cache blocks. */
	void (*log_msg_fn)(char const *);		/* for status and error messages. */
	DBP *cprsubdatabase;
	CCB *ccbs;
	int ccbs_top;		/* index into ccbs[] of least recently used block. */
	std::vector<DBFILE> dbfiles;
	EGDB_STATS lookup_stats;
	void log_msg(const char *fmt, ...)
	{
		char buf[512];
		va_list args;

		if (fmt == NULL)
			return;

		va_start(args, fmt);
		std::vsnprintf(buf, sizeof(buf), fmt, args);
		va_end(args);
		log_msg_fn(buf);
	}
};

const int miniblock_size = 512;
const int minis_per_block = IDX_BLOCKSIZE / miniblock_size;

/* Guards the cache: the lru list, cache_bufferi[], and the cached data until a lookup has read its value. */
static LOCK_TYPE egdb_lock;

/* A table of crc values for each database file. */
static DBCRC dbcrc[] = {
	{"db2.cpr_dtw", 0x5a09dc1f},
	{"db2.idx_dtw", 0x24f77c14},
	{"db3.cpr_dtw", 0x0910ae95},
	{"db3.idx_dtw", 0x0aa423a6},
	{"db4.cpr_dtw", 0x3fbb13cb},
	{"db4.idx_dtw", 0xf4e8d878},
	{"db5.cpr_dtw", 0x0d75073b},
	{"db5.idx_dtw", 0x2889c922},
	{"db6-0303.cpr_dtw", 0xf9866f8e},
	{"db6-0303.idx_dtw", 0xc09764bd},
	{"db6-0312.cpr_dtw", 0xcb51a97e},
	{"db6-0312.idx_dtw", 0xe17d2715},
	{"db6-0321.cpr_dtw", 0x52525db9},
	{"db6-0321.idx_dtw", 0xed386846},
	{"db6-0330.cpr_dtw", 0xbd65442b},
	{"db6-0330.idx_dtw", 0xbd4fded9},
	{"db6-0402.cpr_dtw", 0x01b3f911},
	{"db6-0402.idx_dtw", 0xa91d8f6f},
	{"db6-0411.cpr_dtw", 0xe299dfd2},
	{"db6-0411.idx_dtw", 0x3cf89c14},
	{"db6-0420.cpr_dtw", 0x41bcf1e3},
	{"db6-0420.idx_dtw", 0x31f3510f},
	{"db6-0501.cpr_dtw", 0xef931d8f},
	{"db6-0501.idx_dtw", 0xffacaa32},
	{"db6-0510.cpr_dtw", 0x81c3d7a5},
	{"db6-0510.idx_dtw", 0x963eea05},
	{"db6-1212.cpr_dtw", 0x0e00b8b2},
	{"db6-1212.idx_dtw", 0xae0d1760},
	{"db6-1221.cpr_dtw", 0xc5b10a5d},
	{"db6-1221.idx_dtw", 0xc02c5857},
	{"db6-1230.cpr_dtw", 0xd9875aa6},
	{"db6-1230.idx_dtw", 0x73a2097c},
	{"db6-1302.cpr_dtw", 0x789aafe2},
	{"db6-1302.idx_dtw", 0x91355448},
	{"db6-1311.cpr_dtw", 0x34db20c0},
	{"db6-1311.idx_dtw", 0x67c3147e},
	{"db6-1320.cpr_dtw", 0xfa8d3cab},
	{"db6-1320.idx_dtw", 0xab58a685},
	{"db6-1401.cpr_dtw", 0xe964cb1a},
	{"db6-1401.idx_dtw", 0x9bc79a69},
	{"db6-1410.cpr_dtw", 0xb1de7817},
	{"db6-1410.idx_dtw", 0x7768bf3b},
	{"db6-2121.cpr_dtw", 0xe5bfb6bf},
	{"db6-2121.idx_dtw", 0xc1283173},
	{"db6-2130.cpr_dtw", 0xe0d55d81},
	{"db6-2130.idx_dtw", 0x2cb15789},
	{"db6-2202.cpr_dtw", 0xa4674a27},
	{"db6-2202.idx_dtw", 0xcaf430f9},
	{"db6-2211.cpr_dtw", 0xb9af29e8},
	{"db6-2211.idx_dtw", 0x864aaa8a},
	{"db6-2220.cpr_dtw", 0xe70f0268},
	{"db6-2220.idx_dtw", 0xd6e59cb0},
	{"db6-2301.cpr_dtw", 0xfcb1f599},
	{"db6-2301.idx_dtw", 0x78dd3f9b},
	{"db6-2310.cpr_dtw", 0x23615f85},
	{"db6-2310.idx_dtw", 0xe12e9ee1},
	{"db6-3030.cpr_dtw", 0x8dd25cfa},
	{"db6-3030.idx_dtw", 0xbd75b462},
	{"db6-3102.cpr_dtw", 0xd51cae6d},
	{"db6-3102.idx_dtw", 0xea154e40},
	{"db6-3111.cpr_dtw", 0x4f614900},
	{"db6-3111.idx_dtw", 0xb8d4e2c8},
	{"db6-3120.cpr_dtw", 0x88a219c9},
	{"db6-3120.idx_dtw", 0x79bfac0f},
	{"db6-3201.cpr_dtw", 0xea0d5d5f},
	{"db6-3201.idx_dtw", 0x0a9402a8},
	{"db6-3210.cpr_dtw", 0x35b3ee77},
	{"db6-3210.idx_dtw", 0x53531af8},
	{"db6-4002.cpr_dtw", 0xeb02832a},
	{"db6-4002.idx_dtw", 0xbed460b0},
	{"db6-4011.cpr_dtw", 0x71b949ec},
	{"db6-4011.idx_dtw", 0x35eba8a2},
	{"db6-4020.cpr_dtw", 0x2b67c3a9},
	{"db6-4020.idx_dtw", 0xeecea54a},
	{"db6-4101.cpr_dtw", 0xa7d39b9b},
	{"db6-4101.idx_dtw", 0xe2737df2},
	{"db6-4110.cpr_dtw", 0x7611aa72},
	{"db6-4110.idx_dtw", 0xaec19658},
	{"db6-5001.cpr_dtw", 0x25ac7d49},
	{"db6-5001.idx_dtw", 0x7a6bd071},
	{"db6-5010.cpr_dtw", 0x6291ebd4},
	{"db6-5010.idx_dtw", 0x8d7c817b},
	{"db7-0403.cpr_dtw", 0xa80e84c8},
	{"db7-0403.idx_dtw", 0xc116d12d},
	{"db7-0412.cpr_dtw", 0xaaf35d37},
	{"db7-0412.idx_dtw", 0x88f4714a},
	{"db7-0421.cpr_dtw", 0x698f0166},
	{"db7-0421.idx_dtw", 0xba4cf1d4},
	{"db7-0430.cpr_dtw", 0xd01fc859},
	{"db7-0430.idx_dtw", 0x85c0b13c},
	{"db7-0502.cpr_dtw", 0xa6d8e2d0},
	{"db7-0502.idx_dtw", 0x73298e7a},
	{"db7-0511.cpr_dtw", 0x78888b60},
	{"db7-0511.idx_dtw", 0x61295667},
	{"db7-0520.cpr_dtw", 0x48d048a7},
	{"db7-0520.idx_dtw", 0x7966d82a},
	{"db7-1303.cpr_dtw", 0x7eee40b7},
	{"db7-1303.idx_dtw", 0x3b01c9bf},
	{"db7-1312.cpr_dtw", 0x73015985},
	{"db7-1312.idx_dtw", 0xf5216621},
	{"db7-1321.cpr_dtw", 0x7b327dc1},
	{"db7-1321.idx_dtw", 0xc3af8c2a},
	{"db7-1330.cpr_dtw", 0x505ee804},
	{"db7-1330.idx_dtw", 0xdd8aea44},
	{"db7-1402.cpr_dtw", 0x4d621c5f},
	{"db7-1402.idx_dtw", 0x9a18175a},
	{"db7-1411.cpr_dtw", 0xeed0d8d8},
	{"db7-1411.idx_dtw", 0xbb4d4a41},
	{"db7-1420.cpr_dtw", 0x9cb8b09c},
	{"db7-1420.idx_dtw", 0xce081598},
	{"db7-2203.cpr_dtw", 0x300d3c2d},
	{"db7-2203.idx_dtw", 0x92864c25},
	{"db7-2212.cpr_dtw", 0xa2692ece},
	{"db7-2212.idx_dtw", 0x0cb41d27},
	{"db7-2221.cpr_dtw", 0xb68493ee},
	{"db7-2221.idx_dtw", 0xa5c9c8eb},
	{"db7-2230.cpr_dtw", 0xa2ac7297},
	{"db7-2230.idx_dtw", 0xba628d58},
	{"db7-2302.cpr_dtw", 0x1efd1ba6},
	{"db7-2302.idx_dtw", 0xf023d81c},
	{"db7-2311.cpr_dtw", 0x8a2ad605},
	{"db7-2311.idx_dtw", 0x631eb4c5},
	{"db7-2320.cpr_dtw", 0xa2a1c414},
	{"db7-2320.idx_dtw", 0xf07ea9a5},
	{"db7-3103.cpr_dtw", 0x86cef568},
	{"db7-3103.idx_dtw", 0x86709772},
	{"db7-3112.cpr_dtw", 0xb87feb92},
	{"db7-3112.idx_dtw", 0x401e89e4},
	{"db7-3121.cpr_dtw", 0xd6eab768},
	{"db7-3121.idx_dtw", 0x9d337199},
	{"db7-3130.cpr_dtw", 0x646500e7},
	{"db7-3130.idx_dtw", 0x1095fd38},
	{"db7-3202.cpr_dtw", 0xdd62ce61},
	{"db7-3202.idx_dtw", 0x926f2f67},
	{"db7-3211.cpr_dtw", 0x2fd3c478},
	{"db7-3211.idx_dtw", 0x1c0e8ebc},
	{"db7-3220.cpr_dtw", 0xbe8305c4},
	{"db7-3220.idx_dtw", 0xe1266236},
	{"db7-4003.cpr_dtw", 0x3ca0a686},
	{"db7-4003.idx_dtw", 0x90f62a58},
	{"db7-4012.cpr_dtw", 0x725c0d5b},
	{"db7-4012.idx_dtw", 0xd73ad561},
	{"db7-4021.cpr_dtw", 0x61282a04},
	{"db7-4021.idx_dtw", 0x76ce936d},
	{"db7-4030.cpr_dtw", 0x857784cc},
	{"db7-4030.idx_dtw", 0x8b0c3395},
	{"db7-4102.cpr_dtw", 0x1cdb381e},
	{"db7-4102.idx_dtw", 0xdd57a803},
	{"db7-4111.cpr_dtw", 0x56a64d44},
	{"db7-4111.idx_dtw", 0x05c3fd3b},
	{"db7-4120.cpr_dtw", 0xd053cfa7},
	{"db7-4120.idx_dtw", 0x510db257},
	{"db7-5002.cpr_dtw", 0x6ba684b0},
	{"db7-5002.idx_dtw", 0xe6e1ba46},
	{"db7-5011.cpr_dtw", 0x6284ac01},
	{"db7-5011.idx_dtw", 0x380604d0},
	{"db7-5020.cpr_dtw", 0xbc0212e0},
	{"db7-5020.idx_dtw", 0xd9e36fad},
};


/* Function prototypes. */
static int parseindexfile(DBHANDLE *, DBFILE *, int64_t *allocated_bytes);
void delete_subslices(DBP *dbp);
static void build_file_table(DBHANDLE *hdat, int maxpieces, int maxpiece, int same_pieces_one_file);


static void reset_db_stats(EGDB_DRIVER *handle)
{
	DBHANDLE *hdat = (DBHANDLE *)handle->internal_data;
	memset(&hdat->lookup_stats, 0, sizeof(hdat->lookup_stats));
}

static void assign_subindices(DBHANDLE *hdat, CPRSUBDB *subdb, CCB *ccbp)
{
}

static EGDB_STATS *get_db_stats(EGDB_DRIVER *handle)
{
	DBHANDLE *hdat = (DBHANDLE *)handle->internal_data;
	return(&hdat->lookup_stats);
}


/* Read a cache block from its db file. Return non-zero on error. */
static int read_blocknum_from_file(DBHANDLE *hdat, CCB *ccb)
{
	/* Seek the start position. set_file_pointer() returns non-zero on error (1 with the Win32 API, -1 with stdio). */
	if (set_file_pointer(ccb->subdb->file->fp, (int64_t)ccb->blocknum * CACHE_BLOCKSIZE)) {
		hdat->log_msg("seek failed, %s block %d\n", ccb->subdb->file->name, ccb->blocknum);
		return(1);
	}
	if (!read_file(ccb->subdb->file->fp, ccb->data, CACHE_BLOCKSIZE, CACHE_BLOCKSIZE)) {
		hdat->log_msg("Error reading %s block %d\n", ccb->subdb->file->name, ccb->blocknum);
		return(1);
	}
	return(0);
}


/*
 * Return the maximum number of cacheblocks that could be used if 
 * we had unlimited ram.
 */
static int needed_cache_buffers(DBHANDLE *hdat)
{
	size_t i;
	int count;

	count = 0;
	for (i = 0; i < hdat->dbfiles.size(); ++i)
		if (hdat->dbfiles[i].pieces <= hdat->dbpieces)
			count += hdat->dbfiles[i].num_cacheblocks;

	return(count);
}

#if !CACHE_MINIBLOCK_LENGTHS
uint32_t get_miniblock_length(CPRSUBDB *subdb, int index)
{
	const int nbits_ = miniblock_packed_bitlength;
	const uint64_t mask_ = ((uint64_t)1 << nbits_) - 1;
	int bits_copied, bitoffset;
	size_t start;
	union bytes64 {
		uint64_t word64;
		uint8_t word8[8];
	};
	bytes64 temp;

	bitoffset = (index * (uint64_t)nbits_) & 7;
	start = (index * (uint64_t)nbits_) / 8;
	fseek(subdb->file->fp_idx, (int32_t)start + subdb->miniblock_lengths_offset, SEEK_SET);
	temp.word8[0] = fgetc(subdb->file->fp_idx);
	bits_copied = 8 - bitoffset;
	for (int i = 1; bits_copied < nbits_; ++i, bits_copied += 8)
		temp.word8[i] = fgetc(subdb->file->fp_idx);

	temp.word64 >>= bitoffset;
	temp.word64 &= mask_;
	return((uint32_t)temp.word64);
}
#endif

/* Return the value at target_index in a miniblock, or -1 if the data is corrupt. */
int decode(uint32_t target_index, uint8_t *datap, CPRSUBDB *subdb)
{
	int i, symidx;
	uint16_t repair_sym;
	uint32_t index;
	uint32_t *block;
	Words32_64 codebuf;
	uint64_t temp;
	int bits_in_codebuf, block_index;

	block_index = 0;
	block = (uint32_t *)datap;
	codebuf.word32[1] = block[block_index++];
	codebuf.word32[0] = block[block_index++];
	bits_in_codebuf = 64;
	index = 0;
	while (1) {
		/* re-fill the codebuf. */
		if (bits_in_codebuf < 32 && block_index < miniblock_size / sizeof(block[0])) {
			temp = block[block_index++];
			temp <<= (32 - bits_in_codebuf);
			codebuf.word64 |= temp;
			bits_in_codebuf += 32;
		}

		/* Find the bit length of the next code. */
		for (i = 0; i < (int)subdb->lengthtable.size() && codebuf.word32[1] < subdb->lengthtable[i].huffcode; ++i)
			;
		if (i == (int)subdb->lengthtable.size())
			return(-1);		/* No code matches: corrupt data. */

		/* Get the re-pair symbol. */
		symidx = (codebuf.word32[1] - subdb->lengthtable[i].huffcode) >> (32 - subdb->lengthtable[i].codelength);
		symidx += subdb->lengthtable[i].codetable_index;
		if (symidx < 0 || symidx >= (int)subdb->huffcodes.size())
			return(-1);

		repair_sym = subdb->huffcodes[symidx].value;
		if (repair_sym >= subdb->repair_lengths.size())
			return(-1);
		if (index + subdb->repair_lengths[repair_sym] > target_index)
			break;			/* Found the repair symbol containing the target value. */

		index += subdb->repair_lengths[repair_sym];
		codebuf.word64 <<= subdb->lengthtable[i].codelength;
		bits_in_codebuf -= subdb->lengthtable[i].codelength;
	}

	/* Find the symbol within repair_sym tree that corresponds to target_index. */
	while (subdb->repair_lengths[repair_sym] > 1) {
		uint16_t child_sym = subdb->repair_syms[repair_sym].left;
		if (index + subdb->repair_lengths[child_sym] > target_index)
			repair_sym = child_sym;
		else {
			index += subdb->repair_lengths[child_sym];
			repair_sym = subdb->repair_syms[repair_sym].right;
		}
	}

	return(repair_sym);
}


/*
 * Returns a dtw depth, EGDB_SUBDB_UNAVAILABLE, or EGDB_NOT_IN_CACHE
 * The depth returned is the real depth divided by 2. To convert to the actual depth,
 * multiply by 2, and add 1 if the position is a win.
 * If the value is not already in a cache buffer, the action depends on
 * the argument cl.  If cl is true, DB_NOT_IN_CACHE is returned, 
 * otherwise the disk block is read and cached and the value is obtained.
 */
static int dblookup(EGDB_DRIVER *handle, EGDB_POSITION const *p, int color, int cl)
{
	DBHANDLE *hdat = (DBHANDLE *)handle->internal_data;
	uint32_t index;
	int64_t index64;
	int bm, bk, wm, wk;
	int subslicenum;
	int idx_blocknum;	
	int blocknum;
	INDEX *indices;
	EGDB_POSITION revpos;
	DBP *dbp;
	CPRSUBDB *dbpointer;
	Timer_hires timer;
	double tdiff;
	const bool benchmarks = false;

	if (benchmarks)
		timer.reset();

	/* Start tracking db stats here. */
	++hdat->lookup_stats.db_requests;

	/* set bm, bk, wm, wk. */
	bm = bitcount64(p->black & ~p->king);
	wm = bitcount64(p->white & ~p->king);
	bk = bitcount64(p->black & p->king);
	wk = bitcount64(p->white & p->king);

	/* if one side has nothing, return depth 0 */
	if ((bm + bk) == 0) {
		++hdat->lookup_stats.db_returns;
		return(0);
	}
	if ((wm + wk) == 0) {
		++hdat->lookup_stats.db_returns;
		return(0);
	}

	if ((bm + wm + wk + bk > MAXPIECES) || (bm + bk > MAXPIECE) || (wm + wk > MAXPIECE)) {
		++hdat->lookup_stats.db_not_present_requests;
		return EGDB_SUBDB_UNAVAILABLE;
	}

	/* Reverse the position if material is dominated by white. */
	if (needs_reversal(bm, bk, wm, wk, color)) {
		reverse((BOARD *)&revpos, (BOARD *)p);
		p = &revpos;
		color = OTHER_COLOR(color);
		std::swap(bm, wm);
		std::swap(bk, wk);
	}

	/* get pointer to db. */
	dbp = hdat->cprsubdatabase + DBOFFSET(bm, bk, wm, wk, color);
	dbpointer = dbp->subdb;

	/* check presence. */
	if (dbpointer == 0) {
		++hdat->lookup_stats.db_not_present_requests;
		return(EGDB_SUBDB_UNAVAILABLE);
	}

	index64 = position_to_index_slice(p, bm, bk, wm, wk);
	subslicenum = (int)(index64 / (int64_t)DTW_SUBSLICE_INDICES);
	index = (uint32_t)(index64 - (int64_t)subslicenum * (int64_t)DTW_SUBSLICE_INDICES);

	dbpointer += subslicenum;

	/* A subslice that the index file did not list has no data. */
	if (dbpointer->file == nullptr) {
		++hdat->lookup_stats.db_not_present_requests;
		return(EGDB_SUBDB_UNAVAILABLE);
	}
	if (benchmarks) {
		tdiff = timer.elapsed_usec();
		hdat->log_msg("timer: indexing %.2f usec\n", tdiff);
		timer.reset();
	}

#if LOG_HITS
	++dbpointer->file->hits;
	++dbpointer->hits;
#endif

	int ccbi;
	CCB *ccbp;
	uint32_t first_miniblock;

	/* We know the index and the database, so look in 
	 * the indices array to find the right index block.
	 */
	indices = &dbpointer->indices[0];
	idx_blocknum = find_block(0, dbpointer->num_idx_blocks, indices, index);

	/* See if blocknumber is already in cache. */
	blocknum = dbpointer->first_idx_block + idx_blocknum;
	if (benchmarks) {
		tdiff = timer.elapsed_usec();
		hdat->log_msg("timer: find_block %.2f usec\n", tdiff);
	}

	/* Hold the lock until the value has been decoded. Another thread could evict the cache block, and
	 * the miniblock lengths are read from the index file, which all lookups share. The early returns
	 * release it.
	 */
	std::unique_lock<LOCK_TYPE> guard(egdb_lock);

	/* Is this block already cached? */
	ccbi = dbpointer->file->cache_bufferi[blocknum];
	if (ccbi != UNDEFINED_BLOCK_ID) {

		/* Already cached.  Update the lru list. */
		ccbp = update_lru<CCB>(hdat, ccbi);
	}
	else {

		/* we must load it.
		 * if the lookup was a "conditional lookup", we don't load the block.
		 */
		if (cl) {
			return(EGDB_NOT_IN_CACHE);
		}

		/* If necessary load this block from disk, update lru list. */
		ccbp = load_blocknum<CCB>(hdat, dbpointer, blocknum);
		if (!ccbp)
			return(EGDB_SUBDB_UNAVAILABLE);	/* read error, already logged */
	}

	if (benchmarks)
		timer.reset();

	/* Find the first miniblock in idx_blocknum. */
	if (idx_blocknum == 0)
		first_miniblock = dbpointer->first_miniblock;
	else
		first_miniblock = minis_per_block * idx_blocknum;

	/* Do a linear search to find the miniblock that has the position. */
	uint32_t base_index = dbpointer->indices[idx_blocknum];
	uint32_t tablei = first_miniblock - dbpointer->first_miniblock;
#if !CACHE_MINIBLOCK_LENGTHS
		for ( ; tablei < dbpointer->miniblock_lengths_size; ++tablei) {
			int length = get_miniblock_length(dbpointer, tablei);
			if (base_index + length > index)
				break;

			base_index += length;
		}
		if (tablei >= dbpointer->miniblock_lengths_size) {
			hdat->log_msg("DTW index %u is past the end of its subdb, file %s\n", index, dbpointer->file->name);
			return(EGDB_SUBDB_UNAVAILABLE);
		}
#else
		for ( ; tablei < dbpointer->miniblock_lengths.size(); ++tablei) {
			if (base_index + dbpointer->miniblock_lengths[tablei] > index)
				break;

			base_index += dbpointer->miniblock_lengths[tablei];
		}
		assert(tablei < dbpointer->miniblock_lengths.size());
#endif
	uint8_t *datap;
	int retval;
	datap = ccbp->data + ((tablei + dbpointer->first_miniblock) % minis_per_block) * miniblock_size;
	retval = decode(index - base_index, datap, dbpointer);
	guard.unlock();
	if (retval < 0) {
		hdat->log_msg("DTW decode error, file %s\n", dbpointer->file->name);
		return(EGDB_SUBDB_UNAVAILABLE);
	}
	if (benchmarks) {
		tdiff = timer.elapsed_usec();
		hdat->log_msg("timer: decode %.2f usec\n", tdiff);
	}

	return(retval);
}


/*
 * Open the endgame db driver for the slice32 database.
 * 
 * pieces is the maximum number of pieces to do lookups for.
 * cache_mb is the amount of ram to use for the driver, in bytes * 1E6.
 * filepath is the path to the database files.
 * msg_fn is a pointer to a function which will log status and error messages.
 * A non-zero return value means some kind of error occurred.  The nature of
 * any errors are communicated through the msg_fn.
 */
static int initdblookup(DBHANDLE *hdat, int pieces, int cache_mb, const char *filepath, void (*msg_fn)(const char *))
{
	int i, j, stat;
	int t0, t1, t3;
	char dbname[MAXFILENAME];
	char msg[MAXMSG];
	int64_t allocated_bytes;		/* keep track of heap allocations in bytes. */
	int cache_mb_avail;
	int64_t total_dbsize;
	std::size_t size;
	int count;
	unsigned char *blockp;		/* Base address of an allocate group of cache buffers. */

	t0 = get_tick_count();

	/* Save off some global data. */
	/* File names are built in MAXFILENAME buffers as this path plus a name of up to 20 characters. */
	if (std::strlen(filepath) + 32 >= MAXFILENAME) {
		(*msg_fn)("The database path is too long\n");
		return(1);
	}
	strcpy(hdat->db_filepath, filepath);

	/* Add trailing backslash if needed. */
	size = (int)strlen(hdat->db_filepath);
	if (size && (hdat->db_filepath[size - 1] != '/'))
		strcat(hdat->db_filepath, "/");

	hdat->dbpieces = pieces;
	hdat->log_msg_fn = msg_fn;
	allocated_bytes = 0;

	/* Get the pagesize info. */
	std::sprintf(msg, "There are %d kbytes of ram available.\n", get_mem_available_kb());
	(*hdat->log_msg_fn)(msg);

	init_bitcount();

	/* initialize binomial coefficients. */
	initbicoef();

	/* initialize man index base table. */
	build_man_index_by_rank0_base();

	/* Allocate the cprsubdatabase array. */
	hdat->cprsubdatabase = (DBP *)calloc(DBSIZE, sizeof(DBP));
	if (!hdat->cprsubdatabase) {
		(*hdat->log_msg_fn)("Out of memory allocating cprsubdatabase.\n");
		return(1);
	}
	allocated_bytes += DBSIZE * sizeof(DBP);

	/* Build table of db filenames. */
	build_file_table(hdat, MAXPIECES, MAXPIECE, SAME_PIECES_ONE_FILE);

	/* Parse index files. */
	try {
		for (size_t i = 0; i < hdat->dbfiles.size(); ++i) {

			/* Dont do more pieces than he asked for. */
			if (hdat->dbfiles[i].pieces > pieces)
				break;

			stat = parseindexfile(hdat, &hdat->dbfiles[i], &allocated_bytes);
			if (stat)
				return(1);
		}
	} catch (std::bad_alloc &e) {
		const char *p = e.what();	/* make the compiler happy. */
		hdat->log_msg("Out of memory reading index files.\n");
		return(1);
	} catch (...) {
		hdat->log_msg("Error reading index files.\n");
		return(1);
	}

	/* End of reading index files. */
	t1 = get_tick_count();
	std::sprintf(msg, "Reading index files took %d secs\n", (t1 - t0) / 1000);
	(*hdat->log_msg_fn)(msg);

	/* Find the total size of all the files that will be used. */
	total_dbsize = 0;
	for (size_t i = 0; i < hdat->dbfiles.size(); ++i) {
		if (hdat->dbfiles[i].is_present)
			total_dbsize += (int64_t)hdat->dbfiles[i].num_cacheblocks * CACHE_BLOCKSIZE;
	}

	cache_mb_avail = (int)(cache_mb - allocated_bytes / ONE_MB);
	if (cache_mb_avail < 15)
		cache_mb_avail = 15;

	/* Open file pointers for each db: keep open all the time. */
	for (size_t i = 0; i < hdat->dbfiles.size(); ++i) {

		/* Dont do more pieces than he asked for. */
		if (hdat->dbfiles[i].pieces > pieces)
			break;

		if (!hdat->dbfiles[i].is_present)
			continue;

		std::sprintf(dbname, "%s%s.cpr_dtw", hdat->db_filepath, hdat->dbfiles[i].name);
		hdat->dbfiles[i].fp = open_file(dbname);
		if (!hdat->dbfiles[i].fp) {
			std::sprintf(msg, "Cannot open %s\n", dbname);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}

		/* Allocate the array of indices into ccbs[].
		 * Each array entry is either an index into ccbs or -1 if that block is not loaded.
		 */
		size = hdat->dbfiles[i].num_cacheblocks * sizeof(hdat->dbfiles[i].cache_bufferi[0]);
		hdat->dbfiles[i].cache_bufferi = (int *)malloc(size);
		allocated_bytes += size;
		if (hdat->dbfiles[i].cache_bufferi == NULL) {
			(*hdat->log_msg_fn)("Cannot allocate memory for cache_bufferi array\n");
			return(-1);
		}

		/* Init these L3 buffer indices to UNDEFINED_BLOCK_ID, means that L3 cache block is not loaded. */
		for (j = 0; j < hdat->dbfiles[i].num_cacheblocks; ++j)
			hdat->dbfiles[i].cache_bufferi[j] = UNDEFINED_BLOCK_ID;
	}
	std::sprintf(msg, "Allocated %dkb for indexing\n", (int)((allocated_bytes) / 1024));
	(*hdat->log_msg_fn)(msg);

	/* Figure out how much ram is left for lru cache buffers. */
	i = needed_cache_buffers(hdat);
	if (i > 0) {
		if ((allocated_bytes + MIN_CACHE_BUF_BYTES) / ONE_MB >= cache_mb) {

			/* We need more memory than he gave us, allocate 10mb of cache
			 * buffers if we can use that many.
			 */
			hdat->cacheblocks = (std::min)(MIN_CACHE_BUF_BYTES / CACHE_BLOCKSIZE, i);
			std::sprintf(msg, "Allocating the minimum %d cache buffers\n",
							hdat->cacheblocks);
			(*hdat->log_msg_fn)(msg);
		}
		else {
			hdat->cacheblocks = (int)(((int64_t)cache_mb * (int64_t)ONE_MB - (int64_t)allocated_bytes) / 
					(int64_t)(CACHE_BLOCKSIZE + sizeof(CCB)));
			hdat->cacheblocks = (std::min)(hdat->cacheblocks, i);
		}

		/* Allocate the CCB array. */
		size = hdat->cacheblocks * sizeof(CCB);
		hdat->ccbs = (CCB *)malloc(size);
		if (!hdat->ccbs) {
			(*hdat->log_msg_fn)("Cannot allocate memory for ccbs\n");
			return(1);
		}

		/* Clear so we know which ones got used if we have to bail early. */
		memset(hdat->ccbs, 0, size);

		/* Init the lru list. */
		for (i = 0; i < hdat->cacheblocks; ++i) {
			hdat->ccbs[i].next = i + 1;
			hdat->ccbs[i].prev = i - 1;
			hdat->ccbs[i].blocknum = UNDEFINED_BLOCK_ID;
		}
		hdat->ccbs[hdat->cacheblocks - 1].next = 0;
		hdat->ccbs[0].prev = hdat->cacheblocks - 1;
		hdat->ccbs_top = 0;

		if (hdat->cacheblocks > 0) {
			std::sprintf(msg, "Allocating %d cache buffers of size %d\n",
						hdat->cacheblocks, CACHE_BLOCKSIZE);
			(*hdat->log_msg_fn)(msg);
		}

		/* Allocate the cache buffers in groups of CACHE_ALLOC_COUNT at a time. */
		for (i = 0; i < hdat->cacheblocks; i += CACHE_ALLOC_COUNT) {
			count = (std::min)(CACHE_ALLOC_COUNT, hdat->cacheblocks - i);
			size = count * CACHE_BLOCKSIZE * sizeof(unsigned char);
			blockp = (unsigned char *)aligned_large_alloc(size);
			if (blockp == NULL) {
				(*hdat->log_msg_fn)("ERROR: VirtualAlloc failure on cache buffers\n");
				return(-1);
			}

			/* Assign the blockinfo[] data pointers. */
			for (j = 0; j < count; ++j)
				hdat->ccbs[i + j].data = blockp + j * CACHE_BLOCKSIZE * sizeof(unsigned char);
		}

		t3 = get_tick_count();
		std::sprintf(msg, "Egdb init took %d sec total\n", (t3 - t0) / 1000);
		(*hdat->log_msg_fn)(msg);
	}
	else
		hdat->cacheblocks = 0;

	std::sprintf(msg, "There are %d kbytes of ram available.\n", get_mem_available_kb());
	(*hdat->log_msg_fn)(msg);

	return(0);
}


/*
 * Parse an index file and write all information in cprsubdatabase[].
 * A nonzero return value means some kind of error occurred.
 *
 * Index file layout (subdb header [subdb header, ...])		
 *
 * subdb header: (uint8 npieces, uint8 nbm, uint8 nbk, uint8 nwm, uint8 nwk, uint8 color, uint16 subslicenum)
 * number of repair symbols (uint16_t)
 * nsyms repair symbol pairs (uint16_t left, uint16_t right)
 * number of entries in Huffcode table (uint16_t)
 * n (uint16_t value, uint8_t length) pairs
 * <4k start blocknum> (uint32_t)
 * <miniblock num within start block>  0 .. 31 (uint16_t)
 * nblocks, the number of 4k cache blocks in the subdb (uint32_t)
 * nblocks start indexes (uint32_t)
 * nminiblocks, the number of 512-byte miniblocks in the subdb (uint32_t)
 * nminiblocks sizes, npositions in each miniblock (uint16_t)
 */
static int parseindexfile(DBHANDLE *hdat, DBFILE *f, int64_t *allocated_bytes)
{
	char name[MAXFILENAME];
	char msg[MAXMSG];
	FILE *fp;
	uint8_t nbm, nbk, nwm, nwk, color;
	uint16_t subslice_num;
	uint8_t subslice[6];
	int total_minis;
	CPRSUBDB *dbpointer, *prev;
	int64_t filesize;
	FILE_HANDLE cprfp;
	DBP *dbp;
	const bool verbose = false;

	/* Open the compressed data file. */
	std::sprintf(name, "%s%s.cpr_dtw", hdat->db_filepath, f->name);
	cprfp = open_file(name);
	if (!cprfp) {

		/* We can't find the compressed data file.  Its ok as long as 
		 * this is for more pieces than SAME_PIECES_ONE_FILE pieces.
		 */
		if (f->pieces > SAME_PIECES_ONE_FILE) {
			std::sprintf(msg, "%s not present\n", name);
			(*hdat->log_msg_fn)(msg);
			return(0);
		}
		else {
			std::sprintf(msg, "Cannot open %s\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}
	}

	/* Get the size in bytes and index blocks. */
	filesize = get_file_size(cprfp);
	f->num_cacheblocks = (int)(filesize / IDX_BLOCKSIZE);
	if (filesize % IDX_BLOCKSIZE)
		++f->num_cacheblocks;

	/* Close the file. */
	if (!close_file(cprfp)) {
		std::sprintf(msg, "Error from close_file\n");
		(*hdat->log_msg_fn)(msg);
		return(1);
	}

	std::sprintf(name, "%s%s.idx_dtw", hdat->db_filepath, f->name);
	fp = std::fopen(name, "rb");
	if (fp == 0) {
		std::sprintf(msg, "cannot open index file %s\n", name);
		(*hdat->log_msg_fn)(msg);
		return(1);
	}

	f->is_present = 1;
#if !CACHE_MINIBLOCK_LENGTHS
	f->fp_idx = fp;
#endif
	prev = 0;
	total_minis = 0;
	while (1) {

		/* Read the subslice info: 
		 * (uint8 npieces, uint8 nbm, uint8 nbk, uint8 nwm, uint8 nwk, uint8 color, uint16 subslicenum)
		 */
		if (std::fread(&subslice, sizeof(subslice), 1, fp) != 1)
			break;			/* Done if end of file here. */
		if (std::fread(&subslice_num, sizeof(subslice_num), 1, fp) != 1) {
			std::sprintf(msg, "Error reading subslice data %s\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}
		uint8_t permutation;
		if (std::fread(&permutation, sizeof(permutation), 1, fp) != 1) {
			std::sprintf(msg, "Error reading permutation %s\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}

		nbm = subslice[1];
		nbk = subslice[2];
		nwm = subslice[3];
		nwk = subslice[4];
		color = subslice[5];
		if (subslice[0] != nbm + nbk + nwm + nwk || color > EGDB_WHITE || !material_in_range(nbm, nbk, nwm, nwk, MAXPIECE)) {
			std::sprintf(msg, "Index file %s header inconsistent\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}

		/* Get the subdb node. */
		dbp = hdat->cprsubdatabase + DBOFFSET(nbm, nbk, nwm, nwk, color);

		/* If we have not allocated a subslice table for this subdb, then
		 * do it now.
		 */
		if (!dbp->subdb) {
			dbp->num_subslices = get_num_subslices(nbm, nbk, nwm, nwk, DTW_SUBSLICE_INDICES);
			dbp->subdb = new CPRSUBDB[dbp->num_subslices];
			*allocated_bytes += dbp->num_subslices * sizeof(CPRSUBDB);
			if (!dbp->subdb) {
				(*hdat->log_msg_fn)("Cannot allocate subslice subdb\n");
				return(1);
			}
		}
		if (subslice_num >= dbp->num_subslices) {
			std::sprintf(msg, "Bad subslice number %d in %s\n", subslice_num, name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}
		dbpointer = dbp->subdb + subslice_num;
		dbpointer->file = f;

		/* Read the repair data. */
		uint16_t nsyms;
		if (std::fread(&nsyms, sizeof(nsyms), 1, fp) != 1) {
			std::sprintf(msg, "Error in %s reading nsyms\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}

		dbpointer->repair_syms.reserve(nsyms);
		for (size_t i = 0; i < nsyms; ++i) {
			Repair::Rule rpsym;

			if (std::fread(&rpsym.left, sizeof(rpsym.left), 1, fp) != 1) {
				std::sprintf(msg, "Error reading rp syms from %s\n", name);
				(*hdat->log_msg_fn)(msg);
				return(1);
			}
			if (std::fread(&rpsym.right, sizeof(rpsym.right), 1, fp) != 1) {
				std::sprintf(msg, "Error reading rp syms from %s\n", name);
				(*hdat->log_msg_fn)(msg);
				return(1);
			}
			dbpointer->repair_syms.push_back(rpsym);
		}
		*allocated_bytes += dbpointer->repair_syms.size() * sizeof(dbpointer->repair_syms[0]);

		get_symbol_lengths(dbpointer->repair_syms, dbpointer->repair_lengths);
		*allocated_bytes += dbpointer->repair_lengths.size() * sizeof(dbpointer->repair_lengths[0]);

		/* Read the Huffman data. */
		if (std::fread(&nsyms, sizeof(nsyms), 1, fp) != 1) {
			std::sprintf(msg, "Error in %s reading nsyms\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}
		dbpointer->huffcodes.reserve(nsyms);
		for (size_t i = 0; i < nsyms; ++i) {
			Huffcode huffcode;

			huffcode.huffcode = 0;
			if (std::fread(&huffcode.value, sizeof(huffcode.value), 1, fp) != 1) {
				std::sprintf(msg, "Error reading huffcodes from %s\n", name);
				(*hdat->log_msg_fn)(msg);
				return(1);
			}
			if (std::fread(&huffcode.codelength, sizeof(huffcode.codelength), 1, fp) != 1) {
				std::sprintf(msg, "Error reading huffcodes from %s\n", name);
				(*hdat->log_msg_fn)(msg);
				return(1);
			}
			dbpointer->huffcodes.push_back(huffcode);
		}
		*allocated_bytes += dbpointer->huffcodes.size() * sizeof(dbpointer->huffcodes[0]);

		generate_codes(dbpointer->huffcodes);
		build_length_table(dbpointer->huffcodes, dbpointer->lengthtable);
		*allocated_bytes += dbpointer->lengthtable.size() * sizeof(dbpointer->lengthtable[0]);

		/* Read the start blocknum. */
		if (std::fread(&dbpointer->first_idx_block, sizeof(dbpointer->first_idx_block), 1, fp) != 1) {
			std::sprintf(msg, "Error reading start blocknum from %s\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}

		if (std::fread(&dbpointer->first_miniblock, sizeof(dbpointer->first_miniblock), 1, fp) != 1) {
			std::sprintf(msg, "Error reading first miniblock num from %s\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}

		/* Read the number of index blocks. */
		if (std::fread(&dbpointer->num_idx_blocks, sizeof(dbpointer->num_idx_blocks), 1, fp) != 1) {
			std::sprintf(msg, "Error reading num blocks from %s\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}
		dbpointer->indices.reserve(dbpointer->num_idx_blocks);
		*allocated_bytes += dbpointer->num_idx_blocks * sizeof(dbpointer->indices[0]);

		/* Read the number of miniblocks. */
		uint32_t nminis;
		if (std::fread(&nminis, sizeof(nminis), 1, fp) != 1) {
			std::sprintf(msg, "Error reading num mini blocks from %s\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}
		total_minis += nminis;
		dbpointer->miniblock_lengths = Packed_array(miniblock_packed_bitlength);
		dbpointer->miniblock_lengths.resize(nminis);
#if !CACHE_MINIBLOCK_LENGTHS
		dbpointer->miniblock_lengths_offset = ftell(dbpointer->file->fp_idx);
		dbpointer->miniblock_lengths_size = nminis;
#endif
		size_t bytes_read = std::fread(dbpointer->miniblock_lengths.raw_buf(), 1, dbpointer->miniblock_lengths.raw_size(), fp);
		if (bytes_read != dbpointer->miniblock_lengths.raw_size()) {
			std::sprintf(msg, "Error reading miniblock data from %s\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}
#if CACHE_MINIBLOCK_LENGTHS
		*allocated_bytes += dbpointer->miniblock_lengths.raw_size();
#endif

		/* Write the block indexes using the miniblock lengths. */
		{
			uint32_t index, count;
			index = 0;
			dbpointer->indices.push_back(0);
			count = 1;
			for (size_t i = 1; i < dbpointer->miniblock_lengths.size(); ++i) {
				index += dbpointer->miniblock_lengths[i - 1];
				if (((i + dbpointer->first_miniblock) % minis_per_block) == 0) {
					dbpointer->indices.push_back(index);
					++count;
				}
			}
			assert(count == dbpointer->indices.size());
		}
		if (dbpointer->num_idx_blocks != (int)dbpointer->indices.size() || dbpointer->first_idx_block < 0 ||
					dbpointer->first_idx_block + dbpointer->num_idx_blocks > f->num_cacheblocks) {
			std::sprintf(msg, "Index blocks do not match the data file in %s\n", name);
			(*hdat->log_msg_fn)(msg);
			return(1);
		}
		if (verbose)
			hdat->log_msg("db%d-%d%d%d%d-%d%c:\n"
					"\tfirst idx block %d\n"
					"\tfirst miniblock %d\n"
					"\tnum idx blocks %d\n"
					"\tnum miniblocks %zd\n",
			subslice[0], nbm, nbk, nwm, nwk, subslice_num, color == EGDB_BLACK ? 'b' : 'w',
				dbpointer->first_idx_block, dbpointer->first_miniblock, 
				dbpointer->num_idx_blocks, dbpointer->miniblock_lengths.size());
#if !CACHE_MINIBLOCK_LENGTHS
		dbpointer->miniblock_lengths.clear();
		dbpointer->miniblock_lengths.shrink_to_fit();
#endif
	}

#if CACHE_MINIBLOCK_LENGTHS
		std::fclose(fp);
#endif

	int blocks = (total_minis % minis_per_block) ? 1 + total_minis / minis_per_block : total_minis / minis_per_block;
	std::sprintf(msg, "%10d index blocks: %s\n", blocks, name);
	(*hdat->log_msg_fn)(msg);

	return(0);
}


/*
 * Build the table of db filenames.
 */
static void build_file_table(DBHANDLE *hdat, int maxpieces, int maxpiece, int same_pieces_one_file)
{
	int npieces;
	int nb, nw;
	int nbm, nbk, nwm, nwk;
	DBFILE file;

	file.cache_bufferi = nullptr;
	file.fp = nullptr;
	file.fp_idx = nullptr;
	file.is_present = 0;
	file.num_cacheblocks = 0;
	hdat->dbfiles.clear();
	for (npieces = 2; npieces <= maxpieces; ++npieces) {
		if (npieces <= same_pieces_one_file) {
			std::sprintf(file.name, "db%d", npieces);
			file.pieces = npieces;
			file.fp = nullptr;
			file.cache_bufferi = nullptr;
			hdat->dbfiles.push_back(file);
		}
		else {
			if (npieces > hdat->dbpieces)
				continue;
			for (nb = npieces / 2; nb < npieces; ++nb) {
				if (nb > maxpiece)
					continue;
				nw = npieces - nb;
				if (nw > nb)
					continue;
				for (nbk = 0; nbk <= nb; ++nbk) {
					nbm = nb - nbk;
					for (nwk = 0; nwk <= nw; ++nwk) {
						nwm = nw - nwk;
						if (nbm + nbk == nwm + nwk && nwk > nbk)
							continue;

						std::sprintf(file.name, "db%d-%d%d%d%d",
							npieces, nbm, nbk, nwm, nwk);
						file.pieces = npieces;
						file.fp = nullptr;
						file.cache_bufferi = nullptr;
						hdat->dbfiles.push_back(file);
					}
				}
			}
		}
	}
}


namespace detail {

static int egdb_close_dtw(EGDB_DRIVER *handle)
{
	DBHANDLE *hdat = (DBHANDLE *)handle->internal_data;
	int i;
	DBP *p;

	/* Free the cache buffers in groups of CACHE_ALLOC_COUNT at a time. */
	if (hdat->ccbs) {
		for (i = 0; i < hdat->cacheblocks; i += CACHE_ALLOC_COUNT) {
			if (hdat->ccbs[i].data)
				virtual_free(hdat->ccbs[i].data);
		}

		/* Free the cache control blocks. */
		free(hdat->ccbs);
	}

	for (size_t i = 0; i < hdat->dbfiles.size(); ++i) {
		if (hdat->dbfiles[i].pieces > hdat->dbpieces)
			continue;

		if (!hdat->dbfiles[i].is_present)
			continue;

		if (hdat->dbfiles[i].cache_bufferi) {
			free(hdat->dbfiles[i].cache_bufferi);
			hdat->dbfiles[i].cache_bufferi = 0;
		}

		if (hdat->dbfiles[i].fp)
			close_file(hdat->dbfiles[i].fp);
#if !CACHE_MINIBLOCK_LENGTHS
		/* The index file is opened first, so it can be open when the data file is not. */
		if (hdat->dbfiles[i].fp_idx)
			std::fclose(hdat->dbfiles[i].fp_idx);
#endif
	}
	hdat->dbfiles.clear();
	hdat->dbfiles.shrink_to_fit();

	/* cprsubdatabase is NULL if the open failed before allocating it. */
	for (i = 0; hdat->cprsubdatabase && i < DBSIZE; ++i) {
		p = hdat->cprsubdatabase + i;
		if (p->subdb != NULL)
			delete_subslices(p);
	}
	free(hdat->cprsubdatabase);
	delete hdat;
	free(handle);
	return(0);
}


static int verify_crc(EGDB_DRIVER const *handle, void (*msg_fn)(char const*), int *abort, EGDB_VERIFY_MSGS *msgs)
{
	size_t i;
	int error_count;
	unsigned int crc;
	DBCRC *pcrc;
	FILE *fp;
	char filename[MAXFILENAME];
	char msg[MAXMSG];
	DBHANDLE *hdat = (DBHANDLE *)handle->internal_data;

	error_count = 0;
	for (i = 0; i < hdat->dbfiles.size(); ++i) {
		if (hdat->dbfiles[i].pieces > hdat->dbpieces)
			continue;

		/* Build the index filename. */
		std::sprintf(filename, "%s.idx_dtw", hdat->dbfiles[i].name);
		pcrc = find_file_crc(filename, dbcrc, ARRAY_SIZE(dbcrc));
		if (!pcrc)
			continue;

		std::sprintf(filename, "%s%s.idx_dtw", hdat->db_filepath, hdat->dbfiles[i].name);
		fp = std::fopen(filename, "rb");
		if (!fp)
			continue;

		std::sprintf(msg, "%s  ", filename);
		(*msg_fn)(msg);

		crc = file_crc_calc(fp, abort);
		if (crc != pcrc->crc) {
			std::sprintf(msg, "%s\n", msgs->crc_failed);
			(*msg_fn)(msg);
			++error_count;
		}
		else {
			std::sprintf(msg, "%s\n", msgs->ok);
			(*msg_fn)(msg);
		}
		std::fclose(fp);

		/* Build the data filename. */
		std::sprintf(filename, "%s.cpr_dtw", hdat->dbfiles[i].name);
		pcrc = find_file_crc(filename, dbcrc, ARRAY_SIZE(dbcrc));
		if (!pcrc)
			continue;

		std::sprintf(filename, "%s%s.cpr_dtw", hdat->db_filepath, hdat->dbfiles[i].name);
		fp = std::fopen(filename, "rb");
		if (!fp)
			continue;

		std::sprintf(msg, "%s  ", filename);
		(*msg_fn)(msg);

		crc = file_crc_calc(fp, abort);
		if (crc != pcrc->crc) {
			std::sprintf(msg, "%s\n", msgs->crc_failed);
			(*msg_fn)(msg);
			++error_count;
		}
		else {
			std::sprintf(msg, "%s\n", msgs->ok);
			(*msg_fn)(msg);
		}
		std::fclose(fp);
	}
	if (error_count) {
		std::sprintf(msg, "%d %s\n", error_count, msgs->errors);
		(*msg_fn)(msg);
	}
	else {
		std::sprintf(msg, "%s\n", msgs->no_errors);
		(*msg_fn)(msg);
	}
	return(error_count);
}


static int get_pieces(EGDB_DRIVER const *handle, int *max_pieces, int *max_pieces_1side)
{
	size_t i;
	DBFILE *f;
	DBHANDLE *hdat;

	*max_pieces = 0;
	*max_pieces_1side = 0;
	if (!handle)
		return(0);
	hdat = (DBHANDLE *)handle->internal_data;

	for (i = 0; i < hdat->dbfiles.size(); ++i) {
		f = &hdat->dbfiles[i];
		if (!f)
			continue;
		if (!f->is_present)
			continue;
		if (f->pieces > *max_pieces)
			*max_pieces = f->pieces;
	}
	*max_pieces_1side = (std::min)(MAXPIECE, *max_pieces - 1);
	return(0);
}


static void reset_db_stats(EGDB_DRIVER *handle)
{
	DBHANDLE *hdat = (DBHANDLE *)handle->internal_data;
	std::memset(&hdat->lookup_stats, 0, sizeof(hdat->lookup_stats));
}


static EGDB_STATS *get_db_stats(EGDB_DRIVER const *handle)
{
	DBHANDLE *hdat = (DBHANDLE *)handle->internal_data;
	return(&hdat->lookup_stats);
}


static EGDB_TYPE get_type(EGDB_DRIVER const *handle)
{
	DBHANDLE *hdat = (DBHANDLE *)handle->internal_data;
	return(hdat->db_type);
}

}	// namespace detail


EGDB_DRIVER *egdb_open_dtw(int pieces, int cache_mb, char const *directory, void (*msg_fn)(char const*), EGDB_TYPE db_type)
{
	int status;
	EGDB_DRIVER *handle;

	handle = (EGDB_DRIVER *)std::calloc(1, sizeof(EGDB_DRIVER));
	if (!handle) {
		(*msg_fn)("Cannot allocate memory for driver handle.\n");
		return(0);
	}
	handle->internal_data = new DBHANDLE;
	((DBHANDLE *)(handle->internal_data))->db_type = db_type;
	status = initdblookup((DBHANDLE *)handle->internal_data, pieces, cache_mb, directory, msg_fn);
	if (status) {
		detail::egdb_close_dtw(handle);	/* Not egdb_close(), handle->close is not set yet. */
		return(0);
	}

	handle->lookup = dblookup;

	handle->get_stats = detail::get_db_stats;
	handle->reset_stats = detail::reset_db_stats;
	handle->verify = detail::verify_crc;
	handle->close = detail::egdb_close_dtw;
	handle->get_pieces = detail::get_pieces;
	handle->get_type = detail::get_type;
	return(handle);
}


void delete_subslices(DBP *dbp)
{
	for (int i = 0; i < dbp->num_subslices; ++i) {
		dbp->subdb[i].huffcodes.clear();
		dbp->subdb[i].huffcodes.shrink_to_fit();
		dbp->subdb[i].indices.clear();
		dbp->subdb[i].indices.shrink_to_fit();
		dbp->subdb[i].lengthtable.clear();
		dbp->subdb[i].lengthtable.shrink_to_fit();
		dbp->subdb[i].miniblock_lengths.clear();
		dbp->subdb[i].miniblock_lengths.shrink_to_fit();
		dbp->subdb[i].repair_lengths.clear();
		dbp->subdb[i].repair_lengths.shrink_to_fit();
		dbp->subdb[i].repair_syms.clear();
		dbp->subdb[i].repair_syms.shrink_to_fit();
	}
	delete[] dbp->subdb;
	dbp->subdb = nullptr;
}

/* Used to test mutual exclusion locking. */
LOCK_TYPE *get_dtw_lock(void)
{
	return(&egdb_lock);
}


}	// namespace egdb_interface
