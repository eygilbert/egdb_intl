#include "builddb/indexing.h"
#include "egdb/egdb_intl.h"
#include "engine/bicoef.h"
#include "engine/bitcount.h"
#include "engine/board.h"
#include "engine/bool.h"
#include "engine/project.h"
#include <algorithm>
#include <cinttypes>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace egdb_interface {

static bool did_build_man_index_by_rank0_base;

/*
 * Returns a bitboard with one bit set, the bit that corresponds to 
 * nth unoccupied square, which is given by logical_square.
 * Logical_square numbers start at 0, and skip over occupied squares.
 * For example, if logical_square is 3, then free_square_bitboard returns a bitboard 
 * with a bit set at the 4th unoccupied square starting the bit that represents square 1.
 */
BITBOARD free_square_bitboard(int logical_square, BITBOARD occupied)
{
	int skipcount;
	BITBOARD bitboard, behind, empty_ahead;

	occupied |= GHOSTS;
	bitboard = (BITBOARD)1 << logical_square;
	behind = bitboard - 1;
	empty_ahead = ~(occupied | behind);
	skipcount = bitcount64(behind & occupied);

	while (skipcount) {
		--skipcount;
		empty_ahead &= (empty_ahead - 1);
	}

	return((BITBOARD)1 << LSB64(empty_ahead));
}


/*
 * Similar to free_square_bitboard(), but from white's perspective
 * For example, if logical_square is 3, then free_square_bitboard returns a bitboard 
 * with a bit set at the 4th unoccupied square starting from the bit that represents square 50.
 */
BITBOARD free_square_bitboard_rev(int logical_square, BITBOARD occupied)
{
	int skipcount;
	BITBOARD bitboard, ahead, behind, empty_ahead;

	occupied |= GHOSTS;
	bitboard = (BITBOARD)1 << (mirrored(logical_square) + 1);
	ahead = bitboard - 1;
	empty_ahead = ~occupied & ahead;
	behind = ~ahead;
	skipcount = bitcount64(behind & occupied);

	while (skipcount) {
		--skipcount;
		empty_ahead ^= ((BITBOARD)1 << MSB64(empty_ahead));
	}

	return((BITBOARD)1 << MSB64(empty_ahead));
}


/*
 * Place num_pieces on a bitboard of num_squares unoccupied squares. 
 * The lowest square is square 1, unless a square offset is given.
 */
BITBOARD index2bitboard(uint32_t index, int num_squares, int num_pieces, int offset)
{
	int piece, logical_square;
	BITBOARD bitboard;

	logical_square = num_squares - 1;
	bitboard = 0;
	for (piece = num_pieces; piece > 0; --piece, --logical_square) {
		while (choose(logical_square, piece) > index)
			logical_square--;
		index -= choose(logical_square, piece);
		bitboard |= square0_to_bitboard(logical_square + offset);
	}
	return(bitboard);
}


/*
 * Place num_pieces on a bitboard of num_squares unoccupied squares. 
 * The lowest square is square 1, unless a square offset is given.
 * Any set bits in occupied will be avoided.
 */
BITBOARD index2bitboard(uint32_t index, int num_squares, int num_pieces, int sq_offset, BITBOARD occupied)
{
	int piece, logical_square;
	BITBOARD bitboard;

	occupied |= GHOSTS;
	logical_square = num_squares - 1;
	bitboard = 0;
	for (piece = num_pieces; piece > 0; --piece, --logical_square) {
		while (choose(logical_square, piece) > index)
			logical_square--;
		index -= choose(logical_square, piece);
		bitboard |= free_square_bitboard(logical_square + sq_offset, occupied);
	}
	return(bitboard);
}


/*
 * This is similar to index2bitboard() except from white's perspective. The lowest indexes correspond
 * to square placement starting at the top of the board (square 50).
 */
BITBOARD index2bitboard_rev(uint32_t index, int num_squares, int num_pieces, int sq_offset, BITBOARD occupied)
{
	int piece, logical_square;
	BITBOARD bitboard;

	occupied |= GHOSTS;
	logical_square = num_squares - 1;
	bitboard = 0;
	for (piece = num_pieces; piece > 0; --piece, --logical_square) {
		while (choose(logical_square, piece) > index)
			logical_square--;
		index -= choose(logical_square, piece);
		bitboard |= free_square_bitboard_rev(logical_square + sq_offset, occupied);
	}
	return(bitboard);
}


/* base man index[bm][wm][bm0] */
static int64_t man_index_by_rank0_base[MAXPIECE_INDEXING + 1][MAXPIECE_INDEXING + 1][RANK0MAX + 1];


int64_t position_to_index_slice(EGDB_POSITION const *p, int bm, int bk, int wm, int wk)
{
	BITBOARD bm0_mask;
	BITBOARD bmmask, bkmask, wmmask, wkmask;
	int bm0;
	uint32_t bmindex, bkindex, wmindex, wkindex, bm0index;
	uint32_t bmrange, bm0range, bkrange, wkrange;
	int64_t index64;
	int64_t checker_index_base, checker_index;

	bmmask = p->black & ~p->king;
	bm0_mask = bmmask & ROW0;
	bm0 = bitcount64(bm0_mask);

	/* Indices in this subdb are assigned with index 0 having the highest
	 * number of black men on rank0, ...
	 */
	assert(did_build_man_index_by_rank0_base);
	checker_index_base = man_index_by_rank0_base[bm][wm][bm0];

	/* Set the index for the black men that are not on rank0. */
	bmindex = bitboard2index(bmmask ^ bm0_mask, ROWSIZE);

	/* Set the index for the black men that are on rank0. */
	bm0index = bitboard2index(bm0_mask, 0);

	/* Set the index for the white men,
	 * accounting for any interferences from the black men.
	 */
	wmmask = p->white & ~p->king;
	wmindex = bitboard2index_rev(wmmask, 0, bmmask);

	/* Set the index for the black kings, accounting for any interferences
	 * from the black men and white men.
	 */
	bkmask = p->black & p->king;
	bkindex = bitboard2index(bkmask, 0, bmmask | wmmask);

	/* Set the index for the white kings, accounting for any interferences
	 * from the black men, white men, and black kings.
	 */
	wkmask = p->white & p->king;
	wkindex = bitboard2index(wkmask, 0, bmmask | wmmask | bkmask);

	bmrange = choose(MAXSQUARE - 2 * ROWSIZE, bm - bm0);
	bm0range = choose(ROWSIZE, bm0);
	bkrange = choose(MAXSQUARE - bm - wm, bk);
	wkrange = choose(MAXSQUARE - bm - wm - bk, wk);

	/* Calculate the checker (man) index. */
	checker_index = bm0index + checker_index_base +
					bmindex * bm0range +
					(int64_t)wmindex * (int64_t)bm0range * (int64_t)bmrange;

	index64 = (int64_t)wkindex + 
				(int64_t)bkindex * (int64_t)wkrange +
				(int64_t)(checker_index) * (int64_t)bkrange * (int64_t)wkrange;
	return(index64);
}


int64_t mirror_position_to_index_slice(EGDB_POSITION const *p, int bm, int bk, int wm, int wk)
{
	BITBOARD wm0_mask;
	BITBOARD bmmask, bkmask, wmmask, wkmask;
	int wm0;
	uint32_t bmindex, bkindex, wmindex, wkindex, wm0index;
	uint32_t wmrange, wm0range, bkrange, wkrange;
	int64_t index64;
	int64_t checker_index_base, checker_index;

	wmmask = p->white & ~p->king;
	wm0_mask = wmmask & ROW9;
	wm0 = bitcount64(wm0_mask);

	/* Indices in this subdb are assigned with index 0 having the highest
	 * number of white men on rank9, ...
	 */
	checker_index_base = man_index_by_rank0_base[wm][bm][wm0];

	/* Set the index for the white men that are not on rank9. */
	wmindex = bitboard2index(wmmask ^ wm0_mask, 0, ROW9);

	/* Set the index for the white men that are on rank9. */
	wm0index = bitboard2index(wm0_mask, 0, 0);

	/* Set the index for the black men,
	 * accounting for any interferences from the white men.
	 */
	bmmask = p->black & ~p->king;
	bmindex = bitboard2index(bmmask, 0, wmmask);

	/* Set the index for the white kings, accounting for any interferences
	 * from the black men and white men.
	 */
	wkmask = p->white & p->king;
	wkindex = bitboard2index(wkmask, 0, bmmask | wmmask);

	/* Set the index for the black kings, accounting for any interferences
	 * from the black men, white men, and white kings.
	 */
	bkmask = p->black & p->king;
	bkindex = bitboard2index(bkmask, 0, bmmask | wmmask | wkmask);

	wmrange = choose(MAXSQUARE - 2 * ROWSIZE, wm - wm0);
	wm0range = choose(ROWSIZE, wm0);
	wkrange = choose(MAXSQUARE - bm - wm, wk);
	bkrange = choose(MAXSQUARE - bm - wm - wk, bk);

	/* Calculate the checker (man) index. */
	checker_index = wm0index + checker_index_base +
					wmindex * wm0range +
					(int64_t)bmindex * (int64_t)wm0range * (int64_t)wmrange;

	index64 = (int64_t)bkindex + 
				(int64_t)wkindex * (int64_t)bkrange +
				(int64_t)(checker_index) * (int64_t)wkrange * (int64_t)bkrange;
	return(index64);
}


void indextoposition_men(int64_t menindex, int nbm, int nwm, BITBOARD *bmbb, BITBOARD *wmbb)
{
	int64_t bmrange;
	uint32_t bmindex, wmindex;

	/* Find bmindex. */
	bmrange = choose(MAXSQUARE - ROWSIZE, nbm);
	bmindex = man_index_monotonic::find_bmindex(nbm, nwm, (uint32_t)bmrange, menindex);
	wmindex = (uint32_t)(menindex - man_index_monotonic::base(nbm, nwm, bmindex));

	/* Place black men. */
	*bmbb = index2bitboard((uint32_t)bmindex, MAXSQUARE - ROWSIZE, nbm, 0);

	/* Place white men. */
	*wmbb = index2bitboard_rev((uint32_t)wmindex, MAXSQUARE - ROWSIZE, nwm, 0, *bmbb);
}


void indextoposition_slice(int64_t index, EGDB_POSITION *p, int bm, int bk, int wm, int wk)
{
	int bm0;
	BITBOARD bmmask, bkmask, wmmask, wkmask;
	uint32_t bmindex, bkindex, wmindex, wkindex, bm0index;
	uint32_t bmrange, bm0range, bkrange, wkrange;
	int64_t multiplier, checker_index;

	/* Initialize the board. */
	bmmask = 0;
	bkmask = 0;
	wmmask = 0;
	wkmask = 0;

	bkrange = choose(MAXSQUARE - bm - wm, bk);
	wkrange = choose(MAXSQUARE - bm - wm - bk, wk);

	/* Indices in this subdb are assigned with index 0 having the highest
	* number of black men on rank0, ...  Find the number of black men on rank0.
	*/
	multiplier = (int64_t)bkrange * (int64_t)wkrange;
	checker_index = (index / multiplier);
	index -= checker_index * multiplier;

	/* Find bm0. */
	assert(did_build_man_index_by_rank0_base);
	for (bm0 = (std::min)(bm, ROWSIZE); bm0 > 0; --bm0)
		if (man_index_by_rank0_base[bm][wm][bm0 - 1] > checker_index)
			break;

	checker_index -= man_index_by_rank0_base[bm][wm][bm0];

	/* Compute the range of indices for each piece type. */
	bmrange = choose(MAXSQUARE - 2 * ROWSIZE, bm - bm0);
	bm0range = choose(ROWSIZE, bm0);

	/* Extract the wmindex, bmindex, and bm0index. */
	multiplier = bmrange * bm0range;
	wmindex = (uint32_t)(checker_index / multiplier);
	checker_index -= wmindex * multiplier;

	multiplier = bm0range;
	bmindex = (uint32_t)(checker_index / multiplier);
	checker_index -= bmindex * multiplier;
	bm0index = (uint32_t)checker_index;

	/* Get bkindex and wkindex. */
	bkindex = (uint32_t)(index / wkrange);
	index -= (int64_t)bkindex * (int64_t)wkrange;

	wkindex = (uint32_t)(index);

	/* Place black men, except those on rank0. */
	bmmask = index2bitboard(bmindex, MAXSQUARE - 2 * ROWSIZE, bm - bm0, ROWSIZE);

	/* Place black men on rank0. */
	bmmask |= index2bitboard(bm0index, ROWSIZE, bm0, 0);

	/* Place white men. */
	wmmask = index2bitboard_rev(wmindex, MAXSQUARE - ROWSIZE, wm, 0, bmmask);

	/* Place black kings. */
	bkmask = index2bitboard(bkindex, MAXSQUARE, bk, 0, bmmask | wmmask);

	/* Place white kings. */
	wkmask = index2bitboard(wkindex, MAXSQUARE, wk, 0, bmmask | wmmask | bkmask);

	p->black = bmmask | bkmask;
	p->white = wmmask | wkmask;
	p->king = bkmask | wkmask;
}


void build_man_index_by_rank0_base()
{
	int bm, wm, bm0;
	int64_t base, partial;

	for (bm = 0; bm <= MAXPIECE_INDEXING; ++bm) {
		for (wm = 0; wm <= MAXPIECE_INDEXING; ++wm) {
			base = 0;
			for (bm0 = (std::min)(ROWSIZE, bm); bm0 >= 0; --bm0) {
				man_index_by_rank0_base[bm][wm][bm0] = base;

				/* First the number of men configurations excluding black's backrank. */
				partial = (int64_t)choose(MAXSQUARE - 2 * ROWSIZE, bm - bm0) * (int64_t)choose(MAXSQUARE - ROWSIZE - bm + bm0, wm);

				/* Add the contribution from black's kingrow. */
				partial *= choose(ROWSIZE, bm0);
				base += partial;
			}
		}
	}
	did_build_man_index_by_rank0_base = true;
}


/* 
 * Return the number of database indices for this slice.
 */
int64_t getdatabasesize_slice(int bm, int bk, int wm, int wk)
{
	int64_t size;
	int64_t partial;
	int black_men_backrank;

	/* Compute the number of men configurations first.  Place the black men, summing separately
	 * the contributions of 0, 1, 2, 3, 4, or 5 black men on the backrank.
	 */
	size = 0;
	for (black_men_backrank = 0; black_men_backrank <= (std::min)(bm, ROWSIZE); ++black_men_backrank) {

		/* First the number of men configurations excluding black's backrank. */
		partial = (int64_t)choose(MAXSQUARE - 2 * ROWSIZE, bm - black_men_backrank) * (int64_t)choose(MAXSQUARE - ROWSIZE - bm + black_men_backrank, wm);

		/* Add the contribution from black's kingrow. */
		if (black_men_backrank)
			partial *= choose(ROWSIZE, black_men_backrank);

		size += partial;
	}

	/* Add the black kings. */
	size *= choose(MAXSQUARE - bm - wm, bk);

	/* Add the white kings. */
	size *= choose(MAXSQUARE - bm - wm - bk, wk);

	return(size);
}


/*
 * Return the size with gaps (ignore interferences between men) of a major slice.
 */
int64_t getslicesize_gaps(int bm, int bk, int wm, int wk)
{
	int64_t size;

	/* Black men. */
	size = choose(NUMSQUARES - ROWSIZE, bm);

	/* White men. */
	size *= choose(NUMSQUARES - ROWSIZE, wm);

	/* Add the black kings. */
	size *= choose(NUMSQUARES - bm - wm, bk);

	/* Add the white kings. */
	size *= choose(NUMSQUARES - bm - wm - bk, wk);

	return(size);
}


namespace man_index_monotonic {

	/* man_index_base[nbm][nwm][bm index] gives the base checker index for a given
	 * configuration of nbm, nwm, and bmindex. This table uses 317mb of memory when
	 * MAXPIECES_INDEXING 9, MAXPIECE_INDEXING 6,
	 * so it's only initialized if a class member function is called.
	 */
	int64_t *man_index_base[MAXPIECE_INDEXING + 1][MAXPIECE_INDEXING + 1];
	bool did_init;

	void init_man_index_base(void)
	{
		const bool print = false;
		int nbm, nwm, nbm_interfering;
		int64_t base, bmrange, wmrange, index, size;
		BITBOARD bmmask;

		size = 0;
		for (nbm = 0; nbm <= MAXPIECE_INDEXING; ++nbm) {
			for (nwm = 0; nwm <= MAXPIECE_INDEXING; ++nwm) {
				if (nbm + nwm > MAXPIECES_INDEXING)
					continue;
				base = 0;
				bmrange = choose(NUMSQUARES - ROWSIZE, nbm);
				if (print)
					printf("\nsize tble[%d][%d] = %" PRId64 " entries", nbm, nwm, bmrange);
				man_index_base[nbm][nwm] = (int64_t *)malloc((size_t)bmrange * sizeof(int64_t));
				size += bmrange * sizeof(int64_t);
				for (index = 0; index < bmrange; ++index) {
					man_index_base[nbm][nwm][index] = base;

					/* Place the black men. */
					bmmask = index2bitboard((uint32_t)index, NUMSQUARES - ROWSIZE, nbm, 0);

					/* Find the number of black men on rows 1 through 6. These men will interfere
					 * with the placement of white men.
					 */
					nbm_interfering = nbm - bitcount64(bmmask & ROW0);

					/* Find the number of white men configurations. */
					wmrange = choose(NUMSQUARES - ROWSIZE - nbm_interfering, nwm);
					base += wmrange;
				}
			}
		}
		if (print)
			printf("\nman_index_base table size %" PRId64, size);
	}

}	// namespace man_index_monotonic

}	// namespace egdb_interface
