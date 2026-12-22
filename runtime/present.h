// How the desktop window's frames are handed to the display ("Developer/Tools", Frame queue).
//
// With the swap interval at 0 the driver still queues frames once they come as fast as the
// display refreshes: the swap call then blocks, and each frame waits behind the ones before it.
// Every way here shows only frames that the game made, in order; none makes or repeats one.
//
//   Driver     the swap call alone, as it always was. The default.
//   Wait       waits after each swap until the GPU has done it, and holds the game at the end of
//              a frame until the frame before is through, so the game reads the controller later.
//   Direct     Windows: presents through a DXGI flip-model swap chain, where a new frame takes
//              the place of one that still waits. The picture gets there through
//              WGL_NV_DX_interop2. Without it, or on an error, this is Driver.
//
// GCN_LATENCYLOG (latency.h) shows what each does.
#pragma once
#include <cstdint>

struct SDL_Window;

namespace present {

// Main thread, with the GL context current, before a pass that draws the window at w x h: takes
// up a changed setting or size, and gives the renderer its framebuffer.
void begin(SDL_Window* win, int w, int h);
// What stands for the window's framebuffer: 0, or Direct's own.
unsigned framebuffer();
// Presents what framebuffer() holds. False if this frame was not shown (Direct failed on it).
bool swap(SDL_Window* win);
// The renderer is through with frame `frame` (gx::present_count), shown or not.
void frame_done(uint32_t frame);
void shutdown();

}  // namespace present
