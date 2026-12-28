// Stands in for input_ports.cpp in builds without the desktop frontend (the benchmark, the
// headless EGL frontend, the headset apps), as audio_stub.cpp does for audio.cpp. A game's
// SOURCES go into those targets too, and may ask what a port's controller is and what
// presses a control, or bind one (input_map.h): there is no controller and no mapping here. The filters, the gamepad
// map, raw, want and prompt are in input_filters.cpp, which every target links.
#include "input_map.h"
#include "input_ports.h"

namespace input_ports {
int controller_type(int) { return -1; }
std::vector<std::string> sources(int, const char*, bool) { return {}; }
std::string source_label(int, const std::string& source) { return source; }
}  // namespace input_ports

bool input_map_menu_set(int, const char*, const std::string&, bool, std::string* err) {
    if (err) *err = "this build has no keyboard";
    return false;
}
