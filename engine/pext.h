#pragma once
#ifdef _MSC_VER
#include <intrin.h>
#define PEXT_TARGET
#else
#include <immintrin.h>

/* gcc and clang compile the pext instruction only in functions built for BMI2. The other
 * code stays generic; pext is used only after cpu_has_pext() found it at run time.
 */
#define PEXT_TARGET __attribute__((target("bmi2")))
#endif
#include "egdb/platform.h"
#include <cstdint>
#include "instruction_set.h"

extern bool _cpu_has_pext;


inline PEXT_TARGET uint64_t pext64(uint64_t source, uint64_t mask)
{
#ifdef ENVIRONMENT64
	return(_pext_u64(source, mask));
#else
	return(0);
#endif
}


#ifndef ENVIRONMENT64
inline uint64_t _pext_u64(uint64_t source, uint64_t mask)	// stub
{
	return(0);
}
#endif

inline PEXT_TARGET uint32_t pext32(uint32_t source, uint32_t mask)
{
	return(_pext_u32(source, mask));
}


inline bool cpu_has_pext(void)
{
	return(_cpu_has_pext);
}


/* Force pext to be used or not used, for testing. */
inline void force_pext(bool state)
{
	_cpu_has_pext = state;
}


bool init_pext(void);
uint64_t pdep_u64_emul(uint64_t val, uint64_t mask);

