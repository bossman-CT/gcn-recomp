// The renderer's entry points a game's own sources may call, for the benchmark, which has
// no renderer: a game installs its eye hook from a static initializer and turns its own
// eye on from a vr::GameHooks hook, and the benchmark compiles those sources too, since a
// patch in the game's tables may call into them. Nothing here is ever reached there -- the
// benchmark presents no frame -- so each is a no-op. Only the hook-installation API
// belongs here; a game source that needs more of the renderer than this needs a hook.
#include "gx/render_gl.h"

namespace gx {
void render_set_eye_hook(EyeHook) {}
void render_set_first_person(bool) {}
bool render_first_person() { return false; }
void render_set_frame_hook(FrameHook) {}
void render_set_world_pitch_hook(WorldPitchHook) {}
void render_set_shader_keys(const void*, size_t) {}
void render_set_push_out(float) {}
float render_aspect() { return 4.0f / 3.0f; }
void render_set_wide_anchor(float) {}
void render_set_wide_centred_textures(const uint64_t*, unsigned) {}
void render_set_texture_swap(const TextureSwap&) {}
void render_set_wide_full(float) {}
void render_set_wide_split_views(bool) {}
void render_set_solo_view(float, float) {}
void render_set_solo_scene_band(float, float) {}
void render_set_wide_scene_scissor(float) {}
void render_set_aspect_fade(float) {}
void render_set_hud_scale(float) {}
void render_set_hud_pivot_textures(const uint64_t*, unsigned) {}
void render_set_hud_core_textures(const uint64_t*, unsigned) {}
uint32_t present_count() { return 0; }
}  // namespace gx
