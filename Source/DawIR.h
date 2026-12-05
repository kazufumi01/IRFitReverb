#pragma once
// IR Fit Reverb (1.0.2): the IR of a DAW-bundled reverb (Ableton Reverb, Hybrid Reverb ...) from inside the DAW.
//  1. writeSweep(): a stereo WAV with an exponential sine sweep (20 Hz - 22 kHz, 4 s, -18 dBFS) on the L input, then on the R input.
//  2. In the DAW: put it at the start of a track (48 kHz project), insert the reverb (Mix 100 %), export that track (48 kHz, 32-bit float).
//  3. irFromRecording(): the exported file -> the true-stereo IR (L input's + R input's responses added, as the converter does with a pair),
//     cut at the first arrival. The converter then fits it like any IR.
// The same method and numbers as JPKListeningBench/tools/daw_ir.py (the first pass).
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_dsp/juce_dsp.h>
#include <cmath>
#include <complex>
#include <vector>

namespace irfit::daw
{
constexpr double kSR = 48000.0, kPreS = 1.0, kSweepS = 4.0, kTailS = 10.0, kIrS = 8.0;
inline int segLen() { return (int) std::lround ((kSweepS + kTailS) * kSR); }
inline int neededSamples() { return (int) std::lround (kPreS * kSR) + 2 * segLen(); }      // one pass: L-only, then R-only

// a * b by FFT (full length)
inline std::vector<float> fftConv (const std::vector<float>& a, const std::vector<float>& b)
{
    const size_t n = a.size() + b.size() - 1; int order = 1; while ((size_t) 1 << order < n) ++order;
    const size_t N = (size_t) 1 << order;
    juce::dsp::FFT fft (order);
    std::vector<std::complex<float>> A (N), B (N), FA (N), FB (N);
    for (size_t i = 0; i < a.size(); ++i) A[i] = a[i];
    for (size_t i = 0; i < b.size(); ++i) B[i] = b[i];
    fft.perform (A.data(), FA.data(), false); fft.perform (B.data(), FB.data(), false);
    for (size_t i = 0; i < N; ++i) FA[i] *= FB[i];
    fft.perform (FA.data(), A.data(), true);
    std::vector<float> out (n);
    for (size_t i = 0; i < n; ++i) out[i] = A[i].real();
    return out;
}

// the sweep (amp applied) and its inverse filter (scaled so that sweep * inv has a unit peak)
inline void makeEss (std::vector<float>& sweep, std::vector<float>& inv, double amp)
{
    const double f1 = 20.0, f2 = 22000.0, T = kSweepS, sr = kSR;
    const int n = (int) std::lround (T * sr); const double R = std::log (f2 / f1);
    std::vector<double> s ((size_t) n);
    for (int i = 0; i < n; ++i) s[(size_t) i] = std::sin (2.0 * juce::MathConstants<double>::pi * f1 * T / R * (std::exp ((double) i / sr * R / T) - 1.0));
    const int fade = (int) (0.01 * sr);
    for (int i = 0; i < fade; ++i) { const double w = 0.5 - 0.5 * std::cos (juce::MathConstants<double>::pi * i / fade); s[(size_t) i] *= w; s[(size_t) (n - 1 - i)] *= w; }
    std::vector<float> sw ((size_t) n), iv ((size_t) n);
    for (int i = 0; i < n; ++i) { sw[(size_t) i] = (float) s[(size_t) i]; iv[(size_t) i] = (float) (s[(size_t) (n - 1 - i)] * std::exp (-(double) i / sr * R / T)); }
    const auto h = fftConv (sw, iv); float pk = 0; for (auto v : h) pk = std::max (pk, std::abs (v));
    sweep.resize ((size_t) n); inv.resize ((size_t) n);
    for (int i = 0; i < n; ++i) { sweep[(size_t) i] = (float) (amp * sw[(size_t) i]); inv[(size_t) i] = (float) (iv[(size_t) i] / pk / amp); }
}

// "" = ok
inline juce::String writeSweep (const juce::File& out)
{
    std::vector<float> sw, inv; makeEss (sw, inv, std::pow (10.0, -18.0 / 20.0));
    const int pre = (int) std::lround (kPreS * kSR), seg = segLen();
    juce::AudioBuffer<float> b (2, neededSamples()); b.clear();
    for (int j = 0; j < 2; ++j) for (size_t i = 0; i < sw.size(); ++i) b.setSample (j, pre + j * seg + (int) i, sw[i]);   // j = 0: L only, 1: R only
    out.deleteFile();
    std::unique_ptr<juce::OutputStream> os (out.createOutputStream());
    if (os == nullptr) return "cannot write " + out.getFullPathName();
    juce::WavAudioFormat wav;
    auto opts = juce::AudioFormatWriterOptions().withSampleRate (kSR).withNumChannels (2).withBitsPerSample (32)
                    .withSampleFormat (juce::AudioFormatWriterOptions::SampleFormat::floatingPoint);
    auto w = wav.createWriterFor (os, opts);
    if (w == nullptr) return "cannot write " + out.getFullPathName();
    w->writeFromAudioSampleBuffer (b, 0, b.getNumSamples());
    return {};
}

// the exported recording -> the stereo IR (a 32-bit float WAV). "" = ok, else the reason
inline juce::String irFromRecording (const juce::File& rec, const juce::File& outWav, juce::String* summary = nullptr)
{
    juce::AudioFormatManager fm; fm.registerBasicFormats();
    std::unique_ptr<juce::AudioFormatReader> r (fm.createReaderFor (rec));
    if (r == nullptr) return "cannot read " + rec.getFileName();
    if (std::abs (r->sampleRate - kSR) > 1.0) return "the recording is " + juce::String (r->sampleRate, 0) + " Hz: export it at 48000 Hz";
    const int need = neededSamples();
    if (r->lengthInSamples < (juce::int64) need) return "the recording is too short (" + juce::String ((double) r->lengthInSamples / kSR, 1) + " s; need " + juce::String ((double) need / kSR, 0) + " s or more): export the whole track from the start";
    juce::AudioBuffer<float> y (2, need);
    if (! r->read (&y, 0, need, 0, true, true)) return "cannot read the audio";
    if (r->numChannels < 2) y.copyFrom (1, 0, y, 0, 0, need);
    std::vector<float> sw, inv; makeEss (sw, inv, std::pow (10.0, -18.0 / 20.0));
    const int pre = (int) std::lround (kPreS * kSR), seg = segLen(), irN = (int) (kIrS * kSR), z = (int) sw.size() - 1;
    std::vector<std::vector<float>> ir4;                  // LL, LR, RL, RR
    double floorDb = 0;
    for (int ch = 0; ch < 2; ++ch)
        for (int oc = 0; oc < 2; ++oc)
        {
            std::vector<float> seg1 ((size_t) seg);
            for (int i = 0; i < seg; ++i) seg1[(size_t) i] = y.getSample (oc, pre + ch * seg + i);
            const auto h = fftConv (seg1, inv);
            std::vector<float> ir ((size_t) irN);
            for (int i = 0; i < irN; ++i) ir[(size_t) i] = (size_t) (z + i) < h.size() ? h[(size_t) (z + i)] : 0.0f;
            double pe = 0, pk = 1e-30; for (auto v : ir) pk = std::max (pk, (double) std::abs (v));
            const int a = z - (int) (0.5 * kSR), b = z - (int) (0.05 * kSR);
            for (int i = a; i < b; ++i) pe += (double) h[(size_t) i] * h[(size_t) i];
            floorDb = std::min (floorDb, 10.0 * std::log10 (pe / (b - a) / (pk * pk) + 1e-30));
            ir4.push_back (std::move (ir));
        }
    // silence before the first arrival (-50 dB of the peak, 1 ms margin, 0.5 ms fade-in)
    float peak = 0; for (auto& c : ir4) for (auto v : c) peak = std::max (peak, std::abs (v));
    int k = 0; { const float thr = peak * (float) std::pow (10.0, -50.0 / 20.0); bool f = false; for (int i = 0; i < irN && ! f; ++i) for (auto& c : ir4) if (std::abs (c[(size_t) i]) > thr) { k = i; f = true; break; } }
    const int k0 = std::max (0, k - (int) (0.001 * kSR)), fadeN = (int) (0.0005 * kSR);
    juce::AudioBuffer<float> o (2, irN);
    for (int i = 0; i < irN; ++i)
    {
        float g = i < k0 ? 0.0f : (i < k0 + fadeN ? (float) (i - k0) / (float) (fadeN - 1) : 1.0f);
        o.setSample (0, i, g * (ir4[0][(size_t) i] + ir4[2][(size_t) i]));      // L = LL + RL
        o.setSample (1, i, g * (ir4[1][(size_t) i] + ir4[3][(size_t) i]));      // R = LR + RR
    }
    outWav.deleteFile();
    std::unique_ptr<juce::OutputStream> os (outWav.createOutputStream());
    if (os == nullptr) return "cannot write " + outWav.getFullPathName();
    juce::WavAudioFormat wav;
    auto opts = juce::AudioFormatWriterOptions().withSampleRate (kSR).withNumChannels (2).withBitsPerSample (32)
                    .withSampleFormat (juce::AudioFormatWriterOptions::SampleFormat::floatingPoint);
    auto w = wav.createWriterFor (os, opts);
    if (w == nullptr) return "cannot write " + outWav.getFullPathName();
    w->writeFromAudioSampleBuffer (o, 0, irN);
    if (summary != nullptr) *summary = "noise floor " + juce::String (floorDb, 0) + " dB re the IR peak (-60 dB or lower is fine)";
    return {};
}
}
