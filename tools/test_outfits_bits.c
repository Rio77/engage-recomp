// Unit tests for ConditionFlags negated bit preservation when enabling Somniel outfits in battle.
// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../runtime/hle/outfits_bits.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static int test_bit(const uint8_t *bits, uint32_t idx) {
    return (bits[idx >> 3] >> (idx & 7u)) & 1u;
}

static void sim_add_key(uint8_t *bits, uint32_t idx) {
    bits[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
    uint32_t neg_idx = idx + (OUTFITS_BITSET_HALF_BYTES << 3);
    bits[neg_idx >> 3] &= (uint8_t)~(1u << (neg_idx & 7u));
}

int main(void) {
    uint8_t bits[OUTFITS_BITSET_HALF_BYTES * 2];
    memset(bits, 0, OUTFITS_BITSET_HALF_BYTES);
    memset(bits + OUTFITS_BITSET_HALF_BYTES, 0xFF, OUTFITS_BITSET_HALF_BYTES);

    // Other keys already added (e.g. MPID_Alfred = 17, JID_Avenir = 200): both positive on, negated off.
    sim_add_key(bits, 17);
    sim_add_key(bits, 200);
    CHECK(test_bit(bits, 17) == 1 && test_bit(bits, 17 + 0x800) == 0);
    CHECK(test_bit(bits, 200) == 1 && test_bit(bits, 200 + 0x800) == 0);

    // Snapshot negated half before injecting "casual" (say index 42) in battle.
    uint8_t before[OUTFITS_BITSET_HALF_BYTES];
    memcpy(before, bits + OUTFITS_BITSET_HALF_BYTES, sizeof before);

    sim_add_key(bits, 42);
    CHECK(test_bit(bits, 42) == 1);
    CHECK(test_bit(bits, 42 + 0x800) == 0);  // bug condition: !casual cleared

    // Restore negated bits: positive "casual" stays 1 AND negated "!casual" returns to 1,
    // while already-cleared negated bits (17 + 0x800, 200 + 0x800) stay 0.
    outfits_restore_neg_bits(bits + OUTFITS_BITSET_HALF_BYTES, before, sizeof before);
    CHECK(test_bit(bits, 42) == 1);
    CHECK(test_bit(bits, 42 + 0x800) == 1);
    CHECK(test_bit(bits, 17) == 1 && test_bit(bits, 17 + 0x800) == 0);
    CHECK(test_bit(bits, 200) == 1 && test_bit(bits, 200 + 0x800) == 0);
    CHECK(test_bit(bits, 99 + 0x800) == 1);

    puts("outfits_bits ok");
    return 0;
}
