// ---------------------------------------------------------------------------
// RW Systems Frequency Shifter - FMOD DSP plugin
//
// Single-sideband frequency shifter (NOT a pitch shifter: every partial moves
// by the same number of Hz, so harmonic sounds become inharmonic).
//
//   shift  -5000 .. +5000 Hz, default 0
//
// Method:
//   1. A pair of all-pass chains (Olli Niemitalo's IIR Hilbert design) produces
//      two copies of the input that are 90 degrees apart over the whole band.
//   2. Those are multiplied by a cos/sin oscillator and combined:
//          out = I*cos(phase) + Q*sin(phase)
//
// Artifact control (input high-pass, 4th-order Butterworth):
//   - Always on at 30 Hz. The Hilbert pair cannot separate sidebands near DC, so
//     DC / sub-20 Hz content would otherwise come out as a pure tone at the shift
//     frequency (a "singing bowl" that slides when the shift is automated).
//   - For NEGATIVE shifts the cutoff tracks |shift| (+30 Hz). Content below that
//     would cross 0 Hz and reflect back up as a mirrored image (bass turning into
//     bright harmonics), so it is removed instead.
//
// Automation safety:
//   - The shift value is smoothed per sample (10 ms), so stepped automation
//     from Studio or the game never produces zipper noise.
//   - The oscillator is a phase ACCUMULATOR (double precision), so the phase is
//     continuous when the frequency changes or crosses 0 Hz / changes sign.
//
// Notes:
//   - No latency is reported; the all-pass pair has no linear-phase delay.
//   - Content shifted past Nyquist (or below 0 Hz) wraps/aliases, as in any
//     frequency shifter.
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
#include <cstring>
#include <new>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <xmmintrin.h>
#define RW_HAS_X86_FLUSH 1
#endif

static constexpr int    kMaxChannels = 8;
static constexpr int    kSections = 4;
static constexpr float  kMaxShiftHz = 5000.0f;
static constexpr float  kGlideTime = 0.010f;   // seconds
static constexpr float  kMinHighpassHz = 30.0f;
static constexpr int    kCoefChunk = 32;      // samples between high-pass updates
static constexpr double kTwoPi = 6.283185307179586476925286766559;

enum ParamId { kParamShift = 0, kParamCount };

struct DenormalGuard {
#if defined(RW_HAS_X86_FLUSH)
    unsigned int prevMode;
    DenormalGuard() : prevMode(_mm_getcsr()) { _mm_setcsr(prevMode | 0x8040u); }
    ~DenormalGuard() { _mm_setcsr(prevMode); }
#else
    DenormalGuard() {}
#endif
};

// Niemitalo IIR Hilbert transformer: squared all-pass coefficients
static const double kCoefI[kSections] = {
    0.6923878 * 0.6923878,
    0.9360654322959 * 0.9360654322959,
    0.9882295226860 * 0.9882295226860,
    0.9987488452737 * 0.9987488452737
};
static const double kCoefQ[kSections] = {
    0.4021921162426 * 0.4021921162426,
    0.8561710882420 * 0.8561710882420,
    0.9722909545651 * 0.9722909545651,
    0.9952884791278 * 0.9952884791278
};

// y[n] = c*(x[n] + y[n-2]) - x[n-2]
struct AllpassState {
    double x1 = 0, x2 = 0, y1 = 0, y2 = 0;
};

static inline double runAllpass(AllpassState& s, double c, double x) {
    const double y = c * (x + s.y2) - s.x2;
    s.x2 = s.x1; s.x1 = x;
    s.y2 = s.y1; s.y1 = y;
    return y;
}

struct Biquad {
    double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;

    void makeHighpass(double hz, double q, double fs) {
        hz = std::min(std::max(hz, 5.0), fs * 0.45);
        const double w = kTwoPi * hz / fs;
        const double cs = std::cos(w);
        const double al = std::sin(w) / (2.0 * q);
        const double n = 1.0 / (1.0 + al);
        b0 = (1.0 + cs) * 0.5 * n;
        b1 = -(1.0 + cs) * n;
        b2 = b0;
        a1 = -2.0 * cs * n;
        a2 = (1.0 - al) * n;
    }
};

struct BiquadState { double z1 = 0, z2 = 0; };

static inline double runBiquad(const Biquad& c, BiquadState& s, double x) {
    const double y = c.b0 * x + s.z1;      // transposed direct form II
    s.z1 = c.b1 * x - c.a1 * y + s.z2;
    s.z2 = c.b2 * x - c.a2 * y;
    return y;
}

static constexpr double kButterQ1 = 0.5411961001461970;   // 4th-order Butterworth
static constexpr double kButterQ2 = 1.3065629648763766;

struct ChannelState {
    BiquadState  hp1, hp2;
    AllpassState pathI[kSections];
    AllpassState pathQ[kSections];
    double       delayedI = 0.0;   // the I path is delayed by one sample
};

// ---------------------------------------------------------------------------
class ShifterProcessor {
public:
    std::atomic<float> goalShift{ 0.0f };   // written by control thread

    // Mixer thread only
    ChannelState ch[kMaxChannels];
    double phase = 0.0;
    float  curShift = 0.0f;
    bool   needInit = true;
    Biquad hpA, hpB;                 // shared coefficients, per-channel state

    void clearAll() {
        for (auto& c : ch) c = ChannelState();
        phase = 0.0;
        needInit = true;
    }
};

static FMOD_DSP_PARAMETER_DESC descShift;
static FMOD_DSP_PARAMETER_DESC* descTable[kParamCount] = { &descShift };

// ---------------------------------------------------------------------------
// FMOD callbacks
// ---------------------------------------------------------------------------
FMOD_RESULT F_CALLBACK PluginCreate(FMOD_DSP_STATE* ds) {
    void* block = FMOD_DSP_ALLOC(ds, sizeof(ShifterProcessor));
    if (!block) return FMOD_ERR_MEMORY;
    ds->plugindata = new (block) ShifterProcessor();
    return FMOD_OK;
}

FMOD_RESULT F_CALLBACK PluginRelease(FMOD_DSP_STATE* ds) {
    auto* self = static_cast<ShifterProcessor*>(ds->plugindata);
    if (self) {
        self->~ShifterProcessor();
        FMOD_DSP_FREE(ds, self);
        ds->plugindata = nullptr;
    }
    return FMOD_OK;
}

FMOD_RESULT F_CALLBACK PluginReset(FMOD_DSP_STATE* ds) {
    auto* self = static_cast<ShifterProcessor*>(ds->plugindata);
    if (self) self->clearAll();
    return FMOD_OK;
}

FMOD_RESULT F_CALLBACK PluginSetFloat(FMOD_DSP_STATE* ds, int idx, float v) {
    auto* self = static_cast<ShifterProcessor*>(ds->plugindata);
    if (idx == kParamShift) {
        self->goalShift.store(std::min(std::max(v, -kMaxShiftHz), kMaxShiftHz),
            std::memory_order_relaxed);
        return FMOD_OK;
    }
    return FMOD_ERR_INVALID_PARAM;
}

FMOD_RESULT F_CALLBACK PluginGetFloat(FMOD_DSP_STATE* ds, int idx, float* out, char*) {
    auto* self = static_cast<ShifterProcessor*>(ds->plugindata);
    if (idx == kParamShift) {
        *out = self->goalShift.load(std::memory_order_relaxed);
        return FMOD_OK;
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
    auto* self = static_cast<ShifterProcessor*>(ds->plugindata);

    if (operation == FMOD_DSP_PROCESS_QUERY) {
        if (outArray && inArray) {
            outArray[0].buffernumchannels[0] = inArray[0].buffernumchannels[0];
            outArray[0].speakermode = inArray[0].speakermode;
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
    float* dst = outArray[0].buffers[0];

    DenormalGuard guard;

    int rateInt = 48000;
    FMOD_DSP_GETSAMPLERATE(ds, &rateInt);
    if (rateInt <= 0) rateInt = 48000;
    const double fs = static_cast<double>(rateInt);

    const float goal = self->goalShift.load(std::memory_order_relaxed);
    if (self->needInit) {
        self->curShift = goal;
        self->needInit = false;
    }
    const float glide = 1.0f - std::exp(-1.0f / (kGlideTime * static_cast<float>(fs)));

    double phase = self->phase;

    for (unsigned int i = 0; i < frameCount; ++i) {
        self->curShift += (goal - self->curShift) * glide;

        phase += kTwoPi * static_cast<double>(self->curShift) / fs;
        if (phase > kTwoPi) phase -= kTwoPi;
        if (phase < -kTwoPi) phase += kTwoPi;

        if ((i % kCoefChunk) == 0) {
            float hpHz = kMinHighpassHz;
            if (self->curShift < 0.0f)
                hpHz = std::max(kMinHighpassHz, -self->curShift + kMinHighpassHz);
            self->hpA.makeHighpass(hpHz, kButterQ1, fs);
            self->hpB.makeHighpass(hpHz, kButterQ2, fs);
        }

        const double c = std::cos(phase);
        const double s = std::sin(phase);

        for (int k = 0; k < usedCh; ++k) {
            ChannelState& cs = self->ch[k];
            const size_t pos = static_cast<size_t>(i) * numCh + k;
            const double x = runBiquad(self->hpB, cs.hp2,
                runBiquad(self->hpA, cs.hp1, static_cast<double>(src[pos])));

            double vi = x, vq = x;
            for (int n = 0; n < kSections; ++n) {
                vi = runAllpass(cs.pathI[n], kCoefI[n], vi);
                vq = runAllpass(cs.pathQ[n], kCoefQ[n], vq);
            }
            const double iOut = cs.delayedI;   // I path delayed by one sample
            cs.delayedI = vi;

            dst[pos] = static_cast<float>(iOut * c + vq * s);
        }
    }
    self->phase = phase;

    // Flush tiny filter state so it can never become denormal
    for (int k = 0; k < usedCh; ++k) {
        ChannelState& cs = self->ch[k];
        BiquadState* bq[2] = { &cs.hp1, &cs.hp2 };
        for (auto* p : bq) {
            if (std::fabs(p->z1) < 1e-20) p->z1 = 0.0;
            if (std::fabs(p->z2) < 1e-20) p->z2 = 0.0;
        }
        for (int n = 0; n < kSections; ++n) {
            AllpassState* a[2] = { &cs.pathI[n], &cs.pathQ[n] };
            for (auto* p : a) {
                if (std::fabs(p->y1) < 1e-20) p->y1 = 0.0;
                if (std::fabs(p->y2) < 1e-20) p->y2 = 0.0;
            }
        }
    }

    // Pass through any channels beyond the supported maximum
    if (numCh > usedCh && src != dst) {
        for (int k = usedCh; k < numCh; ++k)
            for (unsigned int i = 0; i < frameCount; ++i)
                dst[static_cast<size_t>(i) * numCh + k] = src[static_cast<size_t>(i) * numCh + k];
    }

    return FMOD_OK;
}

// ---------------------------------------------------------------------------
// Plugin descriptor
// ---------------------------------------------------------------------------
static FMOD_DSP_DESCRIPTION pluginDescription = {
    FMOD_PLUGIN_SDK_VERSION,
    "RW Systems Frequency Shifter",   // must match the name in the Studio .plugin file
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
        FMOD_DSP_INIT_PARAMDESC_FLOAT(descShift, "shift", "Hz", "Frequency Shift", -5000.0f, 5000.0f, 0.0f);
        return &pluginDescription;
    }
}