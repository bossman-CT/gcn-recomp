#pragma once
#include <cstdint>

// ucode_hash is dsp_hle.cpp's fingerprint of the booted ucode; it picks the PB format.
void ax_init(uint32_t ucode_hash);
void ax_process_cmdlist(uint32_t addr, uint16_t size);
// What the AI DMA should play for the block at addr instead of guest memory, big endian
// like it: the enhanced mix (Audio > Quality), where the AX output wrote one there and the
// guest has not changed the block since. Null otherwise: play what memory holds.
const int16_t* ax_host_block(uint32_t addr, uint32_t frames);

// ---- Sound groups: separate volumes for music, effects and voices ----
// A game that knows which of its voices are music, effects and speech registers a
// classifier; the menu then shows a volume for each group (overlay_pages.cpp). The volumes
// change only what the device plays: like Enhanced, the AX output keeps a host copy of
// each block (ax_host_block), and guest memory keeps the console's mix, so replays and
// netplay are unaffected. The DVD audio stream, where a game uses one, is music. Without a
// classifier every AX voice is in Effects.
enum AudioGroup : int { kGroupEffects = 0, kGroupMusic = 1, kGroupVoices = 2, kAudioGroups = 3 };
// A voice as the classifier sees it, from its PB at the start of an audio frame.
struct AxVoiceInfo {
    uint32_t pb_addr;       // the PB's address, as the command list gave it
    uint16_t format;        // 0x00 4-bit ADPCM (addresses in nibbles), 0x0A PCM16, 0x19 PCM8 (in samples)
    bool stream, looping;   // the PB's stream and loop flags
    uint32_t cur, loop, end;  // sample addresses in ARAM, in the format's units
    uint32_t ratio;         // pitch, 16.16
    uint16_t mixer_control;
    uint16_t send[9];       // output volumes: L, R, AuxA L/R, AuxB L/R, AuxB S, S, AuxA S
};
// Returns an AudioGroup. Called for every running voice once a millisecond while a
// group's volume is below 100%, on the thread that runs the DSP: keep it cheap.
using AxVoiceClassifier = int (*)(const AxVoiceInfo& voice);
void ax_set_voice_classifier(AxVoiceClassifier fn);
bool ax_has_voice_classifier();
// 0 to 1, from the menu (any thread); and as a Q15 gain, 32768 for 1.
void audio_set_group_volume(int group, float v);
int32_t audio_group_gain_q15(int group);
