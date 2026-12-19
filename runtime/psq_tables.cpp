// Paired-single quantised loads and stores: the scale tables the inline psq_load and
// psq_store in recomp.h read. On their own, so tests/psq_test.cpp links the real ones.
#include "recomp.h"

// The scale factors of a GQR's six-bit signed scale field, by the field's raw value, for
// the inline psq_load and psq_store in recomp.h. Powers of two, so doubling and halving
// from 1 makes them exactly (as ldexpf did, when it was called per element).
struct PsqScales {
    float dequant[64], quant[64];
    constexpr PsqScales() : dequant(), quant() {
        for (int raw = 0; raw < 64; raw++) {
            const int n = raw & 0x20 ? raw - 64 : raw;
            float up = 1.0f, down = 1.0f;
            for (int i = 0; i < (n < 0 ? -n : n); i++) { up *= 2.0f; down *= 0.5f; }
            quant[raw] = n < 0 ? down : up;    // 2^n
            dequant[raw] = n < 0 ? up : down;  // 2^-n
        }
    }
};
static constexpr PsqScales kPsqScales;
extern "C" const float g_psq_dequant_scale[64] = {
#define S(i) kPsqScales.dequant[i]
#define S8(i) S(i), S(i + 1), S(i + 2), S(i + 3), S(i + 4), S(i + 5), S(i + 6), S(i + 7)
    S8(0), S8(8), S8(16), S8(24), S8(32), S8(40), S8(48), S8(56)};
#undef S
#define S(i) kPsqScales.quant[i]
extern "C" const float g_psq_quant_scale[64] = {S8(0), S8(8), S8(16), S8(24), S8(32), S8(40), S8(48), S8(56)};
#undef S
#undef S8
