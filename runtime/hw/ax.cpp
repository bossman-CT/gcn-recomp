// High-level emulation of the GameCube AX audio ucode: processes the command lists the
// AX library sends, mixes voices from ARAM and writes the final 5ms stereo block that
// the AI DMA plays. The command set is the one every GameCube build shares; the voices'
// mixer control word comes in two forms, picked by the ucode's fingerprint at boot.
#include "../runtime.h"
#include "ax.h"
#include "../settings.h"
#include "../sinc.h"
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <memory>
#include <string>
#include <unordered_map>

namespace {

constexpr int SPMS = 32;          // samples per millisecond (32 kHz)
constexpr int SPF = 5 * SPMS;     // samples per 5ms frame

int32_t g_left[SPF], g_right[SPF], g_surround[SPF];
int32_t g_auxa_l[SPF], g_auxa_r[SPF], g_auxa_s[SPF];
int32_t g_auxb_l[SPF], g_auxb_r[SPF], g_auxb_s[SPF];

// A voice's outputs, in the order of their (volume, delta) pairs in the PB's mixer.
enum { OUT_L, OUT_R, OUT_AUXA_L, OUT_AUXA_R, OUT_AUXB_L, OUT_AUXB_R, OUT_AUXB_S, OUT_S, OUT_AUXA_S, OUT_COUNT };
int32_t* const g_out[OUT_COUNT] = {g_left, g_right, g_auxa_l, g_auxa_r, g_auxb_l, g_auxb_r, g_auxb_s, g_surround, g_auxa_s};

// Fingerprints (dsp_hle.cpp's ucode_hash) of the builds whose mixer control is the
// compact 2001 form. Every other build has a bit per output, which is how Dolphin's AX
// HLE reads all but this one too.
constexpr uint32_t kCompactMixerHashes[] = {0x4E8A8B21};
bool g_compact_mixer;
// That build's PB also ends before the low-pass filter every later one has (Dolphin's AX
// HLE leaves the filter's words out for it too), so it is read and written 4 words shorter.
bool g_has_lpf;

// ---- parameter block (word indices into the big-endian u16 array) ----
enum {
    PB_NEXT_HI = 0, PB_NEXT_LO = 1, PB_SRC_TYPE = 4, PB_COEF_SELECT = 5, PB_MIXER_CONTROL = 6,
    PB_RUNNING = 7, PB_IS_STREAM = 8,
    PB_MIXER = 9,           // 18 words: (vol, delta) pairs for L, R, AuxA L/R, AuxB L/R, AuxB S, S, AuxA S
    PB_UPDATES = 34,        // num_updates[5], data_hi, data_lo
    PB_VOL = 50, PB_VOL_DELTA = 51,
    PB_LOOPING = 55, PB_FORMAT = 56, PB_LOOP_HI = 57, PB_LOOP_LO = 58, PB_END_HI = 59, PB_END_LO = 60,
    PB_CUR_HI = 61, PB_CUR_LO = 62,
    PB_COEFS = 63, PB_GAIN = 79, PB_PRED_SCALE = 80, PB_YN1 = 81, PB_YN2 = 82,
    PB_RATIO_HI = 83, PB_RATIO_LO = 84, PB_FRAC = 85, PB_LAST = 86,
    PB_LOOP_PRED_SCALE = 90, PB_LOOP_YN1 = 91, PB_LOOP_YN2 = 92,
    PB_LPF_ON = 93, PB_LPF_YN1 = 94, PB_LPF_A0 = 95, PB_LPF_B0 = 96,  // not in the 2001 build's PB
    PB_WORDS = 97,
};
int g_pb_words = PB_LPF_ON;  // how much of it this ucode's PB has: PB_WORDS with the filter

struct PB {
    uint16_t w[PB_WORDS];
    uint32_t get32(int i) const { return ((uint32_t)w[i] << 16) | w[i + 1]; }
    void set32(int i, uint32_t v) { w[i] = (uint16_t)(v >> 16); w[i + 1] = (uint16_t)v; }
};

void read_pb(uint32_t addr, PB& pb) {
    for (int i = 0; i < g_pb_words; i++) pb.w[i] = mem_r16(addr + 2 * i);
    for (int i = g_pb_words; i < PB_WORDS; i++) pb.w[i] = 0;
}
void write_pb(uint32_t addr, const PB& pb) {
    for (int i = 0; i < g_pb_words; i++) mem_w16(addr + 2 * i, pb.w[i]);
}

inline uint8_t aram_byte(uint32_t a) { return g_aram[a & (ARAM_SIZE - 1)]; }

// The DSP "accelerator": fetches the next sample for a voice, handling ADPCM
// decoding, the end of the sample data and looping.
struct Accel {
    PB& pb;
    uint32_t cur, end, loop;
    uint16_t fmt;
    bool stopped = false;

    explicit Accel(PB& p) : pb(p), cur(p.get32(PB_CUR_HI)), end(p.get32(PB_END_HI)), loop(p.get32(PB_LOOP_HI)), fmt(p.w[PB_FORMAT]) {}

    int16_t sample() {
        if (stopped) return 0;
        int32_t val = 0;
        switch (fmt) {
        case 0x00: {  // 4-bit DSP ADPCM, addresses in nibbles
            if ((cur & 15) == 0) {
                pb.w[PB_PRED_SCALE] = aram_byte(cur >> 1);
                cur += 2;
            }
            uint16_t ps = pb.w[PB_PRED_SCALE];
            int scale = 1 << (ps & 0xF);
            int ci = (ps >> 4) & 7;
            int32_t c1 = (int16_t)pb.w[PB_COEFS + ci * 2], c2 = (int16_t)pb.w[PB_COEFS + ci * 2 + 1];
            uint8_t b = aram_byte(cur >> 1);
            int t = (cur & 1) ? (b & 0xF) : (b >> 4);
            if (t >= 8) t -= 16;
            int32_t yn1 = (int16_t)pb.w[PB_YN1], yn2 = (int16_t)pb.w[PB_YN2];
            val = scale * t + ((0x400 + c1 * yn1 + c2 * yn2) >> 11);
            val = std::clamp(val, -0x7FFF, 0x7FFF);
            pb.w[PB_YN2] = pb.w[PB_YN1];
            pb.w[PB_YN1] = (uint16_t)val;
            cur++;
            break;
        }
        case 0x0A:  // PCM16, addresses in samples
            val = (int16_t)((aram_byte(cur * 2) << 8) | aram_byte(cur * 2 + 1));
            pb.w[PB_YN2] = pb.w[PB_YN1];
            pb.w[PB_YN1] = (uint16_t)val;
            cur++;
            break;
        case 0x19:  // PCM8
            val = (int16_t)(aram_byte(cur) << 8);
            pb.w[PB_YN2] = pb.w[PB_YN1];
            pb.w[PB_YN1] = (uint16_t)val;
            cur++;
            break;
        default:
            stopped = true;
            return 0;
        }
        if (cur > end) {
            if (pb.w[PB_LOOPING]) {
                cur = loop;
                pb.w[PB_PRED_SCALE] = pb.w[PB_LOOP_PRED_SCALE];
                if (!pb.w[PB_IS_STREAM]) {
                    pb.w[PB_YN1] = pb.w[PB_LOOP_YN1];
                    pb.w[PB_YN2] = pb.w[PB_LOOP_YN2];
                }
            } else {
                pb.w[PB_RUNNING] = 0;
                stopped = true;
            }
        }
        return (int16_t)val;
    }

    void finish() { pb.set32(PB_CUR_HI, cur); }
};

// ---- sample rate conversion ----
// A PB's SRC type picks how a voice is resampled to 32 kHz: 0 a 4-tap polyphase filter, 1
// linear interpolation, 2 none (each output sample repeats the newest input sample). The
// polyphase filter's coefficients come from one of three tables in the DSP's coefficient
// ROM, the PB's coef select picking which and the top 7 bits of the position's fraction
// one of 128 phases. The AX library names the tables by their cutoff for a 32 kHz voice, 8,
// 12 and 16 kHz: half, three quarters and all of the input's Nyquist frequency, so that a
// voice pitched up far enough to alias can be given a lower one. The ROM is not ours to
// ship, so tables of that shape are designed here, windowed sincs with those cutoffs, each
// phase scaled to unity gain: close to the console's, not bit-exact.
constexpr int SRC_PHASES = 128, SRC_TAPS = 4, SRC_TABLES = 3;
int16_t g_src_coefs[SRC_TABLES][SRC_PHASES][SRC_TAPS];

void make_src_tables() {
    const double kCutoff[SRC_TABLES] = {0.5, 0.75, 1.0};
    for (int t = 0; t < SRC_TABLES; t++)
        for (int p = 0; p < SRC_PHASES; p++) {
            double h[SRC_TAPS], sum = 0;
            for (int k = 0; k < SRC_TAPS; k++) {
                // Taps run oldest first; the output point lies between taps 1 and 2, p/128
                // of the way. d is tap k's distance from it, in input samples (-2 to 2).
                const double d = k - 1 - (double)p / SRC_PHASES;
                const double x = sinc::kPi * kCutoff[t] * d;
                const double sinc = d == 0 ? 1 : std::sin(x) / x;
                // Kaiser windows for the two lower cutoffs, Hamming for the full band.
                const double win = t == 2 ? 0.54 + 0.46 * std::cos(sinc::kPi * d / 2)
                                          : sinc::bessel_i0(7 * std::sqrt(std::max(0.0, 1 - d * d / 4))) / sinc::bessel_i0(7);
                h[k] = sinc * win;
                sum += h[k];
            }
            for (int k = 0; k < SRC_TAPS; k++)
                g_src_coefs[t][p][k] = (int16_t)std::min<long>(std::lround(h[k] / sum * 32768), 32767);
        }
}

// For GCN_AXSTATS: voice-milliseconds by SRC (polyphase tables 0-2, linear, none), and with the filter on.
int g_stat_src[5], g_stat_lpf;

// ---- Audio quality: Enhanced ----
// The console's conversions are cheap ones. A voice pitched down (most sounds are recorded
// below 32 kHz) comes out with images of itself above its own Nyquist frequency, which
// linear interpolation leaves only a few dB down, and one pitched up with aliases: grit
// over the top. Enhanced resamples each voice with a 32-tap windowed sinc as well, cutting
// at 0.9 of the lower of its input's and the output's Nyquist frequency, and plays that.
//
// The guest never sees it. Everything that reaches guest memory -- the aux sends its
// effects read (a game can follow their level, as some do to move a speaker's mouth), the
// mix the DMA buffer holds -- is still the console's. The enhanced voices go into the main
// mix as a difference from the console's (g_enh_l/r), output() keeps the result beside the
// block it wrote, and the AI DMA plays that in its place (ax_host_block), so the setting
// changes nothing the guest computes or holds, and needs no logging for replays.
auto& s_quality = settings::choice("audio.quality", "Audio/Quality", "Audio quality", {"Console", "Enhanced"}, 0)
                      .help("Console: the game's sounds are resampled the way the console does it. Enhanced: with a "
                            "sharper filter, for a clearer top end, without the console's grit. The game itself "
                            "sees no difference, so replays and netplay are unaffected.");
bool g_enh_on;  // latched for each command list

constexpr int ENH_TAPS = 32, ENH_BANKS = 16;
// One kernel per cutoff, in sixteenths of the input's Nyquist frequency, made when first used.
std::unique_ptr<sinc::Kernel> g_enh_kernels[ENH_BANKS];
const sinc::Kernel& enh_kernel(uint32_t ratio) {
    const int b = ratio <= 0x10000 ? ENH_BANKS : std::max(1, (int)((uint64_t)ENH_BANKS * 0x10000 / ratio));
    auto& k = g_enh_kernels[b - 1];
    if (!k) k = std::make_unique<sinc::Kernel>(ENH_TAPS, 256, 0.9 * b / ENH_BANKS, 7.0);
    return *k;
}

// A voice's input history for the sinc, by PB address: more than the PB's four samples.
// It starts again whenever the PB's position or newest samples are not as it left them (a
// new sound in that voice, or one the CPU moved).
struct EnhVoice {
    float h[2 * ENH_TAPS];  // doubled ring, so the window is contiguous
    int at = 0;
    uint32_t cur = ~0u;
    int16_t last[4] = {};
    int16_t lpf_yn1 = 0;
    void push(int16_t v) {
        h[at] = h[at + ENH_TAPS] = v;
        at = at + 1 == ENH_TAPS ? 0 : at + 1;
    }
    const float* window() const { return &h[at]; }
    void restart(const int16_t* newest, int16_t yn1) {
        std::fill(std::begin(h), std::end(h), 0.0f);
        at = 0;
        for (int k = 0; k < 4; k++) push(newest[k]);
        lpf_yn1 = yn1;
    }
};
std::unordered_map<uint32_t, EnhVoice> g_enh_voices;
int32_t g_enh_l[SPF], g_enh_r[SPF];  // the enhanced main mix less the console's

// ---- Sound groups: the menu's Music, Effects and Voices volumes ----
// A game that sorts its voices (ax_set_voice_classifier) gets a volume per group. Like
// Enhanced, it changes only what the device plays: each voice's share of main left and
// right is kept per group (g_grp_l/r) and output() scales those shares in the host's copy
// of the block, while guest memory keeps the console's mix. The aux buses (reverb, and
// whatever a game reads from them) are the console's too; what each bus adds back into the
// main mix (g_ret_l/r) is scaled by the groups' volumes weighted by how much each group
// has sent to that bus lately. At 100% each, nothing of this runs.
AxVoiceClassifier g_classifier;
int32_t g_gain_q15[kAudioGroups] = {32768, 32768, 32768};  // latched for each command list
std::atomic<int32_t> g_gain_set[kAudioGroups] = {32768, 32768, 32768};
bool g_groups_on;
int32_t g_grp_l[kAudioGroups][SPF], g_grp_r[kAudioGroups][SPF];
enum { BUS_A, BUS_B, BUSES };
int32_t g_ret_l[BUSES][SPF], g_ret_r[BUSES][SPF];
double g_send_frame[BUSES][kAudioGroups], g_send_avg[BUSES][kAudioGroups];
bool g_host_on;  // g_enh_on || g_groups_on: output() keeps a host block

void clear_group_shares() {
    memset(g_grp_l, 0, sizeof g_grp_l);
    memset(g_grp_r, 0, sizeof g_grp_r);
    memset(g_ret_l, 0, sizeof g_ret_l);
    memset(g_ret_r, 0, sizeof g_ret_r);
}

int classify(uint32_t pb_addr, const PB& pb) {
    if (!g_classifier) return kGroupEffects;
    AxVoiceInfo v;
    v.pb_addr = pb_addr;
    v.format = pb.w[PB_FORMAT];
    v.stream = pb.w[PB_IS_STREAM] != 0;
    v.looping = pb.w[PB_LOOPING] != 0;
    v.cur = pb.get32(PB_CUR_HI);
    v.loop = pb.get32(PB_LOOP_HI);
    v.end = pb.get32(PB_END_HI);
    v.ratio = pb.get32(PB_RATIO_HI);
    v.mixer_control = pb.w[PB_MIXER_CONTROL];
    for (int o = 0; o < 9; o++) v.send[o] = pb.w[PB_MIXER + 2 * o];
    const int g = g_classifier(v);
    return g >= 0 && g < kAudioGroups ? g : kGroupEffects;
}

// out[] += in[] at the output's volume, ramping it. With alt (the voice's enhanced
// samples), alt_diff[] also gets their difference from in[] at the same volume.
// share[], when given, gets what the device plays of it (the enhanced samples, with alt),
// and send, when given, the sum of its magnitudes.
void mix_add(int32_t* out, const int16_t* in, int n, PB& pb, int vol_idx, bool ramp, const int16_t* alt = nullptr,
             int32_t* alt_diff = nullptr, int32_t* share = nullptr, double* send = nullptr) {
    uint16_t vol = pb.w[vol_idx];
    uint16_t delta = ramp ? pb.w[vol_idx + 1] : 0;
    for (int i = 0; i < n; i++) {
        const int32_t s = std::clamp((int32_t)(((int64_t)in[i] * vol) >> 15), -32767, 32767);
        out[i] += s;
        int32_t played = s;
        if (alt) {
            played = std::clamp((int32_t)(((int64_t)alt[i] * vol) >> 15), -32767, 32767);
            alt_diff[i] += played - s;
        }
        if (share) share[i] += played;
        if (send) *send += std::abs(s);
        vol += delta;
    }
    pb.w[vol_idx] = vol;
}

// Which outputs a voice mixes into, and which of those ramp their volume: bit n is OUT_n.
struct Routing { uint16_t on = 0, ramp = 0; };

Routing decode_mixer_control(uint16_t mc) {
    Routing r;
    auto route = [&r](int out, bool on, bool ramp) {
        if (!on) return;
        r.on |= 1u << out;
        if (ramp) r.ramp |= 1u << out;
    };
    if (g_compact_mixer) {
        // Compact form: main L/R always; bit0 AuxA, bit1 AuxB, bit2 surround, bit3 ramps
        // every output. Bit4 selects Dolby Pro Logic II mixing, where the low bits mean
        // something else.
        bool ramp = mc & 8;
        bool auxa, auxb, surround;
        if (mc & 0x10) {
            auxb = (mc & 6) == 0;
            auxa = (mc & 7) == 1;
            surround = false;
        } else {
            auxa = mc & 1;
            auxb = mc & 2;
            surround = mc & 4;
        }
        route(OUT_L, true, ramp);
        route(OUT_R, true, ramp);
        route(OUT_AUXA_L, auxa, ramp);
        route(OUT_AUXA_R, auxa, ramp);
        route(OUT_AUXA_S, auxa && ((mc & 0x10) || surround), ramp);
        route(OUT_AUXB_L, auxb, ramp);
        route(OUT_AUXB_R, auxb, ramp);
        route(OUT_AUXB_S, auxb && surround, ramp);
        route(OUT_S, surround, ramp);
    } else {
        // A bit per output, and a ramp bit per group of them. 0x4000 marks a Dolby Pro
        // Logic II voice; the outputs it names are mixed the same way.
        route(OUT_L, mc & 0x0001, mc & 0x0008);
        route(OUT_R, mc & 0x0002, mc & 0x0008);
        route(OUT_S, mc & 0x0004, mc & 0x0008);
        route(OUT_AUXA_L, mc & 0x0010, mc & 0x0040);
        route(OUT_AUXA_R, mc & 0x0020, mc & 0x0040);
        route(OUT_AUXA_S, mc & 0x0080, mc & 0x0100);
        route(OUT_AUXB_L, mc & 0x0200, mc & 0x0800);
        route(OUT_AUXB_R, mc & 0x0400, mc & 0x0800);
        route(OUT_AUXB_S, mc & 0x1000, mc & 0x2000);
    }
    return r;
}

// GCN_AXVOICES=<file>: a line for each sound a voice plays, written when it ends: when it
// started and ended (5 ms frames), its PB's address, format, stream and loop flags, sample
// addresses, pitch ratio, mixer control and send volumes, and how loud it was on main left
// (peak and RMS of the voice's own contribution). Says which voices a game uses for what.
struct VoiceCensus {
    bool on = false;
    uint32_t start_frame = 0, cur = 0;
    uint16_t at_start[PB_WORDS];
    int32_t peak = 0;
    double energy = 0;
    uint64_t samples = 0;
};
FILE* census_file() {
    static FILE* f = [] { const char* p = getenv("GCN_AXVOICES"); return p && *p ? fopen(p, "w") : nullptr; }();
    return f;
}
std::unordered_map<uint32_t, VoiceCensus> g_census;
extern int g_stat_frames;
void census_end(uint32_t pb_addr, VoiceCensus& c) {
    if (!c.on) return;
    c.on = false;
    const uint16_t* w = c.at_start;
    auto g32 = [w](int i) { return ((uint32_t)w[i] << 16) | w[i + 1]; };
    fprintf(census_file(),
            "%u %u pb=%08X fmt=%02X stream=%u loop=%u cur=%08X loopa=%08X end=%08X ratio=%08X mc=%04X vol=%04X "
            "L=%04X R=%04X AL=%04X AR=%04X BL=%04X BR=%04X peak=%d rms=%.1f\n",
            c.start_frame, (unsigned)g_stat_frames, pb_addr, w[PB_FORMAT], w[PB_IS_STREAM], w[PB_LOOPING], g32(PB_CUR_HI),
            g32(PB_LOOP_HI), g32(PB_END_HI), g32(PB_RATIO_HI), w[PB_MIXER_CONTROL], w[PB_VOL], w[PB_MIXER + 0],
            w[PB_MIXER + 2], w[PB_MIXER + 4], w[PB_MIXER + 6], w[PB_MIXER + 8], w[PB_MIXER + 10], c.peak,
            c.samples ? std::sqrt(c.energy / c.samples) : 0.0);
}
// Before a PB's first millisecond in a frame: a voice that was not running, or whose
// position the CPU moved, starts a new sound.
void census_frame(uint32_t pb_addr, const PB& pb) {
    if (!census_file()) return;
    VoiceCensus& c = g_census[pb_addr];
    const bool running = pb.w[PB_RUNNING] != 0;
    if (c.on && (!running || pb.get32(PB_CUR_HI) != c.cur)) census_end(pb_addr, c);
    if (running && !c.on) {
        c = VoiceCensus{};
        c.on = true;
        c.start_frame = (uint32_t)g_stat_frames;
        memcpy(c.at_start, pb.w, sizeof c.at_start);
    }
}
void census_after(uint32_t pb_addr, const PB& pb) {
    if (!census_file()) return;
    VoiceCensus& c = g_census[pb_addr];
    c.cur = pb.get32(PB_CUR_HI);
    if (c.on && !pb.w[PB_RUNNING]) census_end(pb_addr, c);
}
void census_samples(uint32_t pb_addr, const int16_t* s, int n, uint16_t vol_l) {
    if (!census_file()) return;
    VoiceCensus& c = g_census[pb_addr];
    for (int i = 0; i < n; i++) {
        const int32_t v = (int32_t)(((int64_t)s[i] * vol_l) >> 15);
        c.peak = std::max(c.peak, std::abs(v));
        c.energy += (double)v * v;
    }
    c.samples += n;
}

extern int g_stat_voices;
void process_voice(PB& pb, int offset, uint32_t pb_addr) {
    if (!pb.w[PB_RUNNING]) return;
    if (offset == 0) g_stat_voices++;
    int16_t samples[SPMS];
    Accel acc(pb);
    // Sample rate conversion (above). last[] holds the newest four input samples, oldest first.
    uint32_t ratio = pb.get32(PB_RATIO_HI);
    uint32_t pos = pb.w[PB_FRAC];
    int16_t* last = (int16_t*)&pb.w[PB_LAST];
    const uint16_t src_type = pb.w[PB_SRC_TYPE];
    const int table = std::min<int>(pb.w[PB_COEF_SELECT], SRC_TABLES - 1);
    g_stat_src[src_type == 0 ? table : src_type == 2 ? 4 : 3]++;
    // Enhanced (above), for a voice that is being resampled: not one played as it is.
    int16_t enh[SPMS];
    EnhVoice* ev = nullptr;
    const sinc::Kernel* kern = nullptr;
    if (g_enh_on && src_type != 2 && !(ratio == 0x10000 && (pos & 0xFFFF) == 0)) {
        ev = &g_enh_voices[pb_addr];
        if (ev->cur != pb.get32(PB_CUR_HI) || memcmp(ev->last, last, sizeof ev->last))
            ev->restart(last, (int16_t)pb.w[PB_LPF_YN1]);
        kern = &enh_kernel(ratio);
    }
    for (int i = 0; i < SPMS; i++) {
        int32_t frac = pos & 0xFFFF;
        if (src_type == 0) {
            const int16_t* c = g_src_coefs[table][frac >> 9];
            const int64_t s = (int64_t)last[0] * c[0] + (int64_t)last[1] * c[1] + (int64_t)last[2] * c[2] + (int64_t)last[3] * c[3];
            samples[i] = (int16_t)std::clamp<int64_t>(s >> 15, -32768, 32767);
        } else if (src_type == 2) {
            samples[i] = last[3];
        } else {
            samples[i] = (int16_t)(last[2] + (((last[3] - last[2]) * frac) >> 16));
        }
        if (ev) enh[i] = (int16_t)std::clamp((int32_t)std::lround(kern->apply(ev->window(), frac / 65536.0)), -32768, 32767);
        pos += ratio;
        while (pos >= 0x10000) {
            last[0] = last[1]; last[1] = last[2]; last[2] = last[3];
            last[3] = acc.sample();
            if (ev) ev->push(last[3]);
            pos -= 0x10000;
        }
    }
    pb.w[PB_FRAC] = (uint16_t)pos;
    acc.finish();
    if (ev) {
        ev->cur = pb.get32(PB_CUR_HI);
        memcpy(ev->last, last, sizeof ev->last);
    }
    // Volume envelope
    for (int i = 0; i < SPMS; i++) {
        uint16_t v = pb.w[PB_VOL];
        samples[i] = (int16_t)std::clamp(((int32_t)samples[i] * v) >> 15, -32767, 32767);
        if (ev) enh[i] = (int16_t)std::clamp(((int32_t)enh[i] * v) >> 15, -32767, 32767);
        pb.w[PB_VOL] = (uint16_t)(v + (int16_t)pb.w[PB_VOL_DELTA]);
    }
    // The one-pole low-pass filter a voice can have: y = a0 x + b0 y[-1], in Q15.
    if (g_has_lpf && pb.w[PB_LPF_ON]) {
        if (offset == 0) g_stat_lpf++;
        int16_t yn1 = (int16_t)pb.w[PB_LPF_YN1];
        const int64_t a0 = pb.w[PB_LPF_A0], b0 = pb.w[PB_LPF_B0];
        for (int i = 0; i < SPMS; i++) yn1 = samples[i] = (int16_t)std::clamp<int64_t>((a0 * samples[i] + b0 * yn1) >> 15, -32768, 32767);
        pb.w[PB_LPF_YN1] = (uint16_t)yn1;
        if (ev) {
            yn1 = ev->lpf_yn1;
            for (int i = 0; i < SPMS; i++) yn1 = enh[i] = (int16_t)std::clamp<int64_t>((a0 * enh[i] + b0 * yn1) >> 15, -32768, 32767);
            ev->lpf_yn1 = yn1;
        }
    }
    const Routing r = decode_mixer_control(pb.w[PB_MIXER_CONTROL]);
    census_samples(pb_addr, samples, SPMS, (r.on & (1u << OUT_L)) ? pb.w[PB_MIXER] : 0);
    const int group = g_groups_on ? classify(pb_addr, pb) : kGroupEffects;
    for (int out = 0; out < OUT_COUNT; out++) {
        if (!(r.on & (1u << out))) continue;
        // Only main left and right play enhanced: everything else stays the console's.
        const bool main = out == OUT_L || out == OUT_R;
        const bool alt = ev && main;
        int32_t* share = !g_groups_on || !main ? nullptr : (out == OUT_L ? g_grp_l[group] : g_grp_r[group]) + offset;
        const bool bus_a = out == OUT_AUXA_L || out == OUT_AUXA_R || out == OUT_AUXA_S;
        double* send = g_groups_on && !main && out != OUT_S ? &g_send_frame[bus_a ? BUS_A : BUS_B][group] : nullptr;
        mix_add(g_out[out] + offset, samples, SPMS, pb, PB_MIXER + 2 * out, r.ramp & (1u << out), alt ? enh : nullptr,
                (out == OUT_L ? g_enh_l : g_enh_r) + offset, share, send);
    }
}

void process_pb_list(uint32_t pb_addr) {
    PB pb;
    int guard = 0;
    while (pb_addr && guard++ < 256) {
        read_pb(pb_addr, pb);
        census_frame(pb_addr, pb);
        // Per-millisecond parameter updates: (word index, value) pairs.
        uint32_t upd = pb.get32(PB_UPDATES + 5);
        for (int ms = 0; ms < 5; ms++) {
            uint16_t n = pb.w[PB_UPDATES + ms];
            for (int k = 0; k < n; k++) {
                uint16_t idx = mem_r16(upd), val = mem_r16(upd + 2);
                upd += 4;
                if (idx < g_pb_words) pb.w[idx] = val;
            }
            process_voice(pb, ms * SPMS, pb_addr);
        }
        write_pb(pb_addr, pb);
        census_after(pb_addr, pb);
        pb_addr = pb.get32(PB_NEXT_HI);
    }
}

void write_bufs(uint32_t addr, std::initializer_list<int32_t*> bufs) {
    for (int32_t* b : bufs)
        for (int i = 0; i < SPF; i++, addr += 4) mem_w32(addr, (uint32_t)b[i]);
}
void add_bufs(uint32_t addr, std::initializer_list<int32_t*> bufs) {
    for (int32_t* b : bufs)
        for (int i = 0; i < SPF; i++, addr += 4) b[i] += (int32_t)mem_r32(addr);
}
void set_bufs(uint32_t addr, std::initializer_list<int32_t*> bufs) {
    for (int32_t* b : bufs)
        for (int i = 0; i < SPF; i++, addr += 4) b[i] = (int32_t)mem_r32(addr);
}

// An aux bus's return into the main mix (fn adds it), kept apart for the groups' volumes.
template <typename Fn>
void aux_return(int bus, Fn fn) {
    if (!g_groups_on) { fn(); return; }
    int32_t l[SPF], r[SPF];
    memcpy(l, g_left, sizeof l);
    memcpy(r, g_right, sizeof r);
    fn();
    for (int i = 0; i < SPF; i++) {
        g_ret_l[bus][i] += g_left[i] - l[i];
        g_ret_r[bus][i] += g_right[i] - r[i];
    }
}

// 0x12: the compressor (the AX library's AXSetCompressor), which the library sends every
// frame while it is on: a threshold, a release time in frames and the address of its gain
// table in guest memory, rows of a Q15 gain per sample of a frame: 11 attack rows, each a
// fade from one gain level down to the lowest, then the release rows, each a fade up by one
// level. The compressor keeps a level, 0 (unity) to `release_frames`. A frame whose main
// left or right goes over the threshold anywhere is faded from the current level down to
// the lowest (attack row `level`), and the level goes to `release_frames`. After that each
// frame under the threshold fades up one level (release row `level - 1`), until the level is
// back at 0, where nothing is applied. The rows are the library's own, so this follows the
// console's curve; Dolphin's AX HLE (RunCompressor) does the same. Without it the main mix
// plays louder than the console's whenever the game goes over the threshold, and clips.
constexpr uint32_t kCompAttackRows = 11;
uint16_t g_comp_level;
int g_stat_comp_frames, g_stat_comp_triggered;
void scale_frame(int32_t* b, const uint16_t* coef) {
    for (int i = 0; i < SPF; i++) b[i] = (int32_t)(((int64_t)b[i] * coef[i]) >> 15);
}
void compressor(uint16_t threshold, uint16_t release_frames, uint32_t table) {
    bool triggered = false;
    for (int i = 0; i < SPF && !triggered; i++)
        triggered = std::abs(g_left[i]) > (int32_t)threshold || std::abs(g_right[i]) > (int32_t)threshold;
    g_stat_comp_frames++;
    uint32_t row;
    if (triggered) {
        g_stat_comp_triggered++;
        row = g_comp_level;
        g_comp_level = release_frames;
    } else if (g_comp_level) {
        g_comp_level--;
        row = kCompAttackRows + g_comp_level;
    } else {
        return;
    }
    uint16_t coef[SPF];
    for (int i = 0; i < SPF; i++) coef[i] = mem_r16(table + row * SPF * 2 + 2 * i);
    scale_frame(g_left, coef);
    scale_frame(g_right, coef);
    // The host's copy follows the same gain (Enhanced, the groups' volumes).
    scale_frame(g_enh_l, coef);
    scale_frame(g_enh_r, coef);
    if (g_groups_on) {
        for (int k = 0; k < kAudioGroups; k++) {
            scale_frame(g_grp_l[k], coef);
            scale_frame(g_grp_r[k], coef);
        }
        for (int bus = 0; bus < BUSES; bus++) {
            scale_frame(g_ret_l[bus], coef);
            scale_frame(g_ret_r[bus], coef);
        }
    }
}

// Replace the main buffers with one downloaded mono buffer: L = R = in (0x07), or
// L = -in, R = in (0x11); surround cleared either way.
void set_main_from(uint32_t addr, bool opposite) {
    std::fill(std::begin(g_enh_l), std::end(g_enh_l), 0);
    std::fill(std::begin(g_enh_r), std::end(g_enh_r), 0);
    clear_group_shares();
    for (int i = 0; i < SPF; i++, addr += 4) {
        int32_t v = (int32_t)mem_r32(addr);
        g_left[i] = opposite ? -v : v;
        g_right[i] = v;
        g_surround[i] = 0;
    }
}

// 0x01: add nine downloaded buffers (main L/R/S, AuxA L/R/S, AuxB L/R/S, all read from
// the same address in turn) scaled by a volume per group.
void download_and_mix(uint32_t addr, uint16_t vol_main, uint16_t vol_auxa, uint16_t vol_auxb) {
    int32_t* groups[3][3] = {{g_left, g_right, g_surround}, {g_auxa_l, g_auxa_r, g_auxa_s}, {g_auxb_l, g_auxb_r, g_auxb_s}};
    uint16_t vols[3] = {vol_main, vol_auxa, vol_auxb};
    for (int g = 0; g < 3; g++) {
        uint32_t p = addr;
        for (int b = 0; b < 3; b++)
            for (int i = 0; i < SPF; i++, p += 4) groups[g][b][i] += (int32_t)(((int64_t)(int32_t)mem_r32(p) * vols[g]) >> 15);
    }
}

void setup(uint32_t addr) {
    std::fill(std::begin(g_enh_l), std::end(g_enh_l), 0);
    std::fill(std::begin(g_enh_r), std::end(g_enh_r), 0);
    clear_group_shares();
    int32_t* bufs[9] = {g_left, g_right, g_surround, g_auxa_l, g_auxa_r, g_auxa_s, g_auxb_l, g_auxb_r, g_auxb_s};
    for (int b = 0; b < 9; b++) {
        int32_t init = (int32_t)(((uint32_t)mem_r16(addr) << 16) | mem_r16(addr + 2));
        int16_t delta = (int16_t)mem_r16(addr + 4);
        addr += 6;
        for (int i = 0; i < SPF; i++) { bufs[b][i] = init; init += delta; }
    }
}

int g_stat_voices, g_stat_frames, g_stat_peak;
int g_stat_cmds[0x14];  // for GCN_AXSTATS: how often each command came, since the last report

// The last few blocks output() wrote, with the enhanced mix beside each (big endian, as in
// guest memory), for ax_host_block.
struct HostBlock {
    uint32_t addr = ~0u;
    uint16_t console[2 * SPF], enhanced[2 * SPF];
};
HostBlock g_host_blocks[4];
unsigned g_host_next;
int g_stat_host_played, g_stat_host_missed;  // DMA blocks played from them, and not, with Enhanced on

void output(uint32_t surround_addr, uint32_t lr_addr) {
    for (int i = 0; i < SPF; i++) g_stat_peak = std::max(g_stat_peak, std::abs(g_left[i]));
    if (++g_stat_frames % 400 == 0 && getenv("GCN_AXSTATS")) {
        fprintf(stderr, "[ax] frames=%d voices(running, last frame)=%d peak=%d out=%08X\n", g_stat_frames, g_stat_voices, g_stat_peak, lr_addr);
        fprintf(stderr, "[ax] voice-ms by SRC: polyphase 8k=%d 12k=%d 16k=%d, linear=%d, none=%d; voice-frames with the low-pass on=%d\n",
                g_stat_src[0], g_stat_src[1], g_stat_src[2], g_stat_src[3], g_stat_src[4], g_stat_lpf);
        if (g_host_on)
            fprintf(stderr, "[ax] host mix (Enhanced or the groups' volumes): %d blocks played, %d not (the guest had changed them)\n", g_stat_host_played, g_stat_host_missed);
        std::string cmds;
        for (int c = 0; c < 0x14; c++)
            if (g_stat_cmds[c]) cmds += " " + std::to_string(c) + ":" + std::to_string(g_stat_cmds[c]);
        fprintf(stderr, "[ax] commands (id:count):%s; compressor: %d frames, %d over the threshold, level now %u\n", cmds.c_str(),
                g_stat_comp_frames, g_stat_comp_triggered, g_comp_level);
        g_stat_comp_frames = g_stat_comp_triggered = 0;
        for (int& n : g_stat_cmds) n = 0;
        for (int& n : g_stat_src) n = 0;
        g_stat_peak = g_stat_lpf = g_stat_host_played = g_stat_host_missed = 0;
    }
    for (int i = 0; i < SPF; i++) mem_w32(surround_addr + 4 * i, (uint32_t)g_surround[i]);
    for (int i = 0; i < SPF; i++) {
        int32_t l = std::clamp(g_left[i], -32767, 32767), r = std::clamp(g_right[i], -32767, 32767);
        mem_w16(lr_addr + 4 * i, (uint16_t)r);       // interleaved R, L
        mem_w16(lr_addr + 4 * i + 2, (uint16_t)l);
    }
    if (!g_host_on) {
        for (HostBlock& b : g_host_blocks) b.addr = ~0u;
    } else {
        // The groups' volumes, and the aux returns' weighted by what each group sent lately
        // (a reverb tail outlasts the sound that fed it by a second or two).
        int32_t ret_gain[BUSES] = {32768, 32768};
        if (g_groups_on)
            for (int bus = 0; bus < BUSES; bus++) {
                double sum = 0, weighted = 0;
                for (int k = 0; k < kAudioGroups; k++) {
                    double& avg = g_send_avg[bus][k];
                    avg = avg * 0.9967 + g_send_frame[bus][k];
                    g_send_frame[bus][k] = 0;
                    sum += avg;
                    weighted += avg * g_gain_q15[k];
                }
                if (sum > 0) ret_gain[bus] = (int32_t)std::lround(weighted / sum);
            }
        HostBlock& b = g_host_blocks[g_host_next++ % 4];
        b.addr = lr_addr;
        memcpy(b.console, phys_ptr(lr_addr), sizeof b.console);
        for (int i = 0; i < SPF; i++) {
            int32_t l = g_left[i] + g_enh_l[i], r = g_right[i] + g_enh_r[i];
            if (g_groups_on) {
                int64_t dl = 0, dr = 0;
                for (int bus = 0; bus < BUSES; bus++) {
                    dl += (int64_t)(ret_gain[bus] - 32768) * g_ret_l[bus][i];
                    dr += (int64_t)(ret_gain[bus] - 32768) * g_ret_r[bus][i];
                }
                for (int k = 0; k < kAudioGroups; k++) {
                    dl += (int64_t)(g_gain_q15[k] - 32768) * g_grp_l[k][i];
                    dr += (int64_t)(g_gain_q15[k] - 32768) * g_grp_r[k][i];
                }
                l += (int32_t)(dl >> 15);
                r += (int32_t)(dr >> 15);
            }
            l = std::clamp(l, -32767, 32767);
            r = std::clamp(r, -32767, 32767);
            b.enhanced[2 * i] = GCN_BSWAP16((uint16_t)r);
            b.enhanced[2 * i + 1] = GCN_BSWAP16((uint16_t)l);
        }
    }
}

}  // namespace

void ax_init(uint32_t ucode_hash) {
    g_compact_mixer = false;
    for (uint32_t h : kCompactMixerHashes)
        if (h == ucode_hash) g_compact_mixer = true;
    g_has_lpf = !g_compact_mixer;
    g_pb_words = g_has_lpf ? PB_WORDS : PB_LPF_ON;
    static const bool tables = (make_src_tables(), true);
    (void)tables;
    LOG(LOG_DSP, "AX: ucode %08X, mixer control %s", ucode_hash, g_compact_mixer ? "compact (2001)" : "a bit per output");
}

void ax_process_cmdlist(uint32_t addr, uint16_t size) {
    uint32_t pb_addr = 0;
    uint32_t p = addr, end = addr + size + 64;
    auto rd = [&]() { uint16_t v = mem_r16(p); p += 2; return v; };
    auto rd32 = [&]() { uint32_t hi = rd(); return (hi << 16) | rd(); };
    for (int guard = 0; guard < 256 && p < end; guard++) {
        uint16_t cmd = rd();
        if (cmd < 0x14) g_stat_cmds[cmd]++;
        switch (cmd) {
        case 0x00: setup(rd32()); break;
        case 0x01: { uint32_t a = rd32(); uint16_t vm = rd(), va = rd(), vb = rd(); download_and_mix(a, vm, va, vb); break; }
        case 0x02: pb_addr = rd32(); break;
        case 0x03:
            g_stat_voices = 0;
            g_enh_on = s_quality.get() == 1;
            g_groups_on = false;
            for (int k = 0; k < kAudioGroups; k++) {
                g_gain_q15[k] = g_gain_set[k].load(std::memory_order_relaxed);
                if (g_gain_q15[k] != 32768) g_groups_on = true;
            }
            g_host_on = g_enh_on || g_groups_on;
            process_pb_list(pb_addr);
            break;
        case 0x04: { uint32_t w = rd32(), r = rd32(); write_bufs(w, {g_auxa_l, g_auxa_r, g_auxa_s});
                     aux_return(BUS_A, [&] { add_bufs(r, {g_left, g_right, g_surround}); }); break; }
        case 0x05: { uint32_t w = rd32(), r = rd32(); write_bufs(w, {g_auxb_l, g_auxb_r, g_auxb_s});
                     aux_return(BUS_B, [&] { add_bufs(r, {g_left, g_right, g_surround}); }); break; }
        case 0x06: write_bufs(rd32(), {g_left, g_right, g_surround}); break;
        case 0x07: set_main_from(rd32(), false); break;
        case 0x08: p += 20; break;
        case 0x09: { uint32_t a = rd32(); aux_return(BUS_B, [&] { add_bufs(a, {g_left, g_right, g_surround}); }); break; }  // mix AuxB back in, nothing uploaded
        case 0x0A: case 0x0B: case 0x0C: break;
        case 0x0D: {  // continue in another command buffer: address, size
            uint32_t a = rd32();
            uint16_t sz = rd();
            p = a;
            end = a + sz + 64;
            break;
        }
        case 0x0E: { uint32_t s = rd32(), lr = rd32(); output(s, lr); break; }
        case 0x0F: return;
        case 0x10: {  // upload AuxB L/R, then download the CPU's version of them: add to main, keep as AuxB
            uint32_t up = rd32(), dl = rd32();
            write_bufs(up, {g_auxb_l, g_auxb_r});
            set_bufs(dl, {g_auxb_l, g_auxb_r});
            aux_return(BUS_B, [&] { for (int i = 0; i < SPF; i++) { g_left[i] += g_auxb_l[i]; g_right[i] += g_auxb_r[i]; } });
            break;
        }
        case 0x11: set_main_from(rd32(), true); break;
        case 0x12: {  // the compressor; not in the compact (2001) build
            uint16_t threshold = rd(), frames = rd();
            uint32_t table = rd32();
            if (!g_compact_mixer) compressor(threshold, frames, table);
            break;
        }
        case 0x13: {  // upload AuxA L/R/S and AuxB S; download and add main L, main R, AuxB L, AuxB R
            uint32_t auxa_up = rd32(), auxb_s_up = rd32(), main_l = rd32(), main_r = rd32(), auxb_l = rd32(), auxb_r = rd32();
            write_bufs(auxa_up, {g_auxa_l, g_auxa_r, g_auxa_s});
            write_bufs(auxb_s_up, {g_auxb_s});
            // main L and R come back from AuxA's processing.
            aux_return(BUS_A, [&] { add_bufs(main_l, {g_left}); add_bufs(main_r, {g_right}); });
            add_bufs(auxb_l, {g_auxb_l});
            add_bufs(auxb_r, {g_auxb_r});
            break;
        }
        default: {
            // Say so once, with the list itself, so a command this parser does not know
            // (or whose length it has wrong) can be identified.
            static int reported;
            if (reported++ < 2) {
                std::string words;
                for (uint32_t q = addr; q < addr + 2 * size && q < addr + 128; q += 2) {
                    char b[8]; snprintf(b, sizeof b, "%04X ", mem_r16(q)); words += b;
                }
                LOG(LOG_DSP, "AX: unknown command %04X at +%X in list %08X (%u words): %s", cmd, (unsigned)(p - 2 - addr), addr, size, words.c_str());
            }
            return;
        }
        }
    }
}

const int16_t* ax_host_block(uint32_t addr, uint32_t frames) {
    if (!g_host_on || frames != SPF) return nullptr;
    // Newest first: a guest that double-buffers leaves an older block at the same address.
    for (unsigned k = 1; k <= 4; k++) {
        const HostBlock& b = g_host_blocks[(g_host_next - k) % 4];
        if (((b.addr ^ addr) & 0x01FFFFFF) == 0 && !memcmp(phys_ptr(addr), b.console, sizeof b.console)) {
            g_stat_host_played++;
            return (const int16_t*)b.enhanced;
        }
    }
    g_stat_host_missed++;
    return nullptr;
}

void ax_set_voice_classifier(AxVoiceClassifier fn) { g_classifier = fn; }
bool ax_has_voice_classifier() { return g_classifier != nullptr; }
void audio_set_group_volume(int group, float v) {
    if (group < 0 || group >= kAudioGroups) return;
    g_gain_set[group] = (int32_t)std::lround(std::clamp(v, 0.0f, 1.0f) * 32768);
}
int32_t audio_group_gain_q15(int group) {
    return group >= 0 && group < kAudioGroups ? g_gain_set[group].load(std::memory_order_relaxed) : 32768;
}
