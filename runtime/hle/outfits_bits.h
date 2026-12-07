// Helpers for ConditionFlags negated bitset preservation (runtime/hle/outfits.c).
// Vanilla ConditionFlags stores 2048 positive bits + 2048 negated bits ("!<key>", +0x800) in
// m_Bits[0..511]. Cobalt expands m_Bits to 1024 bytes and patches ConditionFlags::Add's negated
// bit offset to +0xfff (bytes 511..1023). Because ConditionFlags::Add only sets the positive bit
// and clears the negated bit, OR-ing the pre-call snapshot back into m_Bits[0..len) preserves the
// cleared negated bit regardless of bitset size or negated offset while keeping the new positive bit.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define OUTFITS_BITSET_MIN_BYTES 0x200u
#define OUTFITS_BITSET_MAX_BYTES 0x2000u

// Restore any bits cleared by ConditionFlags::Add("casual clothes") outside Somniel.
// Returns the number of individual bits restored (expected: 1 when "!casual" was set).
static inline uint32_t outfits_restore_neg_bits(uint8_t *bits, const uint8_t *before, size_t n) {
    uint32_t restored = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t cleared = (uint8_t)(before[i] & (uint8_t)~bits[i]);
        if (cleared) {
            bits[i] |= cleared;
            restored += (uint32_t)__builtin_popcount((unsigned)cleared);
        }
    }
    return restored;
}
