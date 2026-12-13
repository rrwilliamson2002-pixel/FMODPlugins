// ---------------------------------------------------------------------------
// Formant Filter - FMOD DSP plugin
//
// Copyright (c) <YEAR> <YOUR NAME>. All rights reserved.
// (Replace with your chosen licence, e.g. MIT, if you want others to reuse it.)
//
// Third-party notes:
//  - Filter coefficient formulas follow the public "Audio EQ Cookbook" by
//    Robert Bristow-Johnson.
//  - Requires the FMOD Core API, used under FMOD's own licence terms.
//
// Signal flow (per channel):
//   input -> band-pass (vowel 1) * vowelGain1 --+
//   input -> band-pass (vowel 2) * vowelGain2 --+--> sum -> soft clip -> output
//   input -> LR4 low-pass  * lowLevel  ---------+
//   input -> LR4 high-pass * highLevel ---------+
// ---------------------------------------------------------------------------

#include "fmod.h"
#ifndef F_CALLBACK
    #define F_CALLBACK F_CALL
#endif
#include "fmod_dsp.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <new>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    #include <xmmintrin.h>
    #define KHS_HAS_X86_FLUSH 1
#endif

static constexpr int   kMaxChannels     = 8;
static constexpr int   kChunkSize       = 32;      // samples between coefficient refreshes
static constexpr float kPiF             = 3.14159265358979323846f;
static constexpr float kParamGlideTime  = 0.005f;  // seconds
static constexpr float kLowSplitHz      = 180.0f;
static constexpr float kHighSplitHz     = 3200.0f;
static constexpr float kButterworthQ    = 0.70710678f;
static constexpr float kVowelGain1      = 1.0f;
static constexpr float kVowelGain2      = 0.7f;
static constexpr float kDryBandLevel    = 0.65f;

enum ParamId {
    kParamFormant1 = 0,
    kParamFormant2,
    kParamResonance,
    kParamLows,
    kParamHighs,
    kParamCount
};

// ---------------------------------------------------------------------------
// Denormal protection for the duration of one process call.
// ---------------------------------------------------------------------------
struct DenormalGuard {
#if defined(KHS_HAS_X86_FLUSH)
    unsigned int prevMode;
    DenormalGuard() : prevMode(_mm_getcsr()) { _mm_setcsr(prevMode | 0x8040u); }
    ~DenormalGuard() { _mm_setcsr(prevMode); }
#elif defined(__aarch64__) && (defined(__GNUC__) || defined(__clang__))
    uint64_t prevMode;
    DenormalGuard() {
        asm volatile("mrs %0, fpcr" : "=r"(prevMode));
        uint64_t m = prevMode | (1ull << 24);
        asm volatile("msr fpcr, %0" : : "r"(m));
    }
    ~DenormalGuard() { asm volatile("msr fpcr, %0" : : "r"(prevMode)); }
#else
    DenormalGuard() {}
#endif
};

static inline void zeroIfTiny(float& v) {
    if (std::fabs(v) < 1e-15f) v = 0.0f;
}

// ---------------------------------------------------------------------------
// Second-order section (transposed direct form II)
// ---------------------------------------------------------------------------
struct SosCoeffs {
    float ff0 = 1.0f, ff1 = 0.0f, ff2 = 0.0f;   // feed-forward
    float fb1 = 0.0f, fb2 = 0.0f;               // feedback

    static float limitFreq(float hz, float fs) {
        return std::min(std::max(hz, 10.0f), fs * 0.45f);
    }

    void makeBandPass(float hz, float q, float fs) {
        hz = limitFreq(hz, fs);
        q  = std::max(q, 0.1f);
        const float omega = 2.0f * kPiF * hz / fs;
        const float cs    = std::cos(omega);
        const float al    = std::sin(omega) / (2.0f * q);
        const float norm  = 1.0f / (1.0f + al);
        ff0 =  al * norm;
        ff1 =  0.0f;
        ff2 = -al * norm;
        fb1 = -2.0f * cs * norm;
        fb2 = (1.0f - al) * norm;
    }

    void makeLowPass(float hz, float q, float fs) {
        hz = limitFreq(hz, fs);
        const float omega = 2.0f * kPiF * hz / fs;
        const float cs    = std::cos(omega);
        const float al    = std::sin(omega) / (2.0f * q);
        const float norm  = 1.0f / (1.0f + al);
        ff1 = (1.0f - cs) * norm;
        ff0 = ff1 * 0.5f;
        ff2 = ff0;
        fb1 = -2.0f * cs * norm;
        fb2 = (1.0f - al) * norm;
    }

    void makeHighPass(float hz, float q, float fs) {
        hz = limitFreq(hz, fs);
        const float omega = 2.0f * kPiF * hz / fs;
        const float cs    = std::cos(omega);
        const float al    = std::sin(omega) / (2.0f * q);
        const float norm  = 1.0f / (1.0f + al);
        ff0 =  (1.0f + cs) * 0.5f * norm;
        ff1 = -(1.0f + cs) * norm;
        ff2 =  ff0;
        fb1 = -2.0f * cs * norm;
        fb2 = (1.0f - al) * norm;
    }
};

struct SosMemory {
    float d1[kMaxChannels] = { 0.0f };
    float d2[kMaxChannels] = { 0.0f };
    void clear() {
        std::memset(d1, 0, sizeof(d1));
        std::memset(d2, 0, sizeof(d2));
    }
};

static inline float runSection(const SosCoeffs& c, float& d1, float& d2, float x) {
    const float y = c.ff0 * x + d1;
    d1 = c.ff1 * x - c.fb1 * y + d2;
    d2 = c.ff2 * x - c.fb2 * y;
    return y;
}

// Transparent below 0.8, smoothly saturating above.
static inline float softClip(float x) {
    constexpr float knee = 0.8f, span = 0.2f;
    const float mag = std::fabs(x);
    if (mag <= knee) return x;
    const float shaped = knee + span * std::tanh((mag - knee) / span);
    return x < 0.0f ? -shaped : shaped;
}

// ---------------------------------------------------------------------------
// Per-instance processor state
// ---------------------------------------------------------------------------
class FormantProcessor {
public:
    // Written by the control thread, read by the mixer thread
    std::atomic<float> goalF1{ 730.0f };
    std::atomic<float> goalF2{ 1090.0f };
    std::atomic<float> goalQ{ 6.0f };
    std::atomic<bool>  passLows{ true };
    std::atomic<bool>  passHighs{ true };

    // Mixer thread only
    float liveF1 = 730.0f;
    float liveF2 = 1090.0f;
    float liveQ  = 6.0f;

    int   cachedRate = 0;
    float glideCoef  = 0.1f;
    bool  needFormantRefresh = true;
    bool  needSplitRefresh   = true;

    SosCoeffs coefForm1, coefForm2, coefLow, coefHigh;
    SosMemory memForm1, memForm2, memLowA, memLowB, memHighA, memHighB;

    void clearAll() {
        memForm1.clear(); memForm2.clear();
        memLowA.clear();  memLowB.clear();
        memHighA.clear(); memHighB.clear();
        liveF1 = goalF1.load(std::memory_order_relaxed);
        liveF2 = goalF2.load(std::memory_order_relaxed);
        liveQ  = goalQ.load(std::memory_order_relaxed);
        needFormantRefresh = true;
        needSplitRefresh   = true;
    }
};

static FMOD_DSP_PARAMETER_DESC descF1, descF2, descQ, descLows, descHighs;
static FMOD_DSP_PARAMETER_DESC* descTable[kParamCount] = {
    &descF1, &descF2, &descQ, &descLows, &descHighs
};

// ---------------------------------------------------------------------------
// FMOD callbacks
// ---------------------------------------------------------------------------
FMOD_RESULT F_CALLBACK PluginCreate(FMOD_DSP_STATE* ds) {
    void* block = FMOD_DSP_ALLOC(ds, sizeof(FormantProcessor));
    if (!block) return FMOD_ERR_MEMORY;
    ds->plugindata = new (block) FormantProcessor();
    return FMOD_OK;
}

FMOD_RESULT F_CALLBACK PluginRelease(FMOD_DSP_STATE* ds) {
    auto* self = static_cast<FormantProcessor*>(ds->plugindata);
    if (self) {
        self->~FormantProcessor();
        FMOD_DSP_FREE(ds, self);
        ds->plugindata = nullptr;
    }
    return FMOD_OK;
}

FMOD_RESULT F_CALLBACK PluginReset(FMOD_DSP_STATE* ds) {
    auto* self = static_cast<FormantProcessor*>(ds->plugindata);
    if (self) self->clearAll();
    return FMOD_OK;
}

FMOD_RESULT F_CALLBACK PluginSetFloat(FMOD_DSP_STATE* ds, int idx, float v) {
    auto* self = static_cast<FormantProcessor*>(ds->plugindata);
    switch (idx) {
        case kParamFormant1:   self->goalF1.store(v, std::memory_order_relaxed); return FMOD_OK;
        case kParamFormant2:   self->goalF2.store(v, std::memory_order_relaxed); return FMOD_OK;
        case kParamResonance:  self->goalQ.store(v,  std::memory_order_relaxed); return FMOD_OK;
    }
    return FMOD_ERR_INVALID_PARAM;
}

FMOD_RESULT F_CALLBACK PluginGetFloat(FMOD_DSP_STATE* ds, int idx, float* out, char*) {
    auto* self = static_cast<FormantProcessor*>(ds->plugindata);
    switch (idx) {
        case kParamFormant1:   *out = self->goalF1.load(std::memory_order_relaxed); return FMOD_OK;
        case kParamFormant2:   *out = self->goalF2.load(std::memory_order_relaxed); return FMOD_OK;
        case kParamResonance:  *out = self->goalQ.load(std::memory_order_relaxed);  return FMOD_OK;
    }
    return FMOD_ERR_INVALID_PARAM;
}

FMOD_RESULT F_CALLBACK PluginSetBool(FMOD_DSP_STATE* ds, int idx, FMOD_BOOL v) {
    auto* self = static_cast<FormantProcessor*>(ds->plugindata);
    switch (idx) {
        case kParamLows:   self->passLows.store(v != 0, std::memory_order_relaxed);  return FMOD_OK;
        case kParamHighs:  self->passHighs.store(v != 0, std::memory_order_relaxed); return FMOD_OK;
    }
    return FMOD_ERR_INVALID_PARAM;
}

FMOD_RESULT F_CALLBACK PluginGetBool(FMOD_DSP_STATE* ds, int idx, FMOD_BOOL* out, char*) {
    auto* self = static_cast<FormantProcessor*>(ds->plugindata);
    switch (idx) {
        case kParamLows:   *out = self->passLows.load(std::memory_order_relaxed)  ? 1 : 0; return FMOD_OK;
        case kParamHighs:  *out = self->passHighs.load(std::memory_order_relaxed) ? 1 : 0; return FMOD_OK;
    }
    return FMOD_ERR_INVALID_PARAM;
}

FMOD_RESULT F_CALLBACK PluginProcess(
    FMOD_DSP_STATE* ds,
    unsigned int frameCount,
    const FMOD_DSP_BUFFER_ARRAY* inArray,
    FMOD_DSP_BUFFER_ARRAY* outArray,
    FMOD_BOOL upstreamIdle,
    FMOD_DSP_PROCESS_OPERATION operation)
{
    auto* self = static_cast<FormantProcessor*>(ds->plugindata);

    if (operation == FMOD_DSP_PROCESS_QUERY) {
        if (outArray && inArray) {
            outArray[0].buffernumchannels[0] = inArray[0].buffernumchannels[0];
            outArray[0].speakermode          = inArray[0].speakermode;
        }
        if (upstreamIdle) {
            self->clearAll();
            return FMOD_ERR_DSP_DONTPROCESS;
        }
        return FMOD_OK;
    }

    if (operation != FMOD_DSP_PROCESS_PERFORM) return FMOD_OK;
    if (!inArray || !outArray) return FMOD_ERR_INVALID_PARAM;

    const int numCh = inArray[0].buffernumchannels[0];
    if (numCh <= 0 || frameCount == 0) return FMOD_OK;
    const int usedCh = std::min(numCh, kMaxChannels);
    const float* src = inArray[0].buffers[0];
    float*       dst = outArray[0].buffers[0];

    DenormalGuard guard;

    int rateInt = 48000;
    FMOD_DSP_GETSAMPLERATE(ds, &rateInt);
    if (rateInt <= 0) rateInt = 48000;
    const float fs = static_cast<float>(rateInt);

    if (rateInt != self->cachedRate) {
        self->cachedRate = rateInt;
        self->needSplitRefresh   = true;
        self->needFormantRefresh = true;
        self->glideCoef = 1.0f - std::exp(-static_cast<float>(kChunkSize) / (kParamGlideTime * fs));
    }

    if (self->needSplitRefresh) {
        self->coefLow.makeLowPass(kLowSplitHz, kButterworthQ, fs);
        self->coefHigh.makeHighPass(kHighSplitHz, kButterworthQ, fs);
        self->needSplitRefresh = false;
    }

    const float lowLevel  = self->passLows.load(std::memory_order_relaxed)  ? kDryBandLevel : 0.0f;
    const float highLevel = self->passHighs.load(std::memory_order_relaxed) ? kDryBandLevel : 0.0f;

    const float goalF1 = self->goalF1.load(std::memory_order_relaxed);
    const float goalF2 = self->goalF2.load(std::memory_order_relaxed);
    const float goalQ  = self->goalQ.load(std::memory_order_relaxed);

    const SosCoeffs low  = self->coefLow;
    const SosCoeffs high = self->coefHigh;

    auto glideToward = [](float& value, float goal, float k, float snapDist) {
        const float diff = goal - value;
        if (std::fabs(diff) <= snapDist) value = goal; else value += diff * k;
    };

    for (unsigned int base = 0; base < frameCount; base += kChunkSize) {
        const unsigned int count = std::min<unsigned int>(kChunkSize, frameCount - base);

        const float prevF1 = self->liveF1, prevF2 = self->liveF2, prevQ = self->liveQ;
        glideToward(self->liveF1, goalF1, self->glideCoef, 0.05f);
        glideToward(self->liveF2, goalF2, self->glideCoef, 0.05f);
        glideToward(self->liveQ,  goalQ,  self->glideCoef, 0.005f);
        const bool moved = self->liveF1 != prevF1 || self->liveF2 != prevF2 || self->liveQ != prevQ;

        if (moved || self->needFormantRefresh) {
            self->coefForm1.makeBandPass(self->liveF1, self->liveQ, fs);
            self->coefForm2.makeBandPass(self->liveF2, self->liveQ, fs);
            self->needFormantRefresh = false;
        }

        const SosCoeffs form1 = self->coefForm1;
        const SosCoeffs form2 = self->coefForm2;

        for (int ch = 0; ch < usedCh; ++ch) {
            float f1a = self->memForm1.d1[ch], f1b = self->memForm1.d2[ch];
            float f2a = self->memForm2.d1[ch], f2b = self->memForm2.d2[ch];
            float laA = self->memLowA.d1[ch],  laB = self->memLowA.d2[ch];
            float lbA = self->memLowB.d1[ch],  lbB = self->memLowB.d2[ch];
            float haA = self->memHighA.d1[ch], haB = self->memHighA.d2[ch];
            float hbA = self->memHighB.d1[ch], hbB = self->memHighB.d2[ch];

            for (unsigned int i = 0; i < count; ++i) {
                const size_t pos = static_cast<size_t>(base + i) * numCh + ch;
                const float x = src[pos];

                const float v1 = runSection(form1, f1a, f1b, x);
                const float v2 = runSection(form2, f2a, f2b, x);

                const float lo = runSection(low,  lbA, lbB, runSection(low,  laA, laB, x));
                const float hi = runSection(high, hbA, hbB, runSection(high, haA, haB, x));

                dst[pos] = softClip(v1 * kVowelGain1 + v2 * kVowelGain2 + lo * lowLevel + hi * highLevel);
            }

            zeroIfTiny(f1a); zeroIfTiny(f1b); zeroIfTiny(f2a); zeroIfTiny(f2b);
            zeroIfTiny(laA); zeroIfTiny(laB); zeroIfTiny(lbA); zeroIfTiny(lbB);
            zeroIfTiny(haA); zeroIfTiny(haB); zeroIfTiny(hbA); zeroIfTiny(hbB);

            self->memForm1.d1[ch] = f1a; self->memForm1.d2[ch] = f1b;
            self->memForm2.d1[ch] = f2a; self->memForm2.d2[ch] = f2b;
            self->memLowA.d1[ch]  = laA; self->memLowA.d2[ch]  = laB;
            self->memLowB.d1[ch]  = lbA; self->memLowB.d2[ch]  = lbB;
            self->memHighA.d1[ch] = haA; self->memHighA.d2[ch] = haB;
            self->memHighB.d1[ch] = hbA; self->memHighB.d2[ch] = hbB;
        }
    }

    // Pass through any channels beyond the supported maximum
    if (numCh > usedCh && src != dst) {
        for (int ch = usedCh; ch < numCh; ++ch)
            for (unsigned int i = 0; i < frameCount; ++i)
                dst[static_cast<size_t>(i) * numCh + ch] = src[static_cast<size_t>(i) * numCh + ch];
    }

    return FMOD_OK;
}

// ---------------------------------------------------------------------------
// Plugin descriptor
// ---------------------------------------------------------------------------
static FMOD_DSP_DESCRIPTION pluginDescription = {
    FMOD_PLUGIN_SDK_VERSION,
    "RW Systems Formant Filter",   // must match the name in the Studio .js file
    0x00010000,
    1,                      // input buffers
    1,                      // output buffers
    PluginCreate,
    PluginRelease,
    PluginReset,
    nullptr,                // read
    PluginProcess,
    nullptr,                // setposition
    kParamCount,
    descTable,
    PluginSetFloat,
    nullptr,                // set int
    PluginSetBool,
    nullptr,                // set data
    PluginGetFloat,
    nullptr,                // get int
    PluginGetBool,
    nullptr,                // get data
    nullptr,                // shouldiprocess
    nullptr,                // userdata
    nullptr,                // sys_register
    nullptr,                // sys_deregister
    nullptr                 // sys_mix
};

extern "C" {
F_EXPORT FMOD_DSP_DESCRIPTION* F_CALL FMODGetDSPDescription() {
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descF1,    "formant1", "Hz", "First Formant Frequency",  200.0f,  900.0f,  730.0f);
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descF2,    "formant2", "Hz", "Second Formant Frequency", 500.0f, 2500.0f, 1090.0f);
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descQ,     "q",        "",   "Formant Resonance (Q)",      2.0f,   16.0f,    6.0f);
    FMOD_DSP_INIT_PARAMDESC_BOOL (descLows,  "lows",     "",   "Pass Dry Low Frequencies",  true,  nullptr);
    FMOD_DSP_INIT_PARAMDESC_BOOL (descHighs, "highs",    "",   "Pass Dry High Frequencies", true,  nullptr);
    return &pluginDescription;
}
}
