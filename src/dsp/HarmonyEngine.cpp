#include "HarmonyEngine.h"
#include <algorithm>
#include <cmath>

namespace
{
constexpr float kPi = 3.14159265358979f;

// Scale-step offset -> semitones through a major pattern; used only for the
// chromatic "scale", where degrees have no diatonic meaning.
int chromaticSemis (int steps)
{
    static const int maj[7] = { 0, 2, 4, 5, 7, 9, 11 };
    int k = steps >= 0 ? steps / 7 : -((-steps + 6) / 7);
    const int i = steps - 7 * k;
    return 12 * k + maj[i];
}

// Nearest note (in semitones) whose pitch class is in the held-MIDI set;
// ties resolve downward.
int snapToHeldPc (int note, const bool heldPc[12])
{
    for (int d = 0; d <= 6; ++d)
    {
        if (heldPc[((note - d) % 12 + 12) % 12])
            return note - d;
        if (heldPc[((note + d) % 12 + 12) % 12])
            return note + d;
    }
    return note;
}

int pcOf (int note) { return ((note % 12) + 12) % 12; }

// Smart-mode voicing: the chord tone near `want` that moves least from where
// the voice already is, without doubling or crowding the notes already placed
// (placed[0] is the lead). Weights are in semitones of "worth moving this far
// to avoid" -- tune by ear.
int pickChordTone (int want, int prev, const bool chordPc[12], const int* placed, int numPlaced)
{
    int best = want;
    float bestCost = 1e9f;
    for (int c = want - 6; c <= want + 6; ++c)
    {
        if (! chordPc[pcOf (c)])
            continue;
        float cost = (float) std::abs (c - want) + (c == prev ? 0.0f : 1.5f); // holding is free
        for (int k = 0; k < numPlaced; ++k)
        {
            const int gap = std::abs (c - placed[k]);
            if (gap % 12 == 0)
                cost += 3.0f; // doubling thickens without adding harmony
            else if (gap % 12 == 1 || gap % 12 == 11)
                cost += 2.0f; // semitone rub (lead on a passing tone)
            else if (gap < 5 && std::min (c, placed[k]) < 52)
                cost += 4.0f; // low-interval limit: close voicing below E3 is mud
        }
        if (cost < bestCost)
        {
            bestCost = cost;
            best = c;
        }
    }
    return best;
}
} // namespace

void HarmonyEngine::prepare (double sampleRate, int maxBlockSize)
{
    sr = sampleRate;
    yin.prepare (sr);
    key.reset();
    for (int vi = 0; vi < kNumVoices; ++vi)
    {
        auto& v = voices[vi];
        v.shifter.prepare (sr);
        v.gainL = v.gainR = v.targetGainL = v.targetGainR = 0;
        v.gliding = false;
        // Deterministic per-voice drift rates/phases so humanize is stable
        // across runs but decorrelated between voices.
        v.ph1 = 0.61 * vi;
        v.ph2 = 1.17 * vi + 0.35;
        v.ph3 = 0.83 * vi + 0.11;
    }
    leadShifter.prepare (sr);
    const size_t chunk = (size_t) std::max (maxBlockSize, kHop);
    tmp.assign (chunk, 0.0f);
    leadTmp.assign (chunk, 0.0f);
    delayed.assign (chunk, 0.0f);
    lookRing.assign (kLookRing, 0.0f);
    lookW = kLookRing;
    for (auto& d : look)
        d = {};
    lookPos = 0;
    wetL.assign (chunk, 0.0f);
    wetR.assign (chunk, 0.0f);
    for (int n = 0; n < graph::kNumNodes; ++n)
    {
        nodeL[n].assign (chunk, 0.0f);
        nodeR[n].assign (chunk, 0.0f);
    }
    for (int v = 0; v < kNumVoices; ++v)
    {
        nodeEqL[v].reset();
        nodeEqR[v].reset();
        nodeCompL[v].prepare (sr);
        nodeCompR[v].prepare (sr);
    }
    defaultPlan = graph::compile (graph::defaultEdges());
    masterEqL.reset();
    masterEqR.reset();
    masterCompL.prepare (sr);
    masterCompR.prepare (sr);
    for (int e = 0; e < 2; ++e)
    {
        echoRingL[e].assign (kEchoSize, 0.0f);
        echoRingR[e].assign (kEchoSize, 0.0f);
        echoPos[e] = kEchoSize * 4;
        nodeVerb[e].prepare (sr);
    }
    toneL = toneR = 0;
    std::fill (std::begin (anaRing), std::end (anaRing), 0.0f);
    std::fill (std::begin (dryRing), std::end (dryRing), 0.0f);
    anaPos = 0;
    dryPos = kRingSize;
    hopRemaining = kHop;
    lastEst = {};
    std::fill (std::begin (heldNotes), std::end (heldNotes), false);
    f0Count = unvoicedHops = 0;
    midiCount = midiPos = candHops = 0;
    candNote = -1;
    corrSt = 0;
    stableNote = -1;
    haveChord = false;
    harmNote = harmPending = -1;
    harmHops = 0;
    std::fill (std::begin (smartPrev), std::end (smartPrev), -1);
    updateVoiceGate();
    leadActive = settings.correct != 0;
}

void HarmonyEngine::updateVoiceGate (const bool midiSounding[kNumVoices])
{
    using VM = HarmonySettings::Voice;
    bool anySolo = false;
    for (const auto& vs : settings.voices)
        anySolo = anySolo || (vs.solo && vs.mode != VM::Off);

    int numHeld = 0;
    for (int note = 0; note < 128; ++note)
        if (heldNotes[note])
            ++numHeld;

    int midiIdx = 0;
    for (int vi = 0; vi < kNumVoices; ++vi)
    {
        const auto& vs = settings.voices[vi];
        voiceActive[vi] = vs.mode != VM::Off && ! vs.mute && ! (anySolo && ! vs.solo);
        if (vs.mode == VM::Midi)
        {
            if (midiSounding != nullptr)
                voiceActive[vi] = voiceActive[vi] && midiSounding[vi];
            else
                voiceActive[vi] = voiceActive[vi] && midiIdx < numHeld;
            if (voiceActive[vi])
                ++midiIdx;
        }
    }
}

void HarmonyEngine::noteOn (int note)
{
    if (note >= 0 && note < 128)
        heldNotes[note] = true;
}

void HarmonyEngine::noteOff (int note)
{
    if (note >= 0 && note < 128)
        heldNotes[note] = false;
}

void HarmonyEngine::process (const float* in, const MultiOut& out, int n)
{
    int done = 0;
    while (done < n)
    {
        const int todo = std::min (n - done, hopRemaining);
        // Analysis hears the input live; everything audible runs lookHops behind.
        const float* live = in + done;
        const uint64_t lookDelay = (uint64_t) (lookHops * kHop);
        for (int i = 0; i < todo; ++i)
        {
            lookRing[lookW & (kLookRing - 1)] = live[i];
            delayed[(size_t) i] = lookRing[(lookW - lookDelay) & (kLookRing - 1)];
            ++lookW;
        }
        const float* src = delayed.data();
        float* L = out.mainL + done;
        float* R = out.mainR + done;

        // Lead path: pitch-corrected (own shifter) or latency-aligned dry.
        if (leadActive)
            leadShifter.process (src, leadTmp.data(), todo);
        for (int i = 0; i < todo; ++i)
        {
            anaRing[anaPos++ & kRingMask] = live[i];
            dryRing[dryPos & kRingMask] = src[i];
            if (! leadActive)
                leadTmp[(size_t) i] = dryRing[(dryPos - (uint64_t) curLatency) & kRingMask];
            else if (settings.correct == 0)
                leadTmp[(size_t) i] = dryRing[(dryPos - (uint64_t) curLatency) & kRingMask];
            ++dryPos;
        }

        if (out.leadL != nullptr && out.leadR != nullptr)
            for (int i = 0; i < todo; ++i)
            {
                out.leadL[done + i] = leadTmp[(size_t) i];
                out.leadR[done + i] = leadTmp[(size_t) i];
            }

        // 1. Sources: shifted, humanized, levelled, panned voice signals.
        for (int vi = 0; vi < kNumVoices; ++vi)
        {
            auto& v = voices[vi];
            float* sL = nodeL[graph::kVoice0 + vi].data();
            float* sR = nodeR[graph::kVoice0 + vi].data();
            if (voiceActive[vi])
            {
                v.shifter.process (src, tmp.data(), todo);
                for (int i = 0; i < todo; ++i)
                {
                    v.gainL += 0.002f * (v.targetGainL - v.gainL);
                    v.gainR += 0.002f * (v.targetGainR - v.gainR);
                    sL[i] = v.gainL * tmp[(size_t) i];
                    sR[i] = v.gainR * tmp[(size_t) i];
                }
            }
            else
            {
                for (int i = 0; i < todo; ++i)
                {
                    v.gainL += 0.002f * (v.targetGainL - v.gainL);
                    v.gainR += 0.002f * (v.targetGainR - v.gainR);
                    sL[i] = 0.0f;
                    sR[i] = 0.0f;
                }
            }
        }

        // 2. Run the signal graph: sum inputs, process, per node in topo order.
        const graph::Plan* activePlan = plan != nullptr && plan->valid ? plan : &defaultPlan;
        for (int n : activePlan->order)
        {
            float* dL = nodeL[n].data();
            float* dR = nodeR[n].data();
            const auto& ins = activePlan->inputs[n];
            {
                const float* aL = nodeL[ins[0]].data();
                const float* aR = nodeR[ins[0]].data();
                std::copy_n (aL, todo, dL);
                std::copy_n (aR, todo, dR);
                for (size_t k = 1; k < ins.size(); ++k)
                {
                    const float* bL = nodeL[ins[k]].data();
                    const float* bR = nodeR[ins[k]].data();
                    for (int i = 0; i < todo; ++i)
                    {
                        dL[i] += bL[i];
                        dR[i] += bR[i];
                    }
                }
            }

            const int slot = n % kNumVoices; // pool index within its kind
            switch (graph::kindOf (n))
            {
                case graph::NodeKind::Eq:
                {
                    const auto& vs = settings.voices[slot];
                    if (vs.eqOn && nodeEqL[slot].active)
                        for (int i = 0; i < todo; ++i)
                        {
                            dL[i] = nodeEqL[slot].process (dL[i]);
                            dR[i] = nodeEqR[slot].process (dR[i]);
                        }
                    break;
                }
                case graph::NodeKind::Comp:
                {
                    const auto& vs = settings.voices[slot];
                    if (vs.compOn && vs.compThresh < -0.5f)
                        for (int i = 0; i < todo; ++i)
                        {
                            dL[i] = nodeCompL[slot].process (dL[i], vs.compThresh, vs.compRatio);
                            dR[i] = nodeCompR[slot].process (dR[i], vs.compThresh, vs.compRatio);
                        }
                    break;
                }
                case graph::NodeKind::Sat:
                {
                    const auto& vs = settings.voices[slot];
                    if (vs.satOn && vs.satMix > 0.001f)
                        for (int i = 0; i < todo; ++i)
                        {
                            dL[i] = Saturator::process (dL[i], vs.satDrive, vs.satMix);
                            dR[i] = Saturator::process (dR[i], vs.satDrive, vs.satMix);
                        }
                    break;
                }
                case graph::NodeKind::Gain:
                {
                    const float g = settings.gainLevel[n - graph::kGain0];
                    for (int i = 0; i < todo; ++i)
                    {
                        dL[i] *= g;
                        dR[i] *= g;
                    }
                    break;
                }
                case graph::NodeKind::Echo:
                {
                    const int e = n - graph::kEcho0;
                    const auto& es = settings.echo[e];
                    const int d = (int) (std::clamp (es.time, 0.0f, 1200.0f) * 0.001f * sr);
                    if (d > 32 && es.mix > 0.001f)
                    {
                        float* rL = echoRingL[e].data();
                        float* rR = echoRingR[e].data();
                        uint64_t& pos = echoPos[e];
                        const float fb = std::clamp (es.fb, 0.0f, 0.9f);
                        for (int i = 0; i < todo; ++i)
                        {
                            const float el = rL[(pos - (uint64_t) d) & kEchoMask];
                            const float er = rR[(pos - (uint64_t) d) & kEchoMask];
                            rL[pos & kEchoMask] = dL[i] + fb * er; // ping-pong
                            rR[pos & kEchoMask] = dR[i] + fb * el;
                            ++pos;
                            dL[i] += es.mix * el;
                            dR[i] += es.mix * er;
                        }
                    }
                    break;
                }
                case graph::NodeKind::Verb:
                {
                    const int e = n - graph::kVerb0;
                    const auto& vb = settings.verb[e];
                    if (vb.mix > 0.001f)
                        for (int i = 0; i < todo; ++i)
                        {
                            float rl, rr;
                            nodeVerb[e].process ((dL[i] + dR[i]) * 0.5f * vb.mix, rl, rr);
                            dL[i] += rl;
                            dR[i] += rr;
                        }
                    break;
                }
                case graph::NodeKind::Out:
                case graph::NodeKind::Voice:
                    break; // OUT: summed input *is* the wet bus
            }
        }

        // 3. Wet bus = OUT node input sum (silence when nothing reaches OUT).
        if (! activePlan->inputs[graph::kOut].empty())
        {
            std::copy_n (nodeL[graph::kOut].data(), todo, wetL.data());
            std::copy_n (nodeR[graph::kOut].data(), todo, wetR.data());
        }
        else
        {
            std::fill_n (wetL.begin(), (size_t) todo, 0.0f);
            std::fill_n (wetR.begin(), (size_t) todo, 0.0f);
        }

        // 4. Stems and scopes tap the end of each voice's lane (post-FX,
        // matching the old fixed chains).
        for (int vi = 0; vi < kNumVoices; ++vi)
        {
            const int tap = activePlan->stemTap[vi];
            const float* tL = nodeL[tap].data();
            const float* tR = nodeR[tap].data();
            float* stemL = out.voiceL[vi];
            float* stemR = out.voiceR[vi];
            for (int i = 0; i < todo; ++i)
            {
                scopeRing[vi][(scopeWrite.load (std::memory_order_relaxed) + (uint32_t) i)
                              & (kScopeSize - 1)] = tL[i] + tR[i];
                if (stemL != nullptr)
                {
                    stemL[done + i] = tL[i];
                    stemR[done + i] = tR[i];
                }
            }
        }

        // Wet-bus FX: one-pole tone LPF -> mid/side width. Echo and reverb
        // live on the canvas as graph nodes now.
        const float toneCoef =
            1.0f - std::exp (-2.0f * kPi * std::clamp (settings.tone, 200.0f, 20000.0f) / (float) sr);
        const float width = std::clamp (settings.width, 0.0f, 2.0f);
        const float dryGain = 1.0f - settings.dryWet;
        const bool masterEqOn = settings.mEqOn && masterEqL.active;
        const bool masterCompOn = settings.mCompOn && settings.mCompThresh < -0.5f;
        const bool masterSatOn = settings.mSatOn && settings.mSatMix > 0.001f;

        for (int i = 0; i < todo; ++i)
        {
            float wl = wetL[(size_t) i], wr = wetR[(size_t) i];

            toneL += toneCoef * (wl - toneL);
            toneR += toneCoef * (wr - toneR);
            wl = toneL;
            wr = toneR;

            const float mid = 0.5f * (wl + wr);
            const float side = 0.5f * (wl - wr) * width;
            wl = mid + side;
            wr = mid - side;

            const float lead = leadTmp[(size_t) i];
            L[i] = dryGain * lead + settings.dryWet * wl;
            R[i] = dryGain * lead + settings.dryWet * wr;
            if (masterEqOn)
            {
                L[i] = masterEqL.process (L[i]);
                R[i] = masterEqR.process (R[i]);
            }
            if (masterCompOn)
            {
                L[i] = masterCompL.process (L[i], settings.mCompThresh, settings.mCompRatio);
                R[i] = masterCompR.process (R[i], settings.mCompThresh, settings.mCompRatio);
            }
            if (masterSatOn)
            {
                L[i] = Saturator::process (L[i], settings.mSatDrive, settings.mSatMix);
                R[i] = Saturator::process (R[i], settings.mSatDrive, settings.mSatMix);
            }
            scopeRing[kNumVoices][(scopeWrite.load (std::memory_order_relaxed) + (uint32_t) i)
                                  & (kScopeSize - 1)] = (L[i] + R[i]) * 0.5f;
        }
        scopeWrite.fetch_add ((uint32_t) todo, std::memory_order_relaxed);

        done += todo;
        hopRemaining -= todo;
        if (hopRemaining == 0)
        {
            runAnalysis();
            hopRemaining = kHop;
        }
    }
}

void HarmonyEngine::runAnalysis()
{
    float frame[YinTracker::kFrame];
    for (int i = 0; i < YinTracker::kFrame; ++i)
        frame[i] = anaRing[(anaPos - (uint64_t) YinTracker::kFrame + (uint64_t) i) & kRingMask];

    double hopEnergy = 0.0;
    for (int i = YinTracker::kFrame - kHop; i < YinTracker::kFrame; ++i)
        hopEnergy += frame[i] * frame[i];
    lastRms = (float) std::sqrt (hopEnergy / kHop);

    // Raw YIN on a real voice drops out for a few hops several times a second
    // and throws the odd octave error; every dropout used to bend the harmony
    // voices back toward unison. Ride through short dropouts on the last
    // pitch, and median-of-3 the f0 so a one-hop spike never gets through
    // (measured: a longer median delays the track enough that harmony voices
    // stop cancelling the lead's vibrato cleanly).
    constexpr int kHangHops = 10; // ~60 ms; longer gaps are real consonants/rests
    const PitchEstimate raw = yin.analyze (frame);
    if (raw.voiced)
    {
        f0Hist[2] = f0Hist[1], f0Hist[1] = f0Hist[0];
        f0Hist[0] = raw.f0;
        f0Count = std::min (f0Count + 1, 3);
        float sorted[3];
        std::copy_n (f0Hist, f0Count, sorted);
        std::sort (sorted, sorted + f0Count);
        lastEst = raw;
        lastEst.f0 = sorted[f0Count / 2];
        unvoicedHops = 0;
    }
    else if (! (lastEst.voiced && ++unvoicedHops <= kHangHops && lastRms > 0.005f))
    {
        lastEst = raw;
        f0Count = 0;
    }
    if (lastEst.voiced)
        key.addObservation (lastEst.f0, lastEst.confidence);

    int rootPc, scaleIdx;
    if (settings.scaleMode == 0)
    {
        rootPc = key.rootPc();
        scaleIdx = key.isMinor() ? 1 : 0;
    }
    else
    {
        rootPc = settings.keyRoot;
        scaleIdx = settings.scaleMode - 1;
    }

    const double liveMidi = lastEst.voiced ? 69.0 + 12.0 * std::log2 (lastEst.f0 / 440.0) : 0.0;

    // Which note is the lead on? Rounding the pitch per hop is wrong for a
    // real singer: vibrato, bends and runs swing a semitone or more inside
    // one note, so the answer flipped ~10x a second and dragged every harmony
    // voice (and the correction target) with it. Take the median pitch over
    // ~150 ms, which most of a vibrato cycle cancels out of, and only move
    // once that is clearly nearer another note of the scale *and has stayed
    // there* -- a bend that comes back, or a slide still in motion, is not a
    // new note, and neither is singing a little sharp.
    // All of this waiting is lag unless lookahead is on (see below).
    if (lastEst.voiced)
    {
        midiHist[midiPos] = (float) liveMidi;
        midiPos = (midiPos + 1) % kNoteWin;
        midiCount = std::min (midiCount + 1, kNoteWin);
        float sorted[kNoteWin];
        std::copy_n (midiHist, midiCount, sorted);
        std::nth_element (sorted, sorted + midiCount / 2, sorted + midiCount);
        const float med = sorted[midiCount / 2];
        const int cand = scaleIdx == KeyEngine::kChromatic
                             ? (int) std::lround (med)
                             : KeyEngine::harmonyTarget ((int) std::lround (med), rootPc, scaleIdx, 0);
        candHops = cand == candNote ? candHops + 1 : 1;
        candNote = cand;
        if (stableNote < 0 || midiCount <= kNoteConfirm // phrase start: follow at once
            || (candHops >= kNoteConfirm
                && std::abs (med - (float) cand) + 0.3f < std::abs (med - (float) stableNote)))
            stableNote = cand;
    }
    else
        midiCount = midiPos = candHops = 0; // next phrase starts fresh, no stale history

    // Harmonies answer only to notes the lead stays on. Transcribing a real
    // lead shows ~40% of its notes are under 200 ms -- runs, turns, grace
    // notes. A backing part that mirrors each one is busy and blurs the
    // chord; holding through them is what makes it a harmony line.
    const int followHops = std::clamp ((int) (settings.followMs * 0.001 * sr / kHop), 0, 40);
    if (lastEst.voiced)
    {
        harmHops = stableNote == harmPending ? harmHops + 1 : 0;
        harmPending = stableNote;
        // Live, a phrase's first note is followed at once so harmonies start
        // with the lead; with lookahead there is time to wait for a real one.
        if (harmNote < 0 || (lookHops == 0 && midiCount <= kNoteConfirm) || harmHops >= followHops)
            harmNote = stableNote;
    }

    // Lookahead. Everything above ran on the live input; everything below
    // drives audio that is lookHops behind it. Each decision is read back at
    // the delay that cancels its own lag, so it lands on the note it is about.
    look[lookPos & 63] = { lastEst, stableNote, harmNote };
    const auto ago = [&] (int hops) -> const Decision& { return look[(lookPos - (uint32_t) std::max (0, hops)) & 63]; };
    const int noteLag = kNoteWin / 2 + kNoteConfirm;
    const PitchEstimate est = ago (lookHops).est;
    const int stableThen = ago (lookHops - noteLag).stable;
    const int harmThen = ago (lookHops - noteLag - followHops).harm;
    ++lookPos;
    const double detMidi = est.voiced ? 69.0 + 12.0 * std::log2 (est.f0 / 440.0) : 0.0;
    const int nearest = est.voiced ? (stableThen >= 0 ? stableThen : stableNote) : 0;
    const int harm = est.voiced ? (harmThen >= 0 ? harmThen : harmNote) : 0;
    const double hopDt = kHop / sr;

    // Lead pitch correction: snap toward the nearest scale note.
    float corrRatio = 1.0f;
    if (settings.correct != 0 && est.voiced)
    {
        const int snapped = KeyEngine::harmonyTarget (nearest, rootPc,
                                                      scaleIdx == KeyEngine::kChromatic ? 0 : scaleIdx, 0);
        if (settings.correct == 2)
            corrRatio = (float) std::exp2 ((snapped - detMidi) / 12.0); // hard: the effect
        else
        {
            // Natural: slowly remove the average offset from the note and
            // leave vibrato alone (it is too fast for the smoothing). Pitch
            // far from the note is a run or a slide -- not an error to fix.
            const float err = (float) (snapped - detMidi);
            corrSt += 0.07f * ((std::abs (err) < 0.7f ? err : 0.0f) - corrSt); // ~80 ms
            corrRatio = std::exp2 (corrSt / 12.0f);
        }
    }
    else
        corrSt = 0;
    leadActive = settings.correct != 0;
    if (leadActive)
    {
        leadShifter.setPeriod (est.voiced ? (float) (sr / est.f0) : 0.0f, est.voiced);
        leadShifter.setRatio (corrRatio);
    }

    // Channel-strip coefficients follow the settings at hop rate (cheap, and
    // avoids threading games with the UI).
    for (int vi = 0; vi < kNumVoices; ++vi)
    {
        const auto& vs = settings.voices[vi];
        nodeEqL[vi].set ((float) sr, vs.eqF, vs.eqG);
        nodeEqR[vi].set ((float) sr, vs.eqF, vs.eqG);
    }
    masterEqL.set ((float) sr, settings.mEqF, settings.mEqG);
    masterEqR.set ((float) sr, settings.mEqF, settings.mEqG);
    for (int e = 0; e < 2; ++e)
        nodeVerb[e].setSize (settings.verb[e].size);

    int held[16], numHeld = 0;
    bool heldPc[12] = {};
    for (int note = 0; note < 128; ++note)
        if (heldNotes[note])
        {
            if (numHeld < 16)
                held[numHeld++] = note;
            heldPc[note % 12] = true;
        }
    const bool adapt = settings.midiAdapt && numHeld > 0;

    // Smart harmony: settle the lead note and the chord under it.
    // Off in live mode: without the long wait-and-see it re-voices too eagerly.
    const bool smart = settings.smart && ! settings.lowLatency
                       && scaleIdx != KeyEngine::kChromatic && est.voiced;
    int placed[kNumVoices + 1], numPlaced = 0;
    if (! settings.smart)
        haveChord = false;
    if (smart)
    {
        placed[numPlaced++] = harm;

        const int ln = KeyEngine::harmonyTarget (harm, rootPc, scaleIdx, 0);
        if (numHeld > 0)
        {
            std::copy_n (heldPc, 12, chordPc);
            haveChord = true;
        }
        else
        {
            // Passing notes never get here (see harmNote), so a lead note
            // outside the chord means the chord has moved.
            if (! haveChord || ! chordPc[pcOf (ln)])
            {
                // ponytail: chord guessed from the lead note alone -- the
                // likeliest diatonic triad containing it. No lookahead, no
                // idea what the band is playing. Upgrade path: feed real
                // chords in (MIDI works today; sidechain chroma next).
                static const int rank[7] = { 0, 4, 5, 1, 2, 3, 6 }; // I IV V vi ii iii vii
                int bestRoot = ln, bestRank = 99;
                for (int down : { 0, 2, 4 }) // lead as root, third, fifth
                {
                    const int r = KeyEngine::harmonyTarget (ln, rootPc, scaleIdx, -down);
                    int deg = 0;
                    while (deg < 6
                           && pcOf (KeyEngine::harmonyTarget (rootPc, rootPc, scaleIdx, deg) - r) != 0)
                        ++deg;
                    if (rank[deg] < bestRank)
                    {
                        bestRank = rank[deg];
                        bestRoot = r;
                    }
                }
                std::fill_n (chordPc, 12, false);
                for (int up : { 0, 2, 4 })
                    chordPc[pcOf (KeyEngine::harmonyTarget (bestRoot, rootPc, scaleIdx, up))] = true;
                haveChord = true;
            }
        }
    }

    bool anySolo = false;
    for (const auto& vs : settings.voices)
        anySolo = anySolo || (vs.solo && vs.mode != HarmonySettings::Voice::Off);

    // Scale voices sing their own note: the target pitch itself, not the lead
    // transposed. A transposed copy repeats every bend and vibrato cycle of
    // the lead in every voice, and wobbles as a block; a backing singer holds
    // the note while the lead ornaments. Note changes get a short portamento.
    // Movement comes back through Humanize.
    const auto singNote = [&] (Voice& v, int target)
    {
        v.note = target;
        v.glide = v.gliding ? v.glide + 0.2f * ((float) target - v.glide) : (float) target;
        v.gliding = true;
        return (float) std::exp2 ((v.glide - detMidi) / 12.0);
    };

    int midiIdx = 0;
    for (int vi = 0; vi < kNumVoices; ++vi)
    {
        auto& v = voices[vi];
        const auto& vs = settings.voices[vi];
        using VM = HarmonySettings::Voice;

        float ratio = 1.0f;
        bool sounding = false;
        if (vs.mode != VM::Off && est.voiced)
        {
            switch (vs.mode)
            {
                case VM::Scale:
                {
                    const int steps = vs.degree - 7;
                    if (smart && steps % 7 != 0) // unisons/octaves stay parallel
                    {
                        const int want = KeyEngine::harmonyTarget (harm, rootPc, scaleIdx, steps);
                        const int target = pickChordTone (want, smartPrev[vi], chordPc, placed, numPlaced);
                        smartPrev[vi] = placed[numPlaced++] = target;
                        ratio = singNote (v, target);
                        sounding = true;
                        break;
                    }
                    int target = scaleIdx == KeyEngine::kChromatic
                                     ? harm + chromaticSemis (steps)
                                     : KeyEngine::harmonyTarget (harm, rootPc, scaleIdx, steps);
                    if (adapt) // held chord overrides the diatonic target
                        target = snapToHeldPc (target, heldPc);
                    ratio = singNote (v, target);
                    sounding = true;
                    break;
                }
                case VM::Note: // absolute pitch: alto-pedal / drone voice
                {
                    int target = vs.note;
                    if (adapt)
                        target = snapToHeldPc (target, heldPc);
                    ratio = (float) std::exp2 ((target - detMidi) / 12.0);
                    sounding = true;
                    break;
                }
                case VM::Midi:
                    if (midiIdx < numHeld)
                    {
                        ratio = (float) std::exp2 ((held[midiIdx++] - detMidi) / 12.0);
                        sounding = true;
                    }
                    break;
                default: break;
            }
        }

        if (! (sounding && vs.mode == VM::Scale))
            v.gliding = false;

        // Humanize: slow decorrelated pitch drift + level flutter, like real
        // singers hovering around the note.
        float driftCents = vs.detune;
        float levelMul = 1.0f;
        if (settings.humanize > 0.001f)
        {
            v.ph1 += 2.0 * kPi * (0.31 + 0.07 * vi) * hopDt;
            v.ph2 += 2.0 * kPi * (0.83 + 0.13 * vi) * hopDt;
            v.ph3 += 2.0 * kPi * (0.19 + 0.05 * vi) * hopDt;
            driftCents += settings.humanize * (9.0f * (float) std::sin (v.ph1)
                                               + 4.0f * (float) std::sin (v.ph2));
            levelMul = 1.0f + settings.humanize * 0.15f * (float) std::sin (v.ph3);
        }
        ratio *= std::exp2 (driftCents / 1200.0f);

        // Unvoiced passthrough stays audible (doubles consonants/breaths);
        // a MIDI voice with no assigned note goes silent.
        float g = vs.mode != VM::Off ? vs.gain * levelMul : 0.0f;
        if (vs.mode == VM::Midi && ! sounding)
            g = 0.0f;
        if (vs.mute || (anySolo && ! vs.solo))
            g = 0.0f;

        voiceActive[vi] = vs.mode != VM::Off && ! (vs.mute || (anySolo && ! vs.solo))
                          && ! (vs.mode == VM::Midi && ! sounding);

        v.shifter.setPeriod (est.voiced ? (float) (sr / est.f0) : 0.0f, est.voiced);
        v.shifter.setRatio (ratio);

        const float p = (std::clamp (vs.pan, -1.0f, 1.0f) + 1.0f) * 0.25f * kPi; // constant power
        v.targetGainL = g * std::cos (p);
        v.targetGainR = g * std::sin (p);

        voiceHzOut[vi] = sounding && g > 0.0f ? est.f0 * ratio : 0.0f;
        voiceGainOut[vi] = sounding ? g : 0.0f;
        compGrOut[vi] = vs.compOn ? std::min (nodeCompL[vi].grDb, nodeCompR[vi].grDb) : 0.0f;
    }
    compGrOut[kNumVoices] = settings.mCompOn
                                ? std::min (masterCompL.grDb, masterCompR.grDb)
                                : 0.0f;
}
