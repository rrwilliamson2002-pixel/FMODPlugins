// ---------------------------------------------------------------------------
// RW Systems Upward Expander - FMOD DSP plugin
//
// Boosts the part of the signal that is ABOVE the threshold, so loud peaks get
// louder while everything below the threshold is left untouched. It is the
// mirror image of a compressor.
//
//   static curve (hard knee):   output dB = input dB                         (input <= threshold)
//                               output dB = input dB + (ratio - 1) * over     (input  > threshold)
//   where over = input dB - threshold dB, and the added gain is capped at Max Gain.
//
// Parameters:
//   threshold  dB   level above which expansion starts
//   ratio      :1   1 = off. 2 = every 1 dB above the threshold becomes 2 dB.
//   knee       dB   0 = hard knee, larger = smoother transition around the threshold
//   attack     ms   how fast the boost rises when the level goes above the threshold
//   release    ms   how fast the boost falls back when the level drops
//   maxgain    dB   upper limit on the boost (stops runaway gain)
//   gain       dB   output trim
//
// Design notes:
//   - Peak detector on the loudest channel, so all channels get the same gain
//     (stereo image is preserved, works with any channel count).
//   - The detector and gain smoothing run once per 4-sample chunk, with the gain
//     linearly ramped across the chunk. One log + one exp per chunk keeps CPU low.
//   - No lookahead, so no reported latency. Very fast transients are boosted
//     after the attack time; use a longer attack for gentler results.
//   - There is no limiter. Boosted peaks can exceed 0 dBFS, so keep Max Gain
//     reasonable and put a limiter after it if the output goes to a hard ceiling.
//
// NOTE: tested against a stand-in for the FMOD headers, not the real SDK. If
// the compiler complains about a macro or callback signature, check it against
// your installed fmod_dsp.h.
// ---------------------------------------------------------------------------

#include "fmod.h"
#ifndef F_CALLBACK
    #define F_CALLBACK F_CALL
#endif
#include "fmod_dsp.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <new>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    #include <xmmintrin.h>
    #define RW_HAS_X86_FLUSH 1
#endif

static constexpr int   kChunk           = 4;        // samples per control update
static constexpr float kDetectorRelease = 0.050f;   // seconds, peak detector decay
static constexpr float kOutGlideTime    = 0.010f;   // seconds, output trim smoothing
static constexpr float kDbPerNeper      = 8.685889638f;   // 20 / ln(10)
static constexpr float kNeperPerDb      = 0.1151292546f;  // ln(10) / 20

enum ParamId {
    kParamThreshold = 0,
    kParamRatio,
    kParamKnee,
    kParamAttack,
    kParamRelease,
    kParamMaxGain,
    kParamGain,
    kParamCount
};

struct DenormalGuard {
#if defined(RW_HAS_X86_FLUSH)
    unsigned int prevMode;
    DenormalGuard() : prevMode(_mm_getcsr()) { _mm_setcsr(prevMode | 0x8040u); }
    ~DenormalGuard() { _mm_setcsr(prevMode); }
#else
    DenormalGuard() {}
#endif
};

static inline float clampf(float v, float lo, float hi) { return std::min(std::max(v, lo), hi); }

// ---------------------------------------------------------------------------
class ExpanderProcessor {
public:
    // Written by the control thread, read by the mixer thread
    std::atomic<float> threshold{ -24.0f };
    std::atomic<float> ratio{ 1.5f };
    std::atomic<float> knee{ 6.0f };
    std::atomic<float> attackMs{ 5.0f };
    std::atomic<float> releaseMs{ 120.0f };
    std::atomic<float> maxGain{ 12.0f };
    std::atomic<float> outGain{ 0.0f };

    // Mixer thread only
    float env       = 0.0f;   // linear peak envelope
    float gainDb    = 0.0f;   // smoothed expansion gain (dB, >= 0)
    float lastTotal = 1.0f;   // linear gain applied at the end of the last chunk
    float outLin    = 1.0f;   // smoothed output trim (linear)
    bool  needInit  = true;

    void clearAll() {
        env = 0.0f;
        gainDb = 0.0f;
        lastTotal = 1.0f;
        needInit = true;
    }
};

static FMOD_DSP_PARAMETER_DESC descThreshold, descRatio, descKnee, descAttack,
                               descRelease, descMaxGain, descGain;
static FMOD_DSP_PARAMETER_DESC* descTable[kParamCount] = {
    &descThreshold, &descRatio, &descKnee, &descAttack, &descRelease, &descMaxGain, &descGain
};

// Gain (dB) to add for a level 'over' dB above the threshold
static inline float expansionGainDb(float over, float ratio, float knee, float maxGain) {
    const float slope = ratio - 1.0f;
    float g;
    if (knee <= 0.001f) {
        g = (over > 0.0f) ? slope * over : 0.0f;
    } else if (over <= -0.5f * knee) {
        g = 0.0f;
    } else if (over >= 0.5f * knee) {
        g = slope * over;
    } else {
        const float t = over + 0.5f * knee;           // quadratic soft knee
        g = slope * t * t / (2.0f * knee);
    }
    return std::min(g, maxGain);
}

// ---------------------------------------------------------------------------
// FMOD callbacks
// ---------------------------------------------------------------------------
FMOD_RESULT F_CALLBACK PluginCreate(FMOD_DSP_STATE* ds) {
    void* block = FMOD_DSP_ALLOC(ds, sizeof(ExpanderProcessor));
    if (!block) return FMOD_ERR_MEMORY;
    ds->plugindata = new (block) ExpanderProcessor();
    return FMOD_OK;
}

FMOD_RESULT F_CALLBACK PluginRelease(FMOD_DSP_STATE* ds) {
    auto* self = static_cast<ExpanderProcessor*>(ds->plugindata);
    if (self) {
        self->~ExpanderProcessor();
        FMOD_DSP_FREE(ds, self);
        ds->plugindata = nullptr;
    }
    return FMOD_OK;
}

FMOD_RESULT F_CALLBACK PluginReset(FMOD_DSP_STATE* ds) {
    auto* self = static_cast<ExpanderProcessor*>(ds->plugindata);
    if (self) self->clearAll();
    return FMOD_OK;
}

FMOD_RESULT F_CALLBACK PluginSetFloat(FMOD_DSP_STATE* ds, int idx, float v) {
    auto* self = static_cast<ExpanderProcessor*>(ds->plugindata);
    switch (idx) {
        case kParamThreshold: self->threshold.store(v, std::memory_order_relaxed); return FMOD_OK;
        case kParamRatio:     self->ratio.store(v,     std::memory_order_relaxed); return FMOD_OK;
        case kParamKnee:      self->knee.store(v,      std::memory_order_relaxed); return FMOD_OK;
        case kParamAttack:    self->attackMs.store(v,  std::memory_order_relaxed); return FMOD_OK;
        case kParamRelease:   self->releaseMs.store(v, std::memory_order_relaxed); return FMOD_OK;
        case kParamMaxGain:   self->maxGain.store(v,   std::memory_order_relaxed); return FMOD_OK;
        case kParamGain:      self->outGain.store(v,   std::memory_order_relaxed); return FMOD_OK;
    }
    return FMOD_ERR_INVALID_PARAM;
}

FMOD_RESULT F_CALLBACK PluginGetFloat(FMOD_DSP_STATE* ds, int idx, float* out, char*) {
    auto* self = static_cast<ExpanderProcessor*>(ds->plugindata);
    switch (idx) {
        case kParamThreshold: *out = self->threshold.load(std::memory_order_relaxed); return FMOD_OK;
        case kParamRatio:     *out = self->ratio.load(std::memory_order_relaxed);     return FMOD_OK;
        case kParamKnee:      *out = self->knee.load(std::memory_order_relaxed);      return FMOD_OK;
        case kParamAttack:    *out = self->attackMs.load(std::memory_order_relaxed);  return FMOD_OK;
        case kParamRelease:   *out = self->releaseMs.load(std::memory_order_relaxed); return FMOD_OK;
        case kParamMaxGain:   *out = self->maxGain.load(std::memory_order_relaxed);   return FMOD_OK;
        case kParamGain:      *out = self->outGain.load(std::memory_order_relaxed);   return FMOD_OK;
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
    auto* self = static_cast<ExpanderProcessor*>(ds->plugindata);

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
    const float* src = inArray[0].buffers[0];
    float*       dst = outArray[0].buffers[0];

    DenormalGuard guard;

    int rateInt = 48000;
    FMOD_DSP_GETSAMPLERATE(ds, &rateInt);
    if (rateInt <= 0) rateInt = 48000;
    const float fs = static_cast<float>(rateInt);

    // ---- parameters (sanitised) -------------------------------------------
    const float thr      = clampf(self->threshold.load(std::memory_order_relaxed), -80.0f, 0.0f);
    const float ratio    = clampf(self->ratio.load(std::memory_order_relaxed), 1.0f, 20.0f);
    const float knee     = clampf(self->knee.load(std::memory_order_relaxed), 0.0f, 48.0f);
    const float attackS  = clampf(self->attackMs.load(std::memory_order_relaxed), 0.5f, 500.0f) * 0.001f;
    const float releaseS = clampf(self->releaseMs.load(std::memory_order_relaxed), 5.0f, 5000.0f) * 0.001f;
    const float maxGain  = clampf(self->maxGain.load(std::memory_order_relaxed), 0.0f, 48.0f);
    const float outTrim  = std::exp(clampf(self->outGain.load(std::memory_order_relaxed), -48.0f, 24.0f) * kNeperPerDb);

    const float chunkSec  = static_cast<float>(kChunk) / fs;
    const float coefAtt   = std::exp(-chunkSec / attackS);
    const float coefRel   = std::exp(-chunkSec / releaseS);
    const float detDecay  = std::exp(-chunkSec / kDetectorRelease);
    const float outGlide  = 1.0f - std::exp(-chunkSec / kOutGlideTime);

    if (self->needInit) {
        self->outLin    = outTrim;
        self->lastTotal = outTrim;
        self->needInit  = false;
    }

    for (unsigned int base = 0; base < frameCount; base += kChunk) {
        const unsigned int count = std::min<unsigned int>(kChunk, frameCount - base);
        const size_t first = static_cast<size_t>(base) * numCh;
        const size_t total = static_cast<size_t>(count) * numCh;

        // loudest sample across all channels in this chunk
        float peak = 0.0f;
        for (size_t n = 0; n < total; ++n) peak = std::max(peak, std::fabs(src[first + n]));

        self->env = std::max(peak, self->env * detDecay);
        if (self->env < 1e-12f) self->env = 0.0f;

        // level -> desired expansion gain -> smoothed gain
        const float levelDb = (self->env > 1e-9f) ? kDbPerNeper * std::log(self->env) : -180.0f;
        const float desired = expansionGainDb(levelDb - thr, ratio, knee, maxGain);
        const float coef    = (desired > self->gainDb) ? coefAtt : coefRel;
        self->gainDb = desired + (self->gainDb - desired) * coef;

        self->outLin += (outTrim - self->outLin) * outGlide;
        const float target = std::exp(self->gainDb * kNeperPerDb) * self->outLin;

        // ramp the gain across the chunk (no zipper noise)
        float g = self->lastTotal;
        const float step = (target - g) / static_cast<float>(count);
        for (unsigned int i = 0; i < count; ++i) {
            g += step;
            const size_t pos = first + static_cast<size_t>(i) * numCh;
            for (int ch = 0; ch < numCh; ++ch) dst[pos + ch] = src[pos + ch] * g;
        }
        self->lastTotal = target;
    }

    return FMOD_OK;
}

// ---------------------------------------------------------------------------
// Plugin descriptor
// ---------------------------------------------------------------------------
static FMOD_DSP_DESCRIPTION pluginDescription = {
    FMOD_PLUGIN_SDK_VERSION,
    "RW Systems Upward Expander",   // must match the name in the Studio .plugin file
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
    nullptr,                // set bool
    nullptr,                // set data
    PluginGetFloat,
    nullptr,                // get int
    nullptr,                // get bool
    nullptr,                // get data
    nullptr,                // shouldiprocess
    nullptr,                // userdata
    nullptr,                // sys_register
    nullptr,                // sys_deregister
    nullptr                 // sys_mix
};

extern "C" {
F_EXPORT FMOD_DSP_DESCRIPTION* F_CALL FMODGetDSPDescription() {
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descThreshold, "threshold", "dB", "Threshold",              -60.0f,   0.0f, -24.0f);
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descRatio,     "ratio",     ":1", "Expansion Ratio",          1.0f,   8.0f,   1.5f);
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descKnee,      "knee",      "dB", "Knee Width",               0.0f,  24.0f,   6.0f);
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descAttack,    "attack",    "ms", "Attack Time",              0.5f, 100.0f,   5.0f);
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descRelease,   "release",   "ms", "Release Time",            10.0f,1000.0f, 120.0f);
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descMaxGain,   "maxgain",   "dB", "Maximum Boost",            0.0f,  24.0f,  12.0f);
    FMOD_DSP_INIT_PARAMDESC_FLOAT(descGain,      "gain",      "dB", "Output Gain",            -24.0f,  24.0f,   0.0f);
    return &pluginDescription;
}
}
