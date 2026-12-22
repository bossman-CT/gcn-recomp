// Input-to-screen latency, stage by stage (GCN_LATENCYLOG=1). See latency.cpp.
#pragma once
#include <cstdint>

namespace latency {

bool on();
// Host loop: the controllers' state was just refreshed (update_pad).
void pad_sampled();
// Guest: it read a controller's state from the SI.
void pad_read();
// Guest: it handed frame `frame` (gx::g_frames_submitted) to the GX front end.
void frame_end(uint32_t frame);
// Host: frame `frame` (gx::present_count) was rendered and swapped; the swap call took
// swap_ms and returned at swapped_ns (steady_clock).
void presented(uint32_t frame, double swap_ms, int64_t swapped_ns);
// Host: the GPU got past that frame's swap at `ns` (steady_clock): with a queue in the driver,
// later than the swap call returned.
void gpu_past(uint32_t frame, int64_t ns);
// Host: the display took that frame at `ns`, where the system says so (present.cpp, Direct).
void shown(uint32_t frame, int64_t ns);
// The latest presented(): its frame and when its swap returned (steady_clock ns); both 0
// before the first. Kept whether or not the log is on, for a game that fits optional work
// to the frame rate the player sees. Any thread; the pair can be one frame apart.
void last_presented(uint32_t* frame, int64_t* swapped_ns);

}  // namespace latency
