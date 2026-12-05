// Helpers for ConditionFlags negated bitset preservation (runtime/hle/outfits.c).
// ConditionFlags stores 2048 positive bits in m_Bits[0..255] and 2048 negated
// bits ("!<key>") in m_Bits[256..511].
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define OUTFITS_BITSET_HALF_BYTES 0x100u

// Restore any negated bits cleared when injecting "casual clothes" outside Somniel.
static inline void outfits_restore_neg_bits(uint8_t *neg, const uint8_t *before, size_t n) {
    for (size_t i = 0; i < n; i++) neg[i] |= before[i];
}
