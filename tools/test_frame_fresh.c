// A render target is cleared once per RENDERED frame: the guest presenting (renderer_present_count) while the worker is
// still inside the frame must not make it "fresh" again.
// SPDX-License-Identifier: MIT
#include "../runtime/nvn/vulkan/textures.c"


static uint64_t guest_frame = 5, worker_frame = 5;
uint64_t renderer_present_count(void) { return guest_frame; }
uint64_t vk_frame_counter(void) { return worker_frame; }

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #c); return 1; } } while (0)
int main(void) {
    TexBackend b = {.scalable = true, .presented = true, .req_sx = 1, .req_sy = 2};
    NvnTexture t = {.backend = &b};
    CHECK(renderer_texture_frame_fresh(&t));
    CHECK(!renderer_texture_frame_fresh(&t));
    CHECK(renderer_texture_first_write(&t));
    CHECK(!renderer_texture_first_write(&t));
    guest_frame++;  // the guest queued this frame's present; the worker is still drawing it
    CHECK(!renderer_texture_frame_fresh(&t));
    CHECK(!renderer_texture_first_write(&t));
    worker_frame++;
    CHECK(renderer_texture_frame_fresh(&t));
    CHECK(renderer_texture_first_write(&t));
    puts("frame fresh: ok");
    return 0;
}
