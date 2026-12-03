#pragma once
#include "egdb/egdb_intl.h"
#include "engine/bicoef.h"
#include "engine/bitcount.h"
#include "engine/board.h"
#include "engine/bool.h"
#include "engine/pext.h"
#include <algorithm>
#include <cstdint>

namespace egdb_interface {

#define MAXSQUARE NUMSQUARES
#define MAXPIECES_INDEXING 9
#define MAXPIECE_INDEXING 6
#define RANK0MAX ROWSIZE

#define MAX_SUBSLICE_INDICES (int64_t)(0x80000000)
#define DTW_SUBSLICE_INDICES (int64_t)(0x40000000)

BITBOARD free_square_bitboard(int logical_square, BITBOARD occupied);
BITBOARD free_square_bitboard_rev(int logical_square, BITBOARD occupied);
BITBOARD index2bitboard(uint32_t index, int num_squares, int num_pieces, int offset);
BITBOARD index2bitboard(uint32_t index, int num_squares, int num_pieces, int offset, BITBOARD occupied);
BITBOARD index2bitboard_rev(uint32_t index, int num_squares, int num_pieces, int offset, BITBOARD occupied);

/* This next group of functions provides slice indexing by rank0. In this method, the count of
 * black men on rank0 changes the least often during the placement of the pieces with successive indexes.
 * This makes it easy to deal with the interferences between black and white men. The drawback is that
 * it creates a non-monotonic advancement of pieces with increasing indexes. There is
 * not a simple predecessor/successor relationship between the positions of 2 different indexes.
 */
int64_t position_to_index_slice(EGDB_POSITION const *p, int bm, int bk, int wm, int wk);
void indextoposition_slice(int64_t index, EGDB_POSITION *p, int bm, int bk, int wm, int wk);
void indextoposition_men(int64_t menindex, int nbm, int nwm, BITBOARD *bmbb, BITBOARD *wmbb);
void build_man_index_by_rank0_base();
int64_t getdatabasesize_slice(int bm, int bk, int wm, int wk);
int64_t getslicesize_gaps(int bm, int bk, int wm, int wk);


inline int64_t position_to_index_slice(EGDB_POSITION *p)
{
	int nbm, nbk, nwm, nwk;

	nbm = bitcount64(p->black & ~p->king);
	nbk = bitcount64(p->black & p->king);
	nwm = bitcount64(p->white & ~p->king);
	nwk = bitcount64(p->white & p->king);
	return(position_to_index_slice((EGDB_POSITION *)p, nbm, nbk, nwm, nwk));
}


inline uint32_t bitboard2index(BITBOARD bb, int offset)
{
	int piece, bitnum;
	uint32_t index;

	for (index = 0, piece = 1; bb; ++piece) {

		/* Get square of next piece. */
		bitnum = LSB64(bb);

		/* Remove him from the bitboard. */
		bb = clear_lsb(bb);

		/* Add to his index. */
		index += choose(bitnum_to_square0(bitnum) - offset, piece);
	}
	return(index);
}


inline uint32_t bitboard2index(BITBOARD bb, int offset, BITBOARD interfering)
{
	int piece, bitnum, square0;
	uint32_t index;
	BITBOARD interfering_mask;

	if (cpu_has_pext())
		bb = pext64(bb, ~(interfering | GHOSTS));
	for (piece = 1, index = 0; bb; ++piece) {

		/* Get square of the next piece. */
		bitnum = LSB64(bb);
		bb = clear_lsb(bb);

		/* Subtract from his square the count of pieces on 
		 * squares 0....square-1.
		 */
		if (cpu_has_pext()) {
			index += choose(bitnum - offset, piece);
		}
		else {
			square0 = bitnum_to_square0(bitnum) - offset;
			interfering_mask = (((BITBOARD)1 << bitnum) - 1);
			square0 -= bitcount64(interfering & interfering_mask); 

			/* Add to his index. */
			index += choose(square0, piece);
		}
	}
	return(index);
}


inline uint32_t bitboard2index_rev(BITBOARD bb, int sq_offset, BITBOARD interfering)
{
	int piece, bitnum, square0;
	uint32_t index;

	for (index = 0, piece = 1; bb; ++piece) {
		
		/* Get square of most advanced piece. */
		bitnum = MSB64(bb);

		/* Remove him from the bitboard. */
		bb = bb ^ ((BITBOARD)1 << bitnum);

		/* Get his 'logical' square number, or how far advance he is,
		 * accounting for interfering pieces.
		 */
		square0 = MAXSQUARE - 1 - bitnum_to_square0(bitnum);
		square0 -= bitcount64(interfering & ~(((BITBOARD)1 << bitnum) - 1));

		/* Add to his index. */
		index += choose(square0 - sq_offset, piece);
	}
	return(index);
}


/*
 * The man_index_monotonic namespace has functions for creating an index of black and white checkers men (no kings) that
 * follow a monotonic advancement of pieces with increasing indexes. In other words, if index1 < index2, then index1
 * cannot be a successor position of index2 by the rules of draughts. This is not the case with man indexing by rank0. 
 */
namespace man_index_monotonic {

	/* man_index_base[nbm][nwm][bm index] gives the base checker index for a given
	 * configuration of nbm, nwm, and bmindex. This table uses 317mb of memory when
	 * MAXPIECES_INDEXING 9, MAXPIECE_INDEXING 6, so it's only initialized if an access function is called.
	 */
	extern int64_t *man_index_base[MAXPIECE_INDEXING + 1][MAXPIECE_INDEXING + 1];
	extern bool did_init;
	extern void init_man_index_base(void);

	inline int64_t base(int nbm, int nwm, uint32_t bmindex)
	{
		if (!did_init) {
			init_man_index_base();
			did_init = true;
		}
		return(man_index_base[nbm][nwm][bmindex]);
	}

	inline uint32_t find_bmindex(int nbm, int nwm, uint32_t bmrange, int64_t menindex) 
	{
		if (!did_init) {
			init_man_index_base();
			did_init = true;
		}
		int64_t *first = man_index_base[nbm][nwm];
		auto next_blockp = std::upper_bound(first, first + bmrange, menindex);
		uint32_t bmindex = (uint32_t)(next_blockp - first - 1);
		return(bmindex);
	}

}	// namespace man_index_monotonic

}	// namespace egdb_interface

