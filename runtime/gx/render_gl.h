#pragma once
#include <vector>
#include "render.h"

namespace gx {
// Upper bound on the EFB's supersampling, so that a mistyped digit in vr.txt asks for a
// framebuffer that is merely large rather than one the device cannot allocate at all. 8
// is 5120x4224, past anything either view has a use for.
constexpr int kMaxInternalScale = 8;

// Where compiled shaders are remembered between runs, so that the next run builds them
// all before the game starts instead of at the moment each is first needed. Set before
// render_init; nullptr (the default) builds every shader on first use.
void render_set_shader_cache(const char* path);
void render_init(float internal_scale);

// Building a large cache takes a while -- after a change to the shaders every program is
// compiled again, 6,000 of them in 25 s on a Quest 3 -- and a frontend that must keep
// answering its platform meanwhile (an Android app is killed as not responding after a
// few seconds) builds it in steps instead. Called before render_init, this makes
// render_init only read the file; render_shader_cache_step then builds programs for up to
// `budget_ms` per call and returns true once all are built (or there is no cache), with
// how many are built so far and how many there are. Without it render_init builds them
// all at once, as before.
void render_set_shader_cache_deferred(bool on);
bool render_shader_cache_step(double budget_ms, int* done, int* total);

// Programs the cache does not hold built in the background, where the GL can
// (KHR_parallel_shader_compile), rather than in the frame that first needs one: a draw
// whose program is not built yet is left out of the frame, and drawn once it is. Through
// ANGLE on Metal a program takes about 90 ms to build, so on a headset each new one was a
// visible freeze; this trades it for something appearing a few frames late, the first
// time it is seen. Set before render_init; GCN_ASYNC_SHADERS=0 or 1 overrides it. No
// frontend asks for it since games ship their keys: a missing draw looked more broken than
// the frame its build holds up (graphics.md, "Programs built in the background").
void render_set_async_shaders(bool on);
// Keys a game ships (gcn_add_game's SHADER_KEYS, made by tools/shader_keys.cpp), built
// with the cache's own the first time: on a fresh install the programs a play-through
// needs are compiled before the game starts rather than in the middle of play, and from
// then on come back as binaries with the rest. Only where the GL keeps program binaries:
// elsewhere they would be compiled again on every run. `data` must outlive render_init.
// Set from a static constructor, so it only stores the pointer.
void render_set_shader_keys(const void* data, size_t size);
// After render_init: whether building the cache will compile its programs from source,
// because no binaries for this driver are stored yet -- the first run after an install,
// a driver update or a change to the shaders. False where the GL keeps no binaries.
bool render_shader_cache_compiling();

// Re-scale the EFB between frames. Call only when a whole frame is about to be drawn:
// it discards the EFB's contents and every texture an EFB copy has produced. The scale
// may be fractional (2.25): it is kept to a step of 1/16, at which the EFB's 640x528 is a
// whole number of pixels, within 1 to kMaxInternalScale. See graphics.md, "Internal
// resolution".
void render_set_internal_scale(float scale);
float render_internal_scale();  // the scale the EFB has now
// The GPU's time for a frame's batch, a smoothed value from a timer query read some frames
// after it (never waited for), or -1 where there is none: GL ES, before the first reading, or
// with timing off. The query costs a little, so it runs only while render_set_gpu_timing(true).
void render_set_gpu_timing(bool on);
double render_gpu_ms();
// The last presented picture's size in pixels as drawn: its guest size at that scale.
void render_picture_size(int* w, int* h);
// Where the last presented picture lies in the window: its rect in window pixels from the
// top left (at the window size the renderer has, render_set_window_size), the guest rect
// shown in it (the XFB's or the display copy's width and lines), and how much the frame's
// centred 2D draws were narrowed (render_set_aspect: 1 for a frame shown 4:3). A point
// (gx, gy) of a centred 2D draw shows at x + w * (0.5 + (gx / guest_w - 0.5) * narrow),
// y + h * gy / guest_h. For a frontend's labels over the picture (menu::labels).
struct ShownPicture {
    int x = 0, y = 0, w = 0, h = 0;
    int guest_w = 640, guest_h = 480;
    float narrow = 1.0f;
};
ShownPicture render_shown_picture();
// Whether the last presented frame was written as a frame dump (--dump-dir, with its
// range, every and picks): for a frontend that dumps the window with it.
bool render_last_dumped();

void render_set_window_size(int w, int h);

// Match the output: before each flat frame (render_execute) the renderer picks the internal
// scale itself, the smallest step that covers, pixel for pixel, the rect the picture is
// shown in at the window's size (render_set_window_size) and the aspect frames with a scene
// are shown at. A new window size is followed once it has held for a few frames, so a drag
// doesn't re-make the EFB at every step. Off, the default, keeps the scale last set. The VR
// paths never use it. --scale=window on the command line.
void render_set_match_output(bool on);
bool render_match_output();
// Match output at a fraction of the output's size (0.25 to 1; 1, the default, is the output's
// own), for an upscaler to bring up to the output's size. Takes effect at the next frame.
void render_set_match_fraction(float f);

// ---- Upscaling ----
// How the picture is brought up to the rect it is shown in, when it is drawn smaller:
// 0 (the default) a bilinear blit, exactly as it always was; 1 AMD FidelityFX Super
// Resolution 1 (EASU, then RCAS). A picture drawn at or above the rect's size is always shown
// by the blit. See graphics.md, "Upscaling".
void render_set_upscaler(int mode);
// RCAS sharpening in stops: 0 is the most, each stop halves it. Default 0.2.
void render_set_sharpness(float stops);
// Whether the last present went through the upscaler, and the sizes it went from and to.
bool render_upscaled(int* in_w, int* in_h, int* out_w, int* out_h);

// ---- Widescreen ----
// Show frames with a 3D scene at `aspect` (width over height, 16/9 say) instead of 4:3; 4/3
// or less is off, the default. The EFB keeps its size: a frame's scene is widened by
// narrowing its x after the viewport, so it shows what lay past its frustum's sides, the
// 2D draws over it are narrowed the same way and so keep their proportions, and the frame
// is stretched to `aspect` when presented. A frame with no 3D scene across it is shown
// 4:3 as before. What the game itself culls to its 4:3 view is still missing at the new
// edges: that is the game's to widen. --aspect=W:H on the command line, or GCN_ASPECT.
// See graphics.md, "Widescreen".
void render_set_aspect(float aspect);
float render_aspect();          // the aspect frames with a scene are shown at (4/3 when off)
bool render_presented_wide();   // whether the last presented frame was shown wide
// A 2D draw whose box lies wholly left of -split across the frame (-1 its left edge, 1 its
// right) is kept at its distance from the left edge, one wholly right of +split from the
// right; the rest stay centred. 1, the default, centres everything. GCN_WIDE_ANCHOR
// overrides it.
void render_set_wide_anchor(float split);
// A 2D draw spanning at least -full..full across the frame is taken for a backdrop or a
// fade and stretched over the wider picture instead (default 0.95). GCN_WIDE_FULL
// overrides it.
void render_set_wide_full(float full);
// Split screen: a perspective viewport from one side of the frame to its middle (at least
// 40% of the frame across and down) is taken for a player's view, as is one centred across
// the middle beside such views; each is widened on its own, keeping its place, and 2D draws
// lying in a view move with its nearer edge. Off by default:
// with it off, a frame whose scene is drawn only through such views is shown 4:3.
void render_set_wide_split_views(bool on);
// Split screen shown as one view: in a frame whose scene is drawn through two or more player
// views, show only the view holding the point (x, y) (EFB pixels from the frame's top left),
// filling the frame. Its scene and its 2D draws keep their proportions (a view of another
// shape than the frame shows more of its scene on the long axis, and its 2D draws stay at
// their side), and the other views' draws are left out. What the game reads back of its frame
// (depth peeks) is still the frame as it drew it. Negative x: off (the default). Any thread;
// it applies from the next frame the renderer draws.
void render_set_solo_view(float x, float y);
// In that view, 2D draws lying wholly between these heights (shares of the view's height, from
// its top) are over the scene, such as a sight made of small pieces: they stay centred and
// together, whichever side of the middle each lies on. 0, 0: none (the default). Any thread.
void render_set_solo_scene_band(float top, float bottom);
// A scene draw (a perspective viewport at least 90% of the frame across) whose scissor spans
// at least `span` of the frame's width keeps that scissor as drawn, instead of moving it with
// the narrowed scene. For a scene shown in a window whose frame is drawn across the picture,
// and so stretched with it (render_set_wide_full): the scissor then stays on the window's
// inner edges, and the wider scene fills the window. Off by default (2, more than any span):
// a scissor short of the EFB's width moves with its draw and clips at the 4:3 window's place.
// GCN_WIDE_SCENE_SCISSOR overrides it.
void render_set_wide_scene_scissor(float span);
// 2D draws sampling one of these textures (by content hash, as the draw log's `t0=` shows)
// are never anchored to a side, whatever the split: they stay centred, with the scene.
// For a marker the game places over a point of the scene (an aiming reticle, a lock-on
// bracket, a label over a target), which crosses the split as the point does and would
// otherwise jump, or tear from the rest of its pieces, as it passes. Replaces the list.
void render_set_wide_centred_textures(const uint64_t* hashes, unsigned count);

// ---- Texture swaps ----
// A game can draw some of its textures from pictures of its own: a sign that names a button,
// redrawn for the player's controller. Only what the GPU samples changes: the game's memory,
// its texture and the draw's coordinates stay as they are. See graphics.md, "Texture swaps".
struct TextureSwapDraw {
    uint64_t hash;        // the texture's content hash (TexData::hash)
    uint32_t w, h;        // its size in texels
    // The box the draw covers, in EFB pixels from the frame's top left, y down: a 2D draw's
    // vertices within its viewport, a 3D draw's viewport. With one view of a split screen
    // shown (render_set_solo_view), the box in the frame that is shown.
    float x0, y0, x1, y1;
};
struct TextureSwap {
    const uint64_t* hashes = nullptr;  // the textures that can be swapped; not copied, so they must stay
    unsigned count = 0;
    // Which picture a draw of one of them takes now: 0 the game's own texture, else a number
    // that stands for the picture. Called for every such draw of every frame, on the render
    // thread, before the frame is drawn, so it should be quick.
    uint32_t (*pick)(const TextureSwapDraw& draw) = nullptr;
    // Makes that picture: `scale` times the texture's size each way, RGBA8, row 0 the top
    // (`texels` is the texture's own top level in the same form). False: the game's texture
    // is drawn. Called once for each picture, and again if the renderer let it go.
    bool (*make)(uint32_t picture, uint64_t hash, uint32_t w, uint32_t h, const uint32_t* texels, uint32_t scale,
                 std::vector<uint32_t>& out) = nullptr;
};
// Set once, before the first frame: a static initializer will do. The headset's eye passes
// draw the game's own textures.
void render_set_texture_swap(const TextureSwap& swap);
// HUD scale: the 2D draws of a frame that has a 3D scene across it (the HUD, the boxes
// of talk and the text in them) are drawn `scale` times as large, at any aspect. Each is
// scaled about the anchor of the side it lies on, as render_set_wide_anchor places it: in
// the frame's (or a split view's) left or right outer part about that edge, in its top or
// bottom half about that edge, else about the middle, so a larger HUD grows towards the
// scene's middle and stays on screen, and a smaller one keeps to its corner. A draw
// across the whole frame (a backdrop, a fade) and the off-screen passes are left as drawn.
// A draw's scissor is scaled with it. 1, the default, draws everything as the game did.
// The game says when this should apply (a scene with a HUD, not a menu), by setting 1
// when not. Any thread; it applies from the next frame the renderer draws. GCN_HUD_SCALE
// overrides it.
void render_set_hud_scale(float scale);
// 2D draws sampling one of these textures (content hashes, as for
// render_set_wide_centred_textures) are scaled about their own centre instead, so a marker
// placed over a point of the scene (a reticle, a label) stays on its point. Replaces the list.
void render_set_hud_pivot_textures(const uint64_t* hashes, unsigned count);
// Pivot draws that touch or overlap (within a few pixels) are one marker and scale about one
// centre, so its pieces keep their places in it. That centre is the middle of the group's
// draws sampling one of these textures (the circle a marker's other pieces surround), or of
// all its draws if none does. Replaces the list.
void render_set_hud_core_textures(const uint64_t* hashes, unsigned count);
// When the shown aspect changes (a frame shown 4:3 after one shown wide, or the other way)
// and both frames show a picture, the change is shown as black and the new picture fades in
// over `seconds` of guest time. A change next to a black frame shows as it is. Only the
// output changes, not the frame dumps. Off by default (0). GCN_ASPECT_FADE=<seconds>
// overrides it.
void render_set_aspect_fade(float seconds);

// Redirect the finished frame somewhere other than the window framebuffer, e.g. a VR
// swapchain image. 0 restores the default.
void render_set_output_fbo(unsigned fbo);

bool render_execute(Batch& b);

// Frames presented so far, for tracing what a display frame is actually showing.
uint32_t present_count();


// ---- VR ----
// Set the eye projection, the eye's transform relative to the game's camera, and the
// frame the flat 2D elements are painted on (render_hud_frame).
void render_set_vr_eye(const float proj[16], const float view[16], const float hud[16]);

// Builds that frame: a quad `dist` game units in front of the game's camera, `scale` of
// the vertical field of view tall, its centre `height` game units above the forward axis,
// tilted back by `pitch_rad` (0 standing vertical). `tan_half_fovy` is tan of half that
// field. Both eyes must be given the same frame, or there is nothing for them to fuse
// into.
void render_hud_frame(float dist, float tan_half_fovy, float scale, float height,
                      float pitch_rad, float out[16]);

// Fold the stereo view part of the way back into theater. At 0 an eye shows the game's own
// frame flat on `panel` -- a matrix from the game's clip space to a rectangle in the eye's
// space, built like render_hud_frame -- cropped to it and black around it, which is what
// theater looks like from that eye. At 1 (or more) it is ordinary stereo. Every vertex
// moves between the two in step with its own disparity; see morph_chain. Applies to the
// eye passes that follow, until set again.
void render_set_vr_morph(float t, const float panel[16]);

// Rotate the world back by the game's chase-camera pitch, so the sea comes out level with
// the room instead of sloping. Applies to world geometry only: the HUD frame is placed in
// the headset's own space and stays where it is put. 0 renders what the game draws.
void render_set_world_pitch(float pitch_rad);
// For a game whose chase camera's pitch is not fixed: asked once per batch, on the render
// thread, as the eyes are prepared (unless the game's own eye has taken over), for the
// pitch to take out of that frame, in radians. Returning false keeps the last pitch set.
// Reading the camera on the guest thread and handing it over is the game's business; the
// hook is only where it reaches the renderer, on the renderer's own thread.
using WorldPitchHook = bool (*)(const Batch& b, float* pitch_rad);
void render_set_world_pitch_hook(WorldPitchHook hook);

// A game's depth layers in stereo, for a game that confines layers to bands of the depth
// buffer through the viewport's z range. A perspective draw confined to depths from
// `background_from` to 1 is background, drawn at infinity: turned with the head, the same in
// both eyes. One confined to depths no further than `foreground_to` is foreground -- a weapon
// or a visor, modelled large and far off because a flat picture shows only angular size --
// and is scaled towards the camera by `foreground_scale`, keeping its angular size in each
// eye. 0 turns either off, which is the default.
// A third layer, for a game whose HUD is geometry in a band of its own nearer than the
// weapon's: a perspective draw confined to depths no further than `hud_to` is scaled
// towards the camera by `hud_scale` instead, which is how such a HUD, modelled far out in
// view space, is brought to arm's length without moving the weapon. 0 turns it off.
void render_set_depth_layers(float background_from, float foreground_to, float foreground_scale,
                             float hud_to = 0.0f, float hud_scale = 1.0f);
// A HUD element modelled far nearer than the rest of its layer -- a flat piece of the
// visor a few units out where the rest is some tens -- is still scaled by `hud_scale`, and
// lands a few tens of centimetres from the eyes, where it hurts to look at. A draw in the
// HUD layer whose nearest vertex is nearer than `below` (view-space units, before the
// layer's scale) is scaled about the camera on top of that, so that its nearest vertex is
// at `to`: the same angular size, further off. The whole state goes together, judged by
// its draws in the frame. 0 turns it off, which is the default.
void render_set_hud_push(float below, float to);

// How far an EyePushOut draw is put back, in view-space units: the distance the game pulled
// it towards its camera. 0, the default, leaves it where it was drawn.
void render_set_push_out(float units);

// What a perspective draw the game placed in view space itself is in an eye (PixelState::
// view_space). Off, the default, it is held in front of the camera: drawn with the head's
// transform but outside the world's pitch correction and the game's own eye. On, it is a
// billboard in the world -- a sprite turned to face the camera but standing at a point in
// the scene -- and is drawn as world geometry.
void render_set_view_space_world(bool on);

// A game's draw filter for the eyes (gx::EyeFilter in render.h), installed by the
// frontend from vr::GameHooks::eye_filter.
void render_set_eye_filter(EyeFilter filter);
// A decoded texture's content hash (TexData::hash), 0 for an id the renderer does not hold.
uint64_t render_texture_hash(uint32_t id);

// The game's own eye. The renderer knows how to re-project a batch for an eye and how to
// take the chase camera's pitch out of the world; where else an eye might stand -- on the
// player's vehicle, say -- is a fact about a game, and comes from a hook the game project
// installs. While first person is on (render_set_first_person) the hook is called once per
// frame, before anything is drawn from the batch, with the off-screen passes already
// marked in `offscreen` (one byte per command, as the renderer skips them) and the
// renderer's frame count, which a hook can use to notice a gap. It fills in `out` and
// returns true, or returns false to leave the eye with the chase camera for that frame:
//   view_to_eye  what world geometry goes through before the eye's view, in place of the
//                world-pitch rotation (column-major 4x4)
//   hud_to_eye   what the HUD frame goes through before the eye's view: the identity, or
//                a rotation that keeps it upright as the view tilts (column-major 4x4)
//   hide         one byte per command, 1 to leave that draw out (the player's own model,
//                say); may be left empty. A hidden draw's textures are kept alive.
// Applies to the eye passes only; the flat view is untouched.
struct EyeOverride {
    float view_to_eye[16];
    float hud_to_eye[16];
    std::vector<uint8_t> hide;
};
using EyeHook = bool (*)(const Batch& b, const std::vector<uint8_t>& offscreen, uint32_t frame, EyeOverride& out);
void render_set_eye_hook(EyeHook hook);
void render_set_first_person(bool on);
bool render_first_person();   // what render_set_first_person last said

// A game's look at every frame the renderer is given, however it is drawn -- flat, as a
// stereo pair or through the eyes: called once per batch, before anything is drawn from it
// and before the eye hook, with the off-screen passes marked as the eye hook gets them. For
// a game that follows something on screen every frame whatever the view -- its player's
// vehicle, for motion telemetry, say.
using FrameHook = void (*)(const Batch& b, const std::vector<uint8_t>& offscreen);
void render_set_frame_hook(FrameHook hook);

// Draw one eye's view of a batch into `fbo`. Both eyes share the vertex buffer, the
// CPU-side transform and any render-to-texture results, so only uniforms and draw
// calls are repeated. Pass do_copies for the first eye only.
bool render_execute_eye(Batch& b, unsigned fbo, int w, int h, bool do_copies);

// For a frontend that times its frames: called after each frame's rendering with how long
// it took. A frame of more than 50 ms is logged with what in it is known to stall -- the
// programs compiled for it, and the draws that were the first of a program with a blend
// state, where a GL over Metal (ANGLE) builds a pipeline -- and either way the counts start
// again.
void render_report_frame(const char* what, double ms);

// The flat frame as a stereo pair for a theater panel, like a 3D film: the batch drawn
// twice, into `fbo_l` then `fbo_r`, with every perspective draw seen from half `eye_sep`
// to the side of the game's camera and its frustum sheared so that the depth at which it
// is `panel_width` wide has no disparity -- the panel's own plane, so the panel is a
// window -- and points at infinity have the eyes' full separation. Both in game units.
// Orthographic draws, the 2D elements, are the same in both and sit on the panel. The
// batch is uploaded once; the second pass redoes the EFB copies from its own EFB. The
// frame dumps get `_l` and `_r` suffixes. Returns whether a frame was presented.
bool render_execute_stereo_pair(Batch& b, unsigned fbo_l, unsigned fbo_r, float eye_sep,
                                float panel_width);
// In a stereo pair, a perspective draw the game confines to a band of the depth buffer no
// deeper than `band` (its HUD layer, say) is drawn on the panel itself, with no disparity,
// as a film's subtitles are; a draw with no band at all (a zero-width z range) is not
// affected. 0, the default, pins nothing.
void render_set_panel_band(float band);
extern bool g_cull_swap;
extern const char* g_dump_dir;
extern int g_dump_every;
}  // namespace gx
