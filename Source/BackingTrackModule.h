/**
 * @file BackingTrackModule.h
 * @brief Stereo Backing Track player with RAM-preloaded looping, A/B/C/D section sync,
 *        two-pass automatic .mid tempo-map analysis, and lock-free multi-segment playback.
 *
 * Threading Model & Memory Safety:
 * - Audio Thread: Reads immutable MidiTempoMap snapshots via std::atomic<const MidiTempoMap*>
 *   rtActiveMapPtr and RAM-preloaded StereoAudioData buffers with zero allocations or locks.
 * - Message / Timer Thread (timerCallback): Retires replaced RAM audio buffers and MidiTempoMap
 *   instances through a >=250 ms quarantine queue so the audio thread can never hit freed memory.
 * - Analyzer Background Thread: Runs streaming SuperFlux FFT, 2-pass tempo step detection, and
 *   Ellis (2007) dynamic programming offline to write bar-locked standard .mid tempo maps.
 */

#pragma once
#include <JuceHeader.h>
#include "RigMatrixEngine.h"
#include "ClickModule.h"

/// @brief Single precomputed tempo/time-signature segment inside a loaded MidiTempoMap.
struct TempoMapPoint
{
    int64_t samplePosition = 0;
    double  bpm = 120.0;
    int     timeSigNum = 4;
    int     timeSigDen = 2; // log2(den): 2 => /4, 3 => /8
    double  ppqAtPoint = 0.0;
};

/**
 * @brief Loads, evaluates, and safely edits standard .mid tempo maps.
 *        Supports RigMatrix's optional "RGMX_DOWNBEAT" text meta event (ignored by DAWs)
 *        to align Beat 1 of the Click without shifting any TEMPO events.
 */
class MidiTempoMap
{
public:
    std::vector<TempoMapPoint> points;
    bool hasLoadedMap = false;
    juce::String sourceMidiPath;

    void clear()
    {
        points.clear();
        hasLoadedMap = false;
        sourceMidiPath.clear();
    }

    /// @brief Parses TEMPO, TIME_SIGNATURE, and optional RGMX_DOWNBEAT meta events into a sample-indexed table.
    ///        Aligns ppqAtPoint so Click Beat 1 lands strictly on RGMX_DOWNBEAT without altering DAW ticks.
    bool loadFromMidiFile (const juce::File& midiFile, double targetSampleRate)
    {
        clear();
        if (!midiFile.existsAsFile()) return false;

        juce::FileInputStream fis (midiFile);
        if (!fis.openedOk()) return false;

        juce::MidiFile mf;
        if (!mf.readFrom (fis)) return false;

        short timeFormat = mf.getTimeFormat();
        if (timeFormat <= 0) return false;
        double ticksPerQuarter = (double) timeFormat;

        struct RawMetaEvent { double tick = 0.0; int type = 0; double bpm = 120.0; int num = 4; int den = 2; };
        std::vector<RawMetaEvent> rawEvents;
        double downbeatTick = -1.0;

        for (int t = 0; t < mf.getNumTracks(); ++t) {
            if (const auto* seq = mf.getTrack (t)) {
                for (int i = 0; i < seq->getNumEvents(); ++i) {
                    const auto& msg = seq->getEventPointer (i)->message;
                    if (msg.isTempoMetaEvent()) {
                        double spq = msg.getTempoSecondsPerQuarterNote();
                        if (spq > 0.0)
                            rawEvents.push_back ({ msg.getTimeStamp(), 1, juce::jlimit (30.0, 350.0, 60.0 / spq), 4, 2 });
                    } else if (msg.isTimeSignatureMetaEvent()) {
                        int n = 4, d = 4;
                        msg.getTimeSignatureInfo (n, d);
                        int denLog2 = (d == 1) ? 0 : ((d == 2) ? 1 : ((d == 8) ? 3 : ((d == 16) ? 4 : 2)));
                        rawEvents.push_back ({ msg.getTimeStamp(), 2, 120.0, juce::jlimit (1, 16, n), denLog2 });
                    } else if (msg.isTextMetaEvent() && msg.getTextFromTextMetaEvent() == "RGMX_DOWNBEAT") {
                        downbeatTick = msg.getTimeStamp();
                    }
                }
            }
        }
        if (rawEvents.empty()) return false;

        std::stable_sort (rawEvents.begin(), rawEvents.end(),
                          [](const RawMetaEvent& a, const RawMetaEvent& b) { return a.tick < b.tick; });

        double curBpm = 120.0, lastTick = 0.0, accumSamples = 0.0, accumPpq = 0.0;
        int curNum = 4, curDen = 2;
        double downbeatPpqShift = 0.0;

        for (const auto& ev : rawEvents) {
            double deltaQuarters = std::max (0.0, ev.tick - lastTick) / ticksPerQuarter;
            accumSamples += deltaQuarters * (60.0 / curBpm) * targetSampleRate;
            accumPpq     += deltaQuarters;
            lastTick      = ev.tick;

            if (ev.type == 1) curBpm = ev.bpm;
            if (ev.type == 2) { curNum = ev.num; curDen = ev.den; }

            int64_t sPos = (int64_t) std::llround (accumSamples);
            if (!points.empty() && std::abs (points.back().samplePosition - sPos) <= 2) {
                points.back().bpm = curBpm;
                points.back().timeSigNum = curNum;
                points.back().timeSigDen = curDen;
            } else {
                points.push_back ({ sPos, curBpm, curNum, curDen, accumPpq });
            }
        }

        if (points.front().samplePosition > 0)
            points.insert (points.begin(), { 0, points.front().bpm, points.front().timeSigNum, points.front().timeSigDen, 0.0 });

        // Align ppq so Beat 1 lands strictly on RGMX_DOWNBEAT when present (ignored by external DAW .mid files)
        if (downbeatTick > 0.0) {
            downbeatPpqShift = downbeatTick / ticksPerQuarter;
            for (auto& pt : points)
                pt.ppqAtPoint -= downbeatPpqShift;
        }

        hasLoadedMap = !points.empty();
        sourceMidiPath = midiFile.getFullPathName();
        return hasLoadedMap;
    }

    /// @brief Applies exact /2 or x2 tempo scaling by adjusting TPQ when possible (zero rounding drift),
    ///        rejecting edits that would push any segment outside [30..350] BPM. Atomic temp-file write.
    static bool scaleTempoInMidiFile (const juce::File& midiFile, double factor)
    {
        if (!midiFile.existsAsFile() || factor <= 0.0) return false;
        juce::MidiFile mf;
        {
            juce::FileInputStream fis (midiFile);
            if (!fis.openedOk() || !mf.readFrom (fis)) return false;
        }
        const short timeFmt = mf.getTimeFormat();
        if (timeFmt <= 0) return false;

        // Pass 1: reject scaling if any tempo event would clamp (prevents instant desync!)
        bool hasTempo = false;
        for (int t = 0; t < mf.getNumTracks(); ++t) {
            if (const auto* src = mf.getTrack (t)) {
                for (int i = 0; i < src->getNumEvents(); ++i) {
                    const auto& msg = src->getEventPointer (i)->message;
                    if (msg.isTempoMetaEvent()) {
                        double spq = msg.getTempoSecondsPerQuarterNote();
                        if (spq > 0.0) {
                            double nextBpm = (60.0 / spq) * factor;
                            if (nextBpm < 30.0 || nextBpm > 350.0)
                                return false;
                            hasTempo = true;
                        }
                    }
                }
            }
        }
        if (!hasTempo) return false;

        // Choose exact zero-rounding TPQ/timestamp scaling for /2 and x2
        short newTpq = timeFmt;
        double tsScale = factor;
        if (std::abs (factor - 0.5) < 1e-6 && timeFmt * 2 <= 3840) {
            newTpq = (short) (timeFmt * 2);
            tsScale = 1.0; // exact integer timestamps preserved bit-for-bit!
        } else if (std::abs (factor - 2.0) < 1e-6 && (timeFmt % 2) == 0 && (timeFmt / 2) >= 240) {
            newTpq = (short) (timeFmt / 2);
            tsScale = 1.0; // exact integer timestamps preserved bit-for-bit!
        }

        juce::MidiFile outMf;
        outMf.setTicksPerQuarterNote (newTpq);
        for (int t = 0; t < mf.getNumTracks(); ++t) {
            const auto* src = mf.getTrack (t);
            if (src == nullptr) continue;
            juce::MidiMessageSequence dst;
            for (int i = 0; i < src->getNumEvents(); ++i) {
                auto msg = src->getEventPointer (i)->message;
                double ts = (tsScale == 1.0) ? msg.getTimeStamp() : std::round (msg.getTimeStamp() * tsScale);
                if (msg.isTempoMetaEvent()) {
                    double spq = msg.getTempoSecondsPerQuarterNote();
                    if (spq > 0.0) {
                        double newBpm = (60.0 / spq) * factor;
                        int newUs = (int) std::llround (60000000.0 / newBpm);
                        msg = juce::MidiMessage::tempoMetaEvent (newUs);
                    }
                }
                msg.setTimeStamp (ts);
                dst.addEvent (msg);
            }
            dst.updateMatchedPairs();
            outMf.addTrack (dst);
        }
        juce::TemporaryFile temp (midiFile);
        {
            juce::FileOutputStream fos (temp.getFile());
            if (!fos.openedOk() || !outMf.writeTo (fos)) return false;
            fos.flush();
            if (fos.getStatus().failed()) return false;
        }
        return temp.overwriteTargetFileWithTemporary();
    }

    /// @brief Moves the optional RGMX_DOWNBEAT marker by +-deltaBeats inside the first bar without
    ///        altering any TEMPO timestamps. Written atomically via juce::TemporaryFile.
    static bool shiftDownbeatInMidiFile (const juce::File& midiFile, int deltaBeats)
    {
        if (!midiFile.existsAsFile() || deltaBeats == 0) return false;
        juce::MidiFile mf;
        {
            juce::FileInputStream fis (midiFile);
            if (!fis.openedOk() || !mf.readFrom (fis)) return false;
        }
        const short tpq = mf.getTimeFormat();
        if (tpq <= 0 || mf.getNumTracks() <= 0) return false;

        int sigNum = 4, sigDen = 4;
        double oldDbTick = 0.0;
        bool foundDb = false;

        for (int t = 0; t < mf.getNumTracks(); ++t) {
            if (const auto* src = mf.getTrack (t)) {
                for (int i = 0; i < src->getNumEvents(); ++i) {
                    const auto& msg = src->getEventPointer (i)->message;
                    if (msg.isTimeSignatureMetaEvent())
                        msg.getTimeSignatureInfo (sigNum, sigDen);
                    else if (msg.isTextMetaEvent() && msg.getTextFromTextMetaEvent() == "RGMX_DOWNBEAT") {
                        oldDbTick = msg.getTimeStamp();
                        foundDb = true;
                    }
                }
            }
        }
        const int beatsPerBar = (sigDen == 8 && (sigNum % 3 == 0)) ? 3 : std::max (1, sigNum);
        const double barTicks = (double) (beatsPerBar * tpq);
        double newDbTick = oldDbTick + (double) (deltaBeats * tpq);
        while (newDbTick < 0.0)       newDbTick += barTicks;
        while (newDbTick >= barTicks) newDbTick -= barTicks;
        newDbTick = std::round (newDbTick);

        juce::MidiFile outMf;
        outMf.setTicksPerQuarterNote (tpq);
        bool inserted = false;
        for (int t = 0; t < mf.getNumTracks(); ++t) {
            const auto* src = mf.getTrack (t);
            if (src == nullptr) continue;
            juce::MidiMessageSequence dst;
            for (int i = 0; i < src->getNumEvents(); ++i) {
                auto msg = src->getEventPointer (i)->message;
                double ts = msg.getTimeStamp();
                if (msg.isTextMetaEvent() && msg.getTextFromTextMetaEvent() == "RGMX_DOWNBEAT") {
                    if (!inserted && newDbTick > 0.0) {
                        msg.setTimeStamp (newDbTick);
                        dst.addEvent (msg);
                        inserted = true;
                    }
                    continue;
                }
                msg.setTimeStamp (ts);
                dst.addEvent (msg);
            }
            if (t == 0 && !inserted && newDbTick > 0.0) {
                dst.addEvent (juce::MidiMessage::textMetaEvent (1, "RGMX_DOWNBEAT"), newDbTick);
                inserted = true;
            }
            dst.sort();
            dst.updateMatchedPairs();
            outMf.addTrack (dst);
        }
        juce::TemporaryFile temp (midiFile);
        {
            juce::FileOutputStream fos (temp.getFile());
            if (!fos.openedOk() || !outMf.writeTo (fos)) return false;
            fos.flush();
            if (fos.getStatus().failed()) return false;
        }
        (void) foundDb;
        return temp.overwriteTargetFileWithTemporary();
    }

    TempoMapPoint evaluateAtSample (int64_t samplePos, double sampleRate) const noexcept
    {
        if (!hasLoadedMap || points.empty())
            return { 0, 120.0, 4, 2, 0.0 };

        size_t idx = 0;
        for (size_t i = 1; i < points.size(); ++i) {
            if (points[i].samplePosition <= samplePos) idx = i;
            else break;
        }
        const auto& pt = points[idx];
        double dtSec = (double) std::max ((int64_t) 0, samplePos - pt.samplePosition) / std::max (8000.0, sampleRate);
        return { pt.samplePosition, pt.bpm, pt.timeSigNum, pt.timeSigDen, pt.ppqAtPoint + dtSec * (pt.bpm / 60.0) };
    }
};

struct BackingTrackEntry
{
    juce::String title;
    juce::String audioFilePath;
    juce::String midiFilePath;
    double manualBpm = 120.0;
    int manualNum = 4;
    int manualDen = 2;
    int sectionTag = 0; // 0=None, 1=A, 2=B, 3=C, 4=D
};

/**
 * @brief Offline audio-to-MIDI tempo map analyzer using streaming SuperFlux FFT (log-compressed,
 *        +-1 bin max-filter) and a time-varying Ellis (2007) Dynamic Programming beat tracker.
 *        Tracks human drift and abrupt mid-song tempo shifts (octave-locked across 14 s windows).
 */
class TempoMapAnalyzer
{
public:
    static bool generateMidiTempoMapFromAudio (const juce::File& audioFile,
                                               juce::AudioFormatManager& fmtMgr,
                                               const juce::File& outMidiFile,
                                               std::function<void (double)> onProgress = nullptr)
    {
        std::unique_ptr<juce::AudioFormatReader> reader (fmtMgr.createReaderFor (audioFile));
        if (reader == nullptr || reader->sampleRate <= 8000.0 || reader->lengthInSamples <= 0)
            return false;

        const double sr = reader->sampleRate;
        const int64_t totalSamples = reader->lengthInSamples;

        // SuperFlux FFT parameters (~23 ms window, ~5.8 ms hop across 44.1 / 48 kHz)
        const int fftSize = (sr >= 64000.0) ? 2048 : 1024;
        const int hop = fftSize / 4;
        if (totalSamples < (int64_t) fftSize * 8) return false;

        const double envRate = sr / (double) hop;
        const int nF = (int) ((totalSamples - fftSize) / hop);
        if (nF < 300) return false;

        // Precompute Hann window
        std::vector<float> hann ((size_t) fftSize);
        for (int i = 0; i < fftSize; ++i)
            hann[(size_t) i] = 0.5f * (1.0f - std::cos (2.0f * juce::MathConstants<float>::pi * (float) i / (float) (fftSize - 1)));

        // Iterative radix-2 FFT (pure C++, zero external dependencies)
        auto runFft = [] (std::vector<float>& re, std::vector<float>& im) {
            const size_t n = re.size();
            for (size_t i = 1, j = 0; i < n; ++i) {
                size_t bit = n >> 1;
                for (; j & bit; bit >>= 1) j ^= bit;
                j ^= bit;
                if (i < j) { std::swap (re[i], re[j]); std::swap (im[i], im[j]); }
            }
            for (size_t len = 2; len <= n; len <<= 1) {
                const float ang = -2.0f * juce::MathConstants<float>::pi / (float) len;
                const float wr = std::cos (ang), wi = std::sin (ang);
                for (size_t i = 0; i < n; i += len) {
                    float cr = 1.0f, ci = 0.0f;
                    for (size_t j = 0; j < len / 2; ++j) {
                        const float ur = re[i + j], ui = im[i + j];
                        const float vr = re[i + j + len / 2] * cr - im[i + j + len / 2] * ci;
                        const float vi = re[i + j + len / 2] * ci + im[i + j + len / 2] * cr;
                        re[i + j] = ur + vr; im[i + j] = ui + vi;
                        re[i + j + len / 2] = ur - vr; im[i + j + len / 2] = ui - vi;
                        const float nxt = cr * wr - ci * wi;
                        ci = cr * wi + ci * wr;
                        cr = nxt;
                    }
                }
            }
        };

        const int nBins = fftSize / 2;
        const int b40   = std::max (1, (int) (40.0 * (double) fftSize / sr));
        const int b180  = std::max (b40 + 1, (int) (180.0 * (double) fftSize / sr));
        const int b2500 = std::min (nBins - 1, (int) (2500.0 * (double) fftSize / sr));
        const int b10k  = std::min (nBins, (int) (10000.0 * (double) fftSize / sr));

        std::vector<float> fluxAll   ((size_t) nF, 0.0f);
        std::vector<float> fluxLow   ((size_t) nF, 0.0f);
        std::vector<float> fluxSnare ((size_t) nF, 0.0f);

        std::vector<float> prev1 ((size_t) nBins, 0.0f), prev2 ((size_t) nBins, 0.0f), cur ((size_t) nBins, 0.0f);
        std::vector<float> re ((size_t) fftSize, 0.0f), im ((size_t) fftSize, 0.0f);

        // Stream audio in chunks (~1.5 MB peak RAM even for long concert medleys)
        const int chunkFrames = 256;
        const int chunkSamples = chunkFrames * hop + fftSize;
        juce::AudioBuffer<float> readBuf ((int) std::min ((unsigned int) 2, reader->numChannels), chunkSamples);
        std::vector<float> monoChunk ((size_t) chunkSamples, 0.0f);

        for (int fBase = 0; fBase < nF; fBase += chunkFrames) {
            const int framesHere = std::min (chunkFrames, nF - fBase);
            const int64_t sampleStart = (int64_t) fBase * (int64_t) hop;
            const int toRead = (int) std::min ((int64_t) ((framesHere - 1) * hop + fftSize), totalSamples - sampleStart);
            readBuf.clear();
            reader->read (&readBuf, 0, toRead, sampleStart, true, true);
            const int nCh = readBuf.getNumChannels();
            for (int i = 0; i < toRead; ++i)
                monoChunk[(size_t) i] = (nCh > 1) ? 0.5f * (readBuf.getSample (0, i) + readBuf.getSample (1, i))
                                                  : readBuf.getSample (0, i);

            for (int k = 0; k < framesHere; ++k) {
                const int f = fBase + k;
                const int off = k * hop;
                for (int i = 0; i < fftSize; ++i) {
                    re[(size_t) i] = monoChunk[(size_t) (off + i)] * hann[(size_t) i];
                    im[(size_t) i] = 0.0f;
                }
                runFft (re, im);
                float sL = 0.0f, sM = 0.0f, sH = 0.0f;
                for (int b = b40; b < b10k; ++b) {
                    const float m = std::log1p (100.0f * std::sqrt (re[(size_t) b] * re[(size_t) b] + im[(size_t) b] * im[(size_t) b]));
                    cur[(size_t) b] = m;
                    // Max-filter reference across +-1 bin (SuperFlux vibrato / sustained-guitar suppression)
                    float ref = std::max (prev1[(size_t) b], prev2[(size_t) b]);
                    if (b > b40)      ref = std::max (ref, prev1[(size_t) (b - 1)]);
                    if (b + 1 < b10k) ref = std::max (ref, prev1[(size_t) (b + 1)]);
                    const float d = m - ref;
                    if (d > 0.0f) {
                        if (b < b180)       sL += d;
                        else if (b < b2500) sM += d;
                        else                sH += d;
                    }
                }
                fluxLow[(size_t) f]   = sL;
                fluxSnare[(size_t) f] = sM * 0.60f + sH * 0.70f;
                fluxAll[(size_t) f]   = sL * 2.00f + sM * 0.45f + sH * 0.35f;
                prev2.swap (prev1);
                prev1 = cur;
            }
            if (onProgress && ((fBase / chunkFrames) % 4 == 0))
                onProgress (0.52 * (double) (fBase + framesHere) / (double) nF);
        }

        // Local mean subtraction (0.5 s window) + robust 98th-percentile normalization
        auto whiten = [] (std::vector<float>& v, double rate) {
            const int half = std::max (2, (int) std::llround (0.25 * rate));
            std::vector<double> pref (v.size() + 1, 0.0);
            for (size_t i = 0; i < v.size(); ++i) pref[i + 1] = pref[i] + (double) v[i];
            std::vector<float> out (v.size(), 0.0f);
            for (size_t i = 0; i < v.size(); ++i) {
                const size_t a = (i > (size_t) half) ? (i - (size_t) half) : 0;
                const size_t b = std::min (v.size(), i + (size_t) half + 1);
                out[i] = std::max (0.0f, v[i] - (float) ((pref[b] - pref[a]) / (double) (b - a)));
            }
            std::vector<float> samp;
            const size_t step = std::max ((size_t) 1, out.size() / 2000);
            samp.reserve (out.size() / step + 1);
            for (size_t i = 0; i < out.size(); i += step) samp.push_back (out[i]);
            if (!samp.empty()) {
                std::sort (samp.begin(), samp.end());
                const float p98 = std::max (1e-6f, samp[(size_t) ((double) (samp.size() - 1) * 0.98)]);
                for (float& x : out) x = std::min (2.5f, x / p98);
            }
            v.swap (out);
        };
        whiten (fluxAll, envRate);
        whiten (fluxLow, envRate);
        whiten (fluxSnare, envRate);

        // Gaussian smoothing (sigma = 10 ms) for Ellis dynamic-programming objective
        std::vector<float> obf ((size_t) nF, 0.0f);
        const int gRad = std::max (1, (int) std::llround (0.025 * envRate));
        const double gSig = 0.010 * envRate;
        std::vector<float> gK ((size_t) (2 * gRad + 1));
        float gSum = 0.0f;
        for (int d = -gRad; d <= gRad; ++d) {
            gK[(size_t) (d + gRad)] = (float) std::exp (-0.5 * ((double) d / gSig) * ((double) d / gSig));
            gSum += gK[(size_t) (d + gRad)];
        }
        for (float& x : gK) x /= gSum;
        for (int i = 0; i < nF; ++i) {
            float acc = 0.0f;
            for (int d = -gRad; d <= gRad; ++d)
                acc += gK[(size_t) (d + gRad)] * fluxAll[(size_t) juce::jlimit (0, nF - 1, i + d)];
            obf[(size_t) i] = acc;
        }

        // 1) Windowed SuperFlux tempogram (14 s window, 4 s hop, 60..190 BPM)
        //    Handles abrupt tempo shifts (e.g. Fade to Black @ 3:53: 114 -> 120 -> 137 -> 142 BPM)
        auto acRange = [&] (int sF, int eF, double bpm, bool applyPrior) -> double {
            const double lag = envRate * 60.0 / bpm;
            auto corr = [&] (double L) -> double {
                const int L0 = (int) std::floor (L);
                const double fr = L - (double) L0;
                const int lim = eF - L0 - 1;
                if (L0 <= 0 || lim <= sF) return 0.0;
                double sum = 0.0;
                for (int i = sF; i < lim; ++i)
                    sum += (double) obf[(size_t) i] * ((double) obf[(size_t) (i + L0)] * (1.0 - fr) + (double) obf[(size_t) (i + L0 + 1)] * fr);
                return sum / (double) (lim - sF);
            };
            const double raw = corr (lag) + 0.85 * corr (2.0 * lag) + 0.40 * corr (3.0 * lag) + 0.75 * corr (4.0 * lag);
            if (!applyPrior) return raw;
            const double ld = std::log2 (bpm / 110.0);
            return raw * (0.85 + 0.15 * std::exp (-0.5 * (ld / 0.70) * (ld / 0.70)));
        };

        const int winF = std::min (nF, std::max (64, (int) std::llround (14.0 * envRate)));
        const int hopF = std::max (32, (int) std::llround (4.0 * envRate));
        std::vector<double> winCenterF, winRawBpm, winPeakSc;
        for (int ws = 0; ws < nF; ws += hopF) {
            const int we = std::min (nF, ws + winF);
            const int actualWs = std::max (0, we - winF);
            if (we - actualWs < std::min (nF, (int) (5.0 * envRate))) break;
            double bestB = 120.0, bestS = -1.0;
            for (int b = 60; b <= 190; ++b) {
                const double sc = acRange (actualWs, we, (double) b, true);
                if (sc > bestS) { bestS = sc; bestB = (double) b; }
            }
            winCenterF.push_back (0.5 * (double) (actualWs + we));
            winRawBpm.push_back (bestB);
            winPeakSc.push_back (bestS);
            if (onProgress)
                onProgress (0.52 + 0.16 * (double) we / (double) std::max (1, nF));
        }

        if (winRawBpm.empty()) return false;

        // Anchor octave continuity from the strongest rhythmic window and propagate both directions
        size_t anchorIdx = 0;
        for (size_t i = 1; i < winPeakSc.size(); ++i)
            if (winPeakSc[i] > winPeakSc[anchorIdx]) anchorIdx = i;

        std::vector<double> winBpm = winRawBpm;
        auto lockAndRefine = [&] (size_t idx, double refBpm) {
            if (winPeakSc[idx] < 0.012) {
                winBpm[idx] = refBpm;
                return;
            }
            double bestB = winRawBpm[idx];
            if (refBpm > 0.0) {
                const double cands[3] = { bestB, bestB * 2.0, bestB * 0.5 };
                double bestDist = 1e9;
                for (double c : cands) {
                    if (c < 55.0 || c > 210.0) continue;
                    const double d = std::abs (std::log2 (c / refBpm));
                    if (d < bestDist) { bestDist = d; bestB = c; }
                }
            }
            const int we = std::min (nF, (int) std::llround (winCenterF[idx] + 0.5 * (double) winF));
            const int ws = std::max (0, we - winF);
            double rb = bestB, rs = -1.0;
            for (double cb = std::max (55.0, bestB - 2.0); cb <= std::min (210.0, bestB + 2.0); cb += 0.25) {
                const double sc = acRange (ws, we, cb, false);
                if (sc > rs) { rs = sc; rb = cb; }
            }
            winBpm[idx] = rb;
        };

        lockAndRefine (anchorIdx, 0.0);
        for (size_t i = anchorIdx + 1; i < winBpm.size(); ++i)
            lockAndRefine (i, winBpm[i - 1]);
        for (size_t i = anchorIdx; i > 0; --i)
            lockAndRefine (i - 1, winBpm[i]);

        // 3-point median filter to reject single-window fill/break glitches
        std::vector<double> medBpm = winBpm;
        for (size_t i = 0; i < winBpm.size(); ++i) {
            const double a = (i > 0) ? winBpm[i - 1] : winBpm[i];
            const double b = winBpm[i];
            const double c = (i + 1 < winBpm.size()) ? winBpm[i + 1] : winBpm[i];
            double t[3] = { a, b, c };
            std::sort (t, t + 3);
            medBpm[i] = t[1];
        }

        // Compute median tempo (for 6/8 vs 3/4 tie-break & fallback)
        std::vector<double> sortedBpm = medBpm;
        std::sort (sortedBpm.begin(), sortedBpm.end());
        const double estBpm = sortedBpm[sortedBpm.size() / 2];

        // Unnormalized autocorrelation sum over [sF, eF) for maximum-likelihood step-point search
        auto acSum = [&] (int sF, int eF, double bpm) -> double {
            const double lag = envRate * 60.0 / bpm;
            auto corr = [&] (double L) -> double {
                const int L0 = (int) std::floor (L);
                const double fr = L - (double) L0;
                const int lim = eF - L0 - 1;
                if (L0 <= 0 || lim <= sF) return 0.0;
                double sum = 0.0;
                for (int i = sF; i < lim; ++i)
                    sum += (double) obf[(size_t) i] * ((double) obf[(size_t) (i + L0)] * (1.0 - fr) + (double) obf[(size_t) (i + L0 + 1)] * fr);
                return sum;
            };
            return corr (lag) + 0.85 * corr (2.0 * lag) + 0.40 * corr (3.0 * lag) + 0.75 * corr (4.0 * lag);
        };

        // Step 2 (Pass 2): Conservative Tempo Step Detection between stable 3-window plateaus.
        //         Maximizes joint two-segment autocorrelation acSum(lo, c, pre) + acSum(c, hi, post)
        //         to snap abrupt transitions cleanly (e.g. Fade to Black @ 3:53) while rejecting
        //         fills, outro noise, and gradual accelerandi/ritardandi.
        //         Eliminates linear interpolation ramps at abrupt mid-song tempo changes
        //         while rejecting drum fills, outro noise, and gradual accelerandi/ritardandi.
        struct TempoStep { int cpF; size_t wPre; size_t wPost; };
        std::vector<TempoStep> tempoSteps;
        {
            const double minJumpRatio = 0.075;      // >= 7.5% tempo change
            const double maxPlateauSpread = 0.035;  // <= ~2.5% octave-log spread across 3 windows
            const double minStepScore = 0.015;
            size_t lastEndIdx = 0;

            for (size_t i = 3; i + 3 < medBpm.size(); ++i) {
                if (i < lastEndIdx + 2) continue;

                const double preMin = std::min ({ medBpm[i - 3], medBpm[i - 2], medBpm[i - 1] });
                const double preMax = std::max ({ medBpm[i - 3], medBpm[i - 2], medBpm[i - 1] });
                if (std::abs (std::log2 (preMax / std::max (1.0, preMin))) > maxPlateauSpread) continue;
                const double bpmPre = (medBpm[i - 3] + medBpm[i - 2] + medBpm[i - 1]) / 3.0;

                for (size_t k = 0; k <= 1 && (i + k + 2) < medBpm.size(); ++k) {
                    const double postMin = std::min ({ medBpm[i + k], medBpm[i + k + 1], medBpm[i + k + 2] });
                    const double postMax = std::max ({ medBpm[i + k], medBpm[i + k + 1], medBpm[i + k + 2] });
                    if (std::abs (std::log2 (postMax / std::max (1.0, postMin))) > maxPlateauSpread) continue;
                    const double bpmPost = (medBpm[i + k] + medBpm[i + k + 1] + medBpm[i + k + 2]) / 3.0;

                    if (std::abs (std::log2 (bpmPost / bpmPre)) < std::log2 (1.0 + minJumpRatio)) continue;
                    if (winPeakSc[i - 1] < minStepScore && winPeakSc[i + k] < minStepScore) continue;

                    const int loF = std::max (0, (int) std::llround (winCenterF[i - 1]) - (int) (4.0 * envRate));
                    const int hiF = std::min (nF - 1, (int) std::llround (winCenterF[i + k + 1]) + (int) (4.0 * envRate));
                    const int searchLo = std::max (loF + (int) (3.0 * envRate), (int) std::llround (winCenterF[i - 1] - 2.0 * envRate));
                    const int searchHi = std::min (hiF - (int) (3.0 * envRate), (int) std::llround (winCenterF[i + k] + 2.0 * envRate));
                    if (searchHi <= searchLo) continue;

                    const int coarseStep = std::max (1, (int) std::llround (0.4 * envRate));
                    int bestC = (searchLo + searchHi) / 2;
                    double bestSc = -1e18;
                    for (int c = searchLo; c <= searchHi; c += coarseStep) {
                        const double sc = acSum (loF, c, bpmPre) + acSum (c, hiF, bpmPost);
                        if (sc > bestSc) { bestSc = sc; bestC = c; }
                    }
                    const int fineLo = std::max (searchLo, bestC - coarseStep);
                    const int fineHi = std::min (searchHi, bestC + coarseStep);
                    const int fineStep = std::max (1, (int) std::llround (0.08 * envRate));
                    for (int c = fineLo; c <= fineHi; c += fineStep) {
                        const double sc = acSum (loF, c, bpmPre) + acSum (c, hiF, bpmPost);
                        if (sc > bestSc) { bestSc = sc; bestC = c; }
                    }

                    const double singlePre  = acSum (loF, hiF, bpmPre);
                    const double singlePost = acSum (loF, hiF, bpmPost);
                    const double gain = bestSc / std::max (1e-9, std::max (singlePre, singlePost));
                    if (gain > 1.03) {
                        // Snap boundary to nearest strong onset peak within +-250 ms
                        const int snapRad = (int) std::llround (0.25 * envRate);
                        int snapC = bestC;
                        float bestOn = -1.0f;
                        for (int f = std::max (0, bestC - snapRad); f <= std::min (nF - 1, bestC + snapRad); ++f) {
                            if (obf[(size_t) f] > bestOn) { bestOn = obf[(size_t) f]; snapC = f; }
                        }
                        tempoSteps.push_back ({ snapC, i - 1, i + k });
                        lastEndIdx = i + k + 1;
                        break;
                    }
                }
            }
        }

        // Build piecewise-smooth localPeriod[i] with hard step discontinuities at each accepted tempo step
        std::vector<double> localPeriod ((size_t) nF);
        auto interpMedBpm = [&] (int frame, size_t minW, size_t maxW) -> double {
            const double f = (double) frame;
            if (f <= winCenterF[minW]) return medBpm[minW];
            if (f >= winCenterF[maxW]) return medBpm[maxW];
            for (size_t wi = minW; wi + 1 <= maxW; ++wi) {
                if (f <= winCenterF[wi + 1]) {
                    const double t0 = winCenterF[wi], t1 = winCenterF[wi + 1];
                    const double u = juce::jlimit (0.0, 1.0, (f - t0) / std::max (1.0, t1 - t0));
                    return medBpm[wi] * (1.0 - u) + medBpm[wi + 1] * u;
                }
            }
            return medBpm[maxW];
        };

        std::vector<int> segBounds;
        segBounds.reserve (tempoSteps.size() + 2);
        segBounds.push_back (0);
        for (const auto& st : tempoSteps) segBounds.push_back (st.cpF);
        segBounds.push_back (nF);

        for (size_t s = 0; s + 1 < segBounds.size(); ++s) {
            const int s0 = segBounds[s], s1 = segBounds[s + 1];
            const size_t wLo = (s == 0) ? 0 : tempoSteps[s - 1].wPost;
            const size_t wHi = (s < tempoSteps.size()) ? tempoSteps[s].wPre : (medBpm.size() - 1);
            for (int i = s0; i < s1; ++i) {
                const double bpm = (wLo <= wHi) ? interpMedBpm (i, wLo, wHi)
                                                : medBpm[juce::jlimit<size_t> (0, medBpm.size() - 1, wLo)];
                localPeriod[(size_t) i] = envRate * 60.0 / std::max (40.0, bpm);
            }
        }
        if (onProgress) onProgress (0.70);

        // Step 3: Time-Varying Ellis (2007) Dynamic Programming Beat Tracker.
        //         Penalizes log-ratio deviation from localPeriod[i] (tightness = 95.0) so tracked
        //         beats follow both human drift and sharp tempo steps without octave jumps.
        //    Uses localPeriod[i] so mid-song tempo changes lock in within 1–2 beats!
        const double tightness = 95.0;
        std::vector<double> cumScore ((size_t) nF, 0.0);
        std::vector<int> backLink ((size_t) nF, -1);
        for (int i = 0; i < nF; ++i) {
            const double p = localPeriod[(size_t) i];
            const double invP = 1.0 / p;
            const int minLag = std::max (4, (int) std::llround (p * 0.55));
            const int maxLag = std::min (i, (int) std::llround (p * 1.80));
            double bestPrev = 0.0;
            int bestIdx = -1;
            if (maxLag >= minLag) {
                bestPrev = -1e18;
                for (int lag = minLag; lag <= maxLag; ++lag) {
                    const double r = std::log ((double) lag * invP);
                    const double sc = cumScore[(size_t) (i - lag)] - tightness * r * r;
                    if (sc > bestPrev) { bestPrev = sc; bestIdx = i - lag; }
                }
            }
            cumScore[(size_t) i] = (double) obf[(size_t) i] + bestPrev;
            backLink[(size_t) i] = bestIdx;
            if (onProgress && (i % 4096 == 0))
                onProgress (0.70 + 0.25 * (double) i / (double) nF);
        }

        int bestEnd = nF - 1;
        double bestEndSc = -1e18;
        for (int i = std::max (0, nF - (int) (localPeriod.back() * 3.0)); i < nF; ++i) {
            if (cumScore[(size_t) i] > bestEndSc) { bestEndSc = cumScore[(size_t) i]; bestEnd = i; }
        }
        std::vector<int> beats;
        for (int idx = bestEnd; idx >= 0; idx = backLink[(size_t) idx])
            beats.push_back (idx);
        std::reverse (beats.begin(), beats.end());
        if (beats.size() < 8) return false;

        // Step 4: Active-beat meter (4/4 vs 3/4 vs 6/8) & downbeat scoring.
        //         Filters out quiet frames below 40% of median beat energy so silent intros and breaks
        //         cannot bias kick (Beat 1) vs snare backbeat (Beats 2/4) ratios.
        std::vector<float> beatEnergies;
        beatEnergies.reserve (beats.size());
        for (int f : beats)
            beatEnergies.push_back (fluxLow[(size_t) f] + fluxSnare[(size_t) f]);
        float activeBeatFloor = 0.0f;
        if (!beatEnergies.empty()) {
            auto sbe = beatEnergies;
            std::sort (sbe.begin(), sbe.end());
            activeBeatFloor = sbe[sbe.size() / 2] * 0.40f;
        }

        auto meterScore = [&] (int bpb, int& outShift) -> double {
            double bestS = -1.0;
            outShift = 0;
            for (int sh = 0; sh < bpb; ++sh) {
                double k1 = 0.0, k3 = 0.0, kO = 0.0, sB = 0.0, s1 = 0.0;
                int c1 = 0, c3 = 0, cO = 0, cB = 0;
                for (size_t bi = 0; bi < beats.size(); ++bi) {
                    const int f = beats[bi];
                    if (beatEnergies[bi] < activeBeatFloor) continue;
                    const int pos = ((int) bi + bpb - sh) % bpb;
                    if (pos == 0) {
                        k1 += (double) fluxLow[(size_t) f];
                        s1 += (double) fluxSnare[(size_t) f];
                        ++c1;
                    } else {
                        if (bpb == 4 && pos == 2) { k3 += (double) fluxLow[(size_t) f]; ++c3; }
                        kO += (double) fluxLow[(size_t) f];
                        ++cO;
                        if ((bpb == 4 && (pos == 1 || pos == 3)) || (bpb == 3 && pos == 2)) {
                            sB += (double) fluxSnare[(size_t) f];
                            ++cB;
                        }
                    }
                }
                const double kr = (k1 / (double) std::max (1, c1)) / std::max (0.05, kO / (double) std::max (1, cO));
                const double sr = (sB / (double) std::max (1, cB)) / std::max (0.05, s1 / (double) std::max (1, c1));
                const double k1vs3 = (bpb == 4 && c3 > 0) ? ((k1 / (double) std::max (1, c1)) / std::max (0.05, k3 / (double) c3)) : 1.0;
                const double sc = 0.50 * kr + 0.40 * sr + 0.10 * juce::jlimit (0.5, 2.0, k1vs3);
                if (sc > bestS) { bestS = sc; outShift = sh; }
            }
            return bestS;
        };

        int sh4 = 0, sh3 = 0;
        const double sc4 = meterScore (4, sh4);
        const double sc3 = meterScore (3, sh3);
        int sigNum = 4, sigDen = 4, downbeatBeatIdx = sh4;
        if (sc3 > sc4 * 1.15) {
            if (estBpm >= 138.0) { sigNum = 6; sigDen = 8; }
            else                 { sigNum = 3; sigDen = 4; }
            downbeatBeatIdx = sh3;
        }
        if (downbeatBeatIdx < 0 || downbeatBeatIdx >= (int) beats.size())
            downbeatBeatIdx = 0;

        // Step 4b: Conservative single-section meter change-point detection (4/4 <-> 3/4).
        //          Uses bounded [0..1] cosine autocorrelation on snare, kick, and global flux.
        //          Snaps to a nearby Pass 2 tempo step when present so combined tempo + meter
        //          transitions (e.g. Slice Of Your Pie @ 2:42) align cleanly on the exact bar.
        bool hasMeterChange = false;
        int meterSplitBeat = (int) beats.size();
        int sigNum2 = sigNum, sigDen2 = sigDen;
        if (beats.size() >= 64) {
            const size_t nB = beats.size();
            std::vector<double> bL (nB), bS (nB), bA (nB);
            for (size_t i = 0; i < nB; ++i) {
                const int f = beats[i];
                bL[i] = (double) fluxLow[(size_t) f];
                bS[i] = (double) fluxSnare[(size_t) f];
                bA[i] = (double) obf[(size_t) f];
            }
            auto segCos = [] (const std::vector<double>& v, size_t b0, size_t b1, int lag) -> double {
                if (b1 <= b0 + (size_t) lag + 2) return 0.0;
                double num = 0.0, da = 0.0, db = 0.0;
                for (size_t i = b0; i + (size_t) lag < b1; ++i) {
                    const double a = v[i], b = v[i + (size_t) lag];
                    num += a * b; da += a * a; db += b * b;
                }
                return (da > 1e-6 && db > 1e-6) ? (num / std::sqrt (da * db)) : 0.0;
            };
            auto meterFit = [&] (size_t b0, size_t b1, int bpb) -> double {
                return 0.45 * segCos (bS, b0, b1, bpb)
                     + 0.25 * segCos (bL, b0, b1, bpb)
                     + 0.30 * segCos (bA, b0, b1, bpb);
            };
            const double bestSingle = std::max (meterFit (0, nB, 3), meterFit (0, nB, 4));
            double bestTwo = -1e9;
            size_t bestSplit = 0;
            int bestM1 = 4, bestM2 = 4;
            double bestS1 = 0.0, bestAlt1 = 0.0, bestS2 = 0.0, bestAlt2 = 0.0;
            for (size_t s = 24; s + 24 <= nB; ++s) {
                const double a3 = meterFit (0, s, 3), a4 = meterFit (0, s, 4);
                const double b3 = meterFit (s, nB, 3), b4 = meterFit (s, nB, 4);
                const double opt43 = (a4 * (double) s + b3 * (double) (nB - s)) / (double) nB;
                const double opt34 = (a3 * (double) s + b4 * (double) (nB - s)) / (double) nB;
                if (opt43 > bestTwo) {
                    bestTwo = opt43; bestSplit = s; bestM1 = 4; bestM2 = 3;
                    bestS1 = a4; bestAlt1 = a3; bestS2 = b3; bestAlt2 = b4;
                }
                if (opt34 > bestTwo) {
                    bestTwo = opt34; bestSplit = s; bestM1 = 3; bestM2 = 4;
                    bestS1 = a3; bestAlt1 = a4; bestS2 = b4; bestAlt2 = b3;
                }
            }
            const double gain = bestTwo - bestSingle;
            if (gain >= 0.04 && (bestS1 - bestAlt1) >= 0.06 && (bestS2 - bestAlt2) >= 0.06) {
                // Prefer snapping to a nearby Pass 2 tempo step when one exists in the transition window
                size_t snappedSplit = bestSplit;
                double bestStepDist = 1e9;
                for (const auto& st : tempoSteps) {
                    auto it = std::lower_bound (beats.begin(), beats.end(), st.cpF);
                    if (it == beats.end()) continue;
                    const size_t sb = (size_t) (it - beats.begin());
                    if (sb >= 24 && sb + 24 <= nB) {
                        const double distSec = std::abs ((double) (beats[sb] - beats[bestSplit])) / envRate;
                        if (distSec <= 35.0 && distSec < bestStepDist) {
                            const double sa1 = meterFit (0, sb, bestM1), saAlt = meterFit (0, sb, bestM2);
                            const double sb2 = meterFit (sb, nB, bestM2), sbAlt = meterFit (sb, nB, bestM1);
                            const double sGain = (sa1 * (double) sb + sb2 * (double) (nB - sb)) / (double) nB - bestSingle;
                            if (sGain >= 0.03 && (sa1 - saAlt) >= 0.06 && (sb2 - sbAlt) >= 0.06) {
                                bestStepDist = distSec;
                                snappedSplit = sb;
                            }
                        }
                    }
                }
                hasMeterChange = true;
                sigNum = bestM1; sigDen = 4;
                sigNum2 = bestM2; sigDen2 = 4;
                downbeatBeatIdx = (sigNum == 3) ? sh3 : sh4;

                // Snap onto the strongest re-entry transient (silence -> big hit) within +-4.0 s
                // of the tempo step so combined break + meter transitions (e.g. Slice Of Your Pie
                // @ 2:44.95) land strictly on the exact musical slam instead of inside the silence.
                int slamBeat = (int) snappedSplit;
                {
                    const int winRad = std::max (4, (int) std::llround (4.0 * envRate / std::max (1.0, (double) (beats[std::min (nB - 1, snappedSplit + 1)] - beats[std::max<size_t> (0, snappedSplit)]))));
                    const int sLo = std::max (downbeatBeatIdx + sigNum, (int) snappedSplit - std::min (6, winRad));
                    const int sHi = std::min ((int) nB - sigNum2 * 4, (int) snappedSplit + std::min (12, winRad * 2));
                    double bestReentry = 0.0;
                    int bestSlam = slamBeat;
                    for (int bi = sLo; bi <= sHi; ++bi) {
                        const double hit = (double) obf[(size_t) beats[(size_t) bi]];
                        double prevMin = hit;
                        for (int k = 1; k <= 3 && bi - k >= 0; ++k)
                            prevMin = std::min (prevMin, (double) obf[(size_t) beats[(size_t) (bi - k)]]);
                        const double jump = hit - prevMin;
                        if (hit >= 0.85 && prevMin <= 0.15 && jump > bestReentry) {
                            bestReentry = jump;
                            bestSlam = bi;
                        }
                    }
                    if (bestReentry > 0.70)
                        slamBeat = bestSlam;
                }

                // If we locked onto a clear silence->slam re-entry, preserve that exact Beat 1.
                // Otherwise align onto a bar boundary and refine post-switch kick/snare phase.
                if (slamBeat != (int) snappedSplit) {
                    meterSplitBeat = slamBeat;
                } else {
                    const int g1 = sigNum;
                    const int rel = (int) snappedSplit - downbeatBeatIdx;
                    if (rel > g1) {
                        const int aligned = downbeatBeatIdx + ((rel + g1 / 2) / g1) * g1;
                        meterSplitBeat = juce::jlimit (downbeatBeatIdx + g1, (int) nB - 12, aligned);
                    } else {
                        meterSplitBeat = (int) snappedSplit;
                    }

                    if (meterSplitBeat + sigNum2 * 4 < (int) nB) {
                        int bestPostSh = 0;
                        double bestPostSc = -1.0;
                        for (int sh = 0; sh < sigNum2; ++sh) {
                            double k1 = 0.0, kO = 0.0, sB = 0.0, s1 = 0.0;
                            int c1 = 0, cO = 0, cB = 0;
                            for (size_t bi = (size_t) meterSplitBeat; bi < nB; ++bi) {
                                if (beatEnergies[bi] < activeBeatFloor) continue;
                                const int f = beats[bi];
                                const int pos = ((int) (bi - (size_t) meterSplitBeat) + sigNum2 - sh) % sigNum2;
                                if (pos == 0) {
                                    k1 += (double) fluxLow[(size_t) f];
                                    s1 += (double) fluxSnare[(size_t) f];
                                    ++c1;
                                } else {
                                    kO += (double) fluxLow[(size_t) f];
                                    ++cO;
                                    if ((sigNum2 == 4 && (pos == 1 || pos == 3)) || (sigNum2 == 3 && pos == 2)) {
                                        sB += (double) fluxSnare[(size_t) f];
                                        ++cB;
                                    }
                                }
                            }
                            if (c1 == 0 || cO == 0 || cB == 0) continue;
                            const double kr = (k1 / (double) c1) / std::max (0.05, kO / (double) cO);
                            const double sr = (sB / (double) cB) / std::max (0.05, s1 / (double) c1);
                            const double sc = 0.55 * kr + 0.45 * sr;
                            if (sc > bestPostSc) { bestPostSc = sc; bestPostSh = sh; }
                        }
                        if (meterSplitBeat + bestPostSh + sigNum2 < (int) nB)
                            meterSplitBeat += bestPostSh;
                    }
                }
            }
        }

        // Step 5: Export bar-locked standard .mid tempo map (1 TEMPO meta event per bar).
        //         Tick 0 carries the real initial BPM and RGMX_DOWNBEAT marks Beat 1 accurately.
        //    - Every segment boundary is anchored exactly to a tracked downbeat/bar
        //    - RGMX_DOWNBEAT marker aligns Click Beat 1 to the exact real downbeat sample
        //    - When a section meter change is detected, emits timeSignatureMetaEvent on the exact bar
        const int tpq = 480;
        const int groupBeats = (sigDen == 8) ? 3 : sigNum; // 1 tempo segment per bar (smooth + phase-locked)
        const int groupBeats2 = (sigDen2 == 8) ? 3 : sigNum2;
        juce::MidiMessageSequence track;
        track.addEvent (juce::MidiMessage::timeSignatureMetaEvent (sigNum, sigDen), 0.0);

        auto beatTimeSec = [&] (size_t idx) -> double {
            // Center of FFT window aligns tightly with physical transient onset
            return ((double) beats[idx] * (double) hop + 0.5 * (double) fftSize) / sr;
        };

        const double tDownbeat = beatTimeSec ((size_t) downbeatBeatIdx);
        // Compute initial tempo so ticks stay aligned to exact audio time from sample 0
        double firstBarBpm = estBpm;
        if ((size_t) (downbeatBeatIdx + groupBeats) < beats.size()) {
            const double dt = beatTimeSec ((size_t) (downbeatBeatIdx + groupBeats)) - tDownbeat;
            if (dt > 0.2) firstBarBpm = juce::jlimit (30.0, 350.0, (double) groupBeats * 60.0 / dt);
        }
        track.addEvent (juce::MidiMessage::tempoMetaEvent ((int) std::llround (60000000.0 / firstBarBpm)), 0.0);

        double curTick = 0.0;
        if (tDownbeat > 0.015) {
            curTick = std::round (tDownbeat * (firstBarBpm / 60.0) * (double) tpq);
            if (curTick > 0.0)
                track.addEvent (juce::MidiMessage::textMetaEvent (1, "RGMX_DOWNBEAT"), curTick);
        }

        double prevBpm = firstBarBpm;
        int activeGroup = groupBeats;
        bool switchedMeter = false;
        size_t b = (size_t) downbeatBeatIdx;
        while (b < beats.size()) {
            if (hasMeterChange && !switchedMeter && (int) b < meterSplitBeat && (int) b + activeGroup > meterSplitBeat) {
                const int partialBeats = meterSplitBeat - (int) b;
                const double t0 = beatTimeSec (b);
                const double t1 = beatTimeSec ((size_t) meterSplitBeat);
                if (t1 - t0 > 0.15) {
                    const double pBpm = juce::jlimit (30.0, 350.0, (double) partialBeats * 60.0 / (t1 - t0));
                    if (b == (size_t) downbeatBeatIdx || std::abs (pBpm - prevBpm) >= 0.01) {
                        track.addEvent (juce::MidiMessage::tempoMetaEvent ((int) std::llround (60000000.0 / pBpm)), curTick);
                        prevBpm = pBpm;
                    }
                    curTick += (double) (partialBeats * tpq);
                }
                b = (size_t) meterSplitBeat;
            }
            if (hasMeterChange && !switchedMeter && (int) b >= meterSplitBeat) {
                track.addEvent (juce::MidiMessage::timeSignatureMetaEvent (sigNum2, sigDen2), curTick);
                activeGroup = groupBeats2;
                switchedMeter = true;
            }
            if (b + (size_t) activeGroup >= beats.size()) break;
            const double dt = beatTimeSec (b + (size_t) activeGroup) - beatTimeSec (b);
            if (dt <= 0.15) break;
            const double segBpm = juce::jlimit (30.0, 350.0, (double) activeGroup * 60.0 / dt);
            if (b == (size_t) downbeatBeatIdx || std::abs (segBpm - prevBpm) >= 0.01) {
                track.addEvent (juce::MidiMessage::tempoMetaEvent ((int) std::llround (60000000.0 / segBpm)), curTick);
                prevBpm = segBpm;
            }
            curTick += (double) (activeGroup * tpq);
            b += (size_t) activeGroup;
        }
        track.updateMatchedPairs();

        juce::MidiFile outMf;
        outMf.setTicksPerQuarterNote (tpq);
        outMf.addTrack (track);

        if (outMidiFile.existsAsFile()) outMidiFile.deleteFile();
        juce::FileOutputStream fos (outMidiFile);
        if (!fos.openedOk()) return false;
        const bool written = outMf.writeTo (fos);
        fos.flush();
        if (onProgress) onProgress (1.0);
        return written;
    }
};

/// @brief Global stereo backing track player driving MasterTempoEngine and SectionSyncBus.
class BackingTrackProcessor : public juce::AudioProcessor, private juce::Timer
{
public:
    MasterTempoEngine* tempoPtr = nullptr;
    ClickProcessor*    clickPtr = nullptr;
    SectionSyncBus*    sectionSyncPtr = nullptr;
    std::function<void()> onTransportOrListChanged;

    std::vector<BackingTrackEntry> playlist;
    std::atomic<int>  currentTrackIndex { -1 };
    std::atomic<bool> isPlaying { false };
    std::atomic<bool> stopAtTrackEnd { true };
    std::atomic<bool> loopMode { false };
    std::atomic<bool> autoMapFirstFourToSections { false };
    std::atomic<bool> countInOneBar { false };
    std::atomic<float> outputGainDb { 0.0f };

    std::atomic<double> activeTempoBpm { 120.0 };
    std::atomic<int>    activeSigNum   { 4 };
    std::atomic<int>    activeSigDen   { 2 };
    std::atomic<bool>   activeHasMidiMap { false };
    std::atomic<double> positionSeconds { 0.0 };
    std::atomic<double> totalSeconds    { 0.0 };

    // MIDI-assignable transport trigger parameters (appear natively in MIDI Learn / MIDI Modifier)
    juce::AudioParameterBool* prevParam      = nullptr;
    juce::AudioParameterBool* nextParam      = nullptr;
    juce::AudioParameterBool* playPauseParam = nullptr;
    juce::AudioParameterBool* stopParam      = nullptr;

    BackingTrackProcessor()
        : AudioProcessor (BusesProperties().withOutput ("Out", juce::AudioChannelSet::stereo(), true))
    {
        auto makeTrigAttrs = [] (const juce::String& onLabel) {
            return juce::AudioParameterBoolAttributes()
                .withStringFromValueFunction ([onLabel] (bool v, int) { return v ? onLabel : "Off"; });
        };
        addParameter (prevParam      = new juce::AudioParameterBool (juce::ParameterID ("btPrev",      1), "Prev Track",   false, makeTrigAttrs ("Trigger")));
        addParameter (nextParam      = new juce::AudioParameterBool (juce::ParameterID ("btNext",      1), "Next Track",   false, makeTrigAttrs ("Trigger")));
        addParameter (playPauseParam = new juce::AudioParameterBool (juce::ParameterID ("btPlayPause", 1), "Play / Pause", false, makeTrigAttrs ("Trigger")));
        addParameter (stopParam      = new juce::AudioParameterBool (juce::ParameterID ("btStop",      1), "Stop",         false, makeTrigAttrs ("Trigger")));

        for (auto& p : sectionAudioPtrs) p.store (nullptr, std::memory_order_relaxed);
        formatManager.registerBasicFormats();
        diskThread.startThread (juce::Thread::Priority::high);
        startTimerHz (20);
    }

    ~BackingTrackProcessor() override
    {
        aliveFlag->store (false, std::memory_order_release);
        stopTimer();
        transportSource.stop();
        transportSource.setSource (nullptr);
        readerSource.reset();
        diskThread.stopThread (1500);
    }


    const juce::String getName() const override { return "BackingTrack"; }

    void prepareToPlay (double sr, int bs) override
    {
        const double nextSr = (sr > 8000.0) ? sr : 48000.0;
        const bool srChanged = (std::abs (nextSr - currentSampleRate) >= 1.0);
        currentSampleRate = nextSr;
        transportSource.prepareToPlay (bs, currentSampleRate);
        int idx = currentTrackIndex.load();
        if (juce::isPositiveAndBelow (idx, (int) playlist.size()))
            reloadTempoMapForTrack (idx);
        if (srChanged) {
            rebuildAllSectionPreloads();
            if (juce::isPositiveAndBelow (idx, (int) playlist.size()))
                preloadActiveRamIfNeeded (idx);
        }
    }

    void releaseResources() override { transportSource.releaseResources(); }

    bool isBusesLayoutSupported (const BusesLayout& layouts) const override
    {
        return layouts.getMainOutputChannelSet() == juce::AudioChannelSet::stereo();
    }

    void addTrackToPlaylist (const juce::File& audioFile)
    {
        if (!audioFile.existsAsFile()) return;
        const juce::ScopedLock sl (playlistLock);
        BackingTrackEntry entry;
        entry.title = audioFile.getFileNameWithoutExtension();
        entry.audioFilePath = audioFile.getFullPathName();

        auto autoMid = audioFile.withFileExtension (".mid");
        if (!autoMid.existsAsFile()) autoMid = audioFile.withFileExtension (".midi");
        if (autoMid.existsAsFile())
            entry.midiFilePath = autoMid.getFullPathName();

        bool hasExistingMid = entry.midiFilePath.isNotEmpty();
        if (autoMapFirstFourToSections.load (std::memory_order_relaxed) && playlist.size() < 4)
            entry.sectionTag = (int) playlist.size() + 1;
        playlist.push_back (entry);
        int newIdx = (int) playlist.size() - 1;
        if (entry.sectionTag >= 1 && entry.sectionTag <= 4)
            preloadSectionAsync (entry.sectionTag - 1, newIdx);
        if (currentTrackIndex.load() < 0)
            loadTrack (newIdx, false);
        if (onTransportOrListChanged) onTransportOrListChanged();
        if (!hasExistingMid)
            analyzeTrackAndGenerateMidi (newIdx);
    }

    void setTrackSectionTag (int idx, int tag)
    {
        tag = juce::jlimit (0, 4, tag);
        int prevTag = 0;
        {
            const juce::ScopedLock sl (playlistLock);
            if (!juce::isPositiveAndBelow (idx, (int) playlist.size())) return;
            prevTag = playlist[(size_t) idx].sectionTag;
            // Ensure unique A/B/C/D assignment across playlist
            if (tag >= 1 && tag <= 4) {
                for (auto& tr : playlist)
                    if (tr.sectionTag == tag) tr.sectionTag = 0;
            }
            playlist[(size_t) idx].sectionTag = tag;
        }
        if (prevTag >= 1 && prevTag <= 4 && prevTag != tag)
            clearSectionSlot (prevTag - 1);
        if (tag >= 1 && tag <= 4)
            preloadSectionAsync (tag - 1, idx);
        if (onTransportOrListChanged) onTransportOrListChanged();
    }

    void applyAutoMapFirstFour (bool enabled)
    {
        autoMapFirstFourToSections.store (enabled, std::memory_order_relaxed);
        if (!enabled) return;
        std::vector<std::pair<int, int>> toLoad;
        {
            const juce::ScopedLock sl (playlistLock);
            for (size_t i = 0; i < playlist.size(); ++i) {
                if (i < 4) {
                    playlist[i].sectionTag = (int) i + 1;
                    toLoad.push_back ({ (int) i, (int) i });
                } else if (playlist[i].sectionTag >= 1 && playlist[i].sectionTag <= 4) {
                    playlist[i].sectionTag = 0;
                }
            }
        }
        for (int s = 0; s < 4; ++s) clearSectionSlot (s);
        for (auto& pr : toLoad) preloadSectionAsync (pr.first, pr.second);
        if (onTransportOrListChanged) onTransportOrListChanged();
    }

    void armSection (int sec)
    {
        if (sec < 0 || sec > 3) return;
        if (sectionSyncPtr != nullptr) {
            sectionSyncPtr->backingLoopActive.store (isPlaying.load (std::memory_order_relaxed)
                                                       && loopMode.load (std::memory_order_relaxed)
                                                       && activeRamAudio.load (std::memory_order_relaxed) != nullptr,
                                                       std::memory_order_relaxed);
            sectionSyncPtr->armSection (sec);
        } else {
            // Standalone fallback if no shared bus yet
            int trackIdx = findTrackForSection (sec);
            if (trackIdx >= 0) loadTrack (trackIdx, isPlaying.load (std::memory_order_relaxed));
        }
    }

    int findTrackForSection (int sec) const
    {
        if (sec < 0 || sec > 3) return -1;
        const juce::ScopedLock sl (playlistLock);
        for (int i = 0; i < (int) playlist.size(); ++i)
            if (playlist[(size_t) i].sectionTag == sec + 1)
                return i;
        return -1;
    }

    void rebuildAllSectionPreloads()
    {
        std::vector<std::pair<int, int>> toLoad;
        {
            const juce::ScopedLock sl (playlistLock);
            for (int i = 0; i < (int) playlist.size(); ++i)
                if (playlist[(size_t) i].sectionTag >= 1 && playlist[(size_t) i].sectionTag <= 4)
                    toLoad.push_back ({ playlist[(size_t) i].sectionTag - 1, i });
        }
        for (int s = 0; s < 4; ++s) clearSectionSlot (s);
        for (auto& pr : toLoad) preloadSectionAsync (pr.first, pr.second);
    }

    std::atomic<bool> isAnalyzingTempoMap { false };
    std::atomic<double> analysisProgress { 0.0 };

    void attachMidiToTrack (int idx, const juce::File& midiFile)
    {
        const juce::ScopedLock sl (playlistLock);
        if (!juce::isPositiveAndBelow (idx, (int) playlist.size())) return;
        playlist[(size_t) idx].midiFilePath = midiFile.existsAsFile() ? midiFile.getFullPathName() : juce::String();
        if (idx == currentTrackIndex.load())
            reloadTempoMapForTrack (idx);
        if (onTransportOrListChanged) onTransportOrListChanged();
    }

    void analyzeTrackAndGenerateMidi (int idx, juce::File explicitOutMid = {})
    {
        if (isAnalyzingTempoMap.load()) return;
        juce::File audioF, targetMidF;
        {
            const juce::ScopedLock sl (playlistLock);
            if (!juce::isPositiveAndBelow (idx, (int) playlist.size())) return;
            audioF = juce::File (playlist[(size_t) idx].audioFilePath);
            if (!audioF.existsAsFile()) return;
            targetMidF = explicitOutMid != juce::File() ? explicitOutMid : audioF.withFileExtension (".mid");
        }

        isAnalyzingTempoMap.store (true, std::memory_order_relaxed);
        analysisProgress.store (0.05, std::memory_order_relaxed);

        auto alive = aliveFlag;
        juce::Thread::launch ([this, alive, idx, audioF, targetMidF]() {
            if (!alive->load (std::memory_order_acquire)) return;
            juce::AudioFormatManager localFmtMgr;
            localFmtMgr.registerBasicFormats();
            bool ok = TempoMapAnalyzer::generateMidiTempoMapFromAudio (audioF, localFmtMgr, targetMidF, [this, alive](double p) {
                if (alive->load (std::memory_order_acquire))
                    analysisProgress.store (p, std::memory_order_relaxed);
            });
            juce::MessageManager::callAsync ([this, alive, idx, targetMidF, ok]() {
                if (!alive->load (std::memory_order_acquire)) return;
                isAnalyzingTempoMap.store (false, std::memory_order_relaxed);
                analysisProgress.store (0.0, std::memory_order_relaxed);
                if (ok && targetMidF.existsAsFile())
                    attachMidiToTrack (idx, targetMidF);
            });
        });

    }

    void scaleTempoOfTrack (int idx, double factor)
    {
        juce::File midFile;
        bool hasMid = false;
        {
            const juce::ScopedLock sl (playlistLock);
            if (!juce::isPositiveAndBelow (idx, (int) playlist.size())) return;
            auto& tr = playlist[(size_t) idx];
            if (tr.midiFilePath.isNotEmpty() && juce::File (tr.midiFilePath).existsAsFile()) {
                midFile = juce::File (tr.midiFilePath);
                hasMid = true;
            } else {
                tr.manualBpm = juce::jlimit (40.0, 300.0, tr.manualBpm * factor);
            }
        }
        if (hasMid) {
            if (!MidiTempoMap::scaleTempoInMidiFile (midFile, factor))
                return; // refused safely if out of [30..350] BPM range
        }
        if (currentTrackIndex.load (std::memory_order_relaxed) == idx) {
            reloadTempoMapForTrack (idx);
            syncClockToCurrentPosition (true);
        }
        if (onTransportOrListChanged) onTransportOrListChanged();
    }

    void shiftDownbeatOfTrack (int idx, int deltaBeats)
    {
        juce::File midFile;
        {
            const juce::ScopedLock sl (playlistLock);
            if (!juce::isPositiveAndBelow (idx, (int) playlist.size())) return;
            const auto& tr = playlist[(size_t) idx];
            if (tr.midiFilePath.isEmpty()) return;
            midFile = juce::File (tr.midiFilePath);
            if (!midFile.existsAsFile()) return;
        }
        if (!MidiTempoMap::shiftDownbeatInMidiFile (midFile, deltaBeats))
            return;
        if (currentTrackIndex.load (std::memory_order_relaxed) == idx) {
            reloadTempoMapForTrack (idx);
            syncClockToCurrentPosition (true);
        }
        if (onTransportOrListChanged) onTransportOrListChanged();
    }

    void reloadTempoMapForTrack (int idx)
    {
        const juce::ScopedLock sl (playlistLock);
        if (!juce::isPositiveAndBelow (idx, (int) playlist.size())) return;
        const auto& tr = playlist[(size_t) idx];
        auto newMapPtr = std::make_shared<MidiTempoMap>();
        bool ok = false;
        if (tr.midiFilePath.isNotEmpty())
            ok = newMapPtr->loadFromMidiFile (juce::File (tr.midiFilePath), currentSampleRate);

        {
            const juce::SpinLock::ScopedLockType msl (mapLock);
            activeMap = ok ? *newMapPtr : MidiTempoMap{};
        }
        auto oldMap = activeMapOwned;
        activeMapOwned = ok ? newMapPtr : nullptr;
        rtActiveMapPtr.store (ok ? newMapPtr.get() : nullptr, std::memory_order_release);
        retireOldMap (std::move (oldMap));

        activeHasMidiMap.store (ok, std::memory_order_relaxed);
        if (ok) {
            auto p0 = newMapPtr->evaluateAtSample (0, currentSampleRate);
            activeTempoBpm.store (p0.bpm, std::memory_order_relaxed);
            activeSigNum.store (p0.timeSigNum, std::memory_order_relaxed);
            activeSigDen.store (p0.timeSigDen, std::memory_order_relaxed);
        } else {
            activeTempoBpm.store (tr.manualBpm, std::memory_order_relaxed);
            activeSigNum.store (tr.manualNum, std::memory_order_relaxed);
            activeSigDen.store (tr.manualDen, std::memory_order_relaxed);
        }
    }
    bool loadTrack (int idx, bool autoPlay)
    {
        juce::File audioF;
        {
            const juce::ScopedLock sl (playlistLock);
            if (!juce::isPositiveAndBelow (idx, (int) playlist.size())) return false;
            audioF = juce::File (playlist[(size_t) idx].audioFilePath);
        }

        transportSource.stop();
        isPlaying.store (false, std::memory_order_relaxed);
        countInSamplesRemaining.store (0, std::memory_order_relaxed);
        transportSource.setSource (nullptr);
        readerSource.reset();

        currentTrackIndex.store (idx, std::memory_order_relaxed);
        reloadTempoMapForTrack (idx);

        // Also update RAM loop buffer if current track is small enough (<= 5 min) for seamless click-free looping
        preloadActiveRamIfNeeded (idx);

        if (auto* reader = formatManager.createReaderFor (audioF)) {
            readerSource = std::make_unique<juce::AudioFormatReaderSource> (reader, true);
            transportSource.setSource (readerSource.get(), 32768, &diskThread, reader->sampleRate);
            transportSource.setPosition (0.0);
            totalSeconds.store (transportSource.getLengthInSeconds(), std::memory_order_relaxed);
            positionSeconds.store (0.0, std::memory_order_relaxed);
            if (autoPlay)
                play();
        }
        if (onTransportOrListChanged) onTransportOrListChanged();
        return true;
    }

    void play()
    {
        if (readerSource == nullptr) {
            if (!playlist.empty()) loadTrack (std::max (0, currentTrackIndex.load()), true);
            return;
        }
        if (transportSource.getCurrentPosition() >= transportSource.getLengthInSeconds() - 0.05)
            transportSource.setPosition (0.0);

        syncClockToCurrentPosition (true);

        if (countInOneBar.load (std::memory_order_relaxed) && transportSource.getCurrentPosition() < 0.05) {
            double bpm = activeTempoBpm.load (std::memory_order_relaxed);
            int num = activeSigNum.load (std::memory_order_relaxed);
            int den = activeSigDen.load (std::memory_order_relaxed);
            double beatScale = (den == 3) ? 0.5 : ((den == 1) ? 2.0 : ((den == 0) ? 4.0 : 1.0));
            double barSec = (double) num * (60.0 / std::max (30.0, bpm)) * beatScale;
            countInSamplesRemaining.store (juce::roundToInt (barSec * currentSampleRate), std::memory_order_relaxed);
        } else {
            countInSamplesRemaining.store (0, std::memory_order_relaxed);
            ramReadPos.store (juce::roundToInt (transportSource.getCurrentPosition() * currentSampleRate), std::memory_order_relaxed);
            transportSource.start();
        }
        isPlaying.store (true, std::memory_order_relaxed);
        if (sectionSyncPtr != nullptr) {
            sectionSyncPtr->backingLoopActive.store (loopMode.load (std::memory_order_relaxed)
                                                       && activeRamAudio.load (std::memory_order_relaxed) != nullptr,
                                                       std::memory_order_relaxed);
        }
        if (onTransportOrListChanged) onTransportOrListChanged();
    }

    void pause()
    {
        countInSamplesRemaining.store (0, std::memory_order_relaxed);
        transportSource.stop();
        isPlaying.store (false, std::memory_order_relaxed);
        if (sectionSyncPtr != nullptr)
            sectionSyncPtr->backingLoopActive.store (false, std::memory_order_relaxed);
        if (tempoPtr != nullptr) tempoPtr->isDrivenByTrack.store (false, std::memory_order_relaxed);
        if (onTransportOrListChanged) onTransportOrListChanged();
    }

    void togglePlayPause()
    {
        if (isPlaying.load (std::memory_order_relaxed)) pause();
        else play();
    }

    void stop()
    {
        countInSamplesRemaining.store (0, std::memory_order_relaxed);
        transportSource.stop();
        transportSource.setPosition (0.0);
        ramReadPos.store (0, std::memory_order_relaxed);
        xfadeSamplesLeft = 0;
        positionSeconds.store (0.0, std::memory_order_relaxed);
        isPlaying.store (false, std::memory_order_relaxed);
        if (sectionSyncPtr != nullptr)
            sectionSyncPtr->backingLoopActive.store (false, std::memory_order_relaxed);
        if (tempoPtr != nullptr) tempoPtr->isDrivenByTrack.store (false, std::memory_order_relaxed);
        if (onTransportOrListChanged) onTransportOrListChanged();
    }

    void nextTrack()
    {
        int n = (int) playlist.size();
        if (n <= 0) return;
        loadTrack ((currentTrackIndex.load() + 1) % n, isPlaying.load());
    }

    void prevTrack()
    {
        int n = (int) playlist.size();
        if (n <= 0) return;
        if (transportSource.getCurrentPosition() > 2.5) {
            transportSource.setPosition (0.0);
            syncClockToCurrentPosition (true);
            return;
        }
        loadTrack ((currentTrackIndex.load() - 1 + n) % n, isPlaying.load());
    }

    void seekNormalized (double norm01)
    {
        double len = transportSource.getLengthInSeconds();
        if (auto* ram = activeRamAudio.load (std::memory_order_acquire))
            len = (double) ram->numFrames / std::max (8000.0, currentSampleRate);
        if (len <= 0.0) return;
        double targetSec = juce::jlimit (0.0, 1.0, norm01) * len;
        transportSource.setPosition (targetSec);
        ramReadPos.store ((int) std::llround (targetSec * currentSampleRate), std::memory_order_relaxed);
        positionSeconds.store (targetSec, std::memory_order_relaxed);
        syncClockToCurrentPosition (true);
    }

    void syncClockToCurrentPosition (bool resetDownbeat)
    {
        const double curPosSec = (activeRamAudio.load (std::memory_order_relaxed) != nullptr)
                               ? positionSeconds.load (std::memory_order_relaxed)
                               : transportSource.getCurrentPosition();
        int64_t posSamples = (int64_t) std::llround (curPosSec * currentSampleRate);
        double bpm = activeTempoBpm.load (std::memory_order_relaxed);
        int num = activeSigNum.load (std::memory_order_relaxed);
        int den = activeSigDen.load (std::memory_order_relaxed);
        double ppq = 0.0;

        {
            const juce::SpinLock::ScopedLockType msl (mapLock);
            if (activeMap.hasLoadedMap) {
                auto pt = activeMap.evaluateAtSample (posSamples, currentSampleRate);
                bpm = pt.bpm; num = pt.timeSigNum; den = pt.timeSigDen; ppq = pt.ppqAtPoint;
            } else {
                ppq = curPosSec * (bpm / 60.0);
            }
        }

        activeTempoBpm.store (bpm, std::memory_order_relaxed);
        activeSigNum.store (num, std::memory_order_relaxed);
        activeSigDen.store (den, std::memory_order_relaxed);

        if (tempoPtr != nullptr) {
            tempoPtr->bpm.store (juce::jlimit (40.0, 300.0, bpm), std::memory_order_relaxed);
            tempoPtr->timeSigNum.store (juce::jlimit (1, 32, num), std::memory_order_relaxed);
            tempoPtr->timeSigDen.store (juce::jlimit (0, 4, den), std::memory_order_relaxed);
            tempoPtr->ppqPosition.store (ppq, std::memory_order_relaxed);
            tempoPtr->isDrivenByTrack.store (isPlaying.load (std::memory_order_relaxed), std::memory_order_relaxed);
        }
        if (clickPtr != nullptr) {
            if (clickPtr->numParam != nullptr) *clickPtr->numParam = num;
            if (clickPtr->denParam != nullptr) *clickPtr->denParam = den;
            if (resetDownbeat) clickPtr->resetDownbeat();
        }
    }

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        pollMidiTransportParams();

        int numSamples = buffer.getNumSamples();
        int numCh = buffer.getNumChannels();
        buffer.clear();
        if (numSamples <= 0) return;

        // Check if Looper6 committed a section switch this block (exact-sample alignment!)
        bool externalCommitThisBlock = false;
        int  externalCommitSec = -1;
        int  externalCommitOffset = 0;
        if (sectionSyncPtr != nullptr) {
            uint32_t ser = sectionSyncPtr->sectionCommitSerial.load (std::memory_order_acquire);
            if (ser != lastSeenCommitSerial) {
                lastSeenCommitSerial = ser;
                externalCommitSec = sectionSyncPtr->activeSection.load (std::memory_order_acquire);
                externalCommitOffset = juce::jlimit (0, numSamples - 1, sectionSyncPtr->commitSampleOffset.load (std::memory_order_relaxed));
                externalCommitThisBlock = (externalCommitSec >= 0 && externalCommitSec <= 3);
            }
        }

        const bool looping = loopMode.load (std::memory_order_relaxed);
        const auto* ramAudio = activeRamAudio.load (std::memory_order_acquire);

        if (!isPlaying.load (std::memory_order_relaxed)) {
            if (sectionSyncPtr != nullptr)
                sectionSyncPtr->backingLoopActive.store (false, std::memory_order_relaxed);
            if (externalCommitThisBlock) {
                if (const auto* targetSlot = sectionAudioPtrs[(size_t) externalCommitSec].load (std::memory_order_acquire)) {
                    activeRamAudio.store (targetSlot, std::memory_order_release);
                    currentTrackIndex.store (targetSlot->trackIndex, std::memory_order_relaxed);
                    ramReadPos.store (0, std::memory_order_relaxed);
                    pendingUiTrackSync.store (targetSlot->trackIndex, std::memory_order_release);
                }
            }
            return;
        }

        int ciRem = countInSamplesRemaining.load (std::memory_order_relaxed);
        if (ciRem > 0) {
            int nextCi = ciRem - numSamples;
            if (nextCi <= 0) {
                countInSamplesRemaining.store (0, std::memory_order_relaxed);
                ramReadPos.store (0, std::memory_order_relaxed);
                transportSource.start();
                if (clickPtr != nullptr) clickPtr->resetDownbeat();
            } else {
                countInSamplesRemaining.store (nextCi, std::memory_order_relaxed);
                return;
            }
        }

        float gDb = outputGainDb.load (std::memory_order_relaxed);
        float gain = (gDb <= -59.9f) ? 0.0f : juce::Decibels::decibelsToGain (gDb);

        // Lock-free zero-alloc RAM loop path (4 ms micro-crossfade + sample-exact A/B/C/D switch!)
        if (ramAudio != nullptr && ramAudio->numFrames > 0) {
            if (sectionSyncPtr != nullptr)
                sectionSyncPtr->backingLoopActive.store (looping, std::memory_order_relaxed);

            const int xfadeLen = std::min (2048, std::max (16, juce::roundToInt (currentSampleRate * 0.004)));
            auto* outL = (numCh > 0) ? buffer.getWritePointer (0) : nullptr;
            auto* outR = (numCh > 1) ? buffer.getWritePointer (1) : nullptr;

            int rPos = ramReadPos.load (std::memory_order_relaxed);
            const auto* curAudio = ramAudio;

            auto captureXfadeTail = [&](const PreloadedTrackAudio* src, int startIdx) noexcept {
                if (src == nullptr || src->numFrames <= 0) return;
                for (int k = 0; k < xfadeLen; ++k) {
                    int idx = startIdx + k;
                    if (idx >= src->numFrames) idx = looping ? (idx % src->numFrames) : (src->numFrames - 1);
                    xfadeBufL[(size_t) k] = src->audio.getSample (0, idx);
                    xfadeBufR[(size_t) k] = src->audio.getSample (src->audio.getNumChannels() > 1 ? 1 : 0, idx);
                }
                xfadeSamplesLeft = xfadeLen;
                xfadeTotal = xfadeLen;
            };

            auto switchToSectionAt = [&](int targetSec, int sampleIdx, bool publishToBus) noexcept {
                if (targetSec < 0 || targetSec > 3) return false;
                if (const auto* nxt = sectionAudioPtrs[(size_t) targetSec].load (std::memory_order_acquire)) {
                    captureXfadeTail (curAudio, rPos);
                    curAudio = nxt;
                    activeRamAudio.store (nxt, std::memory_order_release);
                    currentTrackIndex.store (nxt->trackIndex, std::memory_order_relaxed);
                    pendingUiTrackSync.store (nxt->trackIndex, std::memory_order_release);
                    rPos = 0;
                    if (publishToBus && sectionSyncPtr != nullptr) {
                        sectionSyncPtr->commitNow (targetSec, sampleIdx);
                        lastSeenCommitSerial = sectionSyncPtr->sectionCommitSerial.load (std::memory_order_acquire);
                    }
                    return true;
                }
                return false;
            };

            for (int s = 0; s < numSamples; ++s) {
                if (externalCommitThisBlock && s == externalCommitOffset) {
                    switchToSectionAt (externalCommitSec, s, false);
                    externalCommitThisBlock = false;
                }

                if (rPos >= curAudio->numFrames) {
                    if (looping) {
                        int pendSec = (sectionSyncPtr != nullptr) ? sectionSyncPtr->pendingSection.load (std::memory_order_acquire) : -1;
                        if (pendSec >= 0 && switchToSectionAt (pendSec, s, true)) {
                            // Switched cleanly to target section on exact loop boundary!
                        } else {
                            // Seamless wrap with 4 ms micro-crossfade
                            captureXfadeTail (curAudio, std::max (0, curAudio->numFrames - xfadeLen));
                            if (pendSec >= 0 && sectionSyncPtr != nullptr) {
                                // Still tell Looper6 the loop ended even if BackingTrack has no audio tagged for pendSec
                                sectionSyncPtr->commitNow (pendSec, s);
                                lastSeenCommitSerial = sectionSyncPtr->sectionCommitSerial.load (std::memory_order_acquire);
                            }
                            rPos = 0;
                        }
                    } else {
                        break;
                    }
                }

                float sL = curAudio->audio.getSample (0, rPos);
                float sR = curAudio->audio.getSample (curAudio->audio.getNumChannels() > 1 ? 1 : 0, rPos);

                if (xfadeSamplesLeft > 0 && xfadeTotal > 0) {
                    int k = xfadeTotal - xfadeSamplesLeft;
                    float fadeIn = (float) k / (float) xfadeTotal;
                    float fadeOut = 1.0f - fadeIn;
                    sL = sL * fadeIn + xfadeBufL[(size_t) k] * fadeOut;
                    sR = sR * fadeIn + xfadeBufR[(size_t) k] * fadeOut;
                    --xfadeSamplesLeft;
                }

                if (outL != nullptr) outL[s] = sL * gain;
                if (outR != nullptr) outR[s] = sR * gain;
                ++rPos;
            }

            ramReadPos.store (rPos, std::memory_order_relaxed);
            positionSeconds.store ((double) rPos / std::max (8000.0, currentSampleRate), std::memory_order_relaxed);
            totalSeconds.store ((double) curAudio->numFrames / std::max (8000.0, currentSampleRate), std::memory_order_relaxed);

            // Lock-free tempo sync update evaluating the full multi-segment .mid Tempo Map in real time
            if (tempoPtr != nullptr) {
                const double sr = std::max (8000.0, currentSampleRate);
                double bpm = activeTempoBpm.load (std::memory_order_relaxed);
                int sigNum = activeSigNum.load (std::memory_order_relaxed);
                int sigDen = activeSigDen.load (std::memory_order_relaxed);
                double ppq = 0.0;
                if (const auto* rtMap = rtActiveMapPtr.load (std::memory_order_acquire)) {
                    auto pt = rtMap->evaluateAtSample ((int64_t) rPos, sr);
                    bpm    = pt.bpm;
                    sigNum = pt.timeSigNum;
                    sigDen = pt.timeSigDen;
                    ppq    = pt.ppqAtPoint;
                    activeTempoBpm.store (bpm, std::memory_order_relaxed);
                    activeSigNum.store (sigNum, std::memory_order_relaxed);
                    activeSigDen.store (sigDen, std::memory_order_relaxed);
                    tempoPtr->bpm.store (juce::jlimit (40.0, 300.0, bpm), std::memory_order_relaxed);
                } else {
                    ppq = ((double) rPos / sr) * (bpm / 60.0);
                }
                tempoPtr->timeSigNum.store (juce::jlimit (1, 32, sigNum), std::memory_order_relaxed);
                tempoPtr->timeSigDen.store (juce::jlimit (0, 4, sigDen), std::memory_order_relaxed);
                tempoPtr->ppqPosition.store (ppq, std::memory_order_relaxed);
                tempoPtr->isDrivenByTrack.store (true, std::memory_order_relaxed);
            }
            return;
        }

        // Standard streaming fallback (tracks > 5 min or not yet preloaded)
        if (sectionSyncPtr != nullptr)
            sectionSyncPtr->backingLoopActive.store (false, std::memory_order_relaxed);

        juce::AudioSourceChannelInfo info (&buffer, 0, numSamples);
        transportSource.getNextAudioBlock (info);

        if (std::abs (gain - 1.0f) > 1e-4f)
            buffer.applyGain (gain);

        // Lock-free position-based tempo update evaluating full multi-segment .mid Tempo Map in real time
        if (tempoPtr != nullptr) {
            const double sr = std::max (8000.0, currentSampleRate);
            const double curPosSec = transportSource.getCurrentPosition();
            double bpm = activeTempoBpm.load (std::memory_order_relaxed);
            int sigNum = activeSigNum.load (std::memory_order_relaxed);
            int sigDen = activeSigDen.load (std::memory_order_relaxed);
            double ppq = 0.0;
            if (const auto* rtMap = rtActiveMapPtr.load (std::memory_order_acquire)) {
                auto pt = rtMap->evaluateAtSample ((int64_t) std::llround (curPosSec * sr), sr);
                bpm    = pt.bpm;
                sigNum = pt.timeSigNum;
                sigDen = pt.timeSigDen;
                ppq    = pt.ppqAtPoint;
                activeTempoBpm.store (bpm, std::memory_order_relaxed);
                activeSigNum.store (sigNum, std::memory_order_relaxed);
                activeSigDen.store (sigDen, std::memory_order_relaxed);
                tempoPtr->bpm.store (juce::jlimit (40.0, 300.0, bpm), std::memory_order_relaxed);
            } else {
                ppq = curPosSec * (bpm / 60.0);
            }
            tempoPtr->timeSigNum.store (juce::jlimit (1, 32, sigNum), std::memory_order_relaxed);
            tempoPtr->timeSigDen.store (juce::jlimit (0, 4, sigDen), std::memory_order_relaxed);
            tempoPtr->ppqPosition.store (ppq, std::memory_order_relaxed);
            tempoPtr->isDrivenByTrack.store (true, std::memory_order_relaxed);
        }
    }

    void timerCallback() override
    {
        // Reclaim any retired RAM audio buffers safely off the audio thread
        retireExpiredRamBuffers();

        // Execute MIDI-triggered transport commands safely on the Message Thread
        pollMidiTransportParams();
        if (pendingCmdStop.exchange (false, std::memory_order_acq_rel))
            stop();
        if (pendingCmdPrev.exchange (false, std::memory_order_acq_rel))
            prevTrack();
        if (pendingCmdNext.exchange (false, std::memory_order_acq_rel))
            nextTrack();
        if (pendingCmdPlayPause.exchange (false, std::memory_order_acq_rel)) {
            if (isPlaying.load (std::memory_order_relaxed)) pause();
            else play();
        }

        int syncIdx = pendingUiTrackSync.exchange (-1, std::memory_order_acq_rel);
        if (syncIdx >= 0) {
            reloadTempoMapForTrack (syncIdx);
            if (onTransportOrListChanged) onTransportOrListChanged();
        }

        if (activeRamAudio.load (std::memory_order_relaxed) != nullptr) {
            double pos = positionSeconds.load (std::memory_order_relaxed);
            double len = totalSeconds.load (std::memory_order_relaxed);
            if (isPlaying.load (std::memory_order_relaxed) && !loopMode.load (std::memory_order_relaxed)
                && len > 0.1 && pos >= len - 0.02) {
                if (stopAtTrackEnd.load (std::memory_order_relaxed)) {
                    stop();
                } else {
                    int nxt = currentTrackIndex.load() + 1;
                    if (nxt < (int) playlist.size()) loadTrack (nxt, true);
                    else stop();
                }
            }
            return;
        }

        if (readerSource == nullptr) return;
        double pos = transportSource.getCurrentPosition();
        double len = transportSource.getLengthInSeconds();
        positionSeconds.store (pos, std::memory_order_relaxed);
        totalSeconds.store (len, std::memory_order_relaxed);

        if (isPlaying.load (std::memory_order_relaxed) && countInSamplesRemaining.load() == 0
            && len > 0.1 && pos >= len - 0.02) {
            if (loopMode.load (std::memory_order_relaxed)) {
                transportSource.setPosition (0.0);
                syncClockToCurrentPosition (true);
            } else if (stopAtTrackEnd.load (std::memory_order_relaxed)) {
                stop();
            } else {
                int nxt = currentTrackIndex.load() + 1;
                if (nxt < (int) playlist.size()) loadTrack (nxt, true);
                else stop();
            }
        }
    }

    struct Editor : public juce::AudioProcessorEditor, public juce::ListBoxModel, private juce::Timer
    {
        BackingTrackProcessor& bt;
        juce::ListBox listBox { "Playlist", this };
        juce::TextButton addAudioBtn { "+ Add Audio" }, attachMidBtn { "Attach .MID" }, autoDetectMidBtn { "Auto .MID" }, clearMidBtn { "Clear MID" },
                         upBtn { "Up" }, downBtn { "Down" }, delBtn { "Remove" };
        bool wasAnalyzing = false;
        int lastDisplayedTrackIdx = -2;
        juce::TextButton prevBtn { "|<" }, playBtn { "PLAY" }, stopBtn { "STOP" }, nextBtn { ">|" };
        juce::TextButton halfTempoBtn { juce::String (juce::CharPointer_UTF8 ("\xc3\xb7" "2")) }, doubleTempoBtn { juce::String (juce::CharPointer_UTF8 ("\xc3\x97" "2")) };
        juce::TextButton beatBackBtn { "-1" }, beatFwdBtn { "+1" };
        juce::Label beatShiftLbl { {}, "Beat 1:" };
        juce::TextButton secBtns[4];
        juce::ToggleButton autoStopBtn { "Stop at Track End" }, loopBtn { "Loop" }, countInBtn { "1-Bar Count-In" }, autoMapBtn { "Auto A-D" };
        juce::ComboBox sectionTagBox;
        juce::Label sectionLbl { {}, "Sec:" };
        int flashTick = 0;
        juce::Slider gainSlider, bpmManualSlider;
        juce::ComboBox sigNumBox, sigDenBox;
        juce::Label gainLbl { {}, "Level" }, tempoInfoLbl, timeLbl;
        std::unique_ptr<juce::FileChooser> fc;

        explicit Editor (BackingTrackProcessor& p) : AudioProcessorEditor (&p), bt (p)
        {
            listBox.setRowHeight (26);
            listBox.setColour (juce::ListBox::backgroundColourId, juce::Colour (0xff101318));
            addAndMakeVisible (listBox);

            addAudioBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
            addAudioBtn.onClick = [this]() {
                fc = std::make_unique<juce::FileChooser> ("Select Backing Track Audio (WAV/AIFF/FLAC/OGG/MP3)",
                                                          juce::File::getSpecialLocation (juce::File::userMusicDirectory),
                                                          "*.wav;*.aif;*.aiff;*.flac;*.ogg;*.mp3;*.m4a");
                fc->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectMultipleItems | juce::FileBrowserComponent::canSelectFiles,
                                 [this](const juce::FileChooser& chooser) {
                                     for (const auto& f : chooser.getResults())
                                         bt.addTrackToPlaylist (f);
                                     listBox.updateContent();
                                 });
            };
            addAndMakeVisible (addAudioBtn);

            attachMidBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff234561));
            attachMidBtn.onClick = [this]() {
                int sel = listBox.getSelectedRow();
                if (!juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) return;
                fc = std::make_unique<juce::FileChooser> ("Attach MIDI Tempo Map (.mid)",
                                                          juce::File (bt.playlist[(size_t) sel].audioFilePath).getParentDirectory(),
                                                          "*.mid;*.midi");
                fc->launchAsync (juce::FileBrowserComponent::openMode | juce::FileBrowserComponent::canSelectFiles,
                                 [this, sel](const juce::FileChooser& chooser) {
                                     auto f = chooser.getResult();
                                     if (f.existsAsFile()) {
                                         bt.attachMidiToTrack (sel, f);
                                         listBox.repaint();
                                     }
                                 });
            };
            addAndMakeVisible (attachMidBtn);

            autoDetectMidBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
            autoDetectMidBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);
            autoDetectMidBtn.onClick = [this]() {
                int sel = listBox.getSelectedRow();
                if (!juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) return;
                juce::File audioF (bt.playlist[(size_t) sel].audioFilePath);
                juce::File defaultMid = audioF.withFileExtension (".mid");
                if (!defaultMid.existsAsFile()) {
                    bt.analyzeTrackAndGenerateMidi (sel, defaultMid);
                    return;
                }
                juce::File nonOverwritingMid = defaultMid.getNonexistentSibling (true);
                auto* btPtr = &bt;
                juce::Component::SafePointer<Editor> safeEd (this);
                juce::AlertWindow::showYesNoCancelBox (juce::MessageBoxIconType::QuestionIcon,
                    "Existing MIDI File",
                    "\"" + defaultMid.getFileName() + "\" already exists.\nCreate \"" + nonOverwritingMid.getFileName() + "\" instead, or overwrite?",
                    "Create New (.mid)", "Overwrite", "Cancel", this,
                    juce::ModalCallbackFunction::create ([safeEd, btPtr, sel, defaultMid, nonOverwritingMid](int res) {
                        if (safeEd == nullptr) return;
                        if (res == 1)      btPtr->analyzeTrackAndGenerateMidi (sel, nonOverwritingMid);
                        else if (res == 2) btPtr->analyzeTrackAndGenerateMidi (sel, defaultMid);
                    }));
            };
            addAndMakeVisible (autoDetectMidBtn);

            clearMidBtn.onClick = [this]() {
                int sel = listBox.getSelectedRow();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) {
                    bt.attachMidiToTrack (sel, {});
                    listBox.repaint();
                }
            };
            addAndMakeVisible (clearMidBtn);

            upBtn.onClick = [this]() {
                int sel = listBox.getSelectedRow();
                if (sel > 0 && sel < (int) bt.playlist.size()) {
                    const juce::ScopedLock sl (bt.playlistLock);
                    std::swap (bt.playlist[(size_t) sel], bt.playlist[(size_t) (sel - 1)]);
                    if (bt.currentTrackIndex.load() == sel) bt.currentTrackIndex.store (sel - 1);
                    else if (bt.currentTrackIndex.load() == sel - 1) bt.currentTrackIndex.store (sel);
                    listBox.selectRow (sel - 1);
                    listBox.updateContent();
                }
            };
            downBtn.onClick = [this]() {
                int sel = listBox.getSelectedRow();
                if (sel >= 0 && sel + 1 < (int) bt.playlist.size()) {
                    const juce::ScopedLock sl (bt.playlistLock);
                    std::swap (bt.playlist[(size_t) sel], bt.playlist[(size_t) (sel + 1)]);
                    if (bt.currentTrackIndex.load() == sel) bt.currentTrackIndex.store (sel + 1);
                    else if (bt.currentTrackIndex.load() == sel + 1) bt.currentTrackIndex.store (sel);
                    listBox.selectRow (sel + 1);
                    listBox.updateContent();
                }
            };
            delBtn.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff6e2525));
            delBtn.onClick = [this]() {
                int sel = listBox.getSelectedRow();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) {
                    if (sel == bt.currentTrackIndex.load()) bt.stop();
                    {
                        const juce::ScopedLock sl (bt.playlistLock);
                        bt.playlist.erase (bt.playlist.begin() + sel);
                        if (bt.playlist.empty()) bt.currentTrackIndex.store (-1);
                        else if (bt.currentTrackIndex.load() > sel) bt.currentTrackIndex.fetch_sub (1);
                    }
                    listBox.updateContent();
                }
            };
            addAndMakeVisible (upBtn); addAndMakeVisible (downBtn); addAndMakeVisible (delBtn);

            prevBtn.onClick = [this]() { bt.prevTrack(); };
            playBtn.onClick = [this]() { bt.togglePlayPause(); };
            stopBtn.onClick = [this]() { bt.stop(); };
            nextBtn.onClick = [this]() { bt.nextTrack(); };
            addAndMakeVisible (prevBtn); addAndMakeVisible (playBtn); addAndMakeVisible (stopBtn); addAndMakeVisible (nextBtn);

            autoStopBtn.setToggleState (bt.stopAtTrackEnd.load(), juce::dontSendNotification);
            autoStopBtn.onClick = [this]() { bt.stopAtTrackEnd.store (autoStopBtn.getToggleState()); };
            addAndMakeVisible (autoStopBtn);

            loopBtn.setToggleState (bt.loopMode.load(), juce::dontSendNotification);
            loopBtn.onClick = [this]() {
                bool lm = loopBtn.getToggleState();
                bt.loopMode.store (lm, std::memory_order_relaxed);
                if (lm) {
                    bt.stopAtTrackEnd.store (false, std::memory_order_relaxed);
                    autoStopBtn.setToggleState (false, juce::dontSendNotification);
                }
            };
            addAndMakeVisible (loopBtn);

            countInBtn.setToggleState (bt.countInOneBar.load(), juce::dontSendNotification);
            countInBtn.onClick = [this]() { bt.countInOneBar.store (countInBtn.getToggleState()); };
            addAndMakeVisible (countInBtn);

            autoMapBtn.setToggleState (bt.autoMapFirstFourToSections.load(), juce::dontSendNotification);
            autoMapBtn.onClick = [this]() { bt.applyAutoMapFirstFour (autoMapBtn.getToggleState()); listBox.repaint(); };
            addAndMakeVisible (autoMapBtn);

            const char* secNames[4] = { "A", "B", "C", "D" };
            for (int i = 0; i < 4; ++i) {
                secBtns[i].setButtonText (secNames[i]);
                secBtns[i].onClick = [this, i]() { bt.armSection (i); };
                addAndMakeVisible (secBtns[i]);
            }

            addAndMakeVisible (sectionLbl);
            sectionTagBox.addItem ("None", 1);
            sectionTagBox.addItem ("A", 2);
            sectionTagBox.addItem ("B", 3);
            sectionTagBox.addItem ("C", 4);
            sectionTagBox.addItem ("D", 5);
            sectionTagBox.onChange = [this]() {
                int sel = listBox.getSelectedRow();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) {
                    bt.setTrackSectionTag (sel, sectionTagBox.getSelectedId() - 1);
                    listBox.repaint();
                }
            };
            addAndMakeVisible (sectionTagBox);
            gainLbl.setJustificationType (juce::Justification::centred);
            addAndMakeVisible (gainLbl);
            gainSlider.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            gainSlider.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 58, 16);
            gainSlider.setRange (-60.0, 12.0, 0.1);
            gainSlider.setTextValueSuffix (" dB");
            gainSlider.setDoubleClickReturnValue (true, 0.0);
            gainSlider.setValue (bt.outputGainDb.load(), juce::dontSendNotification);
            gainSlider.onValueChange = [this]() { bt.outputGainDb.store ((float) gainSlider.getValue()); };
            addAndMakeVisible (gainSlider);

            bpmManualSlider.setSliderStyle (juce::Slider::IncDecButtons);
            bpmManualSlider.setTextBoxStyle (juce::Slider::TextBoxLeft, false, 72, 22);
            bpmManualSlider.setRange (40.0, 300.0, 0.5);
            bpmManualSlider.setTextValueSuffix (" BPM");
            bpmManualSlider.onValueChange = [this]() {
                int sel = bt.currentTrackIndex.load();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) {
                    bt.playlist[(size_t) sel].manualBpm = bpmManualSlider.getValue();
                    if (!bt.activeHasMidiMap.load()) bt.reloadTempoMapForTrack (sel);
                }
            };
            addAndMakeVisible (bpmManualSlider);

            halfTempoBtn.setTooltip ("Halve track BPM (divide by 2)");
            halfTempoBtn.onClick = [this]() {
                int sel = bt.currentTrackIndex.load();
                if (!juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) sel = listBox.getSelectedRow();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) bt.scaleTempoOfTrack (sel, 0.5);
            };
            addAndMakeVisible (halfTempoBtn);

            doubleTempoBtn.setTooltip ("Double track BPM (multiply by 2)");
            doubleTempoBtn.onClick = [this]() {
                int sel = bt.currentTrackIndex.load();
                if (!juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) sel = listBox.getSelectedRow();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) bt.scaleTempoOfTrack (sel, 2.0);
            };
            addAndMakeVisible (doubleTempoBtn);

            beatShiftLbl.setJustificationType (juce::Justification::centredRight);
            addAndMakeVisible (beatShiftLbl);

            beatBackBtn.setTooltip ("Shift Beat 1 (Click accent) backward by 1 beat and save to .mid");
            beatBackBtn.onClick = [this]() {
                int sel = bt.currentTrackIndex.load();
                if (!juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) sel = listBox.getSelectedRow();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) bt.shiftDownbeatOfTrack (sel, -1);
            };
            addAndMakeVisible (beatBackBtn);

            beatFwdBtn.setTooltip ("Shift Beat 1 (Click accent) forward by 1 beat and save to .mid");
            beatFwdBtn.onClick = [this]() {
                int sel = bt.currentTrackIndex.load();
                if (!juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) sel = listBox.getSelectedRow();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) bt.shiftDownbeatOfTrack (sel, +1);
            };
            addAndMakeVisible (beatFwdBtn);

            for (int n = 1; n <= 16; ++n) sigNumBox.addItem (juce::String (n), n);
            sigNumBox.setSelectedId (4, juce::dontSendNotification);
            sigNumBox.onChange = [this]() {
                int sel = bt.currentTrackIndex.load();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) {
                    bt.playlist[(size_t) sel].manualNum = sigNumBox.getSelectedId();
                    if (!bt.activeHasMidiMap.load()) bt.reloadTempoMapForTrack (sel);
                }
            };
            sigDenBox.addItem ("/1", 1); sigDenBox.addItem ("/2", 2); sigDenBox.addItem ("/4", 3); sigDenBox.addItem ("/8", 4); sigDenBox.addItem ("/16", 5);
            sigDenBox.setSelectedId (3, juce::dontSendNotification);
            sigDenBox.onChange = [this]() {
                int sel = bt.currentTrackIndex.load();
                if (juce::isPositiveAndBelow (sel, (int) bt.playlist.size())) {
                    bt.playlist[(size_t) sel].manualDen = sigDenBox.getSelectedId() - 1;
                    if (!bt.activeHasMidiMap.load()) bt.reloadTempoMapForTrack (sel);
                }
            };
            addAndMakeVisible (sigNumBox); addAndMakeVisible (sigDenBox);

            tempoInfoLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (12.5f).withStyle ("Bold")));
            timeLbl.setFont (juce::Font (juce::FontOptions().withPointHeight (12.0f).withStyle ("Bold")));
            timeLbl.setJustificationType (juce::Justification::centredRight);
            addAndMakeVisible (tempoInfoLbl); addAndMakeVisible (timeLbl);

            int curIdx = bt.currentTrackIndex.load();
            if (curIdx >= 0) listBox.selectRow (curIdx);

            setSize (660, 445);
            startTimerHz (15);
        }

        ~Editor() override { stopTimer(); bt.editorBeingDeleted (this); }

        int getNumRows() override { return (int) bt.playlist.size(); }

        void paintListBoxItem (int row, juce::Graphics& g, int w, int h, bool rowIsSelected) override
        {
            if (!juce::isPositiveAndBelow (row, (int) bt.playlist.size())) return;
            bool isLoaded = (row == bt.currentTrackIndex.load());
            g.fillAll (rowIsSelected ? juce::Colour (0xff234561) : (isLoaded ? juce::Colour (0xff192c38) : (row % 2 == 0 ? juce::Colour (0xff14171e) : juce::Colour (0xff191d26))));

            const auto& item = bt.playlist[(size_t) row];
            g.setColour (isLoaded ? juce::Colour (0xff2ec4b6) : juce::Colours::white);
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (13.0f).withStyle (isLoaded ? "Bold" : "Plain")));
            static const char* tagStrs[5] = { "", "[A] ", "[B] ", "[C] ", "[D] " };
            int stag = juce::jlimit (0, 4, item.sectionTag);
            juce::String prefix = (isLoaded ? "> " : "   ") + juce::String (row + 1).paddedLeft ('0', 2) + ". " + tagStrs[stag];
            g.drawText (prefix + item.title, 8, 0, w - 125, h, juce::Justification::centredLeft, true);

            bool hasMid = item.midiFilePath.isNotEmpty() && juce::File (item.midiFilePath).existsAsFile();
            g.setColour (hasMid ? juce::Colour (0xffff9f1c) : juce::Colours::grey.withAlpha (0.6f));
            g.setFont (juce::Font (juce::FontOptions().withPointHeight (11.0f).withStyle ("Bold")));
            g.drawText (hasMid ? "[MID TEMPO MAP]" : "[Manual BPM]", w - 120, 0, 112, h, juce::Justification::centredRight, false);
        }

        void listBoxItemDoubleClicked (int row, const juce::MouseEvent&) override
        {
            bt.loadTrack (row, true);
            listBox.repaint();
        }

        void timerCallback() override
        {
            bool analyzing = bt.isAnalyzingTempoMap.load (std::memory_order_relaxed);
            if (analyzing) {
                int pct = juce::roundToInt (bt.analysisProgress.load (std::memory_order_relaxed) * 100.0);
                autoDetectMidBtn.setButtonText (juce::String (pct) + "%");
                autoDetectMidBtn.setEnabled (false);
            } else {
                autoDetectMidBtn.setButtonText ("Auto .MID");
                autoDetectMidBtn.setEnabled (true);
                if (wasAnalyzing) listBox.repaint();
            }
            wasAnalyzing = analyzing;

            const int curTrackIdx = bt.currentTrackIndex.load (std::memory_order_relaxed);
            if (curTrackIdx != lastDisplayedTrackIdx) {
                lastDisplayedTrackIdx = curTrackIdx;
                if (juce::isPositiveAndBelow (curTrackIdx, (int) bt.playlist.size()))
                    listBox.scrollToEnsureRowIsOnscreen (curTrackIdx);
                listBox.repaint();
            }

            bool playing = bt.isPlaying.load();
            playBtn.setButtonText (playing ? "PAUSE" : "PLAY");
            playBtn.setColour (juce::TextButton::buttonColourId, playing ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6));
            playBtn.setColour (juce::TextButton::textColourOffId, juce::Colours::black);

            double bpm = bt.activeTempoBpm.load();
            int num = bt.activeSigNum.load();
            int denVal = 1 << bt.activeSigDen.load();
            bool hasMap = bt.activeHasMidiMap.load();
            tempoInfoLbl.setText ((hasMap ? "MIDI Tempo Map: " : "Manual Tempo: ") + juce::String (bpm, 1) + " BPM  (" + juce::String (num) + "/" + juce::String (denVal) + ")", juce::dontSendNotification);
            tempoInfoLbl.setColour (juce::Label::textColourId, hasMap ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2ec4b6));

            bpmManualSlider.setEnabled (!hasMap);
            sigNumBox.setEnabled (!hasMap);
            sigDenBox.setEnabled (!hasMap);
            beatBackBtn.setEnabled (hasMap);
            beatFwdBtn.setEnabled (hasMap);

            auto fmtTime = [](double sec) {
                int s = std::max (0, (int) std::floor (sec));
                return juce::String (s / 60).paddedLeft ('0', 2) + ":" + juce::String (s % 60).paddedLeft ('0', 2);
            };
            double pos = bt.positionSeconds.load();
            double tot = bt.totalSeconds.load();
            timeLbl.setText (fmtTime (pos) + " / " + fmtTime (tot), juce::dontSendNotification);

            ++flashTick;
            bool blinkOn = ((flashTick / 3) % 2) == 0;
            int actSec = (bt.sectionSyncPtr != nullptr) ? bt.sectionSyncPtr->activeSection.load (std::memory_order_relaxed) : -1;
            int pendSec = (bt.sectionSyncPtr != nullptr) ? bt.sectionSyncPtr->pendingSection.load (std::memory_order_relaxed) : -1;
            for (int i = 0; i < 4; ++i) {
                if (i == pendSec) {
                    secBtns[i].setColour (juce::TextButton::buttonColourId, blinkOn ? juce::Colour (0xffff9f1c) : juce::Colour (0xff2a303c));
                    secBtns[i].setColour (juce::TextButton::textColourOffId, blinkOn ? juce::Colours::black : juce::Colours::white);
                } else if (i == actSec) {
                    secBtns[i].setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2ec4b6));
                    secBtns[i].setColour (juce::TextButton::textColourOffId, juce::Colours::black);
                } else {
                    secBtns[i].setColour (juce::TextButton::buttonColourId, juce::Colour (0xff1f242d));
                    secBtns[i].setColour (juce::TextButton::textColourOffId, juce::Colours::white);
                }
            }

            int selRow = listBox.getSelectedRow();
            if (juce::isPositiveAndBelow (selRow, (int) bt.playlist.size()) && !sectionTagBox.isPopupActive()) {
                int wantId = bt.playlist[(size_t) selRow].sectionTag + 1;
                if (sectionTagBox.getSelectedId() != wantId)
                    sectionTagBox.setSelectedId (wantId, juce::dontSendNotification);
            }

            repaint (progressBarArea());
        }

        int listBoxHeight() const { return std::max (188, getHeight() - 257); }
        juce::Rectangle<int> progressBarArea() const { return { 14, 60 + listBoxHeight(), getWidth() - 108, 16 }; }

        void mouseDown (const juce::MouseEvent& e) override
        {
            auto pb = progressBarArea();
            if (pb.contains (e.getPosition()))
                bt.seekNormalized ((double) (e.x - pb.getX()) / (double) std::max (1, pb.getWidth()));
        }

        void paint (juce::Graphics& g) override
        {
            g.fillAll (juce::Colour (0xff14171e));
            auto pb = progressBarArea().toFloat();
            g.setColour (juce::Colour (0xff0b0d11));
            g.fillRoundedRectangle (pb, 4.0f);
            double tot = bt.totalSeconds.load();
            double norm = (tot > 0.0) ? juce::jlimit (0.0, 1.0, bt.positionSeconds.load() / tot) : 0.0;
            if (norm > 0.002) {
                g.setColour (juce::Colour (0xff4ea8de));
                g.fillRoundedRectangle (pb.withWidth (pb.getWidth() * (float) norm), 4.0f);
            }
            g.setColour (juce::Colours::white.withAlpha (0.25f));
            g.drawRoundedRectangle (pb, 4.0f, 1.0f);
        }

        void resized() override
        {
            auto r = getLocalBounds().reduced (14);
            auto topTools = r.removeFromTop (26);
            addAudioBtn.setBounds      (topTools.removeFromLeft (90)); topTools.removeFromLeft (5);
            attachMidBtn.setBounds     (topTools.removeFromLeft (80)); topTools.removeFromLeft (4);
            autoDetectMidBtn.setBounds (topTools.removeFromLeft (76)); topTools.removeFromLeft (4);
            clearMidBtn.setBounds      (topTools.removeFromLeft (68)); topTools.removeFromLeft (8);
            upBtn.setBounds            (topTools.removeFromLeft (38)); topTools.removeFromLeft (4);
            downBtn.setBounds          (topTools.removeFromLeft (48)); topTools.removeFromLeft (5);
            delBtn.setBounds           (topTools);

            r.removeFromTop (8);
            listBox.setBounds (r.removeFromTop (listBoxHeight()));
            r.removeFromTop (34);

            auto rightGain = r.removeFromRight (74);
            gainLbl.setBounds (rightGain.removeFromTop (16));
            gainSlider.setBounds (rightGain);
            r.removeFromRight (10);

            auto transportRow = r.removeFromTop (30);
            prevBtn.setBounds (transportRow.removeFromLeft (44)); transportRow.removeFromLeft (6);
            playBtn.setBounds (transportRow.removeFromLeft (84)); transportRow.removeFromLeft (6);
            stopBtn.setBounds (transportRow.removeFromLeft (64)); transportRow.removeFromLeft (6);
            nextBtn.setBounds (transportRow.removeFromLeft (44)); transportRow.removeFromLeft (8);
            timeLbl.setBounds (transportRow);

            r.removeFromTop (8);
            auto tempoRow = r.removeFromTop (24);
            tempoInfoLbl.setBounds (tempoRow.removeFromLeft (236));
            halfTempoBtn.setBounds (tempoRow.removeFromLeft (30)); tempoRow.removeFromLeft (3);
            doubleTempoBtn.setBounds (tempoRow.removeFromLeft (30)); tempoRow.removeFromLeft (6);
            bpmManualSlider.setBounds (tempoRow.removeFromLeft (106)); tempoRow.removeFromLeft (5);
            sigNumBox.setBounds (tempoRow.removeFromLeft (48)); tempoRow.removeFromLeft (4);
            sigDenBox.setBounds (tempoRow);

            r.removeFromTop (8);
            auto optRow = r.removeFromTop (24);
            autoStopBtn.setBounds (optRow.removeFromLeft (140));
            loopBtn.setBounds     (optRow.removeFromLeft (72));
            countInBtn.setBounds  (optRow.removeFromLeft (130));
            autoMapBtn.setBounds  (optRow.removeFromLeft (90));

            r.removeFromTop (6);
            auto secRow = r.removeFromTop (26);
            for (int i = 0; i < 4; ++i) {
                secBtns[i].setBounds (secRow.removeFromLeft (42));
                secRow.removeFromLeft (5);
            }
            secRow.removeFromLeft (14);
            sectionLbl.setBounds (secRow.removeFromLeft (36));
            sectionTagBox.setBounds (secRow.removeFromLeft (80));
            secRow.removeFromLeft (18);
            beatShiftLbl.setBounds (secRow.removeFromLeft (52)); secRow.removeFromLeft (4);
            beatBackBtn.setBounds  (secRow.removeFromLeft (32)); secRow.removeFromLeft (3);
            beatFwdBtn.setBounds   (secRow.removeFromLeft (32));
        }
    };
    juce::AudioProcessorEditor* createEditor() override { return new Editor (*this); }
    bool hasEditor() const override { return true; }
    double getTailLengthSeconds() const override { return 0.0; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    bool isMidiEffect() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& dest) override
    {
        juce::MemoryOutputStream o (dest, true);
        o.writeFloat (outputGainDb.load());
        o.writeBool  (stopAtTrackEnd.load());
        o.writeBool  (countInOneBar.load());
        o.writeInt   (currentTrackIndex.load());
        const juce::ScopedLock sl (playlistLock);
        o.writeInt ((int) playlist.size());
        for (const auto& tr : playlist) {
            o.writeString (tr.title);
            o.writeString (tr.audioFilePath);
            o.writeString (tr.midiFilePath);
            o.writeDouble (tr.manualBpm);
            o.writeInt    (tr.manualNum);
            o.writeInt    (tr.manualDen);
        }
        // Backward-compatible extension v2.3.3.1 (loopMode + A/B/C/D section tags)
        o.writeInt  (0x42543230); // "BT20"
        o.writeBool (loopMode.load());
        o.writeBool (autoMapFirstFourToSections.load());
        for (const auto& tr : playlist)
            o.writeInt (tr.sectionTag);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (size < 12) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        outputGainDb.store   (in.readFloat());
        stopAtTrackEnd.store (in.readBool());
        countInOneBar.store  (in.readBool());
        int savedIdx = in.readInt();
        int count = in.readInt();
        {
            const juce::ScopedLock sl (playlistLock);
            playlist.clear();
            for (int i = 0; i < count && !in.isExhausted(); ++i) {
                BackingTrackEntry tr;
                tr.title         = in.readString();
                tr.audioFilePath = in.readString();
                tr.midiFilePath  = in.readString();
                tr.manualBpm     = in.readDouble();
                tr.manualNum     = in.readInt();
                tr.manualDen     = in.readInt();
                playlist.push_back (std::move (tr));
            }
            if (!in.isExhausted() && in.getNumBytesRemaining() >= 6) {
                int magic = in.readInt();
                if (magic == 0x42543230) {
                    loopMode.store (in.readBool());
                    autoMapFirstFourToSections.store (in.readBool());
                    for (int i = 0; i < (int) playlist.size() && !in.isExhausted(); ++i)
                        playlist[(size_t) i].sectionTag = juce::jlimit (0, 4, in.readInt());
                }
            }
        }
        rebuildAllSectionPreloads();
        if (juce::isPositiveAndBelow (savedIdx, (int) playlist.size()))
            loadTrack (savedIdx, false);
    }

private:
    struct PreloadedTrackAudio
    {
        juce::AudioBuffer<float> audio;
        int numFrames = 0;
        int trackIndex = -1;
        double sampleRate = 48000.0;
    };

    struct RetiredBuffer { std::shared_ptr<PreloadedTrackAudio> ptr; juce::int64 retireAfterMs = 0; };
    struct RetiredMap    { std::shared_ptr<MidiTempoMap> ptr; juce::int64 retireAfterMs = 0; };

    void retireOldBuffer (std::shared_ptr<PreloadedTrackAudio> oldPtr)
    {
        if (oldPtr == nullptr) return;
        const juce::ScopedLock sl (retireLock);
        retiredBuffers.push_back ({ std::move (oldPtr), juce::Time::currentTimeMillis() + 250 });
    }

    void retireOldMap (std::shared_ptr<MidiTempoMap> oldPtr)
    {
        if (oldPtr == nullptr) return;
        const juce::ScopedLock sl (retireLock);
        retiredMaps.push_back ({ std::move (oldPtr), juce::Time::currentTimeMillis() + 250 });
    }

    void retireExpiredRamBuffers()
    {
        const juce::int64 nowMs = juce::Time::currentTimeMillis();
        const juce::ScopedLock sl (retireLock);
        retiredBuffers.erase (std::remove_if (retiredBuffers.begin(), retiredBuffers.end(),
            [nowMs](const RetiredBuffer& rb) { return nowMs >= rb.retireAfterMs; }), retiredBuffers.end());
        retiredMaps.erase (std::remove_if (retiredMaps.begin(), retiredMaps.end(),
            [nowMs](const RetiredMap& rm) { return nowMs >= rm.retireAfterMs; }), retiredMaps.end());
    }

    void clearSectionSlot (int secIdx)
    {
        if (secIdx < 0 || secIdx > 3) return;
        auto old = sectionOwned[(size_t) secIdx];
        sectionAudioPtrs[(size_t) secIdx].store (nullptr, std::memory_order_release);
        if (activeRamAudio.load (std::memory_order_acquire) == old.get() && old != nullptr)
            activeRamAudio.store (nullptr, std::memory_order_release);
        sectionOwned[(size_t) secIdx].reset();
        retireOldBuffer (std::move (old));
    }

    std::shared_ptr<PreloadedTrackAudio> decodeFileToRam (const juce::File& audioFile, int trackIdx, double targetSr)
    {
        if (!audioFile.existsAsFile()) return nullptr;
        juce::AudioFormatManager localFmt;
        localFmt.registerBasicFormats();
        std::unique_ptr<juce::AudioFormatReader> reader (localFmt.createReaderFor (audioFile));
        if (reader == nullptr || reader->sampleRate <= 8000.0 || reader->lengthInSamples <= 0) return nullptr;

        // Preload up to 5 minutes per section/loop track into RAM for lock-free exact switching
        const double durSec = (double) reader->lengthInSamples / reader->sampleRate;
        if (durSec > 300.0) return nullptr;

        const int srcFrames = (int) reader->lengthInSamples;
        const int srcCh = std::min (2, (int) reader->numChannels);
        juce::AudioBuffer<float> srcBuf (2, srcFrames);
        srcBuf.clear();
        reader->read (&srcBuf, 0, srcFrames, 0, true, srcCh > 1);
        if (srcCh == 1) srcBuf.copyFrom (1, 0, srcBuf, 0, 0, srcFrames);

        auto out = std::make_shared<PreloadedTrackAudio>();
        out->trackIndex = trackIdx;
        out->sampleRate = targetSr;
        if (std::abs (reader->sampleRate - targetSr) < 1.0) {
            out->audio = std::move (srcBuf);
            out->numFrames = srcFrames;
        } else {
            const double ratio = reader->sampleRate / targetSr;
            const int dstFrames = std::max (1, (int) std::llround ((double) srcFrames / ratio));
            out->audio.setSize (2, dstFrames);
            for (int ch = 0; ch < 2; ++ch) {
                const float* sPtr = srcBuf.getReadPointer (ch);
                float* dPtr = out->audio.getWritePointer (ch);
                for (int i = 0; i < dstFrames; ++i) {
                    double pos = (double) i * ratio;
                    int i0 = juce::jlimit (0, srcFrames - 1, (int) pos);
                    int i1 = std::min (srcFrames - 1, i0 + 1);
                    float f = (float) (pos - (double) i0);
                    dPtr[i] = sPtr[i0] + f * (sPtr[i1] - sPtr[i0]);
                }
            }
            out->numFrames = dstFrames;
        }
        return out;
    }

    void preloadSectionAsync (int secIdx, int trackIdx)
    {
        if (secIdx < 0 || secIdx > 3) return;
        juce::File f;
        {
            const juce::ScopedLock sl (playlistLock);
            if (!juce::isPositiveAndBelow (trackIdx, (int) playlist.size())) return;
            f = juce::File (playlist[(size_t) trackIdx].audioFilePath);
        }
        auto alive = aliveFlag;
        const double sr = currentSampleRate;
        juce::Thread::launch ([this, alive, secIdx, trackIdx, f, sr]() {
            if (!alive->load (std::memory_order_acquire)) return;
            auto decoded = decodeFileToRam (f, trackIdx, sr);
            juce::MessageManager::callAsync ([this, alive, secIdx, trackIdx, decoded]() mutable {
                if (!alive->load (std::memory_order_acquire)) return;
                auto old = sectionOwned[(size_t) secIdx];
                sectionOwned[(size_t) secIdx] = decoded;
                sectionAudioPtrs[(size_t) secIdx].store (decoded.get(), std::memory_order_release);
                if (currentTrackIndex.load (std::memory_order_relaxed) == trackIdx) {
                    auto prevAct = activeRamOwned;
                    activeRamOwned = decoded;
                    activeRamAudio.store (decoded.get(), std::memory_order_release);
                    retireOldBuffer (std::move (prevAct));
                }
                retireOldBuffer (std::move (old));
            });
        });
    }

    void preloadActiveRamIfNeeded (int trackIdx)
    {
        // Fast reuse if already preloaded in one of A/B/C/D slots
        for (int s = 0; s < 4; ++s) {
            if (auto ptr = sectionOwned[(size_t) s]) {
                if (ptr->trackIndex == trackIdx && std::abs (ptr->sampleRate - currentSampleRate) < 1.0) {
                    auto prev = activeRamOwned;
                    activeRamOwned = ptr;
                    activeRamAudio.store (ptr.get(), std::memory_order_release);
                    retireOldBuffer (std::move (prev));
                    return;
                }
            }
        }
        juce::File f;
        {
            const juce::ScopedLock sl (playlistLock);
            if (!juce::isPositiveAndBelow (trackIdx, (int) playlist.size())) return;
            f = juce::File (playlist[(size_t) trackIdx].audioFilePath);
        }
        auto prev = activeRamOwned;
        activeRamOwned.reset();
        activeRamAudio.store (nullptr, std::memory_order_release);
        retireOldBuffer (std::move (prev));

        auto alive = aliveFlag;
        const double sr = currentSampleRate;
        juce::Thread::launch ([this, alive, trackIdx, f, sr]() {
            if (!alive->load (std::memory_order_acquire)) return;
            auto decoded = decodeFileToRam (f, trackIdx, sr);
            juce::MessageManager::callAsync ([this, alive, trackIdx, decoded]() mutable {
                if (!alive->load (std::memory_order_acquire)) return;
                if (currentTrackIndex.load (std::memory_order_relaxed) == trackIdx && decoded != nullptr) {
                    auto old = activeRamOwned;
                    activeRamOwned = decoded;
                    activeRamAudio.store (decoded.get(), std::memory_order_release);
                    retireOldBuffer (std::move (old));
                }
            });
        });
    }

    juce::AudioFormatManager formatManager;
    juce::TimeSliceThread diskThread { "RigMatrix_BackingDisk" };
    std::unique_ptr<juce::AudioFormatReaderSource> readerSource;
    juce::AudioTransportSource transportSource;
    double currentSampleRate = 48000.0;
    std::atomic<int> countInSamplesRemaining { 0 };

    std::array<std::shared_ptr<PreloadedTrackAudio>, 4> sectionOwned;
    std::array<std::atomic<const PreloadedTrackAudio*>, 4> sectionAudioPtrs {};
    std::shared_ptr<PreloadedTrackAudio> activeRamOwned;
    std::atomic<const PreloadedTrackAudio*> activeRamAudio { nullptr };
    std::atomic<int> ramReadPos { 0 };
    std::atomic<int> pendingUiTrackSync { -1 };
    uint32_t lastSeenCommitSerial = 0;

    std::array<float, 2048> xfadeBufL {}, xfadeBufR {};
    int xfadeSamplesLeft = 0, xfadeTotal = 0;

    std::vector<RetiredBuffer> retiredBuffers;
    std::vector<RetiredMap> retiredMaps;
    juce::CriticalSection retireLock;

    std::shared_ptr<std::atomic<bool>> aliveFlag = std::make_shared<std::atomic<bool>> (true);
    juce::CriticalSection playlistLock;
    juce::SpinLock mapLock;
    MidiTempoMap activeMap;
    std::shared_ptr<MidiTempoMap> activeMapOwned;
    std::atomic<const MidiTempoMap*> rtActiveMapPtr { nullptr };

    std::atomic<bool> lastPrevState { false }, lastNextState { false }, lastPlayPauseState { false }, lastStopState { false };
    std::atomic<bool> pendingCmdPrev { false }, pendingCmdNext { false }, pendingCmdPlayPause { false }, pendingCmdStop { false };

    void pollMidiTransportParams() noexcept
    {
        auto poll = [] (juce::AudioParameterBool* p, std::atomic<bool>& last, std::atomic<bool>& pending) noexcept {
            if (p == nullptr) return;
            const bool cur = p->get();
            const bool prev = last.exchange (cur, std::memory_order_relaxed);
            if (cur && !prev)
                pending.store (true, std::memory_order_release);
        };
        poll (prevParam,      lastPrevState,      pendingCmdPrev);
        poll (nextParam,      lastNextState,      pendingCmdNext);
        poll (playPauseParam, lastPlayPauseState, pendingCmdPlayPause);
        poll (stopParam,      lastStopState,      pendingCmdStop);
    }
};

