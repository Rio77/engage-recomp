// Unit tests for controller face button presets in runtime/hle/bindings.c.
#include <SDL3/SDL.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "input_bind.h"

int input_pad_family(void) { return 0; }

int main(void) {
    bind_reset(BIND_DEV_PAD);
    assert(bind_face_preset() == BIND_FACE_NINTENDO);
    assert(g_bind_pad[BIND_A] == SDL_GAMEPAD_BUTTON_EAST);
    assert(g_bind_pad[BIND_B] == SDL_GAMEPAD_BUTTON_SOUTH);
    assert(g_bind_pad[BIND_X] == SDL_GAMEPAD_BUTTON_NORTH);
    assert(g_bind_pad[BIND_Y] == SDL_GAMEPAD_BUTTON_WEST);

    bind_apply_face_preset(BIND_FACE_XBOX);
    assert(bind_face_preset() == BIND_FACE_XBOX);
    assert(g_bind_pad[BIND_A] == SDL_GAMEPAD_BUTTON_SOUTH);
    assert(g_bind_pad[BIND_B] == SDL_GAMEPAD_BUTTON_EAST);
    assert(g_bind_pad[BIND_X] == SDL_GAMEPAD_BUTTON_WEST);
    assert(g_bind_pad[BIND_Y] == SDL_GAMEPAD_BUTTON_NORTH);

    // Custom layout detection
    g_bind_pad[BIND_A] = SDL_GAMEPAD_BUTTON_NORTH;
    assert(bind_face_preset() == BIND_FACE_CUSTOM);

    // Back to Nintendo
    bind_apply_face_preset(BIND_FACE_NINTENDO);
    assert(bind_face_preset() == BIND_FACE_NINTENDO);
    assert(bind_is_default(BIND_DEV_PAD));

    // Verify INI roundtrip for Xbox preset
    bind_apply_face_preset(BIND_FACE_XBOX);
    FILE *f = tmpfile();
    assert(f != NULL);
    bind_settings_save(f);
    rewind(f);
    bind_reset(BIND_DEV_PAD);
    assert(bind_face_preset() == BIND_FACE_NINTENDO);
    char line[128];
    while (fgets(line, sizeof line, f)) {
        char k[64], v[64];
        if (sscanf(line, "%63s = %63s", k, v) == 2) bind_settings_load(k, v);
    }
    fclose(f);
    assert(bind_face_preset() == BIND_FACE_XBOX);

    printf("test_bindings: OK\n");
    return 0;
}
