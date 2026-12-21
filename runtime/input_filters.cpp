// input_ports::add_filter, run_filters, set_gamepad_map, raw, want and prompt (input_ports.h). Apart from input_ports.cpp,
// which only the desktop frontend links, so that a game's SOURCES may use them in every
// target; the headless ones simply never run a filter, and have no prompts.
#include "input_ports.h"

#include <vector>

namespace input_ports {
namespace {

// A function-local static: a game adds its filter from a static initializer.
std::vector<void (*)(int, PadState&)>& filters() {
    static std::vector<void (*)(int, PadState&)> v;
    return v;
}

const GamepadMap* (*g_map_fn)(int) = nullptr;
Raw g_raw[4];
bool g_has_raw[4];
unsigned g_want[4];
std::string (*g_prompt_fn)(int, const char*, bool*) = nullptr;

}  // namespace

void add_filter(void (*fn)(int port, PadState& p)) { filters().push_back(fn); }

void run_filters(int port, PadState& p) {
    for (auto fn : filters()) fn(port, p);
}

void set_gamepad_map(const GamepadMap* (*fn)(int port)) { g_map_fn = fn; }

const GamepadMap* gamepad_map(int port) { return g_map_fn && port >= 0 && port < 4 ? g_map_fn(port) : nullptr; }

bool raw(int port, Raw& out) {
    out = Raw();
    if (port < 0 || port > 3 || !g_has_raw[port]) return false;
    out = g_raw[port];
    return true;
}

void want(int port, unsigned what) {
    if (port >= 0 && port < 4) g_want[port] = what;
}

unsigned wanted(int port) { return port >= 0 && port < 4 ? g_want[port] : 0; }

std::string prompt(int port, const char* target, bool* keys) {
    bool k = false;
    const std::string s = g_prompt_fn ? g_prompt_fn(port, target, &k) : std::string();
    if (keys) *keys = k;
    return s;
}

void set_prompt_source(std::string (*fn)(int port, const char* target, bool* keys)) { g_prompt_fn = fn; }

void set_raw(int port, const Raw& r) {
    if (port < 0 || port > 3) return;
    g_raw[port] = r;
    g_has_raw[port] = true;
}

}  // namespace input_ports
