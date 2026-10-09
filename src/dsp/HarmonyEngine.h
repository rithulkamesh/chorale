#pragma once

#include "KeyEngine.h"
#include "PsolaShifter.h"
#include "SignalGraph.h"
#include "VoiceFx.h"
#include "YinTracker.h"
#include <atomic>
#include <cstdint>
#include <vector>

struct HarmonySettings
{
    float dryWet = 0.5f;
    int keyRoot = 0;      // pitch class, 0 = C (manual mode)
    int scaleMode = 0;    // 0 = Auto (K-S detection), 1..8 = KeyEngine scale idx + 1
    int correct = 0;      // lead pitch correction: 0 off, 1 natural (partial), 2 hard
    float humanize = 0;   // 0..1 slow pitch/level drift on harmony voices
    float tone = 20000;   // wet-bus lowpass cutoff Hz
    float width = 1.0f;   // wet-bus stereo width, 0 mono .. 2 extra wide
    bool lowLatency = false; // live mode: halve PSOLA lookahead (~23 ms)
    // Mixing mode: delay the audio ~350 ms behind the analysis so note
    // decisions (which have to wait and see if a note stays) land on time
    // instead of late. Adds that much reported latency; ignored in live mode.
    bool lookahead = false;
    // How long a lead note must last before harmonies move to it. 0 follows
    // everything; higher sings through more ornaments (measured on a real
    // lead: 150 ms leaves ~2/3 of its pitch changes, 230 ms ~45%). Lookahead
    // covers the whole range; without it this is all lag.
    float followMs = 200;

    // ECHO / VERB node params (graph pool). Both nodes are additive: dry
    // passes at unity, mix scales the wet tail.
    struct Echo
    {
        float time = 350; // delay ms (<= ~1 ms disables)
        float fb = 0.35f; // feedback 0..0.9
        float mix = 0.5f; // wet tail level 0..1
    } echo[2];
    struct Verb
    {
        float size = 0.5f;
        float mix = 0.35f;
    } verb[2];

    struct Voice
    {
        // Scale: diatonic interval from the sung note. Note: hold a fixed
        // pitch (alto-pedal style). Midi: track a held MIDI note.
        enum Mode { Off = 0, Scale = 1, Note = 2, Midi = 3 };
        int mode = Off;
        int degree = 7;      // 0..14 -> scale-step offset degree-7 (7 = unison)
        int note = 57;       // MIDI note for Note mode
        float gain = 0.7f;
        float pan = 0.0f;    // -1..1
        float detune = 0.0f; // cents
        bool solo = false;
        bool mute = false;

        // Per-voice channel chain modules (graph node pool). Each has an
        // explicit enable so nothing runs (or reads as loaded) by default.
        bool eqOn = false;
        float eqF[8] = { 80, 200, 500, 1200, 2500, 5000, 9000, 14000 }; // Hz
        float eqG[8] = {};               // dB; band 0 = low shelf, 7 = high shelf
        bool compOn = false;
        float compThresh = 0;            // dB
        float compRatio = 2;             // 1..8
        bool satOn = false;
        float satDrive = 0.3f, satMix = 1.0f;
    } voices[8];

    // MIDI adapt: held notes retune all sounding Scale/Note voices to the
    // nearest chord tone; released -> back to their configured intervals.
    bool midiAdapt = false;

    // Smart harmony: Scale voices sing chord tones with voice leading (hold
    // when they can, step when they must) instead of shadowing the lead in
    // parallel intervals. Chord = held MIDI notes, else inferred from the
    // lead and key. Each voice's interval still sets its register. Ignored
    // in live (lowLatency) mode.
    bool smart = false;

    // GAIN node levels (graph pool).
    float gainLevel[4] = { 1.0f, 1.0f, 1.0f, 1.0f };

    // Master section: EQ -> compressor -> saturator on the main mix.
    bool mEqOn = false;
    float mEqF[8] = { 80, 200, 500, 1200, 2500, 5000, 9000, 14000 };
    float mEqG[8] = {};
    bool mCompOn = false;
    float mCompThresh = 0, mCompRatio = 2;
    bool mSatOn = false;
    float mSatDrive = 0.3f, mSatMix = 1.0f;
};

// Full harmonizer chain, JUCE-free so it can run offline in tests:
// input -> YinTracker (per hop) -> KeyEngine -> per-voice ratio ->
// N x PsolaShifter -> signal graph (EQ/COMP/SAT/GAIN/ECHO/VERB nodes) ->
// wet bus (tone/width) -> blend with lead (delayed dry, or pitch-corrected
// via its own shifter).
class HarmonyEngine
{
public:
    static constexpr int kNumVoices = 8;
    static constexpr int kHop = 256;

    void prepare (double sampleRate, int maxBlockSize);

    // Voice-side signal graph. nullptr -> the default patch (fixed chains).
    // The plan must outlive its use; the processor keeps retired plans alive.
    void setGraph (const graph::Plan* p) { plan = p; }

    void setSettings (const HarmonySettings& s)
    {
        settings = s;
        const int want = s.lowLatency ? PsolaShifter::kLiveLatency : PsolaShifter::kLatency;
        if (want != curLatency) // switching glitches briefly; the param rarely moves
        {
            curLatency = want;
            leadShifter.setLatency (want);
            for (auto& v : voices)
                v.shifter.setLatency (want);
        }
        lookHops = s.lookahead && ! s.lowLatency ? kLookHops : 0;
        updateVoiceGate();
        leadActive = s.correct != 0;
    }
    void noteOn (int note);
    void noteOff (int note);

    // Optional per-bus output taps for multi-output hosts. main is required;
    // lead and voice taps may be null and are then skipped. Lead tap carries
    // the corrected/latency-aligned lead; voice taps are post
    // gain/pan/solo/mute/humanize but pre wet-bus FX (tone/width/echo stay on
    // the main mix only). All taps share the same kLatency delay.
    struct MultiOut
    {
        float* mainL = nullptr;
        float* mainR = nullptr;
        float* leadL = nullptr;
        float* leadR = nullptr;
        float* voiceL[kNumVoices] = {};
        float* voiceR[kNumVoices] = {};
    };

    void process (const float* in, const MultiOut& out, int n);
    // Stereo-only convenience wrapper. outL/outR must be distinct from in.
    void process (const float* in, float* outL, float* outR, int n)
    {
        MultiOut out;
        out.mainL = outL;
        out.mainR = outR;
        process (in, out, n);
    }
    int latencySamples() const { return curLatency + lookHops * kHop; }
    PitchEstimate lastPitch() const { return lastEst; }
    int leadNote() const { return stableNote; } // settled sung note (MIDI), -1 before any
    // Note a Scale voice is singing (MIDI, before glide/detune), -1 otherwise.
    int voiceNote (int v) const { return voices[v].gliding ? voices[v].note : -1; }
    int detectedRootPc() const { return key.rootPc(); }
    bool detectedMinor() const { return key.isMinor(); }
    // Visualizer telemetry (updated per hop).
    float voiceTargetHz (int v) const { return voiceHzOut[v]; }   // 0 when not sounding
    float voiceLevel (int v) const { return voiceGainOut[v]; }
    float inputLevel() const { return lastRms; }

    // Visualiser scope taps: ch 0..7 = post-FX voices, 8 = master mix.
    // Lock-free-ish (races give at worst a glitchy frame of spectrum).
    // Compressor gain reduction (negative dB): ch 0..7 voices, 8 = master.
    float compGrDb (int ch) const { return compGrOut[ch]; }

    static constexpr int kScopeChannels = kNumVoices + 1;
    static constexpr int kScopeSize = 4096; // power of two
    void readScope (int ch, float* dst, int n) const
    {
        const uint32_t end = scopeWrite.load (std::memory_order_relaxed);
        for (int i = 0; i < n; ++i)
            dst[i] = scopeRing[ch][(end - (uint32_t) n + (uint32_t) i) & (kScopeSize - 1)];
    }

private:
    void runAnalysis();
    void updateVoiceGate (const bool midiSounding[kNumVoices] = nullptr);

    static constexpr int kRingSize = 4096;
    static constexpr int kRingMask = kRingSize - 1;
    static constexpr int kEchoSize = 1 << 16; // ~1.3 s @ 48k
    static constexpr int kEchoMask = kEchoSize - 1;

    struct Voice
    {
        PsolaShifter shifter;
        float gainL = 0, gainR = 0; // smoothed
        float targetGainL = 0, targetGainR = 0;
        double ph1 = 0, ph2 = 0, ph3 = 0; // humanize drift oscillators
        int note = 0;         // Scale mode: the note being sung
        float glide = 0;      // ... and its pitch on the way there, MIDI (portamento)
        bool gliding = false; // false -> next note starts on pitch, no slide-in
    };

    HarmonySettings settings;
    int curLatency = PsolaShifter::kLatency;
    YinTracker yin;
    KeyEngine key;
    Voice voices[kNumVoices];
    PsolaShifter leadShifter; // pitch correction path
    PitchEstimate lastEst;

    double sr = 44100.0;
    std::vector<float> tmp, leadTmp, wetL, wetR;
    ChannelEq masterEqL, masterEqR;
    Compressor masterCompL, masterCompR;
    float compGrOut[kNumVoices + 1] = {};

    // Graph node pool: stereo FX state per node (EQ/COMP nodes are stereo now
    // that any mix of panned voices can flow through them).
    const graph::Plan* plan = nullptr; // nullptr -> defaultPlan
    graph::Plan defaultPlan;
    ChannelEq nodeEqL[kNumVoices], nodeEqR[kNumVoices];
    Compressor nodeCompL[kNumVoices], nodeCompR[kNumVoices];
    std::vector<float> nodeL[graph::kNumNodes], nodeR[graph::kNumNodes];
    std::vector<float> echoRingL[2], echoRingR[2]; // per ECHO node
    uint64_t echoPos[2] = {};
    SimpleReverb nodeVerb[2];
    float toneL = 0, toneR = 0; // one-pole LPF state
    float scopeRing[kScopeChannels][kScopeSize] = {};
    std::atomic<uint32_t> scopeWrite { 0 };
    float anaRing[kRingSize] = {}, dryRing[kRingSize] = {};
    uint64_t anaPos = 0, dryPos = kRingSize; // dry starts one ring ahead so the delayed read is valid
    int hopRemaining = kHop;
    bool heldNotes[128] = {};
    float voiceHzOut[kNumVoices] = {}, voiceGainOut[kNumVoices] = {}, lastRms = 0;
    bool voiceActive[kNumVoices] = {};
    // Pitch-track smoothing (see runAnalysis).
    float f0Hist[3] = {};
    int f0Count = 0, unvoicedHops = 0;
    // Sung-note segmentation (see runAnalysis).
    static constexpr int kNoteWin = 26;    // hops, ~150 ms median window
    static constexpr int kNoteConfirm = 8; // hops, ~45 ms a new note must hold
    float midiHist[kNoteWin] = {};
    int midiCount = 0, midiPos = 0, candNote = -1, candHops = 0;
    // Lookahead: decisions run live, audio and its pitch track run this far
    // behind. Sized to the slowest decision: median + confirm + longest follow.
    static constexpr int kLookHops = kNoteWin / 2 + kNoteConfirm + 40;
    static constexpr int kLookRing = 1 << 14; // audio delay line, > kLookHops * kHop
    struct Decision
    {
        PitchEstimate est;
        int stable = -1, harm = -1;
    } look[64];
    uint32_t lookPos = 0;
    int lookHops = 0;
    std::vector<float> lookRing, delayed;
    uint64_t lookW = 0;
    int stableNote = -1; // the note the lead is on, as a singer would name it
    int harmNote = -1, harmPending = -1, harmHops = 0; // the note harmonies answer to
    float corrSt = 0;    // smoothed natural-correction amount, semitones
    // Smart harmony state.
    bool chordPc[12] = {}, haveChord = false;
    int smartPrev[kNumVoices] = {}; // last target per voice (voice leading)
    bool leadActive = true;
};
