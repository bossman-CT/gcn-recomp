// See input_ports.h.
#include "input_ports.h"
#include "input_map.h"
#include "input_script.h"
#include "menu.h"
#include "netplay.h"
#include "runtime.h"
#include "settings.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
// After the standard headers: SDL_endian.h trips over clang's intrinsics otherwise.
#include <SDL.h>

namespace input_ports {

const uint8_t* keyboard_state() {
    static uint8_t s_keys[SDL_NUM_SCANCODES];
    int n = 0;
    const uint8_t* k = SDL_GetKeyboardState(&n);
    memset(s_keys, 0, sizeof(s_keys));
    memcpy(s_keys, k, (size_t)std::min(n, (int)SDL_NUM_SCANCODES));
    const char* names[16];
    const int held = input_script_keys(0, names, 16);
    for (int i = 0; i < held; i++) {
        const SDL_Scancode sc = SDL_GetScancodeFromName(names[i]);
        if (sc != SDL_SCANCODE_UNKNOWN) s_keys[sc] = 1;
    }
    return s_keys;
}

namespace {

enum Key {
    kDevice, kConnected, kLayout, kGyro, kGyroSensitivity, kGyroDeadzone, kGyroSmoothing,
    kGyroHold, kGyroHorizontal, kGyroInvertX, kGyroInvertY, kCount
};

const SettingInfo kSettings[kCount] = {
    {"device", nullptr, "auto", 0, 0, "Which controller takes the port: auto (the next to connect), none, or a device's name"},
    {"connected", "auto|always", "auto", 0, 0, "always: the port reads as plugged in even without a controller"},
    {"layout", "positional|modern", "positional", 0, 0,
     "positional: the face buttons as they sit; modern: bottom confirms, right goes back"},
    {"gyro", "off|stick|cstick", "off", 0, 0, "The controller's gyro onto a stick"},
    {"gyro_sensitivity", nullptr, "1", 0.05f, 10.0f, "Full deflection at 100 degrees a second, times this"},
    {"gyro_deadzone", nullptr, "2", 0.0f, 30.0f, "Turns slower than this, in degrees a second, read as nothing"},
    {"gyro_smoothing", nullptr, "0.03", 0.0f, 0.5f, "The time constant of a low-pass on the gyro, in seconds"},
    {"gyro_hold", nullptr, "none", 0, 0, "Aim only while this gamepad control is held"},
    {"gyro_horizontal", "yaw|roll", "yaw", 0, 0, "Turning (yaw) or tilting (roll) the controller steers left and right"},
    {"gyro_invert_x", "off|on", "off", 0, 0, "Left and right the other way round"},
    {"gyro_invert_y", "off|on", "off", 0, 0, "Tilting the controller up pushes the stick down"},
};

int find_key(const char* key) {
    for (int i = 0; i < kCount; i++)
        if (!strcmp(kSettings[i].key, key)) return i;
    return -1;
}

// The position of `v` among "a|b|c", or -1.
int choice_index(const char* choices, const std::string& v) {
    int i = 0;
    for (const char* p = choices;; i++) {
        const char* e = strchr(p, '|');
        const size_t n = e ? (size_t)(e - p) : strlen(p);
        if (v.size() == n && !SDL_strncasecmp(v.c_str(), p, n)) return i;
        if (!e) return -1;
        p = e + 1;
    }
}

struct Config {
    enum { Auto, None, Named } device = Auto;
    std::string device_name;
    int device_nth = 1;
    bool always = false, modern = false;
    int gyro = 0;  // 0 off, 1 stick, 2 cstick
    float sensitivity = 1.0f, deadzone = 2.0f, smoothing = 0.03f;
    int hold_button = -1, hold_axis = -1;
    bool roll = false, invert_x = false, invert_y = false;
};

// What the port's player touched last, for prompt().
enum class Used { Nothing, Keys, Pad };

struct Port {
    SDL_GameController* ctl = nullptr;
    SDL_JoystickID id = -1;
    int type = -1;  // SDL_GameControllerType, -1 without a controller
    std::string label;
    std::string last;  // GUID and label of the controller it has or last had
    bool has_gyro = false, gyro_on = false;
    float gx = 0.0f, gy = 0.0f;  // the smoothed rate, degrees a second
    uint64_t gyro_t = 0;
    bool rumbling = false;
    Used used = Used::Nothing;
    const GamepadMap* map = nullptr;  // the game's mapping at the last update
    Config cfg;
    std::string override_value[kCount];
    bool overridden[kCount] = {};
};

Port g_ports[4];
void (*g_filter)(int, PadState&) = nullptr;
std::vector<SDL_JoystickID> g_said_full;  // controllers told there is no free port

// "Name #2" -> ("Name", 2)
void split_nth(const std::string& s, std::string& name, int& nth) {
    name = s;
    nth = 1;
    const size_t h = s.rfind(" #");
    if (h == std::string::npos || h + 2 >= s.size()) return;
    for (size_t i = h + 2; i < s.size(); i++)
        if (!isdigit((unsigned char)s[i])) return;
    name = s.substr(0, h);
    nth = atoi(s.c_str() + h + 2);
}

std::string value_of(int port, int key) {
    const Port& P = g_ports[port];
    if (P.overridden[key]) return P.override_value[key];
    // Which controller takes a port can't depend on the controller's type.
    if (const char* v = input_map_setting(port, key == kDevice ? -1 : P.type, kSettings[key].key)) return v;
    return kSettings[key].def;
}

float number_of(int port, int key) { return (float)atof(value_of(port, key).c_str()); }
int choice_of(int port, int key) { return std::max(choice_index(kSettings[key].choices, value_of(port, key)), 0); }

void resolve(int port) {
    Config& c = g_ports[port].cfg;
    c = Config();
    const std::string dev = value_of(port, kDevice);
    if (!SDL_strcasecmp(dev.c_str(), "auto")) c.device = Config::Auto;
    else if (!SDL_strcasecmp(dev.c_str(), "none")) c.device = Config::None;
    else {
        c.device = Config::Named;
        split_nth(dev, c.device_name, c.device_nth);
    }
    c.always = choice_of(port, kConnected) == 1;
    c.modern = choice_of(port, kLayout) == 1;
    c.gyro = choice_of(port, kGyro);
    c.sensitivity = number_of(port, kGyroSensitivity);
    c.deadzone = number_of(port, kGyroDeadzone);
    c.smoothing = number_of(port, kGyroSmoothing);
    const std::string hold = value_of(port, kGyroHold);
    if (SDL_strcasecmp(hold.c_str(), "none") && !input_map_gamepad_control(hold, c.hold_button, c.hold_axis))
        c.hold_button = c.hold_axis = -1;
    c.roll = choice_of(port, kGyroHorizontal) == 1;
    c.invert_x = choice_of(port, kGyroInvertX) == 1;
    c.invert_y = choice_of(port, kGyroInvertY) == 1;
}

bool names(const Config& c, const std::string& label) {
    std::string name;
    int nth;
    split_nth(label, name, nth);
    return c.device == Config::Named && nth == c.device_nth && !SDL_strcasecmp(name.c_str(), c.device_name.c_str());
}

// The port a newly opened controller takes, or -1: a port that names it, else the port it
// last had, else the lowest free one.
int pick(const std::string& label, const std::string& last) {
    for (int p = 0; p < 4; p++)
        if (!g_ports[p].ctl && names(g_ports[p].cfg, label)) return p;
    for (int p = 0; p < 4; p++)
        if (!g_ports[p].ctl && g_ports[p].cfg.device == Config::Auto && g_ports[p].last == last) return p;
    for (int p = 0; p < 4; p++)
        if (!g_ports[p].ctl && g_ports[p].cfg.device == Config::Auto) return p;
    return -1;
}

void attach(int port, SDL_GameController* c, SDL_JoystickID id, const std::string& label, const std::string& last) {
    Port& P = g_ports[port];
    P.ctl = c;
    P.id = id;
    P.label = label;
    P.last = last;
    P.type = (int)SDL_GameControllerGetType(c);
    P.has_gyro = SDL_GameControllerHasSensor(c, SDL_SENSOR_GYRO) == SDL_TRUE;
    P.gyro_on = false;
    P.rumbling = false;
    resolve(port);
    fprintf(stderr, "[input] port %d: %s\n", port + 1, describe(port).c_str());
}

// Every game controller SDL has that is in no port yet, in SDL's order, given a port.
void assign_all() {
    static const bool fake = getenv("GCN_FAKE_PAD") != nullptr;  // fake_pads: only those
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        if (fake && !SDL_JoystickIsVirtual(i)) continue;
        if (!SDL_IsGameController(i) || input_map_binds_index(i)) continue;
        const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
        bool placed = false;
        for (const auto& P : g_ports) placed |= P.ctl && P.id == id;
        if (placed) continue;
        SDL_GameController* c = SDL_GameControllerOpen(i);
        if (!c) continue;
        SDL_Joystick* j = SDL_GameControllerGetJoystick(c);
        const std::string label = input_map_device_label(j);
        char guid[64];
        SDL_JoystickGetGUIDString(SDL_JoystickGetGUID(j), guid, sizeof(guid));
        const std::string last = std::string(guid) + "|" + label;
        const int port = pick(label, last);
        if (port < 0) {
            if (std::find(g_said_full.begin(), g_said_full.end(), id) == g_said_full.end()) {
                g_said_full.push_back(id);
                fprintf(stderr, "[input] \"%s\": no port is free for it\n", label.c_str());
            }
            SDL_GameControllerClose(c);
            continue;
        }
        attach(port, c, id, label, last);
    }
}

uint8_t axis_to_u8(int v, bool invert) {
    float f = v / 32767.0f;
    if (invert) f = -f;
    const int r = 128 + (int)(f * 100.0f);
    return (uint8_t)std::clamp(r, 0, 255);
}

// The keyboard's default keys on port 1. `bit` is the pad control's in
// input_map_gamepad_override's terms; a stick key's dx, dy is its direction.
struct KeyDefault { SDL_Scancode key; const char* target; uint32_t bit; int dx, dy; };
const KeyDefault kKeys[] = {
    {SDL_SCANCODE_RETURN, "start", PAD_START, 0, 0}, {SDL_SCANCODE_X, "A", PAD_A, 0, 0},
    {SDL_SCANCODE_Z, "B", PAD_B, 0, 0}, {SDL_SCANCODE_C, "X", PAD_X, 0, 0},
    {SDL_SCANCODE_S, "Y", PAD_Y, 0, 0}, {SDL_SCANCODE_D, "Z", PAD_Z, 0, 0},
    {SDL_SCANCODE_Q, "L", PAD_L, 0, 0}, {SDL_SCANCODE_W, "R", PAD_R, 0, 0},
    {SDL_SCANCODE_I, "dpad_up", PAD_UP, 0, 0}, {SDL_SCANCODE_K, "dpad_down", PAD_DOWN, 0, 0},
    {SDL_SCANCODE_J, "dpad_left", PAD_LEFT, 0, 0}, {SDL_SCANCODE_L, "dpad_right", PAD_RIGHT, 0, 0},
    {SDL_SCANCODE_LEFT, "stick_left", INPUT_MAP_STICK_X, -100, 0}, {SDL_SCANCODE_RIGHT, "stick_right", INPUT_MAP_STICK_X, 100, 0},
    {SDL_SCANCODE_UP, "stick_up", INPUT_MAP_STICK_Y, 0, 100}, {SDL_SCANCODE_DOWN, "stick_down", INPUT_MAP_STICK_Y, 0, -100},
};

// Whether a default key is still the keyboard's: controls.txt neither binds the key nor
// rebinds its pad control from the keyboard's family.
bool key_default_on(const KeyDefault& d, uint32_t skip) { return !(skip & d.bit) && !input_map_key_used(d.key); }

void keyboard(PadState& p, int type) {
    const uint8_t* k = keyboard_state();
    const uint32_t skip = input_map_key_override(0, type);
    int sx = 0, sy = 0;
    for (const KeyDefault& d : kKeys) {
        if (!k[d.key] || !key_default_on(d, skip)) continue;
        if (d.key == SDL_SCANCODE_RETURN && (SDL_GetModState() & KMOD_ALT)) continue;  // Alt+Enter is fullscreen
        if (d.dx || d.dy) {
            sx += d.dx;
            sy += d.dy;
            continue;
        }
        p.buttons |= (uint16_t)d.bit;
        if (d.bit == PAD_L) p.trig_l = 255;
        if (d.bit == PAD_R) p.trig_r = 255;
    }
    if (sx || sy) {
        p.stick_x = (uint8_t)(128 + sx);
        p.stick_y = (uint8_t)(128 + sy);
    }
}

// Whether a key or mouse button that drives something on the port is down.
bool keys_down(int port, int type) {
    if (port == 0) {
        const uint8_t* k = keyboard_state();
        const uint32_t skip = input_map_key_override(0, type);
        for (const KeyDefault& d : kKeys)
            if (k[d.key] && key_default_on(d, skip)) return true;
    }
    return input_map_keys_down(port, type);
}

struct Face { SDL_GameControllerButton src; uint16_t bit; };
// SDL's a b x y are the bottom, right, left and top buttons.
const Face kPositional[4] = {{SDL_CONTROLLER_BUTTON_A, PAD_A}, {SDL_CONTROLLER_BUTTON_X, PAD_B},
                             {SDL_CONTROLLER_BUTTON_B, PAD_X}, {SDL_CONTROLLER_BUTTON_Y, PAD_Y}};
const Face kModern[4] = {{SDL_CONTROLLER_BUTTON_A, PAD_A}, {SDL_CONTROLLER_BUTTON_B, PAD_B},
                         {SDL_CONTROLLER_BUTTON_X, PAD_X}, {SDL_CONTROLLER_BUTTON_Y, PAD_Y}};
const Face kOthers[] = {
    {SDL_CONTROLLER_BUTTON_START, PAD_START}, {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, PAD_Z},
    {SDL_CONTROLLER_BUTTON_DPAD_UP, PAD_UP}, {SDL_CONTROLLER_BUTTON_DPAD_DOWN, PAD_DOWN},
    {SDL_CONTROLLER_BUTTON_DPAD_LEFT, PAD_LEFT}, {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, PAD_RIGHT},
};

static_assert((int)SDL_CONTROLLER_BUTTON_MAX <= (int)kMapButtons, "GamepadMap has a place for every button");

// The controller's buttons and triggers as held now: the port's controller's, with what a
// scripted press holds (input_script.h, G<control>).
struct Held {
    bool any = false;  // a controller or a scripted control drives the port
    uint32_t buttons = 0;
    int lt = 0, rt = 0;  // 0 to 32767
};
Held held_now(const Port& P, int port) {
    Held h;
    if (P.ctl) {
        h.any = true;
        for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX; b++)
            if (SDL_GameControllerGetButton(P.ctl, (SDL_GameControllerButton)b)) h.buttons |= 1u << b;
        h.lt = std::max(0, (int)SDL_GameControllerGetAxis(P.ctl, SDL_CONTROLLER_AXIS_TRIGGERLEFT));
        h.rt = std::max(0, (int)SDL_GameControllerGetAxis(P.ctl, SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
    }
    const char* names[16];
    const int n = input_script_gamepad(port, names, 16);
    for (int i = 0; i < n; i++) {
        int b = -1, a = -1;
        if (!input_map_gamepad_control(names[i], b, a)) continue;
        h.any = true;
        if (b >= 0 && b < SDL_CONTROLLER_BUTTON_MAX) h.buttons |= 1u << b;
        else if (a == SDL_CONTROLLER_AXIS_TRIGGERLEFT) h.lt = 32767;
        else if (a == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) h.rt = 32767;
    }
    return h;
}

// Whether the controller, or a scripted control, is pressed or pushed well over.
bool pad_down(const Port& P, const Held& h) {
    if (h.buttons || h.lt > 16000 || h.rt > 16000) return true;
    if (!P.ctl) return false;
    for (int a = 0; a < SDL_CONTROLLER_AXIS_TRIGGERLEFT; a++)
        if (abs(SDL_GameControllerGetAxis(P.ctl, (SDL_GameControllerAxis)a)) > 16000) return true;
    return false;
}

// A game's own mapping (set_gamepad_map) of the buttons and triggers held.
void mapped(const GamepadMap& m, const Held& h, PadState& p) {
    for (int b = 0; b < SDL_CONTROLLER_BUTTON_MAX; b++) {
        if (!(h.buttons >> b & 1)) continue;
        p.buttons |= m.to[b];
        if (m.to[b] & PAD_L) p.trig_l = 255;
        if (m.to[b] & PAD_R) p.trig_r = 255;
    }
    // A trigger presses L or R's click past most of its travel, as by default, and another
    // button past half of it.
    auto trigger = [&](int v, uint16_t to) {
        if (!to || v <= 1000) return;
        const uint8_t a = (uint8_t)(v * 255 / 32767);
        if (to & PAD_L) p.trig_l = std::max(p.trig_l, a);
        if (to & PAD_R) p.trig_r = std::max(p.trig_r, a);
        if (v > 30000) p.buttons |= to;
        else if (v > 16000) p.buttons |= to & ~(PAD_L | PAD_R);
    };
    trigger(h.lt, m.to[kMapLT]);
    trigger(h.rt, m.to[kMapRT]);
}

// The default gamepad mapping, less what controls.txt takes over on this port: the pad
// controls it binds from the gamepad, and the gamepad controls it binds. A stick or
// trigger is taken over only while it is pushed, so that it can share the pad with the
// keyboard and a headset's controllers. With a game's own mapping (`map`), that decides the
// buttons and triggers instead.
void gamepad(const Port& P, int port, PadState& p, const Held& h, const GamepadMap* map) {
    SDL_GameController* c = P.ctl;
    uint32_t skip = input_map_gamepad_override(port, P.type);
    const uint64_t used = input_map_gamepad_sources(port, P.type);
    auto axis_used = [&](SDL_GameControllerAxis a) { return (used >> (32 + a) & 1) != 0; };
    if (axis_used(SDL_CONTROLLER_AXIS_LEFTX)) skip |= INPUT_MAP_STICK_X;
    if (axis_used(SDL_CONTROLLER_AXIS_LEFTY)) skip |= INPUT_MAP_STICK_Y;
    if (axis_used(SDL_CONTROLLER_AXIS_RIGHTX)) skip |= INPUT_MAP_CSTICK_X;
    if (axis_used(SDL_CONTROLLER_AXIS_RIGHTY)) skip |= INPUT_MAP_CSTICK_Y;
    if (axis_used(SDL_CONTROLLER_AXIS_TRIGGERLEFT)) skip |= PAD_L;
    if (axis_used(SDL_CONTROLLER_AXIS_TRIGGERRIGHT)) skip |= PAD_R;
    auto press = [&](const Face& f) {
        if (!(skip & f.bit) && !(used >> f.src & 1) && (h.buttons >> f.src & 1)) p.buttons |= f.bit;
    };
    if (map) {
        mapped(*map, h, p);
    } else {
        for (const Face& f : P.cfg.modern ? kModern : kPositional) press(f);
        for (const Face& f : kOthers) press(f);
        if (!(skip & PAD_L) && h.lt > 1000) { p.trig_l = std::max(p.trig_l, (uint8_t)(h.lt * 255 / 32767)); if (h.lt > 30000) p.buttons |= PAD_L; }
        if (!(skip & PAD_R) && h.rt > 1000) { p.trig_r = std::max(p.trig_r, (uint8_t)(h.rt * 255 / 32767)); if (h.rt > 30000) p.buttons |= PAD_R; }
    }
    if (!c) return;  // scripted controls only: their sticks come in as the pad's (S, C)
    const int lx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTX);
    const int ly = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_LEFTY);
    if (abs(lx) > 4000 || abs(ly) > 4000) {
        if (!(skip & INPUT_MAP_STICK_X)) p.stick_x = axis_to_u8(lx, false);
        if (!(skip & INPUT_MAP_STICK_Y)) p.stick_y = axis_to_u8(ly, true);
    }
    const int rx = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTX);
    const int ry = SDL_GameControllerGetAxis(c, SDL_CONTROLLER_AXIS_RIGHTY);
    if (abs(rx) > 1000 || abs(ry) > 1000) {
        if (!(skip & INPUT_MAP_CSTICK_X)) p.cstick_x = axis_to_u8(rx, false);
        if (!(skip & INPUT_MAP_CSTICK_Y)) p.cstick_y = axis_to_u8(ry, true);
    }
}

bool held(SDL_GameController* c, const Config& cfg) {
    if (cfg.hold_button >= 0) return SDL_GameControllerGetButton(c, (SDL_GameControllerButton)cfg.hold_button);
    if (cfg.hold_axis >= 0) return abs(SDL_GameControllerGetAxis(c, (SDL_GameControllerAxis)cfg.hold_axis)) > 16000;
    return true;
}

// -1 to 1 added onto a stick axis, spread over the axis's range (input_map_stick_range) so
// that the first movement past the dead zone is already one the game responds to.
void add_to_stick(int axis, float v, uint8_t& out) {
    if (v == 0.0f) return;
    float lo, hi;
    input_map_stick_range(axis, lo, hi);
    const int off = (int)(lo + (hi - lo) * std::min(std::fabs(v), 1.0f) + 0.001f);
    const int was = (int)out - 128;
    const int lim = std::max((int)hi, abs(was));
    out = (uint8_t)(128 + std::clamp(was + (v < 0.0f ? -off : off), -lim, lim));
}

void gyro(Port& P, PadState& p) {
    const Config& c = P.cfg;
    const bool taken = wanted((int)(&P - g_ports)) & WantGyro;  // a filter reads it from Raw instead
    const bool want = (c.gyro != 0 || taken) && P.has_gyro;
    if (want != P.gyro_on) {
        SDL_GameControllerSetSensorEnabled(P.ctl, SDL_SENSOR_GYRO, want ? SDL_TRUE : SDL_FALSE);
        P.gyro_on = want;
        P.gx = P.gy = 0.0f;
        P.gyro_t = 0;
    }
    if (!want) return;
    const uint64_t now = SDL_GetPerformanceCounter();
    const float dt = P.gyro_t ? (float)(now - P.gyro_t) / (float)SDL_GetPerformanceFrequency() : 0.0f;
    P.gyro_t = now;
    if (!held(P.ctl, c)) {
        P.gx = P.gy = 0.0f;
        return;
    }
    float d[3];
    if (SDL_GameControllerGetSensorData(P.ctl, SDL_SENSOR_GYRO, d, 3) != 0) return;
    // SDL: radians a second, counter-clockwise about x (right), y (up) and z (towards the
    // player). Right and up positive, as on the pad.
    const float deg = 57.2957795f;
    float x = -(c.roll ? d[2] : d[1]) * deg, y = d[0] * deg;
    if (c.invert_x) x = -x;
    if (c.invert_y) y = -y;
    const float m = std::hypot(x, y);
    if (m <= c.deadzone) x = y = 0.0f;
    else {
        const float k = (m - c.deadzone) / m;
        x *= k;
        y *= k;
    }
    if (c.smoothing > 0.0f && dt > 0.0f) {
        const float a = 1.0f - std::exp(-dt / c.smoothing);
        P.gx += (x - P.gx) * a;
        P.gy += (y - P.gy) * a;
    } else {
        P.gx = x;
        P.gy = y;
    }
    if (taken) return;
    const bool on_main = c.gyro == 1;
    add_to_stick(on_main ? 0 : 2, P.gx * c.sensitivity / 100.0f, on_main ? p.stick_x : p.cstick_x);
    add_to_stick(on_main ? 1 : 3, P.gy * c.sensitivity / 100.0f, on_main ? p.stick_y : p.cstick_y);
}

// ---- the mouse, for a filter that wants it (Raw) ----
bool g_relative;            // relative mouse mode is on
float g_mdx, g_mdy;         // motion since the last update
int g_wheel;

// Relative mode while port 1's filter wants the mouse, the menu is closed and the window has
// the keyboard focus; the motion since the last update, and the buttons, into `r`.
void mouse(Raw& r) {
    const bool on = (wanted(0) & WantMouse) && !menu::is_open() && SDL_GetKeyboardFocus() != nullptr;
    if (on != g_relative) {
        SDL_SetRelativeMouseMode(on ? SDL_TRUE : SDL_FALSE);
        g_relative = on;
        g_mdx = g_mdy = 0.0f;
        g_wheel = 0;
    }
    if (!on) return;
    r.mouse = true;
    r.mx = g_mdx;
    r.my = g_mdy;
    r.wheel = g_wheel;
    const uint32_t b = SDL_GetMouseState(nullptr, nullptr);
    r.mbuttons = (b & SDL_BUTTON_LMASK ? 1u : 0u) | (b & SDL_BUTTON_MMASK ? 2u : 0u) | (b & SDL_BUTTON_RMASK ? 4u : 0u) |
                 (b & SDL_BUTTON_X1MASK ? 8u : 0u) | (b & SDL_BUTTON_X2MASK ? 16u : 0u);
    g_mdx = g_mdy = 0.0f;
    g_wheel = 0;
}

// The port's controller as it is, for Raw.
void read_raw(int port, Raw& r) {
    const Port& P = g_ports[port];
    if (P.ctl) {
        auto ax = [&](SDL_GameControllerAxis a) { return std::clamp(SDL_GameControllerGetAxis(P.ctl, a) / 32767.0f, -1.0f, 1.0f); };
        r.pad = true;
        r.playstation = P.type >= 0 && (type_mask("playstation") >> (unsigned)P.type & 1);
        r.lx = ax(SDL_CONTROLLER_AXIS_LEFTX);
        r.ly = -ax(SDL_CONTROLLER_AXIS_LEFTY);
        r.rx = ax(SDL_CONTROLLER_AXIS_RIGHTX);
        r.ry = -ax(SDL_CONTROLLER_AXIS_RIGHTY);
        if (P.gyro_on && (wanted(port) & WantGyro)) {
            r.gyro = true;
            r.gx = P.gx;
            r.gy = P.gy;
        }
    }
    r.modern_layout = P.cfg.modern;
    const Held h = held_now(P, port);
    if (h.any) {
        r.pad = true;
        r.buttons = h.buttons;
        r.lt = h.lt / 32767.0f;
        r.rt = h.rt / 32767.0f;
    }
    if (port == 0) mouse(r);
}

// ---- the menu: Controls > Controller ----
// Every port; "From controls.txt" (the default) leaves each port's own setting alone.
auto& s_layout = settings::choice("controls.layout", "Controls/Controller", "Face buttons",
                                  {"From controls.txt", "Positional", "Modern"}, 0)
                     .help("Positional: the face buttons as they sit on the controller (bottom A, left B, right X, "
                           "top Y). Modern: bottom confirms, right goes back. From controls.txt: each port's "
                           "layout line, positional without one.");
auto& s_gyro = settings::choice("controls.gyro", "Controls/Controller", "Gyro",
                                {"From controls.txt", "Off", "Control stick", "C-stick"}, 0)
                   .help("The controller's gyro (DualShock 4, DualSense, Switch Pro and the like) onto a stick: "
                         "turning the controller pushes the stick as fast as it turns. From controls.txt: each "
                         "port's gyro line, off without one.");
auto& s_gyro_sens = settings::slider("controls.gyro_sensitivity", "Controls/Controller", "Gyro sensitivity",
                                     1.0f, 0.1f, 5.0f)
                        .format("%.2fx")
                        .help("Full deflection at 100 degrees a second, times this. Wins over controls.txt once "
                              "changed, or whenever Gyro is set here.");

auto& s_rumble = settings::slider("controls.rumble", "Controls/Controller", "Rumble", 100, 0, 100)
                     .format("%d%%")
                     .help("How hard the controller shakes when the game runs the pad's rumble motor. 0 turns it off.");

// Applies the menu's entries to every port when one of them changes (and on the first
// update, after settings.txt is loaded).
void apply_menu() {
    static double last[3] = {-1, -1, -1};
    const double now[3] = {s_layout.value(), s_gyro.value(), s_gyro_sens.value()};
    if (now[0] == last[0] && now[1] == last[1] && now[2] == last[2]) return;
    static const char* const kLayouts[] = {nullptr, "positional", "modern"};
    static const char* const kGyros[] = {nullptr, "off", "stick", "cstick"};
    const int layout = (int)now[0], gyro = (int)now[1];
    const bool sens = gyro != 0 || !s_gyro_sens.is_default();
    char buf[32];
    snprintf(buf, sizeof buf, "%g", (float)now[2]);
    for (int p = 0; p < 4; p++) {
        if (layout > 0 && layout < 3) setting_set(p, "layout", kLayouts[layout]); else setting_clear(p, "layout");
        if (gyro > 0 && gyro < 4) setting_set(p, "gyro", kGyros[gyro]); else setting_clear(p, "gyro");
        if (sens) setting_set(p, "gyro_sensitivity", buf); else setting_clear(p, "gyro_sensitivity");
    }
    std::copy(now, now + 3, last);
}

std::string prompt_now(int port, const char* target, bool* from_keys);  // input_ports::prompt, below

// GCN_FAKE_PAD=xbox, playstation, switch or other, with a comma between several: controllers
// that SDL makes up and nobody presses, so that what depends on a controller's make (names
// in prompts, layouts) can be looked at without one. See diagnostics.md.
void fake_pads() {
    const char* e = getenv("GCN_FAKE_PAD");
    if (!e) return;
    static const struct { const char* name; Uint16 vendor, product; } kMakes[] = {
        {"xbox", 0x045E, 0x0B12}, {"playstation", 0x054C, 0x0CE6}, {"switch", 0x057E, 0x2009}, {"other", 0x1234, 0x0001}};
    std::string all = e;
    for (size_t at = 0; at <= all.size();) {
        const size_t end = std::min(all.find(',', at), all.size());
        const std::string one = all.substr(at, end - at);
        at = end + 1;
        for (const auto& m : kMakes) {
            if (one != m.name) continue;
            SDL_VirtualJoystickDesc d;
            SDL_zero(d);
            d.version = SDL_VIRTUAL_JOYSTICK_DESC_VERSION;
            d.type = SDL_JOYSTICK_TYPE_GAMECONTROLLER;
            d.naxes = SDL_CONTROLLER_AXIS_MAX;
            d.nbuttons = SDL_CONTROLLER_BUTTON_MAX;
            d.vendor_id = m.vendor;
            d.product_id = m.product;
            d.name = m.name;
            const int index = SDL_JoystickAttachVirtualEx(&d);
            SDL_Joystick* j = index >= 0 ? SDL_JoystickOpen(index) : nullptr;  // kept open
            if (!j) {
                fprintf(stderr, "[input] GCN_FAKE_PAD: no %s: %s\n", m.name, SDL_GetError());
                continue;
            }
            // A trigger at rest is at the low end of its axis, not in the middle.
            SDL_JoystickSetVirtualAxis(j, SDL_CONTROLLER_AXIS_TRIGGERLEFT, SDL_JOYSTICK_AXIS_MIN);
            SDL_JoystickSetVirtualAxis(j, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, SDL_JOYSTICK_AXIS_MIN);
        }
    }
}

}  // namespace

void init() {
    fake_pads();
    set_prompt_source(prompt_now);
    for (int p = 0; p < 4; p++) resolve(p);
    for (int p = 1; p < 4; p++)
        if (g_ports[p].cfg.always) fprintf(stderr, "[input] port %d: connected without a controller\n", p + 1);
}

void event(const SDL_Event& e) {
    if (e.type == SDL_MOUSEMOTION && g_relative) {
        g_mdx += (float)e.motion.xrel;
        g_mdy += (float)e.motion.yrel;
    } else if (e.type == SDL_MOUSEWHEEL && g_relative) {
        g_wheel += e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -e.wheel.y : e.wheel.y;
    } else if (e.type == SDL_CONTROLLERDEVICEADDED) {
        assign_all();
    } else if (e.type == SDL_CONTROLLERDEVICEREMOVED) {
        g_said_full.erase(std::remove(g_said_full.begin(), g_said_full.end(), e.cdevice.which), g_said_full.end());
        for (int p = 0; p < 4; p++) {
            Port& P = g_ports[p];
            if (!P.ctl || P.id != e.cdevice.which) continue;
            fprintf(stderr, "[input] port %d: \"%s\" disconnected\n", p + 1, P.label.c_str());
            SDL_GameControllerClose(P.ctl);
            P.ctl = nullptr;
            P.id = -1;
            P.type = -1;
            P.has_gyro = P.gyro_on = P.rumbling = false;
            P.used = Used::Nothing;
            resolve(p);
        }
        assign_all();  // one that found no port may have one now
    }
}

void merge(int port, PadState& p) {
    Port& P = g_ports[port];
    if (port == 0) keyboard(p, P.type);
    const GamepadMap* map = gamepad_map(port);
    const Held h = held_now(P, port);
    if (h.any) gamepad(P, port, p, h, map);
    P.map = map;
    if (keys_down(port, P.type)) P.used = Used::Keys;
    if (pad_down(P, h)) P.used = Used::Pad;
    input_map_apply(port, p, P.ctl, P.type, map == nullptr);
    if (P.ctl) gyro(P, p);
    // The pad's rumble motor on the controller, renewed while it runs. In netplay, the motor of
    // the channel this port plays, which on the joiner is not its own number.
    const int chan = netplay::channel_of_port(port);
    const bool motor = chan >= 0 && pad_motor(chan) && !guest_paused() && s_rumble.get() > 0;  // a paused game leaves its motor on
    if (P.ctl && (motor || P.rumbling)) {
        const float k = s_rumble.get() / 100.0f;
        SDL_GameControllerRumble(P.ctl, motor ? (Uint16)(0x6000 * k) : 0, motor ? (Uint16)(0xA000 * k) : 0, motor ? 200 : 0);
    }
    P.rumbling = motor;
}

void update() {
    apply_menu();
    const unsigned scripted = input_script_ports();
    for (int port = 0; port < 4; port++) {
        PadState p;
        // A port the script drives is plugged in, as a controller would be.
        p.connected = connected(port) || (scripted >> port & 1);
        if (p.connected) merge(port, p);
        // Scripted presses stand in for a controller, so the game's filters see them too.
        input_script_apply(p, port);
        Raw r;
        read_raw(port, r);
        // While a scripted press is active it stands in for the controller here too: its
        // sticks as the raw ones, and its mouse motion (MX, MY) and buttons (MBL, MBM, MBR)
        // as the mouse.
        int mx, my;
        unsigned mb;
        if (input_script_now(port, &mx, &my, &mb)) {
            r.pad = true;
            r.lx = ((int)p.stick_x - 128) / 100.0f;
            r.ly = ((int)p.stick_y - 128) / 100.0f;
            r.rx = ((int)p.cstick_x - 128) / 100.0f;
            r.ry = ((int)p.cstick_y - 128) / 100.0f;
            if (mx || my || mb) {
                r.mouse = true;
                r.mx += (float)mx;
                r.my += (float)my;
                r.mbuttons |= mb;
            }
        }
        set_raw(port, r);
        run_filters(port, p);
        if (g_filter) g_filter(port, p);
        pad_set_state(port, p);
    }
}

void set_filter(void (*fn)(int port, PadState& p)) { g_filter = fn; }

bool connected(int port) {
    if (port < 0 || port > 3) return false;
    return port == 0 || g_ports[port].ctl || g_ports[port].cfg.always;
}

std::string describe(int port) {
    if (port < 0 || port > 3) return "";
    const Port& P = g_ports[port];
    std::string s = port == 0 ? "keyboard" : "";
    if (P.ctl) {
        if (!s.empty()) s += " and ";
        s += "\"" + P.label + "\" (" + type_name(P.type) + (P.has_gyro ? ", gyro" : "") + ")";
    } else if (port > 0 && P.cfg.always) {
        s = "no controller, connected";
    }
    return s;
}

const SettingInfo* settings(int* count) {
    if (count) *count = kCount;
    return kSettings;
}

std::string setting_get(int port, const char* key) {
    const int k = find_key(key);
    if (k < 0 || port < 0 || port > 3) return "";
    return value_of(port, k);
}

bool setting_set(int port, const char* key, const std::string& value, std::string* err) {
    std::string e;
    if (port < 0 || port > 3) e = "no such port";
    else if (!check_setting(key, value, e)) {}
    if (!e.empty()) {
        if (err) *err = e;
        return false;
    }
    const int k = find_key(key);
    g_ports[port].override_value[k] = value;
    g_ports[port].overridden[k] = true;
    resolve(port);
    return true;
}

void setting_clear(int port, const char* key) {
    const int k = find_key(key);
    if (k < 0 || port < 0 || port > 3 || !g_ports[port].overridden[k]) return;
    g_ports[port].overridden[k] = false;
    g_ports[port].override_value[k].clear();
    resolve(port);
}

bool is_setting(const std::string& key) { return find_key(key.c_str()) >= 0; }

bool check_setting(const std::string& key, const std::string& value, std::string& err) {
    const int k = find_key(key.c_str());
    if (k < 0) { err = "unknown setting \"" + key + "\""; return false; }
    const SettingInfo& s = kSettings[k];
    if (s.choices) {
        if (choice_index(s.choices, value) >= 0) return true;
        std::string list = s.choices;
        std::replace(list.begin(), list.end(), '|', ' ');
        err = key + " is one of: " + list;
        return false;
    }
    if (k == kDevice) {
        if (!value.empty()) return true;
        err = "device is auto, none or a device's name";
        return false;
    }
    if (k == kGyroHold) {
        int b, a;
        if (!SDL_strcasecmp(value.c_str(), "none") || input_map_gamepad_control(value, b, a)) return true;
        err = "gyro_hold is none or a gamepad control (leftshoulder, lefttrigger, l1, ...)";
        return false;
    }
    char* end;
    const float v = strtof(value.c_str(), &end);
    if (value.empty() || *end || v < s.lo || v > s.hi) {
        char buf[96];
        snprintf(buf, sizeof(buf), " is a number from %g to %g", s.lo, s.hi);
        err = key + buf;
        return false;
    }
    return true;
}

namespace {

// The default mapping's gamepad control for a pad control, as controls.txt spells it, and
// the pad control's bit in input_map_gamepad_override's terms.
struct PadDefault { const char* target; const char* positional; const char* modern; uint32_t bit; };
const PadDefault kPadDefaults[] = {
    {"A", "a", "a", PAD_A}, {"B", "x", "b", PAD_B}, {"X", "b", "x", PAD_X}, {"Y", "y", "y", PAD_Y},
    {"Z", "rightshoulder", "rightshoulder", PAD_Z}, {"start", "start", "start", PAD_START},
    {"dpad_up", "dpup", "dpup", PAD_UP}, {"dpad_down", "dpdown", "dpdown", PAD_DOWN},
    {"dpad_left", "dpleft", "dpleft", PAD_LEFT}, {"dpad_right", "dpright", "dpright", PAD_RIGHT},
    {"L", "lefttrigger", "lefttrigger", PAD_L}, {"R", "righttrigger", "righttrigger", PAD_R},
    {"stick_left", "leftx-", "leftx-", INPUT_MAP_STICK_X}, {"stick_right", "leftx+", "leftx+", INPUT_MAP_STICK_X},
    {"stick_up", "lefty+", "lefty+", INPUT_MAP_STICK_Y}, {"stick_down", "lefty-", "lefty-", INPUT_MAP_STICK_Y},
    {"cstick_left", "rightx-", "rightx-", INPUT_MAP_CSTICK_X}, {"cstick_right", "rightx+", "rightx+", INPUT_MAP_CSTICK_X},
    {"cstick_up", "righty+", "righty+", INPUT_MAP_CSTICK_Y}, {"cstick_down", "righty-", "righty-", INPUT_MAP_CSTICK_Y},
};

bool family(int type, const char* name) { return type >= 0 && (type_mask(name) >> (unsigned)type & 1); }

const char* button_label(int type, int b) {
    static const char* const kGeneric[] = {
        "Bottom button", "Right button", "Left button", "Top button", "Back", "Guide", "Start",
        "Left stick click", "Right stick click", "Left shoulder", "Right shoulder",
        "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Misc", "Paddle 1", "Paddle 2",
        "Paddle 3", "Paddle 4", "Touchpad"};
    static const char* const kPlayStation[] = {
        "Cross", "Circle", "Square", "Triangle", "Share", "PS", "Options", "L3", "R3", "L1", "R1",
        "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Mute", "Paddle 1", "Paddle 2",
        "Paddle 3", "Paddle 4", "Touchpad"};
    static const char* const kXbox[] = {
        "A", "B", "X", "Y", "View", "Xbox", "Menu", "LS", "RS", "LB", "RB",
        "D-pad up", "D-pad down", "D-pad left", "D-pad right", "Share", "P1", "P2", "P3", "P4", "Touchpad"};
    if (b < 0 || b >= (int)(sizeof kGeneric / sizeof kGeneric[0])) return "?";
    if (family(type, "playstation")) {
        if (type == SDL_CONTROLLER_TYPE_PS5 && b == SDL_CONTROLLER_BUTTON_BACK) return "Create";
        if (type == SDL_CONTROLLER_TYPE_PS3 && b == SDL_CONTROLLER_BUTTON_BACK) return "Select";
        if (type == SDL_CONTROLLER_TYPE_PS3 && b == SDL_CONTROLLER_BUTTON_START) return "Start";
        return kPlayStation[b];
    }
    if (family(type, "xbox")) {
        if (type == SDL_CONTROLLER_TYPE_XBOX360 && b == SDL_CONTROLLER_BUTTON_BACK) return "Back";
        if (type == SDL_CONTROLLER_TYPE_XBOX360 && b == SDL_CONTROLLER_BUTTON_START) return "Start";
        return kXbox[b];
    }
    return kGeneric[b];
}

std::string axis_label(int type, int a, char half) {
    if (a == SDL_CONTROLLER_AXIS_TRIGGERLEFT || a == SDL_CONTROLLER_AXIS_TRIGGERRIGHT) {
        const bool l = a == SDL_CONTROLLER_AXIS_TRIGGERLEFT;
        if (family(type, "playstation")) return l ? "L2" : "R2";
        if (family(type, "xbox")) return l ? "LT" : "RT";
        return l ? "Left trigger" : "Right trigger";
    }
    std::string s = a < SDL_CONTROLLER_AXIS_RIGHTX ? "Left stick" : "Right stick";
    const bool x = a == SDL_CONTROLLER_AXIS_LEFTX || a == SDL_CONTROLLER_AXIS_RIGHTX;
    if (half == '+') return s + (x ? " right" : " up");
    if (half == '-') return s + (x ? " left" : " down");
    return s + (x ? " left and right" : " up and down");
}

}  // namespace

std::vector<std::string> sources(int port, const char* target, bool keys) {
    std::vector<std::string> out;
    if (port < 0 || port > 3) return out;
    const Port& P = g_ports[port];
    if (keys) {
        if (port == 0) {
            const uint32_t skip = input_map_key_override(0, P.type);
            for (const KeyDefault& d : kKeys)
                if (!SDL_strcasecmp(d.target, target) && key_default_on(d, skip)) {
                    const std::string n = SDL_GetScancodeName(d.key);
                    out.push_back("key " + (n.find(' ') != std::string::npos ? "\"" + n + "\"" : n));
                }
        }
    } else {
        const uint32_t skip = input_map_gamepad_override(port, P.type);
        const uint64_t used = input_map_gamepad_sources(port, P.type);
        for (const PadDefault& d : kPadDefaults) {
            if (SDL_strcasecmp(d.target, target) || (skip & d.bit)) continue;
            std::string name = P.cfg.modern ? d.modern : d.positional;
            const char half = name.back();
            if (half == '+' || half == '-') name.pop_back();
            int b, a;
            if (!input_map_gamepad_control(name, b, a)) continue;
            if (b >= 0 ? (used >> b & 1) : (used >> (32 + a) & 1)) continue;
            out.push_back(std::string("gamepad ") + (P.cfg.modern ? d.modern : d.positional));
        }
    }
    for (const std::string& s : input_map_sources(port, P.type, target, keys))
        if (s != "none" && s != "key none") out.push_back(s);
    return out;
}

namespace {

// A key's name as the player's keyboard layout has it, where that is plain text; else as
// controls.txt spells it (`spelled`).
std::string key_name(const std::string& spelled) {
    const SDL_Scancode sc = SDL_GetScancodeFromName(spelled.c_str());
    if (sc == SDL_SCANCODE_UNKNOWN) return spelled;
    const std::string n = SDL_GetKeyName(SDL_GetKeyFromScancode(sc));
    for (char c : n)
        if (c < 0x20 || c > 0x7E) return spelled;
    return n.empty() ? spelled : n;
}

// The first thing that presses `target` in one family, as a prompt names it, or "".
std::string prompt_from(int port, const char* target, bool keys) {
    const Port& P = g_ports[port];
    if (!keys && P.map)  // the game's mapping alone says what the buttons and triggers press
        for (const PadDefault& d : kPadDefaults) {
            if (SDL_strcasecmp(d.target, target) || !(d.bit & 0xFFFF)) continue;
            for (int n = 0; n < kMapSize; n++) {
                if (!(P.map->to[n] & d.bit)) continue;
                if (n == kMapLT) return axis_label(P.type, SDL_CONTROLLER_AXIS_TRIGGERLEFT, 0);
                if (n == kMapRT) return axis_label(P.type, SDL_CONTROLLER_AXIS_TRIGGERRIGHT, 0);
                return button_label(P.type, n);
            }
            return "";
        }
    const std::vector<std::string> all = sources(port, target, keys);
    if (all.empty()) return "";
    const std::string& s = all.front();
    if (s.compare(0, 4, "key ")) return source_label(port, s);
    std::string name = s.substr(4);
    if (!name.empty() && name.front() == '"') name = name.substr(1, name.find('"', 1) - 1);
    else name = name.substr(0, name.find(' '));
    return key_name(name);
}

// input_ports::prompt.
std::string prompt_now(int port, const char* target, bool* from_keys) {
    if (port < 0 || port > 3) return "";
    const Port& P = g_ports[port];
    bool keys = P.used == Used::Keys || (P.used == Used::Nothing && !P.ctl);
    std::string s = prompt_from(port, target, keys);
    if (s.empty() && (keys ? P.ctl != nullptr : port == 0)) s = prompt_from(port, target, keys = !keys);
    *from_keys = keys;
    return s;
}

}  // namespace

std::string source_label(int port, const std::string& source) {
    const int type = port >= 0 && port < 4 ? g_ports[port].type : -1;
    std::string w0, rest;
    const size_t sp = source.find(' ');
    w0 = source.substr(0, sp);
    rest = sp == std::string::npos ? "" : source.substr(sp + 1);
    std::string w1 = rest.substr(0, rest.find(' '));
    if (w1.size() > 1 && w1.front() == '"') w1 = rest.substr(1, rest.find('"', 1) - 1);
    if (w0 == "none") return "Nothing";
    if (w0 == "key") return w1 == "none" ? "Nothing" : w1 + " key";
    if (w0 == "mouse") {
        if (w1 == "left") return "Left mouse button";
        if (w1 == "right") return "Right mouse button";
        if (w1 == "middle") return "Middle mouse button";
        return w1 == "x1" ? "Mouse button 4" : "Mouse button 5";
    }
    if (w0 == "gamepad") {
        char half = 0;
        if (w1.size() > 1 && (w1.back() == '+' || w1.back() == '-')) {
            half = w1.back();
            w1.pop_back();
        }
        int b, a;
        if (!input_map_gamepad_control(w1, b, a)) return source;
        return b >= 0 ? button_label(type, b) : axis_label(type, a, half);
    }
    return source;
}

int controller_type(int port) { return port >= 0 && port < 4 ? g_ports[port].type : -1; }
int controller_id(int port) { return port >= 0 && port < 4 && g_ports[port].ctl ? (int)g_ports[port].id : -1; }

void swap(int a, int b) {
    if (a < 0 || a > 3 || b < 0 || b > 3 || a == b) return;
    Port &A = g_ports[a], &B = g_ports[b];
    std::swap(A.ctl, B.ctl);
    std::swap(A.id, B.id);
    std::swap(A.type, B.type);
    std::swap(A.label, B.label);
    std::swap(A.last, B.last);
    std::swap(A.has_gyro, B.has_gyro);
    std::swap(A.gyro_on, B.gyro_on);
    std::swap(A.gx, B.gx);
    std::swap(A.gy, B.gy);
    std::swap(A.gyro_t, B.gyro_t);
    std::swap(A.rumbling, B.rumbling);
    resolve(a);
    resolve(b);
    fprintf(stderr, "[input] port %d: %s; port %d: %s\n", a + 1, describe(a).c_str(), b + 1, describe(b).c_str());
}

void identify(int port) {
    if (port >= 0 && port < 4 && g_ports[port].ctl) SDL_GameControllerRumble(g_ports[port].ctl, 0xC000, 0xC000, 400);
}

namespace {
constexpr unsigned bit(SDL_GameControllerType t) { return 1u << (unsigned)t; }
const unsigned kXbox = bit(SDL_CONTROLLER_TYPE_XBOX360) | bit(SDL_CONTROLLER_TYPE_XBOXONE);
const unsigned kPlayStation = bit(SDL_CONTROLLER_TYPE_PS3) | bit(SDL_CONTROLLER_TYPE_PS4) | bit(SDL_CONTROLLER_TYPE_PS5);
const unsigned kJoyCon = bit(SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT) |
                         bit(SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT) |
                         bit(SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR);
const struct { const char* name; unsigned mask; } kTypes[] = {
    {"xbox360", bit(SDL_CONTROLLER_TYPE_XBOX360)}, {"xboxone", bit(SDL_CONTROLLER_TYPE_XBOXONE)},
    {"ps3", bit(SDL_CONTROLLER_TYPE_PS3)}, {"ps4", bit(SDL_CONTROLLER_TYPE_PS4)}, {"ps5", bit(SDL_CONTROLLER_TYPE_PS5)},
    {"switch", bit(SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO)}, {"joycon", kJoyCon},
    {"virtual", bit(SDL_CONTROLLER_TYPE_VIRTUAL)}, {"luna", bit(SDL_CONTROLLER_TYPE_AMAZON_LUNA)},
    {"stadia", bit(SDL_CONTROLLER_TYPE_GOOGLE_STADIA)}, {"shield", bit(SDL_CONTROLLER_TYPE_NVIDIA_SHIELD)},
    {"other", bit(SDL_CONTROLLER_TYPE_UNKNOWN)},
    {"xbox", kXbox}, {"playstation", kPlayStation},
    {"nintendo", bit(SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO) | kJoyCon},
};
}  // namespace

unsigned type_mask(const std::string& name) {
    for (const auto& t : kTypes)
        if (!SDL_strcasecmp(t.name, name.c_str())) return t.mask;
    return 0;
}

const char* type_name(int sdl_type) {
    if (sdl_type < 0) return "none";
    for (const auto& t : kTypes)
        if (t.mask == (1u << (unsigned)sdl_type)) return t.name;
    for (const auto& t : kTypes)
        if (t.mask & (1u << (unsigned)sdl_type)) return t.name;
    return "other";
}

}  // namespace input_ports
