// The performance overlay: frames a second, frame time with a graph of the last few seconds,
// and in the Full view the slowest frames, the renderer's internal scale, the GPU's time and
// whatever lines a game adds (menu::perf_lines). Interface > Overlays > Performance overlay,
// Off by default. It only watches the host's frames: it reads no guest memory, never waits on
// the guest, and so changes nothing a replay does. See overlay.cpp, which calls it.
#pragma once

namespace perf {

// A frame was just presented (overlay::draw).
void frame();
// Whether the overlay is on, so the frontend draws an ImGui frame for it.
bool showing();
// Draws it, inside an ImGui frame; `scale` is the menu's scale.
void draw(float scale);
// What the frontend spent drawing the whole overlay frame, in ms, for the Full view.
void note_cost(double ms);

}  // namespace perf
