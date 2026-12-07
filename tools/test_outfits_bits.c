// Unit tests for ConditionFlags negated bit preservation when enabling Somniel outfits in battle
// (both vanilla 512-byte / +0x800 and Cobalt 1024-byte / +0xfff bitset layouts).
// SPDX-License-Identifier: MIT
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../runtime/hle/outfits_bits.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)

static int test_bit(const uint8_t *bits, uint32_t idx) {
    return (bits[idx >> 3] >> (idx & 7u)) & 1u;
}

static void sim_add_key(uint8_t *bits, uint32_t neg_bit_off, uint32_t idx) {
    bits[idx >> 3] |= (uint8_t)(1u << (idx & 7u));
    uint32_t neg_idx = idx + neg_bit_off;
    bits[neg_idx >> 3] &= (uint8_t)~(1u << (neg_idx & 7u));
}

static int run_layout(uint32_t total_bytes, uint32_t neg_bit_off, uint32_t casual_idx) {
    uint8_t bits[OUTFITS_BITSET_MAX_BYTES];
    uint8_t before[OUTFITS_BITSET_MAX_BYTES];
    CHECK(total_bytes >= OUTFITS_BITSET_MIN_BYTES && total_bytes <= OUTFITS_BITSET_MAX_BYTES);

    // Initialize positive region to 0 and negated region (from neg_bit_off onward) to 1.
    memset(bits, 0, total_bytes);
    for (uint32_t b = neg_bit_off; b < total_bytes * 8u; b++)
        bits[b >> 3] |= (uint8_t)(1u << (b & 7u));

    // Other keys already added (e.g. MPID_Alfred = 17, JID_Avenir = 200): both positive on, negated off.
    sim_add_key(bits, neg_bit_off, 17);
    sim_add_key(bits, neg_bit_off, 200);
    CHECK(test_bit(bits, 17) == 1 && test_bit(bits, 17 + neg_bit_off) == 0);
    CHECK(test_bit(bits, 200) == 1 && test_bit(bits, 200 + neg_bit_off) == 0);

    // Snapshot full m_Bits before injecting "casual" in battle.
    memcpy(before, bits, total_bytes);

    sim_add_key(bits, neg_bit_off, casual_idx);
    CHECK(test_bit(bits, casual_idx) == 1);
    CHECK(test_bit(bits, casual_idx + neg_bit_off) == 0);  // bug condition: !casual cleared

    // Restore cleared bits: positive "casual" stays 1 AND negated "!casual" returns to 1,
    // while already-cleared negated bits (17, 200) stay 0.
    uint32_t restored = outfits_restore_neg_bits(bits, before, total_bytes);
    CHECK(restored == 1);
    CHECK(test_bit(bits, casual_idx) == 1);
    CHECK(test_bit(bits, casual_idx + neg_bit_off) == 1);
    CHECK(test_bit(bits, 17) == 1 && test_bit(bits, 17 + neg_bit_off) == 0);
    CHECK(test_bit(bits, 200) == 1 && test_bit(bits, 200 + neg_bit_off) == 0);
    CHECK(test_bit(bits, 99 + neg_bit_off) == 1);
    return 0;
}

int main(void) {
    // Vanilla: 512 bytes (4096 bits), negated offset +0x800 (2048 bits)
    if (run_layout(0x200u, 0x800u, 42u) != 0) return 1;
    // Cobalt: 1024 bytes (8192 bits), negated offset +0xfff (4095 bits, spans byte 0x1ff..0x3ff)
    if (run_layout(0x400u, 0xfffu, 42u) != 0) return 1;
    // Edge case under Cobalt: index 0 -> neg_idx = 0xfff (byte 0x1ff bit 7)
    if (run_layout(0x400u, 0xfffu, 0u) != 0) return 1;

    puts("outfits_bits ok");
    return 0;
}
