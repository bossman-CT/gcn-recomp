// The performance overlay. See perf_overlay.h.
//
// Each presented frame adds one sample: the host time since the previous presented frame.
// The samples of the last 6 seconds are kept in a ring. The numbers are worked out from them
// once every 15 frames (the sort for the slowest 1% included), so that drawing the overlay
// is a few text lines and one polyline a frame. The overlay measures its own cost: the time
// the frontend spends on the whole ImGui frame when the overlay is the only thing on screen,
// averaged, shown in the Full view.
#include "perf_overlay.h"
#include "menu.h"
#include "settings.h"
#include "gx/render_gl.h"
#include "imgui.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

auto& s_mode = settings::choice("interface.performance_overlay", "Interface/Overlays", "Performance overlay",
                                {"Off", "FPS", "Full"}, 0)
                   .help("Shows the frames a second and the frame time, with a graph of the last few seconds, "
                         "in a corner of the window. Full also shows the slowest 1% of frames, the internal "
                         "resolution, the GPU's time, and the game's own numbers. It watches the picture "
                         "only: the game runs the same with it on or off.");
auto& s_corner = settings::choice("interface.performance_corner", "Interface/Overlays", "Performance overlay corner",
                                  {"Top left", "Top right", "Bottom left", "Bottom right"}, 0)
                     .help("Which corner of the window the performance overlay sits in.");

constexpr int kRing = 768;           // samples kept: 6 s at 120 frames a second
constexpr double kWindowMs = 6000;   // how far back the numbers and the graph look
constexpr double kFpsWindowMs = 1000;

struct Sample {
    double at_ms;  // when the frame was presented
    float dt_ms;   // since the frame before
};
Sample g_ring[kRing];
int g_count;       // samples held, up to kRing
int g_head;        // next write
double g_last_ms = -1;
uint32_t g_frames;

// Worked out every 15 frames.
struct Stats {
    float fps = 0, avg_ms = 0, worst_ms = 0;
    float low_fps = 0, low_ms = 0;  // the slowest 1%
    float graph_top = 20;
    float median_ms = 16.7f;
} g_stats;

double g_cost_ms;     // smoothed cost of the overlay's own frame
bool g_gpu_on;

double host_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

const Sample& at(int back) { return g_ring[(g_head - 1 - back + kRing * 2) % kRing]; }

void work_out(double now_ms) {
    Stats s;
    std::vector<float> dts;
    dts.reserve(g_count);
    double sum1 = 0;
    int n1 = 0;
    float worst = 0;
    for (int i = 0; i < g_count; i++) {
        const Sample& m = at(i);
        if (now_ms - m.at_ms > kWindowMs) break;
        dts.push_back(m.dt_ms);
        worst = std::max(worst, m.dt_ms);
        if (now_ms - m.at_ms <= kFpsWindowMs) {
            sum1 += m.dt_ms;
            n1++;
        }
    }
    if (n1 > 0) {
        s.avg_ms = (float)(sum1 / n1);
        s.fps = 1000.0f / s.avg_ms;
    }
    s.worst_ms = worst;
    if (!dts.empty()) {
        std::sort(dts.begin(), dts.end());
        s.median_ms = dts[dts.size() / 2];
        // The slowest 1% (at least one frame): their mean time, as frames a second.
        const size_t k = std::max<size_t>(1, dts.size() / 100);
        double slow = 0;
        for (size_t i = 0; i < k; i++) slow += dts[dts.size() - 1 - i];
        s.low_ms = (float)(slow / k);
        s.low_fps = 1000.0f / s.low_ms;
        static const float levels[] = {20, 33.4f, 50, 100, 200, 500};
        s.graph_top = levels[5];
        for (float l : levels)
            if (worst <= l) { s.graph_top = l; break; }
    }
    g_stats = s;
}

ImU32 colour_for(float dt, float median) {
    if (dt <= median * 1.25f + 0.5f) return IM_COL32(90, 220, 110, 255);
    if (dt <= median * 2.0f) return IM_COL32(240, 200, 70, 255);
    return IM_COL32(240, 80, 70, 255);
}

}  // namespace

namespace perf {

void frame() {
    const double now_ms = host_ms();
    const bool want_gpu = s_mode.get() == 2;
    if (want_gpu != g_gpu_on) {
        g_gpu_on = want_gpu;
        gx::render_set_gpu_timing(want_gpu);
    }
    if (g_last_ms >= 0 && now_ms > g_last_ms) {
        g_ring[g_head] = Sample{now_ms, (float)(now_ms - g_last_ms)};
        g_head = (g_head + 1) % kRing;
        g_count = std::min(g_count + 1, kRing);
        if (s_mode.get() != 0 && ++g_frames % 15 == 0) work_out(now_ms);
    }
    g_last_ms = now_ms;
}

bool showing() { return s_mode.get() != 0; }

// GCN_PERF_LOG=1 prints the overlay's mean cost and the mean frame time every 600 frames it is
// on, to check the cost against its budget (0.2 ms a frame) without a person at the screen.
void note_cost(double ms) {
    g_cost_ms = g_cost_ms == 0 ? ms : g_cost_ms + (ms - g_cost_ms) * 0.05;
    static const bool log = getenv("GCN_PERF_LOG") != nullptr;
    if (!log) return;
    static double sum, frames_sum, worst;
    static int n;
    sum += ms;
    worst = std::max(worst, ms);
    if (++n < 600) return;
    for (int i = 0; i < 600 && i < g_count; i++) frames_sum += at(i).dt_ms;
    fprintf(stderr, "[perf] overlay frame cost: mean %.4f ms, worst %.3f ms over %d frames (mean frame time %.3f ms)\n",
            sum / n, worst, n, frames_sum / std::min(n, g_count));
    sum = frames_sum = worst = 0;
    n = 0;
}

void draw(float scale) {
    const int mode = s_mode.get();
    if (!mode) return;
    const bool full = mode == 2;
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float margin = 8.0f * scale;
    const int corner = s_corner.get();
    const ImVec2 pos((corner & 1) ? ds.x - margin : margin, (corner & 2) ? ds.y - margin : margin);
    ImGui::SetNextWindowPos(pos, ImGuiCond_Always, ImVec2((corner & 1) ? 1.0f : 0.0f, (corner & 2) ? 1.0f : 0.0f));
    ImGui::SetNextWindowBgAlpha(0.6f);
    ImGui::Begin("##perf", nullptr,
                 ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_AlwaysAutoResize |
                     ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoSavedSettings);

    // No frame for half a second: the game is paused (the menu) or loading.
    const double now_ms = host_ms();
    const bool idle = g_count == 0 || now_ms - g_last_ms > 500;
    const Stats& s = g_stats;
    if (idle || s.fps <= 0) ImGui::TextUnformatted("FPS --");
    else ImGui::Text("%5.1f FPS   %5.2f ms", s.fps, s.avg_ms);

    // The graph: one column a sample, the newest on the right, 5 s wide at most.
    const float step = std::max(1.0f, std::floor(scale)), gw = 300.0f * step, gh = 36.0f * scale;
    const ImVec2 p0 = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(p0, ImVec2(p0.x + gw, p0.y + gh), IM_COL32(0, 0, 0, 90));
    const int cols = std::min(g_count, 300);
    for (int i = 0; i < cols; i++) {
        const Sample& m = at(i);
        if (now_ms - m.at_ms > kWindowMs) break;
        const float h = std::min(1.0f, m.dt_ms / s.graph_top) * gh;
        const float x = p0.x + gw - (i + 1) * step;
        dl->AddRectFilled(ImVec2(x, p0.y + gh - h), ImVec2(x + step, p0.y + gh), colour_for(m.dt_ms, s.median_ms));
    }
    // A reference line at 16.7 ms (60 frames a second), when it is on the graph.
    if (s.graph_top > 16.7f) {
        const float y = p0.y + gh - 16.7f / s.graph_top * gh;
        dl->AddLine(ImVec2(p0.x, y), ImVec2(p0.x + gw, y), IM_COL32(255, 255, 255, 70));
    }
    ImGui::Dummy(ImVec2(gw, gh));
    ImGui::TextDisabled("graph top %.0f ms", s.graph_top);

    if (full) {
        ImGui::Separator();
        if (s.low_fps > 0) ImGui::Text("slowest 1%%: %.1f FPS (%.1f ms)", s.low_fps, s.low_ms);
        ImGui::Text("worst frame: %.1f ms", s.worst_ms);
        const double gpu = gx::render_gpu_ms();
        if (gpu >= 0) ImGui::Text("GPU: %.2f ms", gpu);
        else ImGui::TextDisabled("GPU: waiting");
        ImGui::Text("internal scale: %.4gx", gx::render_internal_scale());
        std::vector<std::string> lines;
        for (auto fn : menu::perf_sources()) fn(lines);
        for (const std::string& l : lines) ImGui::TextUnformatted(l.c_str());
        ImGui::TextDisabled("overlay: %.3f ms a frame", g_cost_ms);
    }
    ImGui::End();
}

}  // namespace perf
