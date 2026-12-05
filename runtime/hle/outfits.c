// Somniel outfits everywhere (Game tab; larecomp.ini somniel_outfits).
//
// Every character model comes from App.AssetTable (assettable.xml: rows whose conditions match replace the parts
// they name, later rows over earlier ones). AssetTable.Result.Setup(mode, unit, equipped, conditions) gathers the
// conditions; its ConditionFlags.Add(unit) already adds the unit's equipped accessories (AID_...) everywhere, and
// "体アクセサリ無し" (no body accessory) when there is no outfit. But the outfit rows read
// "私服;AID_<outfit>;男装/女装" ("casual clothes"), and only Somniel's own conditions carry "私服" - so outfits show
// there alone. tools/patches.py turns Setup's call to ConditionFlags.Add(unit) (0x7001bb2718) into a call here:
// the original, then "私服" as well when the setting is on, the model is a unit model (mode 2: battle, talk, supports,
// real-time scenes, the unit's info; the map's mode 1 has no outfit rows), the unit wears a body outfit (no
// "体アクセサリ無し") and is not engaged (ConditionFlags.GetState: the Engage rows come before the outfit rows, so
// the outfit would cover the Engage attire).
//
// Unique classes (Alfred, Fogado, Alear, Diamant, Alcryst, Rafal, Nel) carry "!私服" on their earlier class rows
// (setting BodyAnim, RideDressModel, mount accessories). ConditionFlags.Add("私服") clears the "!私服" bit, which
// dropped Alfred's Avenir anim layer and left him T-posing on his horse at battle start. When injecting "私服"
// outside Somniel, we preserve prior negated bits in m_Bits[256..511] so "!私服" class rows run first and the
// later "私服" outfit rows cleanly override DressModel/crowns on top.
// A/B: ENGAGE_OUTFITS=0 disables outfits; ENGAGE_OUTFITS_KEEP_CLASS_ANIM=0 restores negated-bit clear;
//      ENGAGE_OUTFITS_LOG=1 logs each decision.
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "../guest_mem.h"
#include "../hle.h"
#include "../settings.h"
#include "outfits_bits.h"

#define CF_ADD_UNIT  0x7001bb0200ull  // ConditionFlags::Add(unit)
#define CF_GET_STATE 0x7001bb0100ull  // static ConditionFlags::GetState(unit): 0 = not engaged
#define CF_TEST_KEY  0x7001bafc70ull  // ConditionFlags::Test(key)
#define CF_ADD_KEY   0x7001bafdd0ull  // ConditionFlags::Add(key)
#define IL2CPP_INIT_METADATA 0x7000492060ull  // il2cpp_codegen_initialize_runtime_metadata(slot)
#define SLOT_NO_BODY_ACC 0x70061c67c0ull  // string literal "体アクセサリ無し" (set up by Add(unit) itself)
#define SLOT_CASUAL      0x70061c7760ull  // string literal "私服"

#define CF_BITS_FIELD_OFF    0x10ull  // ConditionFlags.m_Bits (System.Byte[])
#define IL2CPP_ARRAY_LEN_OFF 0x18ull  // Il2CppArray::max_length (uint32_t)
#define IL2CPP_ARRAY_DATA_OFF 0x20ull // Il2CppArray elements start

static bool outfits_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_OUTFITS"); on = !e || atoi(e) != 0; }
    return on && g_settings.somniel_outfits;
}
static bool outfits_keep_class_anim_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_OUTFITS_KEEP_CLASS_ANIM"); on = !e || atoi(e) != 0; }
    return on != 0;
}
static bool outfits_log(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_OUTFITS_LOG"); on = e && atoi(e) != 0; }
    return on;
}

// Validate ConditionFlags.m_Bits and return host pointer to the negated half [0x100..0x200).
static uint8_t *cf_neg_bits_ptr(uint64_t flags) {
    if (!flags || guest_mem_validate_range(flags + CF_BITS_FIELD_OFF, 8, 8, GMEM_PERM_R) != GMEM_OK) return NULL;
    uint64_t bits_arr = *(const uint64_t *)(uintptr_t)(flags + CF_BITS_FIELD_OFF);
    if (!bits_arr || guest_mem_validate_range(bits_arr + IL2CPP_ARRAY_LEN_OFF, 4, 4, GMEM_PERM_R) != GMEM_OK)
        return NULL;
    uint32_t len = *(const uint32_t *)(uintptr_t)(bits_arr + IL2CPP_ARRAY_LEN_OFF);
    if (len < OUTFITS_BITSET_HALF_BYTES * 2u) return NULL;
    uint64_t neg_addr = bits_arr + IL2CPP_ARRAY_DATA_OFF + OUTFITS_BITSET_HALF_BYTES;
    if (guest_mem_validate_range(neg_addr, OUTFITS_BITSET_HALF_BYTES, 1, GMEM_PERM_RW) != GMEM_OK) return NULL;
    return (uint8_t *)(uintptr_t)neg_addr;
}

// A string literal's slot holds its encoded index (odd) until the game first uses it, then the String object.
static uint64_t literal(Cpu *c, uint64_t slot) {
    uint64_t v = *(const uint64_t *)(uintptr_t)slot;
    if (!v || (v & 1)) {
        c->x[0] = slot;
        guest_call(c, IL2CPP_INIT_METADATA);
        v = *(const uint64_t *)(uintptr_t)slot;
    }
    return v && !(v & 1) ? v : 0;
}

// At Setup's `bl ConditionFlags::Add(unit)`: x0 = the condition flags, x1 = the unit, w21 = Setup's mode.
void rt_outfit_conditions(Cpu *c) {
    uint64_t flags = c->x[0], unit = c->x[1];
    uint32_t mode = (uint32_t)c->x[21];
    guest_call(c, CF_ADD_UNIT);
    if (!outfits_on() || mode != 2 || !flags || !unit) return;
    c->x[0] = unit, c->x[1] = 0;
    guest_call(c, CF_GET_STATE);
    uint32_t state = (uint32_t)c->x[0];
    uint64_t no_body = literal(c, SLOT_NO_BODY_ACC), casual = literal(c, SLOT_CASUAL);
    if (state || !no_body || !casual) {
        if (outfits_log()) LOG("[outfits] unit %llx: engaged state %u, literals %llx %llx -> unchanged\n", unit, state,
                               no_body, casual);
        return;
    }
    c->x[0] = flags, c->x[1] = no_body, c->x[2] = 0;
    guest_call(c, CF_TEST_KEY);
    bool wears_outfit = !(c->x[0] & 1);
    if (!wears_outfit) {
        if (outfits_log()) LOG("[outfits] unit %llx: no outfit\n", unit);
        return;
    }
    // Somniel itself already carries "私服"; leave ConditionFlags untouched there.
    c->x[0] = flags, c->x[1] = casual, c->x[2] = 0;
    guest_call(c, CF_TEST_KEY);
    if (c->x[0] & 1) {
        if (outfits_log()) LOG("[outfits] unit %llx: casual already set (Somniel)\n", unit);
        return;
    }
    uint8_t neg_before[OUTFITS_BITSET_HALF_BYTES];
    bool preserve = outfits_keep_class_anim_on();
    uint8_t *neg_ptr = preserve ? cf_neg_bits_ptr(flags) : NULL;
    if (neg_ptr) memcpy(neg_before, neg_ptr, sizeof neg_before);
    c->x[0] = flags, c->x[1] = casual, c->x[2] = 0;
    guest_call(c, CF_ADD_KEY);
    if (neg_ptr) {
        uint8_t *neg_after = cf_neg_bits_ptr(flags);
        if (neg_after) outfits_restore_neg_bits(neg_after, neg_before, sizeof neg_before);
        else neg_ptr = NULL;
    }
    if (outfits_log())
        LOG("[outfits] unit %llx: outfit -> casual rows on%s\n", unit,
            neg_ptr ? " (kept !casual class anim)" : "");
}
