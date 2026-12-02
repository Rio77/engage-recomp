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
// the outfit would cover the Engage attire). The outfit rows sit after the default casual rows, as in Somniel.
// A/B: ENGAGE_OUTFITS=0 leaves it out whatever the setting; ENGAGE_OUTFITS_LOG=1 logs each decision.
#include <stdlib.h>

#include "../hle.h"
#include "../settings.h"

#define CF_ADD_UNIT  0x7001bb0200ull  // ConditionFlags::Add(unit)
#define CF_GET_STATE 0x7001bb0100ull  // static ConditionFlags::GetState(unit): 0 = not engaged
#define CF_TEST_KEY  0x7001bafc70ull  // ConditionFlags::Test(key)
#define CF_ADD_KEY   0x7001bafdd0ull  // ConditionFlags::Add(key)
#define IL2CPP_INIT_METADATA 0x7000492060ull  // il2cpp_codegen_initialize_runtime_metadata(slot)
#define SLOT_NO_BODY_ACC 0x70061c67c0ull  // string literal "体アクセサリ無し" (set up by Add(unit) itself)
#define SLOT_CASUAL      0x70061c7760ull  // string literal "私服"

static bool outfits_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_OUTFITS"); on = !e || atoi(e) != 0; }
    return on && g_settings.somniel_outfits;
}
static bool outfits_log(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("ENGAGE_OUTFITS_LOG"); on = e && atoi(e) != 0; }
    return on;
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
    if (outfits_log()) LOG("[outfits] unit %llx: %s\n", unit, wears_outfit ? "outfit -> casual rows on" : "no outfit");
    if (!wears_outfit) return;
    c->x[0] = flags, c->x[1] = casual, c->x[2] = 0;
    guest_call(c, CF_ADD_KEY);
}
