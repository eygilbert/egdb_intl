#include "engine/bicoef.h"
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

namespace egdb_interface {
bool did_initbicoef;
unsigned int bicoef[MAXSQUARE_BICOEF + 1][MAXPIECES_BICOEF + 1];


/*
 * Return the number of ways to choose k objects from a set of n objects.
 */
static unsigned int binomial_coefficient(int n, int k)
{
	int64_t result = 1;
	int i;

	i = k;
	while (i) {
		result *= (n - i + 1);
		i--;
	}

	i = k;
	while (i) {
		result /= i;
		i--;
	}

	assert(result < ((int64_t)1 << 32));
	return((uint32_t)(result));
}


/*
 * Initialize binomial coefficients table.
 */
void initbicoef(void)
{
	int i, j;

	for (i = 0; i <= MAXSQUARE_BICOEF; i++) {
		for (j = 1; j <= (std::min)(MAXPIECES_BICOEF, i); j++) {

			// choose j from i:
			bicoef[i][j] = binomial_coefficient(i, j);
		}
		// define choosing 0 for simplicity 
		bicoef[i][0] = 1;
	}

	// choosing n from 0: bicoef = 0
	for (i = 1; i <= MAXPIECES_BICOEF; i++)
		bicoef[0][i] = 0;

	did_initbicoef = true;
}

}	// namespace egdb_interface

