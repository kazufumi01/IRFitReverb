#pragma once
// Reverb Anatomy Lab: late reverb (16-line FDN with a per-band reverb time), input / output stages,
// master EQ, the reverb-time curve and the IR measurement (T30 / EDT / C80 / D50 / IACC).
// Copyright (c) 2026 Johan Plus Kei. All rights reserved.
#include "ERCore.h"
#include <juce_dsp/juce_dsp.h>
#include <memory>
#include <atomic>
#include <complex>
#include <thread>
#include <cfenv>
#if ! defined(JPK_SSE2) && (defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2))
  #define JPK_SSE2 1   // MSVC does not define __SSE2__ (0.2.11)
#endif
#if defined(JPK_SSE2)
  #include <emmintrin.h>
#elif defined(__ARM_NEON)
  #include <arm_neon.h>
#endif

namespace rv
{
using er::clampd; using er::kPi;

// ---------------------------------------------------------------------------
//  Biquad (float state, transposed direct form II)
// ---------------------------------------------------------------------------
struct BQ
{
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0, z1 = 0, z2 = 0;
    inline float run (float x) { const float y = b0 * x + z1; z1 = b1 * x - a1 * y + z2; z2 = b2 * x - a2 * y; return y; }
    void reset() { z1 = z2 = 0; }
    void set (double B0, double B1, double B2, double A0, double A1, double A2)
    { b0 = (float) (B0 / A0); b1 = (float) (B1 / A0); b2 = (float) (B2 / A0); a1 = (float) (A1 / A0); a2 = (float) (A2 / A0); }
    void peak (double fc, double q, double gdB, double sr)
    {
        const double A = std::pow (10.0, gdB / 40), w = 2 * kPi * std::min (fc, sr * 0.49) / sr, al = std::sin (w) / (2 * q), c = std::cos (w);
        set (1 + al * A, -2 * c, 1 - al * A, 1 + al / A, -2 * c, 1 - al / A);
    }
    void shelf (bool high, double fc, double gdB, double sr, double S = 1.0)
    {
        const double A = std::pow (10.0, gdB / 40), w = 2 * kPi * std::min (fc, sr * 0.49) / sr, c = std::cos (w), s = std::sin (w);
        const double al = s / 2 * std::sqrt ((A + 1 / A) * (1 / S - 1) + 2), sq = 2 * std::sqrt (A) * al;
        if (! high) set (A * ((A + 1) - (A - 1) * c + sq), 2 * A * ((A - 1) - (A + 1) * c), A * ((A + 1) - (A - 1) * c - sq),
                         (A + 1) + (A - 1) * c + sq, -2 * ((A - 1) + (A + 1) * c), (A + 1) + (A - 1) * c - sq);
        else set (A * ((A + 1) + (A - 1) * c + sq), -2 * A * ((A - 1) + (A + 1) * c), A * ((A + 1) + (A - 1) * c - sq),
                  (A + 1) - (A - 1) * c + sq, 2 * ((A - 1) - (A + 1) * c), (A + 1) - (A - 1) * c - sq);
    }
    void pass (bool high, double fc, double q, double sr)
    {
        const double w = 2 * kPi * std::min (fc, sr * 0.49) / sr, c = std::cos (w), al = std::sin (w) / (2 * q);
        if (high) set ((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + al, -2 * c, 1 - al);
        else set ((1 - c) / 2, 1 - c, (1 - c) / 2, 1 + al, -2 * c, 1 - al);
    }
    void pass1 (bool high, double fc, double sr)
    {
        const double K = std::tan (kPi * std::min (fc, sr * 0.49) / sr);
        if (high) set (1, -1, 0, 1 + K, K - 1, 0); else set (K, K, 0, 1 + K, K - 1, 0);
    }
    double magDb (double f, double sr) const
    {
        const double w = 2 * kPi * f / sr; const std::complex<double> z = std::polar (1.0, -w), z2 = z * z;
        const auto h = ((double) b0 + (double) b1 * z + (double) b2 * z2) / (1.0 + (double) a1 * z + (double) a2 * z2);
        return 20 * std::log10 (std::max (1e-12, std::abs (h)));
    }
};

// ---------------------------------------------------------------------------
//  Reverb time per octave band: 31.25 Hz .. 16 kHz (10 bands)
// ---------------------------------------------------------------------------
constexpr int kBands = 10;
// a cheap sine for modulation (|error| < 0.001): x in [-pi, pi]
inline float fastSin (float x)
{
    const float B = 4.0f / 3.14159265f, C = -4.0f / (3.14159265f * 3.14159265f);
    float y = B * x + C * x * std::abs (x);
    return 0.225f * (y * std::abs (y) - y) + y;
}
inline double bandFc (int k) { return 31.25 * std::pow (2.0, k); }
struct RTCurve { std::array<double, kBands> rt {}; };

// EQ mode: an "EQ" on the reverb time. ln RT = ln Decay + sum of ln(mult) x shape: node 1 low shelf, node 5 high shelf,
// nodes 2-4 bells (in octaves). Q sets the width (bells) or the steepness (shelves).
inline double rtShape (int idx, double f, double fc, double q)
{
    const double x = std::log2 (f / fc), qq = clampd (q, 0.3, 4.0);
    if (idx == 0) return 1.0 / (1.0 + std::exp (4.0 * qq * x));
    if (idx == 4) return 1.0 / (1.0 + std::exp (-4.0 * qq * x));
    const double sg = 0.6 / qq; return std::exp (-0.5 * (x / sg) * (x / sg));
}
inline double rtAtEQ (double f, double decay, const double* nf, const double* nm, const double* nq)
{
    double l = std::log (decay);
    for (int i = 0; i < 5; ++i) l += std::log (clampd (nm[i], 0.05, 20)) * rtShape (i, f, nf[i], nq[i]);
    return std::exp (l);
}
// multiband mode: n bands split at n - 1 crossovers; the multiplier blends over +-1/2 octave around each crossover
inline double rtAtMB (double f, double decay, const double* xo, const double* m, int nBands)
{
    double lm = std::log (m[0]);
    for (int i = 0; i + 1 < nBands; ++i)
    {
        const double x = clampd (std::log2 (f / xo[i]) + 0.5, 0, 1), s = x * x * (3 - 2 * x);
        lm += s * (std::log (m[i + 1]) - std::log (m[i]));
    }
    return decay * std::exp (lm);
}

// ---------------------------------------------------------------------------
//  Graphic EQ in the loop: 10 peaking filters at the band centres. The gains come from the
//  interaction matrix (each filter's response at every centre), inverted once per sample rate,
//  so the attenuation at each centre is what the reverb time asks for.
// ---------------------------------------------------------------------------
struct GeqDesign
{
    double sr = 0, q = 0.92;                                   // 1.5-octave bandwidth
    std::array<std::array<double, kBands>, kBands> inv {};
    void prepare (double s)
    {
        if (s == sr) return;
        sr = s;
        for (int i = 0; i < kBands; ++i) { const double w = 2 * kPi * bandFc (i) / sr; zc[(size_t) i] = std::polar (1.0, -w); zc2[(size_t) i] = zc[(size_t) i] * zc[(size_t) i]; }
        const double Gp = 6.0;                                 // a prototype gain where the filters are still about linear
        double B[kBands][kBands];
        for (int j = 0; j < kBands; ++j)
        {
            BQ f; make (f, j, Gp);
            for (int i = 0; i < kBands; ++i) B[i][j] = f.magDb (bandFc (i), sr) / Gp;
        }
        // Gauss-Jordan inverse
        double M[kBands][2 * kBands];
        for (int i = 0; i < kBands; ++i) for (int j = 0; j < 2 * kBands; ++j) M[i][j] = j < kBands ? B[i][j] : (j - kBands == i ? 1 : 0);
        for (int c = 0; c < kBands; ++c)
        {
            int p = c; for (int r = c + 1; r < kBands; ++r) if (std::abs (M[r][c]) > std::abs (M[p][c])) p = r;
            for (int j = 0; j < 2 * kBands; ++j) std::swap (M[c][j], M[p][j]);
            const double d = M[c][c]; for (int j = 0; j < 2 * kBands; ++j) M[c][j] /= d;
            for (int r = 0; r < kBands; ++r) if (r != c) { const double f = M[r][c]; for (int j = 0; j < 2 * kBands; ++j) M[r][j] -= f * M[c][j]; }
        }
        for (int i = 0; i < kBands; ++i) for (int j = 0; j < kBands; ++j) inv[(size_t) i][(size_t) j] = M[i][kBands + j];
    }
    // the end bands are shelves, so below 31 Hz and above 16 kHz decay too (DC must not ring forever)
    void make (BQ& f, int j, double gDb) const
    {
        if (j == 0) f.shelf (false, bandFc (0) * 1.41, gDb, sr, 0.7);
        else if (j == kBands - 1) f.shelf (true, bandFc (kBands - 1) / 1.41, gDb, sr, 0.7);
        else f.peak (bandFc (j), q, gDb, sr);
    }
    // correct the gains with the cascade's actual response at the centres (the filters are not quite linear in dB)
    void refine (const double* targetDb, double* g, int passes) const
    {
        for (int p = 0; p < passes; ++p)
        {
            double act[kBands] {}, err[kBands], dg[kBands];
            for (int j = 0; j < kBands; ++j) { BQ f; make (f, j, g[j]); for (int i = 0; i < kBands; ++i) act[i] += magAt (f, i); }
            for (int i = 0; i < kBands; ++i) err[i] = targetDb[i] - act[i];
            gains (err, dg);
            for (int i = 0; i < kBands; ++i) g[i] += dg[i];
        }
    }
    // BQ::magDb at a band centre, with z (= e^-jw) kept from prepare (the same numbers, without the trig per call)
    std::array<std::complex<double>, kBands> zc {}, zc2 {};
    double magAt (const BQ& f, int i) const
    {
        const auto z = zc[(size_t) i], z2 = zc2[(size_t) i];
        const auto h = ((double) f.b0 + (double) f.b1 * z + (double) f.b2 * z2) / (1.0 + (double) f.a1 * z + (double) f.a2 * z2);
        return 20 * std::log10 (std::max (1e-12, std::abs (h)));
    }
    void gains (const double* targetDb, double* g) const
    {
        for (int i = 0; i < kBands; ++i) { double s = 0; for (int j = 0; j < kBands; ++j) s += inv[(size_t) i][(size_t) j] * targetDb[j]; g[i] = s; }
    }
};

// ---------------------------------------------------------------------------
//  Late reverb: 16-line FDN (Hadamard), input diffusion, modulated delay lines, per-band decay, freeze
// ---------------------------------------------------------------------------
struct TailSettings
{
    double sizeMs = 80, diffusion = 0.7, modDepthMs = 0.3, modRate = 0.6;
    RTCurve rt; bool freeze = false;
    int engine = 0;                                            // 0 = FDN (rooms / halls), 1 = plate, 2 = spring, 3 = ambient
    double gravity = 0, feedback = 0;                          // (ambient) -1 swell .. 0 .. +1 front-heavy; 0 .. 0.9 back into the input
    double spreadMs = 0, shape = 0;                            // 0.6.1: build-up (the input smeared over Spread ms, envelope by Shape -1..+1)
    double bassWidth = 1;                                      // 0.6.1: the tail's width below ~250 Hz (0 = mono .. 1 = as is)
    double spreadHi = 1;                                       // 0.7.3: the build-up time of the band above ~1.5 kHz, as a ratio of Spread (1 = the same)
    bool flatSpread = false;                                   // (IR Fit 0.3.2) the build-up as a flat dense FIR (flatbu)
    double modFb = 0;                                          // 1.2: the share of the modulation in the feedback path (0 = at the read)
    double fill = 0;                                           // 0.7.2: onset fill (Hall engine): extra outputs part-way along each line, 0..1
    // 0.10.3: two slopes (connected rooms): a second FDN with its own reverb time and size, mixed in (levels are amplitudes: sqrt of the energy shares)
    bool dual = false; RTCurve rt2; double sizeMs2 = 80, gain1 = 1, gain2 = 0, delay2Ms = 0;
    // core 0.2.0: denser FDN (bit flags, 0 = the original). 1: pseudo-random in/out sign vectors (the Walsh patterns with the
    // Hadamard matrix fold a pass's energy into one line, heard as flutter and L/R correlation); 2: line lengths spread
    // geometrically over 0.30..1.0 of the size and rounded to primes (the even spread shares a common period);
    // 4: a short allpass in every line (echo density grows much faster, the modal peaks blur); 8: no build-up FIR (Spread);
    // 16: size floor (the longest line >= 30 ms per second of mid reverb time); 32: the lines' modulations out of step, 0.3 x depth.
    // IR Fit Reverb's "Dense" tail = 4 | 8 | 16 | 32.
    int dense = 0;
    // core 0.2.4: CPU mode (0 = Full / default, 1 = Light: single FDN + 3-band absorption + unsplit build-up,
    // 2 = Eco: Light + 8-line FDN + sparse velvet build-up + capped ER taps)
    int cpuMode = 0;
    // core 0.2.5: wider absorption bells in the Hall FDN (Q 0.6 instead of 0.92). The reverb time between the band centres goes
    // from up to +4 % (+9 % above 4 kHz) too long to within +0.4 % (+1.2 %): octave-spaced resonances in the late tail go away.
    // Same CPU. false = the original. (cpuMode >= 1 uses shelves and is not affected; plate / spring / ambient are not affected.)
    // Switching it on a ringing tail re-makes the filters at once: switch it together with an engine fade.
    bool smoothDecay = false;
    // core 0.2.6: attack: a short burst of reflections (0.8 .. 30 ms) from the input straight to the output, so a hit starts at
    // once instead of fading in with the tail (the Dense size floor starts the FDN ~27 ms late at RT 2 s). The value is the
    // burst's gain (L2 of its taps) at Size 37 ms / RT 2 s; (0.2.9) it follows the tail's level at other sizes and reverb
    // times. Different taps per side. 0 = off = the original.
    double attack = 0;
    // core 0.2.7: the burst fades in over attackRiseMs (amplitude linear), then stays nearly level (-4 dB) to 30 ms.
    // A change re-makes the taps at once (set it with the rest of a preset, not while sound is ringing).
    double attackRiseMs = 10;
};
inline int& tailDenseOverride() { static int v = -1; return v; }   // (tests / lab) >= 0 forces TailSettings::dense

// ---------------------------------------------------------------------------
//  0.6.1: build-up ("Spread" / "Shape"): the tail's input goes through a sparse random FIR (velvet noise, ~1 tap per ms)
//  whose envelope over Spread ms is rising (Shape > 0), flat (0) or falling (< 0). Energy-normalised, different noise
//  per side; a change crossfades the old and new tap sets over 20 ms. Spread 0 = bypass.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
//  (IR Fit 0.3.2) flat build-up: a sparse random FIR colours the spectrum for good (|H|^2 of one noise sequence is exponential:
//  ~10 peaks of 6-11 dB between 1 and 9 kHz on every converted hall, heard as resonances through the whole tail).
//  Here a dense FIR with the same envelope over Spread ms, its magnitude flattened by alternating projections
//  (unit magnitude <-> the envelope in time; 8 rounds: peaks <= ~3 dB over a 1/3-octave average, 1.9 ms for 60 ms), played by a zero-latency
//  partitioned convolution (64 direct taps, 64-sample partitions to 1024, 1024-sample partitions after).
//  Used only when TailSettings::flatSpread is on (IR Fit Reverb); the Lab keeps the sparse FIR.
// ---------------------------------------------------------------------------
namespace flatbu
{
inline std::vector<float> design (int L, double shape, unsigned seed, int iters = 8)
{
    std::vector<float> h ((size_t) L, 0.0f); if (L <= 0) return h;
    std::vector<double> env ((size_t) L);
    for (int i = 0; i < L; ++i) { const double u = (i + 0.5) / L; env[(size_t) i] = shape >= 0 ? std::pow (u, shape * 4.0) : std::pow (1.0 - u, -shape * 4.0); }
    int ord = 7; while ((1 << ord) < 2 * L) ++ord;
    const int N = 1 << ord; juce::dsp::FFT fft (ord); std::vector<float> b ((size_t) (2 * N));
    juce::Random rnd ((juce::int64) seed);
    for (int i = 0; i < L; ++i) h[(size_t) i] = (float) (rnd.nextFloat() * 2.0f - 1.0f) * (float) env[(size_t) i];
    const int W = 48; std::vector<double> cs ((size_t) L + 1);
    for (int it = 0; it < iters; ++it)
    {
        std::fill (b.begin(), b.end(), 0.0f); std::copy (h.begin(), h.end(), b.begin());
        fft.performRealOnlyForwardTransform (b.data(), true);
        for (int k = 0; k <= N / 2; ++k)
        {
            const float re = b[(size_t) (2 * k)], im = b[(size_t) (2 * k + 1)], m = std::sqrt (re * re + im * im);
            if (m > 1e-20f) { b[(size_t) (2 * k)] = re / m; b[(size_t) (2 * k + 1)] = im / m; } else { b[(size_t) (2 * k)] = 1.0f; b[(size_t) (2 * k + 1)] = 0.0f; }
        }
        fft.performRealOnlyInverseTransform (b.data());
        // the envelope back: local RMS over 1 ms -> the wanted envelope
        cs[0] = 0; for (int i = 0; i < L; ++i) cs[(size_t) i + 1] = cs[(size_t) i] + (double) b[(size_t) i] * b[(size_t) i];
        for (int i = 0; i < L; ++i)
        {
            const int lo = std::max (0, i - W / 2), hi = std::min (L, i + W / 2);
            const double rms = std::sqrt ((cs[(size_t) hi] - cs[(size_t) lo]) / std::max (1, hi - lo) + 1e-30);
            h[(size_t) i] = (float) (b[(size_t) i] * env[(size_t) i] / rms);
        }
    }
    double e = 0; for (auto v : h) e += (double) v * v;
    const float g = (float) (1.0 / std::sqrt (e + 1e-30)); for (auto& v : h) v *= g;
    return h;
}

constexpr int kHead = 64, kP1 = 64, kO1 = 7, kP2 = 1024, kO2 = 11, kMax1 = 15;
struct Fir
{
    std::array<float, kHead> head {};
    int K1 = 0, K2 = 0; std::vector<float> H1, H2;          // partitions k = 1..K: (2 (P + 1)) floats each
    int len = 0;
};
inline std::shared_ptr<const Fir> makeFir (const std::vector<float>& h)
{
    auto f = std::make_shared<Fir>(); const int L = (int) h.size(); f->len = L;
    for (int i = 0; i < kHead && i < L; ++i) f->head[(size_t) i] = h[(size_t) i];
    auto parts = [&h, L] (int P, int ord, int k0, int k1, std::vector<float>& H)
    {
        juce::dsp::FFT fft (ord); std::vector<float> b ((size_t) (4 * P));
        H.assign ((size_t) std::max (0, k1 - k0 + 1) * (size_t) (2 * (P + 1)), 0.0f);
        for (int k = k0; k <= k1; ++k)
        {
            std::fill (b.begin(), b.end(), 0.0f);
            for (int i = 0; i < P && k * P + i < L; ++i) b[(size_t) i] = h[(size_t) (k * P + i)];
            fft.performRealOnlyForwardTransform (b.data(), true);
            std::copy (b.begin(), b.begin() + 2 * (P + 1), H.begin() + (ptrdiff_t) (k - k0) * 2 * (P + 1));
        }
    };
    f->K1 = std::clamp ((std::min (L, kP2) + kP1 - 1) / kP1 - 1, 0, kMax1);         // taps 64..1023
    f->K2 = L > kP2 ? (L + kP2 - 1) / kP2 - 1 : 0;                                  // taps 1024..
    parts (kP1, kO1, 1, f->K1, f->H1); parts (kP2, kO2, 1, f->K2, f->H2);
    return f;
}
// one channel, up to two filters (a cross-fade); x in place
class Conv
{
public:
    void prepare (int maxLen)
    {
        static thread_local juce::dsp::FFT tf1 (kO1), tf2 (kO2); f1 = &tf1; f2 = &tf2;          // (one per thread: offline renders make many engines)
        prepared = true;
        n2 = std::max (1, (maxLen + kP2 - 1) / kP2 + 1);
        X1.assign ((size_t) (kMax1 + 1) * (size_t) (2 * (kP1 + 1)), 0.0f); X2.assign ((size_t) n2 * (size_t) (2 * (kP2 + 1)), 0.0f);
        win1.assign ((size_t) (2 * kP1), 0.0f); win2.assign ((size_t) (2 * kP2), 0.0f);
        b1.assign ((size_t) (4 * kP1), 0.0f); b2.assign ((size_t) (4 * kP2), 0.0f); y1.assign ((size_t) (4 * kP1), 0.0f); y2.assign ((size_t) (4 * kP2), 0.0f);
        for (int k = 0; k < 2; ++k) { o1[k].assign ((size_t) kP1, 0.0f); o2[k].assign ((size_t) kP2, 0.0f); yk[k].assign ((size_t) kP1, 0.0f); }
        lin.assign ((size_t) (kHead - 1 + kP1), 0.0f);
        reset();
    }
    void reset()
    {
        std::fill (X1.begin(), X1.end(), 0.0f); std::fill (X2.begin(), X2.end(), 0.0f); std::fill (win1.begin(), win1.end(), 0.0f); std::fill (win2.begin(), win2.end(), 0.0f);
        for (int k = 0; k < 2; ++k) { std::fill (o1[k].begin(), o1[k].end(), 0.0f); std::fill (o2[k].begin(), o2[k].end(), 0.0f); }
        std::fill (lin.begin(), lin.end(), 0.0f); t = 0; b1n = b2n = 0; seen[0] = seen[1] = nullptr;
    }
    // g: the weights of fir[0], fir[1] per sample are given by the caller's fade (w0 = 1 - xf, w1 = xf)
    void process (float* x, int n, const Fir* fa, const Fir* fb, bool fade, float& xf, float step)
    {
        const Fir* F[2] = { fa, fb }; const int nf = fade ? 2 : 1;
        for (int k = 0; k < 2; ++k) if (F[k] != seen[k]) { seen[k] = F[k]; outs (1, k, F[k]); outs (2, k, F[k]); }
        for (int p = 0; p < n;)
        {
            // a chunk up to the next 64 boundary: the 64 direct taps over a linear history, then the partitions' outputs
            const int i1 = (int) (t & (kP1 - 1)), i2 = (int) (t & (kP2 - 1)), m = std::min (n - p, kP1 - i1);
            float* lx = lin.data();                                         // lin: 63 past samples + this chunk
            std::copy (x + p, x + p + m, lx + kHead - 1);
            for (int k = 0; k < nf; ++k)
            {
                float* y = yk[k].data();
                if (F[k] == nullptr) { std::copy (x + p, x + p + m, y); continue; }
                const float* __restrict a1 = o1[k].data() + i1; const float* __restrict a2 = o2[k].data() + i2;
                float* __restrict yr = y;
                for (int i = 0; i < m; ++i) yr[i] = a1[i] + a2[i];
                const auto& h = F[k]->head;
                for (int q = 0; q < kHead; ++q) { const float g = h[(size_t) q]; const float* __restrict src = lx + kHead - 1 - q; for (int i = 0; i < m; ++i) yr[i] += g * src[i]; }
            }
            for (int i = 0; i < m; ++i)
            {
                const float v = x[p + i];
                win1[(size_t) (kP1 + i1 + i)] = v; win2[(size_t) (kP2 + i2 + i)] = v;
            }
            if (fade) for (int i = 0; i < m; ++i) { xf = std::min (1.0f, xf + step); x[p + i] = yk[0][(size_t) i] + xf * (yk[1][(size_t) i] - yk[0][(size_t) i]); }
            else std::copy (yk[0].begin(), yk[0].begin() + m, x + p);
            std::copy (lx + m, lx + m + kHead - 1, lx);                    // (the last 63 inputs stay)
            t += m; p += m;
            if ((t & (kP1 - 1)) == 0) block (1, F);
            if ((t & (kP2 - 1)) == 0) block (2, F);
        }
    }
private:
    void block (int s, const Fir* const* F)
    {
        const int P = s == 1 ? kP1 : kP2; auto& win = s == 1 ? win1 : win2; auto& b = s == 1 ? b1 : b2; auto& X = s == 1 ? X1 : X2;
        auto& fft = s == 1 ? *f1 : *f2; const int nmax = s == 1 ? kMax1 + 1 : n2; auto& bn = s == 1 ? b1n : b2n;
        std::fill (b.begin(), b.end(), 0.0f); std::copy (win.begin(), win.end(), b.begin());
        fft.performRealOnlyForwardTransform (b.data(), true);
        const long long blk = bn++;
        std::copy (b.begin(), b.begin() + 2 * (P + 1), X.begin() + (ptrdiff_t) ((blk % nmax) * 2 * (P + 1)));
        std::copy (win.begin() + P, win.end(), win.begin());
        for (int k = 0; k < 2; ++k) outs (s, k, F[k]);
    }
    // the stage's output for the coming block from the spectra so far (also when a filter comes in mid-block: its share at once)
    void outs (int s, int k, const Fir* f)
    {
        const int P = s == 1 ? kP1 : kP2; auto& X = s == 1 ? X1 : X2; auto& fft = s == 1 ? *f1 : *f2;
        const int nmax = s == 1 ? kMax1 + 1 : n2; const long long blk = (s == 1 ? b1n : b2n) - 1; auto& y = s == 1 ? y1 : y2;
        auto& o = s == 1 ? o1[k] : o2[k];
        const int K = f == nullptr ? 0 : (s == 1 ? f->K1 : f->K2);
        if (K == 0 || blk < 0) { if (! oZero[s - 1][k]) { std::fill (o.begin(), o.end(), 0.0f); oZero[s - 1][k] = true; } return; }
        oZero[s - 1][k] = false;
        const auto& H = s == 1 ? f->H1 : f->H2;
        std::fill (y.begin(), y.end(), 0.0f);
        float* __restrict yp = y.data();
        for (int q = 1; q <= K; ++q)
        {
            const long long xb = blk + 1 - q; if (xb < 0) break;
            const float* __restrict xp = X.data() + (xb % nmax) * 2 * (P + 1); const float* __restrict hp = H.data() + (size_t) (q - 1) * 2 * (P + 1);
            for (int j = 0; j <= P; ++j)
            {
                const float ar = xp[2 * j], ai = xp[2 * j + 1], br = hp[2 * j], bi = hp[2 * j + 1];
                yp[2 * j] += ar * br - ai * bi; yp[2 * j + 1] += ar * bi + ai * br;
            }
        }
        fft.performRealOnlyInverseTransform (y.data());
        std::copy (y.begin() + P, y.begin() + 2 * P, o.begin());
    }
    const Fir* seen[2] { nullptr, nullptr };
    juce::dsp::FFT* f1 = nullptr; juce::dsp::FFT* f2 = nullptr; int n2 = 1;
public:
    bool prepared = false;
private:
    std::vector<float> X1, X2, win1, win2, b1, b2, y1, y2; std::array<std::vector<float>, 2> o1, o2;
    std::vector<float> lin; std::array<std::vector<float>, 2> yk; long long t = 0, b1n = 0, b2n = 0; bool oZero[2][2] { { false, false }, { false, false } };
};
// designs off the audio thread (real time): the newest request per spreader wins; a small cache keeps recent designs
class Designer : private juce::Thread
{
public:
    static Designer& get() { static Designer d; return d; }
    struct Key { int L = 0; int shapeQ = 0; unsigned seed = 0; bool operator== (const Key& o) const { return L == o.L && shapeQ == o.shapeQ && seed == o.seed; } };
    static std::shared_ptr<const Fir> make (const Key& k)
    {
        {   const juce::SpinLock::ScopedLockType l (get().cacheLock);
            for (auto& c : get().cache) if (c.first == k && c.second) { ++stats().hits; return c.second; } }
        const auto t0 = juce::Time::getMillisecondCounterHiRes();
        auto f = makeFir (design (k.L, k.shapeQ / 1000.0, k.seed));
        stats().us += (long long) (1000 * (juce::Time::getMillisecondCounterHiRes() - t0)); ++stats().n;
        const juce::SpinLock::ScopedLockType l (get().cacheLock);
        auto& C = get().cache; C[(size_t) (get().cacheNext++ % C.size())] = { k, f };
        return f;
    }
    struct Stats { std::atomic<long long> us { 0 }; std::atomic<int> n { 0 }, hits { 0 }; };
    static Stats& stats() { static Stats s; return s; }
    // a request slot owned by one spreader channel
    struct Req { std::atomic<int> state { 0 }; Key key; std::shared_ptr<const Fir> out; };      // 0 idle, 1 asked, 2 ready
    void ask (Req* r) { { const juce::SpinLock::ScopedLockType l (qLock); if (std::find (q.begin(), q.end(), r) == q.end()) q.push_back (r); } notify(); }
    void forget (Req* r)
    {   // (a spreader going away: out of the queue, and not while its design is being written)
        for (;;)
        {
            { const juce::SpinLock::ScopedLockType l (qLock); q.erase (std::remove (q.begin(), q.end(), r), q.end()); if (busy != r) return; }
            juce::Thread::sleep (1);
        }
    }
private:
    Designer() : juce::Thread ("IR Fit build-up") { q.reserve (64); startThread (juce::Thread::Priority::low); }
    ~Designer() override { stopThread (2000); }
    void run() override
    {
        while (! threadShouldExit())
        {
            Req* r = nullptr; { const juce::SpinLock::ScopedLockType l (qLock); if (! q.empty()) { r = q.front(); q.erase (q.begin()); } busy = r; }
            if (r == nullptr) { wait (50); continue; }
            struct Done { Designer& d; ~Done() { const juce::SpinLock::ScopedLockType l (d.qLock); d.busy = nullptr; } } done { *this };
            if (r->state.load() != 1) continue;
            const Key k = r->key; auto f = make (k);
            if (r->state.load() == 1 && r->key == k) { r->out = f; r->state = 2; }
            else if (r->state.load() == 1) ask (r);                       // (asked again meanwhile)
        }
    }
    juce::SpinLock qLock, cacheLock; std::vector<Req*> q; Req* busy = nullptr;
    std::array<std::pair<Key, std::shared_ptr<const Fir>>, 64> cache {}; size_t cacheNext = 0;
};
}

class Spreader
{
public:
    // (IR Fit 0.3.2) the flat build-up (flatbu): off = the Lab's sparse FIR. realtime: designs come from the designer thread
    bool flat = false, realtime = false; unsigned seedBase = 777;
    ~Spreader() { for (auto& r : req) flatbu::Designer::get().forget (&r); }
    void prepare (double s) { fconv[0].prepared = fconv[1].prepared = false; if (flat || realtime) { fconv[0].prepare ((int) (0.31 * s)); fconv[1].prepare ((int) (0.31 * s)); } fL = -1; fSq = 0; fcur[0].reset(); fcur[1].reset(); fnxt[0].reset(); fnxt[1].reset(); fFade = false; fX = 1; fFirst = true; sr = s; size = 1; while (size < (int) (0.32 * sr) + 8192) size <<= 1; for (auto& b : buf) b.assign ((size_t) size, 0.0f); w = 0; cur[0].clear(); cur[1].clear(); nxt[0].clear(); nxt[1].clear(); x = 1; }
    void reset() { for (auto& b : buf) std::fill (b.begin(), b.end(), 0.0f); fconv[0].reset(); fconv[1].reset(); }
    bool active() const { return flat ? (fcur[0] != nullptr || fFade || pending()) : (! cur[0].empty() || ! nxt[0].empty()); }
    void ensureConv() { if (! fconv[0].prepared) { fconv[0].prepare ((int) (0.31 * sr)); fconv[1].prepare ((int) (0.31 * sr)); } }
    bool pending() const { return req[0].state.load() != 0 || req[1].state.load() != 0; }
    void set (double spreadMs, double shape)
    {
        if (flat) { setFlat (spreadMs, shape); return; }
        if (fcur[0] || fFade) { fcur[0].reset(); fcur[1].reset(); fnxt[0].reset(); fnxt[1].reset(); fFade = false; fL = -1; }
        spreadMs = std::clamp (spreadMs, 0.0, 300.0); shape = std::clamp (shape, -1.0, 1.0);
        if (std::abs (spreadMs - sMs) < 0.05 && std::abs (shape - sSh) < 0.002) return;
        sMs = spreadMs; sSh = shape;
        Taps t[2];
        if (spreadMs >= 1.0)
        {
            const int segN = std::max (1, (int) (0.001 * sr)), n = std::max (1, (int) (spreadMs * 0.001 * sr / segN));
            juce::Random rnd (777);
            for (int c = 0; c < 2; ++c)
            {
                double e = 0;
                for (int k = 0; k < n; ++k)
                {
                    const double u = (k + 0.5) / n;
                    const double env = shape >= 0 ? std::pow (u, shape * 4.0) : std::pow (1.0 - u, -shape * 4.0);
                    const int d = k * segN + rnd.nextInt (segN);
                    const float g = (float) ((rnd.nextBool() ? 1.0 : -1.0) * env);
                    t[c].push_back ({ d, g }); e += env * env;
                }
                const float nrm = (float) (1.0 / std::sqrt (e + 1e-12));
                for (auto& tp : t[c]) tp.g *= nrm;
            }
        }
        if (cur[0].empty() && nxt[0].empty() && ! t[0].empty() && firstSet) { cur[0] = t[0]; cur[1] = t[1]; x = 1; }
        else { nxt[0] = t[0]; nxt[1] = t[1]; x = 0; fadeOn = true; }
        firstSet = false;
    }
    void setInstant()
    {
        if (flat) { poll(); if (fFade) { fcur[0] = fnxt[0]; fcur[1] = fnxt[1]; fnxt[0].reset(); fnxt[1].reset(); fFade = false; fX = 1; } return; }
        if (fadeOn) { cur[0] = nxt[0]; cur[1] = nxt[1]; nxt[0].clear(); nxt[1].clear(); fadeOn = false; x = 1; }
    }
    // in place. Block form: the block goes into the history first, then each tap adds its delayed copy over the whole block
    void process (float* L, float* R, int n)
    {
        if (flat)
        {
            poll();
            if (fcur[0] == nullptr && ! fFade) return;
            const float st = (float) (1.0 / (0.02 * sr)); float xx = fX;
            float* io[2] = { L, R };
            for (int c = 0; c < 2; ++c) { xx = fX; fconv[c].process (io[c], n, fcur[c].get(), fnxt[c].get(), fFade, xx, st); }
            fX = xx;
            if (fFade && fX >= 1.0f) { fcur[0] = fnxt[0]; fcur[1] = fnxt[1]; fnxt[0].reset(); fnxt[1].reset(); fFade = false; fX = 1; }
            return;
        }
        if (! active() && ! fadeOn) return;
        const int mask = size - 1; const float st = (float) (1.0 / (0.02 * sr));
        float* io[2] = { L, R };
        if ((int) acc.size() < n) { acc.resize ((size_t) n); acc2.resize ((size_t) n); }
        for (int c = 0; c < 2; ++c)
        {
            auto& b = buf[(size_t) c];
            for (int i = 0; i < n; ++i) b[(size_t) ((w + i) & mask)] = io[c][i];
            auto run = [&] (const Taps& taps, float* out)
            {
                if (taps.empty()) { for (int i = 0; i < n; ++i) out[i] = b[(size_t) ((w + i) & mask)]; return; }
                std::fill (out, out + n, 0.0f);
                for (const auto& tp : taps)
                {
                    const int i0 = (w - tp.d) & mask; const int seg = std::min (n, size - i0);
                    const float* src = b.data() + i0; const float g = tp.g;
                    for (int i = 0; i < seg; ++i) out[i] += src[i] * g;
                    const float* src2 = b.data() - seg;                              // (wrapped: continues from index 0)
                    for (int i = seg; i < n; ++i) out[i] += src2[i] * g;
                }
            };
            run (cur[c], acc.data());
            if (fadeOn)
            {
                run (nxt[c], acc2.data());
                float xx = x;
                for (int i = 0; i < n; ++i) { xx = std::min (1.0f, xx + st); acc[(size_t) i] += xx * (acc2[(size_t) i] - acc[(size_t) i]); }
                if (c == 1) x = xx;
            }
            std::copy (acc.begin(), acc.begin() + n, io[c]);
        }
        w = (w + n) & mask;
        if (fadeOn && x >= 1.0f) { cur[0] = nxt[0]; cur[1] = nxt[1]; nxt[0].clear(); nxt[1].clear(); fadeOn = false; }
    }
private:
    void setFlat (double spreadMs, double shape)
    {
        spreadMs = std::clamp (spreadMs, 0.0, 300.0); shape = std::clamp (shape, -1.0, 1.0);
        const int L = spreadMs >= 1.0 ? std::max (48, (int) std::lround (spreadMs * 0.001 * sr / 24.0) * 24) : 0;      // (a 0.5 ms grid)
        const int sq = (int) std::lround (shape * 100.0) * 10;                                                      // (0.01)
        if (L == fL && sq == fSq) return;
        fL = L; fSq = sq;
        if (! fconv[0].prepared) { fconv[0].prepare ((int) (0.31 * sr)); fconv[1].prepare ((int) (0.31 * sr)); }      // (offline engines: on first use)
        if (L == 0) { req[0].state = 0; req[1].state = 0; std::shared_ptr<const flatbu::Fir> none[2]; apply (none); return; }
        flatbu::Designer::Key k[2] = { { L, sq, seedBase }, { L, sq, seedBase + 1000 } };
        if (! realtime) { std::shared_ptr<const flatbu::Fir> f[2] = { flatbu::Designer::make (k[0]), flatbu::Designer::make (k[1]) }; apply (f); return; }
        for (int c = 0; c < 2; ++c) { req[c].state = 0; req[c].key = k[c]; req[c].state = 1; flatbu::Designer::get().ask (&req[c]); }
    }
    void poll()
    {
        if (req[0].state.load() == 2 && req[1].state.load() == 2)
        {
            std::shared_ptr<const flatbu::Fir> f[2] = { req[0].out, req[1].out };
            req[0].out.reset(); req[1].out.reset(); req[0].state = 0; req[1].state = 0;
            apply (f);
        }
    }
    void apply (std::shared_ptr<const flatbu::Fir>* f)
    {
        if (fFirst && fcur[0] == nullptr && ! fFade) { fcur[0] = f[0]; fcur[1] = f[1]; fFirst = false; return; }
        if (fFade) { fcur[0] = fnxt[0]; fcur[1] = fnxt[1]; }           // (a fade still running: from where it was going)
        fnxt[0] = f[0]; fnxt[1] = f[1]; fFade = true; fX = 0; fFirst = false;
    }
    flatbu::Conv fconv[2]; std::shared_ptr<const flatbu::Fir> fcur[2], fnxt[2]; flatbu::Designer::Req req[2];
    int fL = -1, fSq = 0; bool fFade = false, fFirst = true; float fX = 1;
    struct Tap { int d; float g; }; using Taps = std::vector<Tap>;
    double sr = 48000, sMs = -1, sSh = 0; std::vector<float> buf[2], acc, acc2; int size = 1, w = 0; Taps cur[2], nxt[2]; float x = 1; bool fadeOn = false, firstSet = true;
};

class FdnCore
{
public:
    static constexpr int N = 16;
    static constexpr double kMaxMs = 2500;                     // the delay lines can be seconds long (for the ambient engine later)
    void prepare (double sampleRate, double maxMs = kMaxMs)
    {
        sr = sampleRate; prepareBells();
        size_t len = 1; while ((double) len < maxMs * sr / 1000.0 + 8) len <<= 1;
        mask = (int) len - 1;
        for (auto& b : buf) b.assign (len, 0.0f);
        for (int c = 0; c < 2; ++c) for (int k = 0; k < 4; ++k) { apBuf[c][k].assign ((size_t) (0.02 * sr) + 4, 0.0f); apPos[c][k] = 0; }
        for (auto& b : lapBuf) b.assign ((size_t) (0.004 * sr) + 8, 0.0f);
        reset(); configured = false;
    }
    void reset()
    {
        for (auto& b : buf) std::fill (b.begin(), b.end(), 0.0f);
        for (auto& b : fbBuf) b.fill (0.0f); fbW = 0;
        for (auto& f : filt) for (auto& q : f) q.reset();
        for (auto& g : b4) for (auto& bd : g) { for (int j = 0; j < 4; ++j) { bd.z1[j] = 0; bd.z2[j] = 0; } }
        for (int c = 0; c < 2; ++c) for (int k = 0; k < 4; ++k) std::fill (apBuf[c][k].begin(), apBuf[c][k].end(), 0.0f);
        for (auto& b : lapBuf) std::fill (b.begin(), b.end(), 0.0f); for (auto& p : lapPos) p = 0;
        w = 0; inGain = freezeIn ? 0.0f : 1.0f;
    }
    static constexpr double kBellQ = 0.92, kSmoothQ = 0.6;
    void prepareBells()
    {
        geq.prepare (sr);
        for (int k = 0; k < kBands; ++k) { const double w = 2 * kPi * std::min (bandFc (k), sr * 0.49) / sr; pkC[k] = std::cos (w); pkAl[k] = std::sin (w) / (2 * geq.q); }
    }
    // control rate (when the settings change)
    void setup (const TailSettings& t, bool instant = false)
    {
        // line lengths: spread over 0.45..1.0 of the size, mutually prime-ish ratios
        static const double ratio[N] = { 0.451, 0.487, 0.521, 0.559, 0.593, 0.631, 0.667, 0.703, 0.739, 0.773, 0.811, 0.847, 0.883, 0.919, 0.957, 1.0 };
        static const double ratio8[8] = { 0.451, 0.521, 0.593, 0.667, 0.739, 0.811, 0.883, 1.0 };
        // (dense & 2) geometric 0.30..1.0, the order shuffled so neighbouring lines (Hadamard pairs) are not similar
        static const double ratioD[N] = { 1.0, 0.383, 0.708, 0.300, 0.866, 0.455, 0.596, 0.333, 0.931, 0.419, 0.651, 0.552, 0.786, 0.364, 0.510, 0.479 };
        static const double ratioD8[8] = { 1.0, 0.300, 0.866, 0.383, 0.708, 0.455, 0.596, 0.510 };
        dense = tailDenseOverride() >= 0 ? tailDenseOverride() : t.dense;
        cpuMode = std::clamp (t.cpuMode, 0, 2);
        const int nLines = cpuMode >= 2 ? 8 : N;
        const double wantQ = t.smoothDecay ? kSmoothQ : kBellQ;
        const bool qChanged = geq.q != wantQ;
        if (qChanged) { geq.q = wantQ; geq.sr = 0; prepareBells(); instant = true; }
        // (dense & 16) size floor: the loop's total delay sets the modal density; a short loop with a long decay rings (metallic).
        // the longest line is kept >= 30 ms per second of mid reverb time (2 s -> 60 ms)
        double sizeMs = t.sizeMs;
        if (dense & 16) { const double rtMid = 0.5 * (t.rt.rt[4] + t.rt.rt[5]); sizeMs = std::max (sizeMs, std::min (150.0, 30.0 * rtMid)); }
        modTarget = (float) (clampd (t.modDepthMs, 0, 20) * sr / 1000.0);
        // (core 0.2.3, dense & 32) a third of the depth: with the size floor and the in-loop allpasses the modes no longer need
        // the modulation to blur them (CREST 2.04-2.09 dB for 0..1 x depth), and the depth heard as a slow pitch swing
        // (0.98 -> ~0.25 cents at 250 Hz) is what listening marked as wavering
        if ((tailDenseOverride() >= 0 ? tailDenseOverride() : t.dense) & 32) modTarget *= 0.3f;
        if (! configured) modDepth = modTarget;
        for (int i = 0; i < nLines; ++i)
        {
            const double rat = cpuMode >= 2 ? ((dense & 2) ? ratioD8[i] : ratio8[i]) : ((dense & 2) ? ratioD[i] : ratio[i]);
            target[i] = std::round (clampd (sizeMs * rat * sr / 1000.0, 8.0, (double) mask - 0.03 * sr - 8));
            if (dense & 2) target[i] = nearPrime (target[i]);
            if (instant || ! configured) cur[i] = target[i];
            else if (cur[i] != target[i]) curDirty = true;
            rate[i] = (float) (2 * kPi * t.modRate * (0.83 + 0.034 * i) / sr);
            if (dense & 32)
            {   // (core 0.2.2) the lines' modulations not in step: rates spread irregularly over 0.5..1.6 x, a second slower sine
                // at an unrelated rate, and different start phases. The original's close rates start together and swing as one
                // (a slow vibrato of ~2 cents, heard on low notes)
                static const float kR1[N] = { 0.53f, 1.47f, 0.79f, 1.21f, 0.61f, 1.59f, 0.97f, 1.33f, 0.71f, 1.11f, 0.89f, 1.41f, 0.57f, 1.03f, 1.27f, 0.83f };
                static const float kR2[N] = { 0.31f, 0.43f, 0.37f, 0.29f, 0.47f, 0.34f, 0.41f, 0.27f, 0.39f, 0.45f, 0.33f, 0.26f, 0.49f, 0.36f, 0.28f, 0.44f };
                rate[i] = (float) (2 * kPi * t.modRate * kR1[i] / sr); rate2[i] = (float) (2 * kPi * t.modRate * kR2[i] / sr);
                if (! configured || ! phasesSet) { ph[i] = (float) (2 * kPi * std::fmod (0.618034 * (i + 1), 1.0)); ph2[i] = (float) (2 * kPi * std::fmod (0.414214 * (i + 3), 1.0)); }
            }
        }
        // (dense & 4) in-loop allpasses: 0.6..3.4 ms, primes, scaled down for small sizes (at most a sixth of the line)
        for (int i = 0; i < nLines; ++i)
        {
            static const double lapMs[N] = { 1.13, 2.71, 0.61, 3.37, 1.71, 0.89, 2.29, 1.37, 3.07, 0.73, 1.97, 2.53, 1.01, 2.93, 1.53, 0.97 };
            const double want = std::min (lapMs[i] * sr / 1000.0, target[i] / 6.0);
            lapLen[i] = std::max (3, std::min ((int) lapBuf[i].size() - 1, (int) nearPrime (std::round (want))));
        }
        // absorption per line: the attenuation per pass that gives the reverb time in every band
        if (cpuMode >= 1)
        {   // Light / Eco: 3-band absorption (Low shelf 250 Hz + Mid gain + High shelf 3 kHz) packed into 2 biquads
            for (int i = 0; i < nLines; ++i)
            {
                double tgt[kBands];
                const double loopLen = target[i] + ((dense & 4) ? (double) lapLen[i] : 0.0);
                for (int k = 0; k < kBands; ++k) tgt[k] = t.freeze ? 0.0 : -60.0 * loopLen / (clampd (t.rt.rt[(size_t) k], 0.05, 60) * sr);
                const double midDb = (tgt[4] + tgt[5] + tgt[6]) / 3.0;
                const double loDb  = (tgt[1] + tgt[2]) * 0.5 - midDb;
                const double hiDb  = (tgt[7] + tgt[8]) * 0.5 - midDb;
                gTgt[i][0] = (float) loDb; gTgt[i][1] = (float) hiDb; gTgt[i][2] = (float) midDb;
                if (instant || ! configured) { gCur[i][0] = gTgt[i][0]; gCur[i][1] = gTgt[i][1]; gCur[i][2] = gTgt[i][2]; applyGain3 (i); }
                else if (gCur[i][0] != gTgt[i][0] || gCur[i][1] != gTgt[i][1] || gCur[i][2] != gTgt[i][2]) gainsDirty = true;
            }
        }
        else
        {
            for (int i = 0; i < N; ++i)
            {
                double tgt[kBands], g[kBands];
                const double loopLen = target[i] + ((dense & 4) ? (double) lapLen[i] : 0.0);
                for (int k = 0; k < kBands; ++k) tgt[k] = t.freeze ? 0.0 : -60.0 * loopLen / (clampd (t.rt.rt[(size_t) k], 0.05, 60) * sr);
                geq.gains (tgt, g);
                geq.refine (tgt, g, 2);
                for (int k = 0; k < kBands; ++k)
                {
                    gTgt[i][k] = (float) g[k];
                    if (instant || ! configured) { gCur[i][k] = gTgt[i][k]; applyGain (i, k); }
                    else if (gCur[i][k] != gTgt[i][k]) gainsDirty = true;
                }
            }
        }
        // (dense) the tail's energy goes with 1 / loop length at a given reverb time: longer loops (size floor, in-loop allpasses)
        // would play it quieter, so the output makes it up (the original lengths at the set size are the reference)
        if (dense & (4 | 16 | 2))
        {
            double a = 0, b = 0;
            for (int i = 0; i < nLines; ++i) { const double r0 = cpuMode >= 2 ? ratio8[i] : ratio[i]; a += t.sizeMs * r0; b += target[i] * 1000.0 / sr + ((dense & 4) ? lapLen[i] * 1000.0 / sr : 0.0); }
            compTarget = (float) std::sqrt (std::max (1.0, b) / std::max (1.0, a));
        }
        else compTarget = 1.0f;
        if (instant || ! configured) comp = compTarget;
        // input diffusion: 4 allpasses per channel
        static const double apMs[2][4] = { { 1.31, 2.27, 3.71, 5.33 }, { 1.43, 2.41, 3.97, 5.71 } };
        for (int c = 0; c < 2; ++c) for (int k = 0; k < 4; ++k)
            apLen[c][k] = std::max (1, std::min ((int) apBuf[c][k].size() - 1, (int) std::lround (apMs[c][k] * sr / 1000.0)));
        apTarget = (float) (clampd (t.diffusion, 0, 1) * 0.72); if (! configured) apG = apTarget;
        fillTarget = (float) clampd (t.fill, 0, 1); if (instant || ! configured) fillCur = fillTarget;
        freezeIn = t.freeze;
        modFbT = (float) clampd (t.modFb, 0, 1); if (instant || ! configured) modFbC = modFbT;
        configured = true; phasesSet = (dense & 32) != 0;
    }
    // the loop gains glide (a jump in a recursive filter's coefficients clicks): every 16 samples, ~50 ms
    void applyGain (int i, int k)
    {
        auto& f = filt[(size_t) i][(size_t) k]; const float z1 = f.z1, z2 = f.z2;
        if (k == 0 || k == kBands - 1) geq.make (f, k, gCur[i][k]);
        else
        {   // peaking: only A changes (cos / alpha are fixed per band)
            const double A = std::pow (10.0, gCur[i][k] / 40.0), a0 = 1 + pkAl[k] / A;
            f.b0 = (float) ((1 + pkAl[k] * A) / a0); f.b1 = f.a1 = (float) (-2 * pkC[k] / a0); f.b2 = (float) ((1 - pkAl[k] * A) / a0); f.a2 = (float) ((1 - pkAl[k] / A) / a0);
        }
        f.z1 = z1; f.z2 = z2;
        // the loop runs the 16 lines' filters in 4-wide SIMD groups (interleaved per band for L1 locality)
        auto& bd = b4[i >> 2][k]; const int lane = i & 3;
        bd.b0[lane] = f.b0; bd.b1[lane] = f.b1; bd.b2[lane] = f.b2; bd.a1[lane] = f.a1; bd.a2[lane] = f.a2;
    }
    void applyGain3 (int i)
    {
        BQ f0, f1;
        f0.shelf (false, 250.0, gCur[i][0], sr, 0.7);
        f1.shelf (true, 3000.0, gCur[i][1], sr, 0.7);
        const float midG = (float) std::pow (10.0, gCur[i][2] / 20.0);
        const int grp = i >> 2, lane = i & 3;
        auto& bd0 = b4[grp][0]; bd0.b0[lane] = f0.b0; bd0.b1[lane] = f0.b1; bd0.b2[lane] = f0.b2; bd0.a1[lane] = f0.a1; bd0.a2[lane] = f0.a2;
        auto& bd1 = b4[grp][1]; bd1.b0[lane] = f1.b0 * midG; bd1.b1[lane] = f1.b1 * midG; bd1.b2[lane] = f1.b2 * midG; bd1.a1[lane] = f1.a1; bd1.a2[lane] = f1.a2;
    }
    void glideGains()
    {
        if (! gainsDirty) return;
        const float k16 = (float) (1.0 - std::exp (-16.0 / (0.05 * sr)));
        const int nLines = cpuMode >= 2 ? 8 : N;
        bool any = false;
        if (cpuMode >= 1)
        {
            for (int i = 0; i < nLines; ++i)
            {
                bool ch = false;
                for (int k = 0; k < 3; ++k)
                {
                    const float d = gTgt[i][k] - gCur[i][k];
                    if (std::abs (d) < 1e-6f) continue;
                    gCur[i][k] = std::abs (d) < 1e-4f ? gTgt[i][k] : gCur[i][k] + d * k16;
                    ch = true;
                }
                if (ch) { applyGain3 (i); any = true; }
            }
        }
        else
        {
            for (int i = 0; i < N; ++i)
                for (int k = 0; k < kBands; ++k)
                {
                    const float d = gTgt[i][k] - gCur[i][k];
                    if (std::abs (d) < 1e-6f) continue;
                    gCur[i][k] = std::abs (d) < 1e-4f ? gTgt[i][k] : gCur[i][k] + d * k16;
                    applyGain (i, k);
                    any = true;
                }
        }
        if (! any) gainsDirty = false;
    }
    void process (const float* inL, const float* inR, float* outL, float* outR, int n)
    {
        const float glide = (float) (1.0 - std::exp (-1.0 / (0.12 * sr)));
        const float inTarget = freezeIn ? 0.0f : 1.0f, inStep = (float) (1.0 / (0.03 * sr));
        float* bPtr[N]; for (int i = 0; i < N; ++i) bPtr[i] = buf[(size_t) i].data();
        const bool d1 = (dense & 1) != 0, d4 = (dense & 4) != 0, d32 = (dense & 32) != 0;
        const int nGrp = cpuMode >= 2 ? 2 : 4, nLines = nGrp * 4, nB = cpuMode >= 1 ? 2 : kBands;
        const float hadScale = cpuMode >= 2 ? 0.35355339f : 0.25f;
        const float outMul = cpuMode >= 2 ? (0.35f * 2.0f) : 0.35f;

        // Snap near-converged smoothers (only within 1e-5 so waveform matches reference < -100 dBFS)
        if (std::abs (modTarget - modDepth) < 1e-5f) modDepth = modTarget;
        if (std::abs (apTarget - apG) < 1e-5f) apG = apTarget;
        if (std::abs (fillTarget - fillCur) < 1e-5f) fillCur = fillTarget;
        if (std::abs (compTarget - comp) < 1e-5f) comp = compTarget;
        if (std::abs (modFbT - modFbC) < 1e-5f) modFbC = modFbT;

        // Fast sub-block path (B = 32 samples): when parameters are steady and every delay line is > B + 4 samples,
        // the feedback written in a sub-block is not read within the same sub-block, so processing band-by-band
        // over B samples is bit-equivalent while cutting filter coefficient/state memory traffic by 32x.
        constexpr int kSub = 32;
        bool canSub = ! gainsDirty && ! curDirty && modFbC <= 1e-4f && modFbT <= 1e-4f
                   && modDepth == modTarget && apG == apTarget
                   && inGain == inTarget && fillCur == fillTarget && comp == compTarget;
        if (canSub)
        {
            const double minNeeded = (double) kSub + 4.0 + (double) modDepth;
            for (int i = 0; i < nLines; ++i) if (cur[i] < minNeeded) { canSub = false; break; }
        }
        int s0 = 0;
        if (canSub && n >= kSub)
        {
            const bool doMod = modDepth > 0.0f;
            const float modScale = doMod ? modDepth * 0.5f : 0.0f;
            const float apGc = apG, inGc = inGain, fillC = fillCur, outScale = outMul * comp;
            const bool doFill = fillC > 0.001f;
            const float fillW1 = 1.0f - 0.35f * fillC, fillW2 = 0.45f * fillC;
            int fillD1[N], fillD2[N];
            if (doFill) for (int i = 0; i < nLines; ++i) { fillD1[i] = (int) (cur[i] * 0.333); fillD2[i] = (int) (cur[i] * 0.667); }
            alignas (16) float gblk[4][kSub][4];
            float diffIn[2][kSub];
            const int msk = mask;
            for (; s0 + kSub <= n; s0 += kSub)
            {
                // 1. Input diffusion (2ch x 4 allpasses over kSub samples)
                std::copy (inL + s0, inL + s0 + kSub, diffIn[0]);
                std::copy (inR + s0, inR + s0 + kSub, diffIn[1]);
                for (int c = 0; c < 2; ++c)
                    for (int k = 0; k < 4; ++k)
                    {
                        float* __restrict b = apBuf[c][k].data(); int p = apPos[c][k]; const int len = apLen[c][k];
                        float* __restrict x = diffIn[c];
                        for (int s = 0; s < kSub; ++s)
                        {
                            const float d = b[p], v = x[s] + apGc * d;
                            b[p] = v; if (++p >= len) p = 0;
                            x[s] = d - apGc * v;
                        }
                        apPos[c][k] = p;
                    }
                // 2. Read 16 delay lines (+ optional in-loop allpass) in 4-wide SIMD groups
#if defined(JPK_SSE2)
                {
                    const __m128 vTwoPi = _mm_set1_ps ((float) (2 * kPi));
                    const __m128 vPi    = _mm_set1_ps ((float) kPi);
                    const __m128 vB     = _mm_set1_ps (4.0f / 3.14159265f);
                    const __m128 vC     = _mm_set1_ps (-4.0f / (3.14159265f * 3.14159265f));
                    const __m128 vP     = _mm_set1_ps (0.225f);
                    const __m128 vAbsM  = _mm_castsi128_ps (_mm_set1_epi32 (0x7fffffff));
                    const __m128 vOne   = _mm_set1_ps (1.0f);
                    const __m128 vTwo   = _mm_set1_ps (2.0f);
                    const __m128 vHalf  = _mm_set1_ps (0.5f);
                    const __m128 vSixth = _mm_set1_ps (1.0f / 6.0f);
                    const __m128 vW1    = _mm_set1_ps (0.65f);
                    const __m128 vW2    = _mm_set1_ps (0.35f);
                    const __m128 vWG    = _mm_set1_ps (kWaveG);
                    auto fastSin4 = [&] (__m128 x)
                    {
                        const __m128 ax = _mm_and_ps (x, vAbsM);
                        const __m128 y  = _mm_add_ps (_mm_mul_ps (vB, x), _mm_mul_ps (_mm_mul_ps (vC, x), ax));   // (0.2.8) the order of fastSin
                        const __m128 ay = _mm_and_ps (y, vAbsM);
                        return _mm_add_ps (_mm_mul_ps (vP, _mm_sub_ps (_mm_mul_ps (y, ay), y)), y);
                    };
                    for (int g = 0; g < nGrp; ++g)
                    {
                        const int i0g = g * 4;
                        const float* __restrict b0 = bPtr[i0g + 0]; const float* __restrict b1 = bPtr[i0g + 1];
                        const float* __restrict b2 = bPtr[i0g + 2]; const float* __restrict b3 = bPtr[i0g + 3];
                        const __m128d curLo = _mm_loadu_pd (cur + i0g), curHi = _mm_loadu_pd (cur + i0g + 2);
                        const __m128d vModD = _mm_set1_pd ((double) modScale), vOneD = _mm_set1_pd (1.0);
                        __m128 vPh  = _mm_loadu_ps (ph + i0g);
                        __m128 vPh2 = _mm_loadu_ps (ph2 + i0g);
                        const __m128 vR1 = _mm_loadu_ps (rate + i0g);
                        const __m128 vR2 = _mm_loadu_ps (rate2 + i0g);
                        int ws = w;
                        for (int s = 0; s < kSub; ++s)
                        {
                            vPh = _mm_add_ps (vPh, vR1);
                            vPh = _mm_sub_ps (vPh, _mm_and_ps (_mm_cmpgt_ps (vPh, vTwoPi), vTwoPi));
                            if (d32)
                            {
                                vPh2 = _mm_add_ps (vPh2, vR2);
                                vPh2 = _mm_sub_ps (vPh2, _mm_and_ps (_mm_cmpgt_ps (vPh2, vTwoPi), vTwoPi));
                            }
                            __m128d dLo = curLo, dHi = curHi;
                            if (doMod)
                            {
                                __m128 wave = fastSin4 (_mm_sub_ps (vPh, vPi));
                                if (d32) wave = _mm_mul_ps (_mm_add_ps (_mm_mul_ps (vW1, wave), _mm_mul_ps (vW2, fastSin4 (_mm_sub_ps (vPh2, vPi)))), vWG);
                                dLo = _mm_add_pd (dLo, _mm_mul_pd (vModD, _mm_sub_pd (vOneD, _mm_cvtps_pd (wave))));
                                dHi = _mm_add_pd (dHi, _mm_mul_pd (vModD, _mm_sub_pd (vOneD, _mm_cvtps_pd (_mm_movehl_ps (wave, wave)))));
                            }
                            const __m128i iLo = _mm_cvttpd_epi32 (dLo), iHi = _mm_cvttpd_epi32 (dHi);
                            const __m128 fr = _mm_movelh_ps (_mm_cvtpd_ps (_mm_sub_pd (dLo, _mm_cvtepi32_pd (iLo))), _mm_cvtpd_ps (_mm_sub_pd (dHi, _mm_cvtepi32_pd (iHi))));
                            alignas (16) int ex[4]; _mm_store_si128 ((__m128i*) ex, _mm_unpacklo_epi64 (iLo, iHi));
                            const int p0 = (ws - ex[0]) & msk, p1 = (ws - ex[1]) & msk;
                            const int p2 = (ws - ex[2]) & msk, p3 = (ws - ex[3]) & msk;
                            const __m128 sm  = _mm_setr_ps (b0[(p0 + 1) & msk], b1[(p1 + 1) & msk], b2[(p2 + 1) & msk], b3[(p3 + 1) & msk]);
                            const __m128 s0v = _mm_setr_ps (b0[p0],             b1[p1],             b2[p2],             b3[p3]);
                            const __m128 s1v = _mm_setr_ps (b0[(p0 - 1) & msk], b1[(p1 - 1) & msk], b2[(p2 - 1) & msk], b3[(p3 - 1) & msk]);
                            const __m128 s2v = _mm_setr_ps (b0[(p0 - 2) & msk], b1[(p1 - 2) & msk], b2[(p2 - 2) & msk], b3[(p3 - 2) & msk]);
                            const __m128 xm = _mm_add_ps (fr, vOne), x1 = _mm_sub_ps (fr, vOne), x2 = _mm_sub_ps (fr, vTwo);
                            const __m128 xmfr = _mm_mul_ps (xm, fr);
                            const __m128 t0 = _mm_mul_ps (_mm_mul_ps (_mm_mul_ps (_mm_mul_ps (fr, x1), x2), vSixth), sm);
                            const __m128 t1 = _mm_mul_ps (_mm_mul_ps (_mm_mul_ps (_mm_mul_ps (xm, x1), x2), vHalf), s0v);
                            const __m128 t2 = _mm_mul_ps (_mm_mul_ps (_mm_mul_ps (xmfr, x2), vHalf), s1v);
                            const __m128 t3 = _mm_mul_ps (_mm_mul_ps (_mm_mul_ps (xmfr, x1), vSixth), s2v);
                            _mm_store_ps (gblk[g][s], _mm_add_ps (_mm_sub_ps (_mm_sub_ps (t1, t0), t2), t3));
                            ws = (ws + 1) & msk;
                        }
                        _mm_storeu_ps (ph + i0g, vPh); _mm_storeu_ps (ph2 + i0g, vPh2);
                        if (d4)
                            for (int lane = 0; lane < 4; ++lane)
                            {
                                const int i = i0g + lane;
                                float* __restrict lb = lapBuf[(size_t) i].data(); int lp = lapPos[i]; const int llen = lapLen[i];
                                for (int s = 0; s < kSub; ++s)
                                {
                                    const float dl = lb[lp], v = gblk[g][s][lane] + kLapG * dl;
                                    lb[lp] = v; if (++lp >= llen) lp = 0;
                                    gblk[g][s][lane] = dl - kLapG * v;
                                }
                                lapPos[i] = lp;
                            }
                    }
                }
#else
                for (int i = 0; i < nLines; ++i)
                {
                    const int g = i >> 2, lane = i & 3;
                    const float* __restrict b = bPtr[i];
                    float phi = ph[i], phi2 = ph2[i];
                    const float r1 = rate[i], r2 = rate2[i];
                    int ws = w;
                    for (int s = 0; s < kSub; ++s)
                    {
                        phi += r1; if (phi > (float) (2 * kPi)) phi -= (float) (2 * kPi);
                        if (d32) { phi2 += r2; if (phi2 > (float) (2 * kPi)) phi2 -= (float) (2 * kPi); }
                        double dd = cur[i];
                        if (doMod)
                        {
                            float wave = fastSin (phi - (float) kPi);
                            if (d32) wave = (0.65f * wave + 0.35f * fastSin (phi2 - (float) kPi)) * kWaveG;
                            dd += (double) modScale * (1.0 - (double) wave);
                        }
                        const int di = (int) dd; const float fr = (float) (dd - di);
                        const int i0 = (ws - di) & msk;
                        float sm, s0v, s1v, s2v;
                        if (i0 >= 2 && i0 < msk) { sm = b[i0 + 1]; s0v = b[i0]; s1v = b[i0 - 1]; s2v = b[i0 - 2]; }
                        else { sm = b[(i0 + 1) & msk]; s0v = b[i0]; s1v = b[(i0 - 1) & msk]; s2v = b[(i0 - 2) & msk]; }
                        const float xm = fr + 1.0f, x1 = fr - 1.0f, x2 = fr - 2.0f;
                        gblk[g][s][lane] = -fr * x1 * x2 * (1.0f / 6.0f) * sm + xm * x1 * x2 * 0.5f * s0v - xm * fr * x2 * 0.5f * s1v + xm * fr * x1 * (1.0f / 6.0f) * s2v;
                        ws = (ws + 1) & msk;
                    }
                    ph[i] = phi; ph2[i] = phi2;
                    if (d4)
                    {
                        float* __restrict lb = lapBuf[(size_t) i].data(); int lp = lapPos[i]; const int llen = lapLen[i];
                        for (int s = 0; s < kSub; ++s)
                        {
                            const float dl = lb[lp], v = gblk[g][s][lane] + kLapG * dl;
                            lb[lp] = v; if (++lp >= llen) lp = 0;
                            gblk[g][s][lane] = dl - kLapG * v;
                        }
                        lapPos[i] = lp;
                    }
                }
#endif
                // 3. Absorption: nB bands x 4-wide SIMD over kSub samples (coefficients & states stay in registers)
                for (int g = 0; g < nGrp; ++g)
                {
                    for (int k = 0; k < nB; ++k)
                    {
                        auto& bd = b4[g][k];
#if defined(JPK_SSE2)
                        const __m128 b0 = _mm_load_ps (bd.b0), b1 = _mm_load_ps (bd.b1), b2 = _mm_load_ps (bd.b2);
                        const __m128 a1 = _mm_load_ps (bd.a1), a2 = _mm_load_ps (bd.a2);
                        __m128 z1 = _mm_load_ps (bd.z1), z2 = _mm_load_ps (bd.z2);
                        float* p = &gblk[g][0][0];
                        for (int s = 0; s < kSub; ++s, p += 4)
                        {
                            const __m128 xv = _mm_load_ps (p);
                            const __m128 o  = _mm_add_ps (_mm_mul_ps (b0, xv), z1);
                            z1 = _mm_add_ps (_mm_sub_ps (_mm_mul_ps (b1, xv), _mm_mul_ps (a1, o)), z2);
                            z2 = _mm_sub_ps (_mm_mul_ps (b2, xv), _mm_mul_ps (a2, o));
                            _mm_store_ps (p, o);
                        }
                        _mm_store_ps (bd.z1, z1); _mm_store_ps (bd.z2, z2);
#elif defined(__ARM_NEON)
                        const float32x4_t b0 = vld1q_f32 (bd.b0), b1 = vld1q_f32 (bd.b1), b2 = vld1q_f32 (bd.b2);
                        const float32x4_t a1 = vld1q_f32 (bd.a1), a2 = vld1q_f32 (bd.a2);
                        float32x4_t z1 = vld1q_f32 (bd.z1), z2 = vld1q_f32 (bd.z2);
                        float* p = &gblk[g][0][0];
                        for (int s = 0; s < kSub; ++s, p += 4)
                        {
                            const float32x4_t xv = vld1q_f32 (p);
                            const float32x4_t o  = vmlaq_f32 (z1, b0, xv);
                            z1 = vmlsq_f32 (vmlaq_f32 (z2, b1, xv), a1, o);
                            z2 = vmlsq_f32 (vmulq_f32 (b2, xv), a2, o);
                            vst1q_f32 (p, o);
                        }
                        vst1q_f32 (bd.z1, z1); vst1q_f32 (bd.z2, z2);
#else
                        for (int s = 0; s < kSub; ++s)
                            for (int lane = 0; lane < 4; ++lane)
                            {
                                const float xv = gblk[g][s][lane], o = bd.b0[lane] * xv + bd.z1[lane];
                                bd.z1[lane] = bd.b1[lane] * xv - bd.a1[lane] * o + bd.z2[lane];
                                bd.z2[lane] = bd.b2[lane] * xv - bd.a2[lane] * o;
                                gblk[g][s][lane] = o;
                            }
#endif
                    }
                }
                // 4. Output tap sum, optional onset fill, Hadamard 16, write back to delay lines
                for (int s = 0; s < kSub; ++s)
                {
                    alignas (16) float y[N];
#if defined(JPK_SSE2)
                    __m128 v0 = _mm_load_ps (gblk[0][s]), v1 = _mm_load_ps (gblk[1][s]);
                    __m128 v2 = nGrp > 2 ? _mm_load_ps (gblk[2][s]) : _mm_setzero_ps();
                    __m128 v3 = nGrp > 2 ? _mm_load_ps (gblk[3][s]) : _mm_setzero_ps();
                    float oL, oR;
                    if (! d1)
                    {
                        const __m128 sum = nGrp > 2 ? _mm_add_ps (_mm_add_ps (v0, v1), _mm_add_ps (v2, v3)) : _mm_add_ps (v0, v1);
                        alignas (16) float sv[4]; _mm_store_ps (sv, sum);
                        oL = (sv[0] - sv[1]) + (sv[2] - sv[3]);
                        oR = (sv[0] + sv[1]) - (sv[2] + sv[3]);
                    }
                    else
                    {
                        _mm_store_ps (y + 0, v0); _mm_store_ps (y + 4, v1);
                        if (nGrp > 2) { _mm_store_ps (y + 8, v2); _mm_store_ps (y + 12, v3); }
                        oL = 0; oR = 0; for (int i = 0; i < nLines; ++i) { oL += kOutL[i] * y[i]; oR += kOutR[i] * y[i]; }
                    }
                    const __m128 s1 = _mm_setr_ps (1.0f, -1.0f, 1.0f, -1.0f);
                    const __m128 s2 = _mm_setr_ps (1.0f, 1.0f, -1.0f, -1.0f);
                    auto h4 = [&] (__m128 v)
                    {
                        __m128 a = _mm_shuffle_ps (v, v, _MM_SHUFFLE (2, 2, 0, 0));
                        __m128 b = _mm_shuffle_ps (v, v, _MM_SHUFFLE (3, 3, 1, 1));
                        v = _mm_add_ps (a, _mm_mul_ps (b, s1));
                        a = _mm_shuffle_ps (v, v, _MM_SHUFFLE (1, 0, 1, 0));
                        b = _mm_shuffle_ps (v, v, _MM_SHUFFLE (3, 2, 3, 2));
                        return _mm_add_ps (a, _mm_mul_ps (b, s2));
                    };
                    v0 = h4 (v0); v1 = h4 (v1);
                    if (nGrp > 2)
                    {
                        v2 = h4 (v2); v3 = h4 (v3);
                        __m128 a0 = _mm_add_ps (v0, v1), a1 = _mm_sub_ps (v0, v1);
                        __m128 a2 = _mm_add_ps (v2, v3), a3 = _mm_sub_ps (v2, v3);
                        _mm_store_ps (y + 0,  _mm_add_ps (a0, a2)); _mm_store_ps (y + 4,  _mm_add_ps (a1, a3));
                        _mm_store_ps (y + 8,  _mm_sub_ps (a0, a2)); _mm_store_ps (y + 12, _mm_sub_ps (a1, a3));
                    }
                    else
                    {
                        _mm_store_ps (y + 0, _mm_add_ps (v0, v1)); _mm_store_ps (y + 4, _mm_sub_ps (v0, v1));
                    }
#else
                    for (int g = 0; g < nGrp; ++g) for (int l = 0; l < 4; ++l) y[g * 4 + l] = gblk[g][s][l];
                    float oL = 0, oR = 0;
                    if (d1) for (int i = 0; i < nLines; ++i) { oL += kOutL[i] * y[i]; oR += kOutR[i] * y[i]; }
                    else for (int i = 0; i < nLines; ++i) { oL += (i & 1) ? -y[i] : y[i]; oR += ((i >> 1) & 1) ? -y[i] : y[i]; }
                    for (int h = 1; h < nLines; h <<= 1) for (int k = 0; k < nLines; k += h << 1) for (int j = k; j < k + h; ++j) { const float u = y[j], v = y[j + h]; y[j] = u + v; y[j + h] = u - v; }
#endif
                    if (doFill)
                    {
                        float fL = 0, fR = 0;
                        for (int i = 0; i < nLines; ++i)
                        {
                            const float* b = bPtr[i];
                            const float v = b[(w - fillD1[i]) & msk] - b[(w - fillD2[i]) & msk];
                            fL += ((i >> 2) & 1) ? -v : v;
                            fR += (nLines == 8 ? ((i & 1) ^ ((i >> 2) & 1)) : ((i >> 3) & 1)) ? -v : v;
                        }
                        oL = oL * fillW1 + fL * fillW2; oR = oR * fillW1 + fR * fillW2;
                    }
                    const float iL = diffIn[0][s] * inGc, iR = diffIn[1][s] * inGc;
                    if (d1) for (int i = 0; i < nLines; ++i) bPtr[i][w] = y[i] * hadScale + kInL[i] * iL + kInR[i] * iR;
                    else for (int i = 0; i < nLines; ++i) bPtr[i][w] = y[i] * hadScale + ((i & 1) ? iR : iL) * ((i & 2) ? -1.0f : 1.0f);
                    w = (w + 1) & msk;
                    outL[s0 + s] = oL * outScale; outR[s0 + s] = oR * outScale;
                }
                gCount += (unsigned) kSub;
            }
            if (s0 == n) return;
        }
        for (int s = s0; s < n; ++s)
        {
            if ((++gCount & 15) == 0 && gainsDirty) glideGains();
            modFbC += (modFbT - modFbC) * 0.0005f;                 // (1.2) the feedback share glides too
            fbMean = modFbC > 1e-4f ? 2.0f + modFbC * modDepth * 0.5f : 0.0f;   // the feedback delay's mean, taken off the lines
            modDepth += (modTarget - modDepth) * 0.0005f;          // depth glides (~40 ms): a jump would move the read position
            apG += (apTarget - apG) * 0.0005f;                     // so does the diffusion (an allpass coefficient jump clicks)
            // input diffusion
            float x[2] = { inL[s], inR[s] };
            for (int c = 0; c < 2; ++c)
                for (int k = 0; k < 4; ++k)
                {
                    auto& b = apBuf[c][k]; int& p = apPos[c][k];
                    const float d = b[(size_t) p], v = x[c] + apG * d;
                    b[(size_t) p] = v; if (++p >= apLen[c][k]) p = 0;
                    x[c] = d - apG * v;
                }
            inGain += inGain < inTarget ? std::min (inStep, inTarget - inGain) : -std::min (inStep, inGain - inTarget);
            // read the lines (fractional, modulated), absorb
            alignas (16) float y[N];
            const bool doMod = modDepth > 0.0f;
            const double modScale = doMod ? (double) ((1.0f - modFbC) * modDepth) * 0.5 : 0.0;
            bool stillMoving = false;
            for (int i = 0; i < nLines; ++i)
            {
                if (curDirty)
                {
                    const double diff = target[i] - cur[i];
                    if (std::abs (diff) > 1e-9) { cur[i] += std::clamp (diff * glide, -glideLim, glideLim); stillMoving = true; }
                    else cur[i] = target[i];
                }
                double d = cur[i] - (double) fbMean;
                // (0.2.8) the phases run at depth 0 too (as up to 0.2.3: a later depth change starts from the same point)
                ph[i] += rate[i]; if (ph[i] > (float) (2 * kPi)) ph[i] -= (float) (2 * kPi);
                if (d32) { ph2[i] += rate2[i]; if (ph2[i] > (float) (2 * kPi)) ph2[i] -= (float) (2 * kPi); }
                if (doMod)
                {
                    float wave = fastSin (ph[i] - (float) kPi);
                    if (d32) wave = (0.65f * wave + 0.35f * fastSin (ph2[i] - (float) kPi)) * kWaveG;
                    d += modScale * (1.0 - (double) wave);
                }
                const int di = (int) d; const float fr = (float) (d - di);
                const float* b = bPtr[i];
                const int i0 = (w - di) & mask;
                // 3rd-order Lagrange: linear interpolation would be a low-pass on every pass round the loop
                const float sm = b[(i0 + 1) & mask], s0 = b[i0], s1 = b[(i0 - 1) & mask], s2 = b[(i0 - 2) & mask];
                const float xm = fr + 1.0f, x1 = fr - 1.0f, x2 = fr - 2.0f;
                // (0.2.8) the multiplication order of 0.2.3: another grouping rounds differently, and the loop builds that up to -67 dBFS
                y[i] = -fr * x1 * x2 * (1.0f / 6.0f) * sm + xm * x1 * x2 * 0.5f * s0 - xm * fr * x2 * 0.5f * s1 + xm * fr * x1 * (1.0f / 6.0f) * s2;
            }
            if (curDirty && ! stillMoving) curDirty = false;
            if (d4)
                for (int i = 0; i < nLines; ++i)
                {
                    float* b = lapBuf[(size_t) i].data(); int& p = lapPos[i];
                    const float d = b[p], v = y[i] + kLapG * d;
                    b[p] = v; if (++p >= lapLen[i]) p = 0;
                    y[i] = d - kLapG * v;
                }
            // absorption: 4-wide SIMD across nGrp groups (8 or 16 lines)
#if defined(JPK_SSE2)
            __m128 v0 = _mm_load_ps (y + 0), v1 = _mm_load_ps (y + 4);
            __m128 v2 = nGrp > 2 ? _mm_load_ps (y + 8) : _mm_setzero_ps();
            __m128 v3 = nGrp > 2 ? _mm_load_ps (y + 12) : _mm_setzero_ps();
            for (int k = 0; k < nB; ++k)
            {
                auto step4 = [&] (Band4& bd, __m128& yv)
                {
                    const __m128 z1 = _mm_load_ps (bd.z1), z2 = _mm_load_ps (bd.z2);
                    const __m128 o  = _mm_add_ps (_mm_mul_ps (_mm_load_ps (bd.b0), yv), z1);
                    const __m128 n1 = _mm_add_ps (_mm_sub_ps (_mm_mul_ps (_mm_load_ps (bd.b1), yv), _mm_mul_ps (_mm_load_ps (bd.a1), o)), z2);
                    const __m128 n2 = _mm_sub_ps (_mm_mul_ps (_mm_load_ps (bd.b2), yv), _mm_mul_ps (_mm_load_ps (bd.a2), o));
                    _mm_store_ps (bd.z1, n1); _mm_store_ps (bd.z2, n2);
                    yv = o;
                };
                step4 (b4[0][k], v0); step4 (b4[1][k], v1);
                if (nGrp > 2) { step4 (b4[2][k], v2); step4 (b4[3][k], v3); }
            }
            _mm_store_ps (y + 0, v0); _mm_store_ps (y + 4, v1);
            if (nGrp > 2) { _mm_store_ps (y + 8, v2); _mm_store_ps (y + 12, v3); }
#elif defined(__ARM_NEON)
            float32x4_t v0 = vld1q_f32 (y + 0), v1 = vld1q_f32 (y + 4);
            float32x4_t v2 = nGrp > 2 ? vld1q_f32 (y + 8) : vdupq_n_f32 (0.0f);
            float32x4_t v3 = nGrp > 2 ? vld1q_f32 (y + 12) : vdupq_n_f32 (0.0f);
            for (int k = 0; k < nB; ++k)
            {
                auto step4 = [&] (Band4& bd, float32x4_t& yv)
                {
                    const float32x4_t z1 = vld1q_f32 (bd.z1), z2 = vld1q_f32 (bd.z2);
                    const float32x4_t o  = vmlaq_f32 (z1, vld1q_f32 (bd.b0), yv);
                    const float32x4_t n1 = vmlsq_f32 (vmlaq_f32 (z2, vld1q_f32 (bd.b1), yv), vld1q_f32 (bd.a1), o);
                    const float32x4_t n2 = vmlsq_f32 (vmulq_f32 (vld1q_f32 (bd.b2), yv), vld1q_f32 (bd.a2), o);
                    vst1q_f32 (bd.z1, n1); vst1q_f32 (bd.z2, n2);
                    yv = o;
                };
                step4 (b4[0][k], v0); step4 (b4[1][k], v1);
                if (nGrp > 2) { step4 (b4[2][k], v2); step4 (b4[3][k], v3); }
            }
            vst1q_f32 (y + 0, v0); vst1q_f32 (y + 4, v1);
            if (nGrp > 2) { vst1q_f32 (y + 8, v2); vst1q_f32 (y + 12, v3); }
#else
            for (int g = 0; g < nGrp; ++g)
            {
                float* yg = y + g * 4;
                for (int k = 0; k < nB; ++k)
                {
                    auto& bd = b4[g][k];
                    for (int i = 0; i < 4; ++i)
                    {
                        const float xv = yg[i], o = bd.b0[i] * xv + bd.z1[i];
                        bd.z1[i] = bd.b1[i] * xv - bd.a1[i] * o + bd.z2[i]; bd.z2[i] = bd.b2[i] * xv - bd.a2[i] * o; yg[i] = o;
                    }
                }
            }
#endif
            float oL = 0, oR = 0;
            if (d1) for (int i = 0; i < nLines; ++i) { oL += kOutL[i] * y[i]; oR += kOutR[i] * y[i]; }
            else for (int i = 0; i < nLines; ++i) { oL += (i & 1) ? -y[i] : y[i]; oR += ((i >> 1) & 1) ? -y[i] : y[i]; }
            // onset fill: the same lines read a third and two thirds of the way along. What went in arrives there sooner,
            // so the tail is dense from its start (no gap between the ER and the tail); the decay is unchanged (not fed back)
            fillCur += (fillTarget - fillCur) * 0.0005f;
            if (fillCur > 0.001f)
            {
                float fL = 0, fR = 0;
                for (int i = 0; i < nLines; ++i)
                {
                    const int d1i = (int) (cur[i] * 0.333), d2i = (int) (cur[i] * 0.667);
                    const float* b = bPtr[i];
                    const float v = b[(w - d1i) & mask] - b[(w - d2i) & mask];
                    fL += ((i >> 2) & 1) ? -v : v;
                    fR += (nLines == 8 ? ((i & 1) ^ ((i >> 2) & 1)) : ((i >> 3) & 1)) ? -v : v;
                }
                oL = oL * (1.0f - 0.35f * fillCur) + fL * 0.45f * fillCur; oR = oR * (1.0f - 0.35f * fillCur) + fR * 0.45f * fillCur;
            }
            // Hadamard 8 / 16 (orthonormal: / sqrt(N))
#if defined(JPK_SSE2)
            {
                const __m128 s1 = _mm_setr_ps (1.0f, -1.0f, 1.0f, -1.0f);
                const __m128 s2 = _mm_setr_ps (1.0f, 1.0f, -1.0f, -1.0f);
                auto h4 = [&] (__m128 v)
                {
                    __m128 a = _mm_shuffle_ps (v, v, _MM_SHUFFLE (2, 2, 0, 0));
                    __m128 b = _mm_shuffle_ps (v, v, _MM_SHUFFLE (3, 3, 1, 1));
                    v = _mm_add_ps (a, _mm_mul_ps (b, s1));
                    a = _mm_shuffle_ps (v, v, _MM_SHUFFLE (1, 0, 1, 0));
                    b = _mm_shuffle_ps (v, v, _MM_SHUFFLE (3, 2, 3, 2));
                    return _mm_add_ps (a, _mm_mul_ps (b, s2));
                };
                v0 = h4 (v0); v1 = h4 (v1);
                if (nGrp > 2)
                {
                    v2 = h4 (v2); v3 = h4 (v3);
                    __m128 a0 = _mm_add_ps (v0, v1), a1 = _mm_sub_ps (v0, v1);
                    __m128 a2 = _mm_add_ps (v2, v3), a3 = _mm_sub_ps (v2, v3);
                    _mm_store_ps (y + 0,  _mm_add_ps (a0, a2)); _mm_store_ps (y + 4,  _mm_add_ps (a1, a3));
                    _mm_store_ps (y + 8,  _mm_sub_ps (a0, a2)); _mm_store_ps (y + 12, _mm_sub_ps (a1, a3));
                }
                else
                {
                    _mm_store_ps (y + 0, _mm_add_ps (v0, v1)); _mm_store_ps (y + 4, _mm_sub_ps (v0, v1));
                }
            }
#else
            for (int h = 1; h < nLines; h <<= 1) for (int k = 0; k < nLines; k += h << 1) for (int j = k; j < k + h; ++j) { const float u = y[j], v = y[j + h]; y[j] = u + v; y[j + h] = u - v; }
#endif
            const float iL = x[0] * inGain, iR = x[1] * inGain;
            if (modFbC > 1e-4f)
            {   // (1.2) modulation in the feedback path: each pass round the loop adds its share; the input below is written unmodulated
                const float dep = modFbC * modDepth;
                for (int i = 0; i < nLines; ++i)
                {
                    auto& fb = fbBuf[(size_t) i]; fb[(size_t) fbW] = y[i];
                    const float dd = 2.0f + dep * (1.0f - fastSin (ph[i] + 1.3f - (float) kPi)) * 0.5f;
                    const int di = (int) dd; const float fr = dd - (float) di;
                    const float sm = fb[(size_t) ((fbW - di + 1) & kFbMask)], s0 = fb[(size_t) ((fbW - di) & kFbMask)], s1 = fb[(size_t) ((fbW - di - 1) & kFbMask)], s2 = fb[(size_t) ((fbW - di - 2) & kFbMask)];
                    const float xm = fr + 1, x1 = fr - 1, x2 = fr - 2;
                    y[i] = -fr * x1 * x2 * (1.0f / 6.0f) * sm + xm * x1 * x2 * 0.5f * s0 - xm * fr * x2 * 0.5f * s1 + xm * fr * x1 * (1.0f / 6.0f) * s2;
                }
                fbW = (fbW + 1) & kFbMask;
            }
            if (d1) for (int i = 0; i < nLines; ++i) bPtr[i][w] = y[i] * hadScale + kInL[i] * iL + kInR[i] * iR;
            else for (int i = 0; i < nLines; ++i) bPtr[i][w] = y[i] * hadScale + ((i & 1) ? iR : iL) * ((i & 2) ? -1.0f : 1.0f);
            w = (w + 1) & mask;
            comp += (compTarget - comp) * 0.0005f;
            outL[s] = oL * outMul * comp; outR[s] = oR * outMul * comp;
        }
    }
    double sampleRate() const { return mask > 0 ? sr : 0.0; }       // 0 until prepared
private:
    double sr = 48000; GeqDesign geq;
    std::array<std::vector<float>, N> buf; int mask = 0, w = 0;
    std::array<std::array<BQ, kBands>, N> filt;
    struct alignas (16) Band4 { alignas (16) float b0[4] { 1, 1, 1, 1 }, b1[4] {}, b2[4] {}, a1[4] {}, a2[4] {}, z1[4] {}, z2[4] {}; };
    Band4 b4[4][kBands] {};
    bool gainsDirty = false, curDirty = false;
public:
    double glideLim = 0.05;                                    // (IR Fit Reverb 0.2.1) the largest pitch shift while a line's length moves
    double lineLen (int i) const { return cur[i]; }            // (tests)
private:
    double cur[N] {}, target[N] {}; float ph[N] {}, rate[N] {}, modDepth = 0, modTarget = 0;
    float ph2[N] {}, rate2[N] {}; bool phasesSet = false;      // (core 0.2.2, dense & 32)
    static constexpr float kWaveG = 1.2f;                       // (the two sines' sum has ~0.74 of one sine's RMS: most of the blur is kept)
    std::vector<float> apBuf[2][4]; int apPos[2][4] {}, apLen[2][4] {}; float apG = 0.5f, apTarget = 0.5f;
    static constexpr int kFbMask = 2047; std::array<std::array<float, 2048>, N> fbBuf {}; int fbW = 0;   // (1.2) feedback-path modulation (depth <= 20 ms clamp = 960 samples)
    float modFbT = 0, modFbC = 0, fbMean = 0;
    // (core 0.2.0) dense
    int dense = 0, cpuMode = 0; float comp = 1.0f, compTarget = 1.0f; std::array<std::vector<float>, N> lapBuf; int lapPos[N] {}, lapLen[N] {}; static constexpr float kLapG = 0.5f;
    // pseudo-random signs (not Walsh rows); L and R orthogonal, each input on 8 lines as before
    static constexpr float kInL[N]  = { 1.0f, 0, -1.0f, 0, 1.0f, 0, 0, -1.0f, 0, 1.0f, -1.0f, 0, 1.0f, 0, 0, -1.0f };
    static constexpr float kInR[N]  = { 0, 1.0f, 0, 1.0f, 0, -1.0f, 1.0f, 0, -1.0f, 0, 0, 1.0f, 0, -1.0f, 1.0f, 0 };
    static constexpr float kOutL[N] = { 1, -1, -1, 1, 1, 1, -1, 1, -1, -1, 1, -1, 1, 1, -1, -1 };
    static constexpr float kOutR[N] = { 1, 1, -1, -1, -1, 1, 1, 1, -1, 1, -1, -1, -1, 1, 1, -1 };
    static double nearPrime (double x)
    {
        auto prime = [] (long n) { if (n < 2) return false; for (long d = 2; d * d <= n; ++d) if (n % d == 0) return false; return true; };
        const long n = (long) x; for (long k = 0; k < 2000; ++k) { if (prime (n + k)) return (double) (n + k); if (prime (n - k)) return (double) (n - k); }
        return x;
    }
    float inGain = 1, fillCur = 0, fillTarget = 0; bool freezeIn = false, configured = false;
    float gTgt[N][kBands] {}, gCur[N][kBands] {}; double pkC[kBands] {}, pkAl[kBands] {}; unsigned gCount = 0;
};

// ---------------------------------------------------------------------------
//  Plate: the classic figure-of-eight tank (input diffusers, two cross-fed halves of
//  modulated allpass - delay - absorption - allpass - delay; output taps from both halves).
//  The absorption is the same graphic EQ as the FDN's, so the RT curve (per band) holds here too.
// ---------------------------------------------------------------------------
class Plate
{
public:
    double glideLim = 0.05;                                    // (0.2.1, see FdnCore)
    void prepare (double sampleRate)
    {
        sr = sampleRate; geq.prepare (sr);
        const double k = sr / 29761.0 * 3.2 + 8;                 // room for sizes up to 3x the original tank
        auto mk = [&] (VD& d, double len) { size_t n = 1; while ((double) n < len * k + 64) n <<= 1; d.b.assign (n, 0.0f); d.mask = (int) n - 1; d.w = 0; };
        for (int i = 0; i < 4; ++i) mk (inAp[i], kIn[i] / 3.2 + 1);
        for (int h = 0; h < 2; ++h) { mk (ap1[h], (kAp1[h] + 40) / 3.2); mk (dl1[h], kDl1[h] / 3.2); mk (ap2[h], kAp2[h] / 3.2); mk (dl2[h], kDl2[h] / 3.2); }
        reset(); configured = false;
    }
    void reset()
    {
        for (auto* d : all()) std::fill (d->b.begin(), d->b.end(), 0.0f);
        for (auto& h : filt) for (auto& f : h) f.reset();
        fb[0] = fb[1] = 0; inGain = freezeIn ? 0.0f : 1.0f;
    }
    void setup (const TailSettings& t, bool instant = false)
    {
        // size: 80 ms of the FDN = the original tank; glide like the FDN (<= 5 % pitch)
        scaleT = clampd (t.sizeMs / 80.0, 0.3, 3.0); if (instant || ! configured) scale = scaleT;
        difT = clampd (t.diffusion, 0, 1); if (instant || ! configured) dif = difT;
        excT = clampd (t.modDepthMs, 0, 2.0) * sr / 1000.0 * 0.5; if (instant || ! configured) exc = excT;
        rateW = 2 * kPi * clampd (t.modRate, 0.05, 5.0) / sr;
        freezeIn = t.freeze;
        // absorption per half-loop: the attenuation per pass that gives the reverb time in every band
        for (int h = 0; h < 2; ++h)
        {
            // (x 1.1: the allpasses' stored energy makes the loop act about 10 % longer than its delays add up to)
            const double Lsec = (kAp1[h] + kDl1[h] + kAp2[h] + kDl2[h]) / 29761.0 * scaleT * 1.1;
            double tgt[kBands], g[kBands];
            for (int b = 0; b < kBands; ++b) tgt[b] = t.freeze ? 0.0 : -60.0 * Lsec / clampd (t.rt.rt[(size_t) b], 0.05, 60);
            geq.gains (tgt, g); geq.refine (tgt, g, 2);
            for (int b = 0; b < kBands; ++b) { gTgt[h][b] = (float) g[b]; if (instant || ! configured) { gCur[h][b] = gTgt[h][b]; geq.make (filt[h][(size_t) b], b, gCur[h][b]); } }
        }
        configured = true;
    }
    void process (const float* inL, const float* inR, float* outL, float* outR, int n)
    {
        const float inTarget = freezeIn ? 0.0f : 1.0f, inStep = (float) (1.0 / (0.03 * sr));
        const double ks = sr / 29761.0;
        for (int s = 0; s < n; ++s)
        {
            if ((++cnt & 15) == 0)
            {   // control rate: size, modulation depth, diffusion (an allpass coefficient jump clicks) and the absorption glide
                // size: at most ~1.5 % pitch on the longest line while it moves (a faster change is heard as a swoop / click)
                const double lim = std::min (0.015, glideLim) * 16 / (kDl1[0] * ks);
                scale += std::clamp ((scaleT - scale) * 0.01, -lim, lim);
                dif += (difT - dif) * 0.01;
                exc += (excT - exc) * 0.01;
                for (int h = 0; h < 2; ++h) for (int b = 0; b < kBands; ++b)
                {
                    const float d = gTgt[h][b] - gCur[h][b]; if (std::abs (d) < 1e-6f) continue;
                    gCur[h][b] = std::abs (d) < 1e-4f ? gTgt[h][b] : gCur[h][b] + d * 0.015f;
                    geq.make (filt[h][(size_t) b], b, gCur[h][b]);
                }
            }
            inGain += inGain < inTarget ? std::min (inStep, inTarget - inGain) : -std::min (inStep, inGain - inTarget);
            const float g1 = (float) (0.75 * dif), g2 = (float) (0.625 * dif), dd1 = (float) (0.7 * dif), dd2 = 0.5f;
            // input: mono, four diffusers
            float x = 0.5f * (inL[s] + inR[s]) * inGain;
            for (int i = 0; i < 4; ++i) x = allpass (inAp[i], kIn[i] * ks, i < 2 ? g1 : g2, x);
            ph += rateW; if (ph > 2 * kPi) ph -= 2 * kPi;
            float half[2];
            for (int h = 0; h < 2; ++h)
            {
                float v = x + fb[1 - h];
                const double m = exc * std::sin (ph + h * 1.6);
                v = allpass (ap1[h], kAp1[h] * ks * scale + m, -dd1, v);
                dl1[h].write (v); v = dl1[h].read (kDl1[h] * ks * scale);
                for (auto& f : filt[h]) v = f.run (v);
                v = allpass (ap2[h], kAp2[h] * ks * scale, dd2, v);
                dl2[h].write (v); half[h] = dl2[h].read (kDl2[h] * ks * scale);
            }
            fb[0] = half[0]; fb[1] = half[1];
            // output taps (left from both halves, right mirrored)
            const double q = ks * scale;
            auto tA = [&] (VD& d, double t) { return d.read (t * q); };
            const float yl = tA (dl1[1], 266) + tA (dl1[1], 2974) - tA (ap2[1], 1913) + tA (dl2[1], 1996) - tA (dl1[0], 1990) - tA (ap2[0], 187) - tA (dl2[0], 1066);
            const float yr = tA (dl1[0], 353) + tA (dl1[0], 3627) - tA (ap2[0], 1228) + tA (dl2[0], 2673) - tA (dl1[1], 2111) - tA (ap2[1], 335) - tA (dl2[1], 121);
            outL[s] = yl * kOut; outR[s] = yr * kOut;
        }
    }
    double sampleRate() const { return configured || ! inAp[0].b.empty() ? sr : 0.0; }
private:
    struct VD
    {
        std::vector<float> b; int mask = 0, w = 0;
        void write (float v) { b[(size_t) w] = v; w = (w + 1) & mask; }
        float read (double d) const       // d samples back from the last write (cubic)
        {
            d = std::max (1.0, std::min (d, (double) mask - 4));
            const int di = (int) d; const float fr = (float) (d - di);
            const int i0 = (w - 1 - di) & mask;
            const float sm = b[(size_t) ((i0 + 1) & mask)], s0 = b[(size_t) i0], s1 = b[(size_t) ((i0 - 1) & mask)], s2 = b[(size_t) ((i0 - 2) & mask)];
            const float xm = fr + 1, x1 = fr - 1, x2 = fr - 2;
            return -fr * x1 * x2 * (1.0f / 6.0f) * sm + xm * x1 * x2 * 0.5f * s0 - xm * fr * x2 * 0.5f * s1 + xm * fr * x1 * (1.0f / 6.0f) * s2;
        }
    };
    static float allpass (VD& d, double len, float g, float x)
    {
        const float dl = d.read (len - 1); const float v = x + g * dl; d.write (v); return dl - g * v;
    }
    std::vector<VD*> all() { std::vector<VD*> v; for (auto& d : inAp) v.push_back (&d); for (int h = 0; h < 2; ++h) { v.push_back (&ap1[h]); v.push_back (&dl1[h]); v.push_back (&ap2[h]); v.push_back (&dl2[h]); } return v; }
    // the tank's lengths at its original 29761 Hz
    static constexpr double kIn[4] = { 142, 107, 379, 277 };
    static constexpr double kAp1[2] = { 672, 908 }, kDl1[2] = { 4453, 4217 }, kAp2[2] = { 1800, 2656 }, kDl2[2] = { 3720, 3163 };
    static constexpr float kOut = 1.30f;          // about the FDN's level
    double sr = 48000; GeqDesign geq;
    VD inAp[4], ap1[2], dl1[2], ap2[2], dl2[2];
    std::array<std::array<BQ, kBands>, 2> filt;
    float gTgt[2][kBands] {}, gCur[2][kBands] {}, fb[2] {}, inGain = 1;
    double scale = 1, scaleT = 1, dif = 0.7, difT = 0.7, exc = 0, excT = 0, rateW = 0, ph = 0; unsigned cnt = 0;
    bool freezeIn = false, configured = false;
};

// ---------------------------------------------------------------------------
//  Spring: three springs, each a feedback loop of a dispersive allpass chain (the "chirp":
//  low frequencies travel slower along a spring, so a click comes back as a falling "boing"),
//  a transit delay and the per-band absorption. The output is band-limited like a real tank.
//  (After the stretched-allpass spring models in the literature; an approximation for learning.)
// ---------------------------------------------------------------------------
class Spring
{
public:
    static constexpr int kSprings = 3, kStages = 48;
    void prepare (double sampleRate)
    {
        sr = sampleRate; geq.prepare (sr);
        K = std::max (1, (int) std::round (sr / (2.0 * kChirpHz)));
        for (auto& sp : sp)
        {
            size_t n = 1; while ((double) n < kMaxDelayMs * 3.0 * sr / 1000.0 + 64) n <<= 1;
            sp.dl.assign (n, 0.0f); sp.mask = (int) n - 1; sp.w = 0;
            for (auto& st : sp.ap) { st.x.assign ((size_t) K, 0.0f); st.y.assign ((size_t) K, 0.0f); }
        }
        for (auto& f : outLP) f.pass (false, 5200, 0.6, sr);
        for (auto& f : outHP) f.pass1 (true, 90, sr);
        reset(); configured = false;
    }
    void reset()
    {
        for (auto& p : sp) { std::fill (p.dl.begin(), p.dl.end(), 0.0f); p.w = 0; p.fb = 0; for (auto& st : p.ap) { std::fill (st.x.begin(), st.x.end(), 0.0f); std::fill (st.y.begin(), st.y.end(), 0.0f); } p.k = 0; for (auto& f : p.filt) f.reset(); }
        for (auto& f : outLP) f.reset(); for (auto& f : outHP) f.reset();
        inGain = freezeIn ? 0.0f : 1.0f;
    }
    // the chain's group delay in samples at f (all stages): a stretched first-order allpass, K x (1 - a^2) / (1 + 2a cos(K w) + a^2)
    double chainDelay (double f, double a) const
    {
        const double w = 2 * kPi * f / sr;
        return kStages * K * (1 - a * a) / (1 + 2 * a * std::cos (K * w) + a * a);
    }
    void setup (const TailSettings& t, bool instant = false)
    {
        scaleT = clampd (t.sizeMs / 80.0, 0.4, 3.0); if (instant || ! configured) scale = scaleT;
        // diffusion = how strongly the spring disperses (how much "boing")
        aT = -(0.35 + 0.35 * clampd (t.diffusion, 0, 1)); if (instant || ! configured) a = aT;
        excT = clampd (t.modDepthMs, 0, 2.0) * sr / 1000.0 * 0.4; if (instant || ! configured) exc = excT;
        rateW = 2 * kPi * clampd (t.modRate, 0.05, 5.0) / sr;
        freezeIn = t.freeze;
        for (int i = 0; i < kSprings; ++i)
        {
            const double D = kDelayMs[i] * scaleT * sr / 1000.0;
            double tgt[kBands], g[kBands];
            for (int b = 0; b < kBands; ++b)
            {
                // the loop is longer where the chirp is slow: the absorption per pass follows the real loop time in each band
                const double Ls = (D + chainDelay (bandFc (b), aT)) / sr;
                tgt[b] = t.freeze ? 0.0 : -60.0 * Ls / clampd (t.rt.rt[(size_t) b], 0.05, 60);
            }
            geq.gains (tgt, g); geq.refine (tgt, g, 2);
            for (int b = 0; b < kBands; ++b) { gTgt[i][b] = (float) g[b]; if (instant || ! configured) { gCur[i][b] = gTgt[i][b]; geq.make (sp[i].filt[(size_t) b], b, gCur[i][b]); } }
        }
        configured = true;
    }
    void process (const float* inL, const float* inR, float* outL, float* outR, int n)
    {
        const float inTarget = freezeIn ? 0.0f : 1.0f, inStep = (float) (1.0 / (0.03 * sr));
        for (int s = 0; s < n; ++s)
        {
            if ((++cnt & 15) == 0)
            {
                const double lim = 0.015 * 16 / (kDelayMs[2] * sr / 1000.0);
                scale += std::clamp ((scaleT - scale) * 0.01, -lim, lim);
                a += (aT - a) * 0.005; exc += (excT - exc) * 0.01;
                for (int i = 0; i < kSprings; ++i) for (int b = 0; b < kBands; ++b)
                {
                    const float d = gTgt[i][b] - gCur[i][b]; if (std::abs (d) < 1e-6f) continue;
                    gCur[i][b] = std::abs (d) < 1e-4f ? gTgt[i][b] : gCur[i][b] + d * 0.015f;
                    geq.make (sp[i].filt[(size_t) b], b, gCur[i][b]);
                }
            }
            inGain += inGain < inTarget ? std::min (inStep, inTarget - inGain) : -std::min (inStep, inGain - inTarget);
            const float x = 0.5f * (inL[s] + inR[s]) * inGain;
            ph += rateW; if (ph > 2 * kPi) ph -= 2 * kPi;
            const float af = (float) a;
            float y[kSprings];
            for (int i = 0; i < kSprings; ++i)
            {
                auto& p = sp[i];
                float v = x * kIn[i] + p.fb;
                // the dispersive chain (stretched allpasses: y[n] = a x[n] + x[n-K] - a y[n-K])
                for (auto& st : p.ap)
                {
                    const float xk = st.x[(size_t) p.k], yk = st.y[(size_t) p.k];
                    const float o = af * v + xk - af * yk;
                    st.x[(size_t) p.k] = v; st.y[(size_t) p.k] = o; v = o;
                }
                if (++p.k >= K) p.k = 0;
                // transit delay (slightly wobbling: a spring is never still)
                p.dl[(size_t) p.w] = v;
                const double d = kDelayMs[i] * scale * sr / 1000.0 + exc * std::sin (ph + i * 2.1);
                const float o = readCubic (p, d);
                p.w = (p.w + 1) & p.mask;
                float r = o; for (auto& f : p.filt) r = f.run (r);
                p.fb = r; y[i] = o;
            }
            float l = y[0] + 0.6f * y[2] - 0.25f * y[1], rr = y[1] + 0.6f * y[2] - 0.25f * y[0];
            l = outHP[0].run (outLP[0].run (l)); rr = outHP[1].run (outLP[1].run (rr));
            outL[s] = l * kOut; outR[s] = rr * kOut;
        }
    }
private:
    struct Stage { std::vector<float> x, y; };
    struct One { std::vector<float> dl; int mask = 0, w = 0, k = 0; float fb = 0; std::array<Stage, kStages> ap; std::array<BQ, kBands> filt; };
    static float readCubic (const One& p, double d)
    {
        d = std::max (1.0, std::min (d, (double) p.mask - 4));
        const int di = (int) d; const float fr = (float) (d - di);
        const int i0 = (p.w - di) & p.mask;
        const float sm = p.dl[(size_t) ((i0 + 1) & p.mask)], s0 = p.dl[(size_t) i0], s1 = p.dl[(size_t) ((i0 - 1) & p.mask)], s2 = p.dl[(size_t) ((i0 - 2) & p.mask)];
        const float xm = fr + 1, x1 = fr - 1, x2 = fr - 2;
        return -fr * x1 * x2 * (1.0f / 6.0f) * sm + xm * x1 * x2 * 0.5f * s0 - xm * fr * x2 * 0.5f * s1 + xm * fr * x1 * (1.0f / 6.0f) * s2;
    }
    static constexpr double kChirpHz = 4300;                         // where the chirp folds over (a typical tank)
    static constexpr double kDelayMs[kSprings] = { 31.0, 37.0, 43.0 }, kMaxDelayMs = 43.0;
    static constexpr float kIn[kSprings] = { 1.0f, -0.9f, 0.8f };
    static constexpr float kOut = 1.8f;           // about the FDN's level
    double sr = 48000; int K = 6; GeqDesign geq;
    std::array<One, kSprings> sp; BQ outLP[2], outHP[2];
    float gTgt[kSprings][kBands] {}, gCur[kSprings][kBands] {}, inGain = 1;
    double scale = 1, scaleT = 1, a = -0.6, aT = -0.6, exc = 0, excT = 0, rateW = 0, ph = 0; unsigned cnt = 0;
    bool freezeIn = false, configured = false;
};

// ---------------------------------------------------------------------------
//  Ambient: a space bigger than any room. 8 long lines (about 0.1-1.3 s, by Size) with an allpass
//  in each loop (the smear), a Householder mix, the per-band absorption, strong slow modulation.
//  Before it: GRAVITY, a bank of taps over up to 3 s whose weights rise (swell, < 0) or fall
//  (front-heavy, > 0); after it: FEEDBACK, the output fed back into the input through a soft limiter
//  (the tail grows longer than Decay says and blooms).
// ---------------------------------------------------------------------------
class Ambient
{
public:
    double glideLim = 0.05;                                    // (0.2.1, see FdnCore)
    static constexpr int N = 8, kTaps = 16;
    void prepare (double sampleRate)
    {
        sr = sampleRate; geq.prepare (sr);
        auto pow2 = [] (double n) { size_t m = 1; while ((double) m < n) m <<= 1; return m; };
        for (int i = 0; i < N; ++i)
        {
            auto& l = ln[i];
            l.dl.assign (pow2 (kDelayMs[i] * kMaxScale * sr / 1000.0 + 64 + 8 * sr / 1000.0), 0.0f); l.mask = (int) l.dl.size() - 1;
            l.ap.assign (pow2 (kApMs[i] * kMaxScale * sr / 1000.0 + 8), 0.0f); l.apMask = (int) l.ap.size() - 1;
        }
        sw.assign (pow2 (3.2 * sr + 8), 0.0f); swMask = (int) sw.size() - 1;
        for (int i = 0; i < 4; ++i) { inAp[i].assign (pow2 (kInMs[i] * sr / 1000.0 + 4), 0.0f); }
        fbd.assign (pow2 (0.6 * sr + 8), 0.0f); fbMask = (int) fbd.size() - 1;
        reset(); configured = false;
    }
    void reset()
    {
        for (auto& l : ln) { std::fill (l.dl.begin(), l.dl.end(), 0.0f); std::fill (l.ap.begin(), l.ap.end(), 0.0f); l.w = l.aw = 0; l.v = 0; for (auto& f : l.filt) f.reset(); }
        std::fill (sw.begin(), sw.end(), 0.0f); sww = 0;
        for (auto& a : inAp) std::fill (a.begin(), a.end(), 0.0f); for (auto& w : inW) w = 0;
        std::fill (fbd.begin(), fbd.end(), 0.0f); fbw = 0; fbLp = 0;
        inGain = freezeIn ? 0.0f : 1.0f;
    }
    void setup (const TailSettings& t, bool instant = false)
    {
        scaleT = clampd (t.sizeMs / 80.0 * 1.5, 0.25, kMaxScale); if (instant || ! configured) scale = scaleT;
        // a big jump (a preset): gliding there would sweep the pitch for seconds; fade out, start the space anew, fade in
        else if (std::abs (std::log (scaleT / scale)) > 0.25) jump = true;
        dif = 0.45 + 0.3 * clampd (t.diffusion, 0, 1);
        excT = clampd (t.modDepthMs, 0, 2.0) * 4.0 * sr / 1000.0; if (instant || ! configured) exc = excT;
        rateW = 2 * kPi * clampd (t.modRate, 0.05, 5.0) * 0.35 / sr;
        freezeIn = t.freeze;
        fbT = clampd (t.feedback, 0, 0.9); if (instant || ! configured) fb = fbT;
        // gravity: tap weights over Ts (a part of the 1 kHz decay, up to 3 s)
        const double g = clampd (t.gravity, -1, 1), Ts = clampd (0.45 * t.rt.rt[4], 0.15, 3.0);
        double e = 0, wv[kTaps];
        for (int k = 0; k < kTaps; ++k)
        {
            const double x = (k + 0.5) / kTaps;                                  // 0..1 over Ts
            wv[k] = std::abs (g) * (g < 0 ? std::exp (3.5 * (x - 1)) : std::exp (-5.0 * x));
            e += wv[k] * wv[k];
        }
        const double dry = 1 - std::abs (g);
        const double norm = 1.0 / std::sqrt (dry * dry + e + 1e-12);
        tapDry = (float) (dry * norm);
        for (int k = 0; k < kTaps; ++k) { tapW[k] = (float) (wv[k] * norm); tapD[k] = (float) (((k + 0.5) / kTaps + 0.013 * ((k * 7) % 5)) * Ts * sr); }
        for (int i = 0; i < N; ++i)
        {
            const double Ls = (kDelayMs[i] + kApMs[i]) * scaleT / 1000.0 * 1.06;      // (x 1.06: the allpass's delay, measured)
            double tgt[kBands], gg[kBands];
            for (int b = 0; b < kBands; ++b) tgt[b] = t.freeze ? 0.0 : -60.0 * Ls / clampd (t.rt.rt[(size_t) b], 0.05, 120);
            geq.gains (tgt, gg); geq.refine (tgt, gg, 2);
            for (int b = 0; b < kBands; ++b) { gTgt[i][b] = (float) gg[b]; if (instant || ! configured) { gCur[i][b] = gTgt[i][b]; geq.make (ln[i].filt[(size_t) b], b, gCur[i][b]); } }
        }
        configured = true;
    }
    void process (const float* inL, const float* inR, float* outL, float* outR, int n)
    {
        const float inTarget = freezeIn ? 0.0f : 1.0f, inStep = (float) (1.0 / (0.05 * sr));
        for (int s = 0; s < n; ++s)
        {
            if (jump)
            {   // 20 ms out, then the new size from silence
                duck -= (float) (1.0 / (0.02 * sr));
                if (duck <= 0) { duck = 0; const bool fz = freezeIn; reset(); freezeIn = fz; inGain = fz ? 0.0f : 1.0f; scale = scaleT; jump = false; }
            }
            else if (duck < 1) duck = std::min (1.0f, duck + (float) (1.0 / (0.02 * sr)));
            if ((++cnt & 15) == 0)
            {
                const double lim = std::min (0.03, glideLim) * 16 / (kDelayMs[N - 1] * sr / 1000.0);       // (at most a 3 % pitch drift while Size moves)
                scale += std::clamp ((scaleT - scale) * 0.01, -lim, lim);
                exc += (excT - exc) * 0.01; fb += (fbT - fb) * 0.01;
                for (int i = 0; i < N; ++i) for (int b = 0; b < kBands; ++b)
                {
                    const float d = gTgt[i][b] - gCur[i][b]; if (std::abs (d) < 1e-6f) continue;
                    gCur[i][b] = std::abs (d) < 1e-4f ? gTgt[i][b] : gCur[i][b] + d * 0.015f;
                    geq.make (ln[i].filt[(size_t) b], b, gCur[i][b]);
                }
            }
            inGain += inGain < inTarget ? std::min (inStep, inTarget - inGain) : -std::min (inStep, inGain - inTarget);
            // FEEDBACK: the output, 0.5 s later, darker, through a soft limiter
            const float fbo = fbd[(size_t) ((fbw - (int) (0.5 * sr)) & fbMask)];
            fbLp += 0.35f * (fbo - fbLp);
            float x = 0.5f * (inL[s] + inR[s]) * inGain + (float) fb * std::tanh (fbLp);
            // GRAVITY: the tap bank (swell / front-heavy)
            sw[(size_t) sww] = x;
            float g = tapDry * x;
            if (tapDry < 0.999f) for (int k = 0; k < kTaps; ++k) g += tapW[k] * sw[(size_t) ((sww - (int) tapD[k]) & swMask)];
            sww = (sww + 1) & swMask;
            // input diffusion (4 allpasses)
            for (int i = 0; i < 4; ++i)
            {
                auto& a = inAp[i]; const int len = (int) (kInMs[i] * sr / 1000.0); auto& w = inW[i];
                const float d = a[(size_t) ((w - len) & (int) (a.size() - 1))], v = g + 0.6f * d;
                a[(size_t) w] = v; w = (w + 1) & (int) (a.size() - 1); g = d - 0.6f * v;
            }
            ph += rateW; if (ph > 2 * kPi) ph -= 2 * kPi;
            // the lines
            float o[N], sum = 0;
            for (int i = 0; i < N; ++i)
            {
                auto& l = ln[i];
                const double d = kDelayMs[i] * scale * sr / 1000.0 + exc * (1 + std::sin (ph * (1 + 0.13 * i) + i * 0.9));
                float v = readCubic (l.dl, l.mask, l.w, d);
                // the allpass in the loop (smear)
                // (a fractional read: its length glides with Size, an integer jump would click)
                const float ad = readCubic (l.ap, l.apMask, l.aw, kApMs[i] * scale * sr / 1000.0), av = v + (float) dif * ad;
                l.ap[(size_t) l.aw] = av; l.aw = (l.aw + 1) & l.apMask; v = ad - (float) dif * av;
                for (auto& f : l.filt) v = f.run (v);
                o[i] = v; sum += v;
            }
            const float hh = sum * (2.0f / N);
            float L = 0, R = 0;
            for (int i = 0; i < N; ++i)
            {
                auto& l = ln[i];
                l.dl[(size_t) l.w] = o[i] - hh + g * kInSign[i];
                l.w = (l.w + 1) & l.mask;
                (i & 1 ? R : L) += o[i] * kOutSign[i];
            }
            fbd[(size_t) fbw] = 0.35f * (L + R); fbw = (fbw + 1) & fbMask;          // (taken before the output gain: the loop's gain does not depend on it)
            L *= kOut * duck; R *= kOut * duck;
            outL[s] = L; outR[s] = R;
        }
    }
private:
    struct Line { std::vector<float> dl, ap; int mask = 0, apMask = 0, w = 0, aw = 0; float v = 0; std::array<BQ, kBands> filt; };
    static float readCubic (const std::vector<float>& b, int mask, int w, double d)
    {
        d = std::max (1.0, std::min (d, (double) mask - 4));
        const int di = (int) d; const float fr = (float) (d - di);
        const int i0 = (w - di) & mask;
        const float sm = b[(size_t) ((i0 + 1) & mask)], s0 = b[(size_t) i0], s1 = b[(size_t) ((i0 - 1) & mask)], s2 = b[(size_t) ((i0 - 2) & mask)];
        const float xm = fr + 1, x1 = fr - 1, x2 = fr - 2;
        return -fr * x1 * x2 * (1.0f / 6.0f) * sm + xm * x1 * x2 * 0.5f * s0 - xm * fr * x2 * 0.5f * s1 + xm * fr * x1 * (1.0f / 6.0f) * s2;
    }
    static constexpr double kMaxScale = 5.0;
    static constexpr double kDelayMs[N] = { 61, 79, 97, 113, 131, 149, 167, 191 };
    static constexpr double kApMs[N] = { 7.1, 11.3, 13.7, 17.9, 19.3, 23.1, 29.3, 31.7 };
    static constexpr double kInMs[4] = { 4.77, 3.59, 12.73, 9.31 };
    static constexpr float kInSign[N] = { 1, -1, 1, 1, -1, 1, -1, -1 };
    static constexpr float kOutSign[N] = { 1, 1, -1, 1, -1, 1, 1, -1 };
    static constexpr float kOut = 1.5f;            // about the FDN's level (for the same decay)
    double sr = 48000; GeqDesign geq;
    std::array<Line, N> ln; std::vector<float> sw, fbd; std::array<std::vector<float>, 4> inAp; int inW[4] {}; int swMask = 0, sww = 0, fbMask = 0, fbw = 0;
    float gTgt[N][kBands] {}, gCur[N][kBands] {}, tapW[kTaps] {}, tapD[kTaps] {}, tapDry = 1, inGain = 1, fbLp = 0;
    double scale = 1, scaleT = 1, dif = 0.6, exc = 0, excT = 0, rateW = 0, ph = 0, fb = 0, fbT = 0; unsigned cnt = 0;
    bool freezeIn = false, configured = false, jump = false; float duck = 1;
};

// ---------------------------------------------------------------------------
//  The tail: the FDN or the plate (30 ms crossfade when the engine changes)
// ---------------------------------------------------------------------------
class Fdn
{
public:
    static constexpr double kMaxMs = FdnCore::kMaxMs;
    static constexpr int kEngines = 4;                         // 0 FDN (rooms / halls), 1 plate, 2 spring, 3 ambient
    void prepare (double s) { attackPrepare (s); fdn.prepare (s); fdn2.prepare (s, 400.0); d2L.assign ((size_t) (0.25 * s) + 8, 0.0f); d2R.assign (d2L.size(), 0.0f); d2w = 0; plate.prepare (s); spring.prepare (s); amb.prepare (s); sr = s; spread.prepare (s); spreadH.prepare (s); for (int c = 0; c < 2; ++c) { dEq[c][0].peak (kSplitHz, 1.27, -3.0, s); dEq[c][1].peak (400.0, 0.8, 1.2, s); } for (auto& l : xLp) for (auto& b : l) { b.pass (false, kSplitHz, 0.70710678, s); b.reset(); } for (auto& l : xHp) for (auto& b : l) { b.pass (true, kSplitHz, 0.70710678, s); b.reset(); } for (auto& b : bwLp) { b.pass (false, 250.0, 0.70710678, s); b.reset(); } for (auto& b : bwHp) { b.pass (true, 250.0, 0.70710678, s); b.reset(); } }
    void reset() { for (auto& b : atkBuf) std::fill (b.begin(), b.end(), 0.0f); for (auto& c : dEq) for (auto& b : c) b.reset(); fdn.reset(); fdn2.reset(); std::fill (d2L.begin(), d2L.end(), 0.0f); std::fill (d2R.begin(), d2R.end(), 0.0f); plate.reset(); spring.reset(); amb.reset(); for (auto& r : ramp) r = 1; spread.reset(); spreadH.reset(); for (auto& l : xLp) for (auto& b : l) b.reset(); for (auto& l : xHp) for (auto& b : l) b.reset(); for (auto& b : bwLp) b.reset(); for (auto& b : bwHp) b.reset(); }
    double lineLen (int i, bool second = false) const { return second ? fdn2.lineLen (i) : fdn.lineLen (i); }      // (tests)
    void setRealtime (bool r) { spread.realtime = spreadH.realtime = r; if (r) { spread.ensureConv(); spreadH.ensureConv(); } }        // (IR Fit 0.3.2) the flat build-up's designs off the audio thread
    void setGlideLimit (double l) { fdn.glideLim = l; fdn2.glideLim = l; plate.glideLim = l; amb.glideLim = l; }      // (0.2.1)
    void rampIn() { for (auto& r : ramp) r = 0; atkCur = 0; }               // after a reset in the running signal: the input fades in
    void setup (const TailSettings& t, bool instant = false)
    {
        if (const double r = std::clamp (t.attackRiseMs, 0.5, 25.0); r != atkRise) { atkRise = r; attackTaps (sr); }
        {   // (0.2.9) the burst follows the tail's level: the Dense FDN's energy per unit impulse goes with RT / Size
            // (115 x RT / Size measured, within 0.5 dB for Size <= 80 ms and RT >= 1 s), less when the loop is long against
            // the decay (exp term, within ~1.5 dB). attack = 1 means the level heard at Size 37 ms, RT 2 s
            auto rel = [] (double rt, double sz) { rt = std::max (0.05, rt); sz = std::max (5.0, sz); return rt / sz * std::exp (-std::pow (sz / rt / 224.0, 1.8)); };
            const double rtMid = 0.5 * (t.rt.rt[4] + t.rt.rt[5]);
            atkTarget = (float) std::clamp (t.attack * std::sqrt (rel (rtMid, t.sizeMs) / rel (2.0, 37.0)), 0.0, 4.0);
        }
        if (instant || ! configured) atkCur = atkTarget;
        fdn.setup (t, instant); plate.setup (t, instant); spring.setup (t, instant); amb.setup (t, instant);
        {   // two slopes: the second FDN, its input delay and the two levels
            if (t.dual)
            {
                TailSettings t2 = t; t2.rt = t.rt2; t2.sizeMs = t.sizeMs2; t2.fill = 0; t2.modDepthMs = t.modDepthMs;
                if (! dual2 || instant) fdn2.reset ();
                fdn2.setup (t2, instant || ! dual2);
                d2len = std::clamp ((int) std::lround (t.delay2Ms * sr / 1000.0), 0, (int) d2L.size() - 2);
                g1t = (float) t.gain1; g2t = (float) t.gain2;
                if (instant) { g1c = g1t; g2c = g2t; }                     // (otherwise the levels glide from where they are: a step in a ringing tail would click)
            }
            else { g1t = 1.0f; g2t = 0.0f; if (instant) { g1c = 1.0f; g2c = 0.0f; } }
            dual2 = t.dual;
        }
        splitOn = t.spreadMs >= 1.0 && t.cpuMode == 0;               // Light / Eco: unsplit single build-up (half the convolution cost)
        spread.flat = spreadH.flat = t.flatSpread && t.cpuMode < 2;  // Eco: sparse velvet noise (zero FFT cost)
        spreadH.seedBase = 3777;
        // (core 0.2.0, dense & 8) no build-up FIR: its fixed fine spectrum stays in the whole tail (+-3 dB ripple); the in-loop allpasses build the density instead
        const int dn = tailDenseOverride() >= 0 ? tailDenseOverride() : t.dense;
        const double spMs = (dn & 8) ? 0.0 : t.spreadMs;
        // (core 0.2.1) the dense tail keeps the original's tone: the split build-up's two bands (different noise) add as powers,
        // a ~3 dB dip around 1.5 kHz the fitted models were made with; the in-loop allpasses take ~1 dB from 250-500 Hz
        dEqDip = (dn & 8) != 0 && t.spreadMs >= 1.0; dEqLow = (dn & 4) != 0;
        spread.set (spMs, t.shape); if (instant) spread.setInstant();
        spreadH.set (splitOn ? spMs * t.spreadHi : 0.0, t.shape); if (instant) spreadH.setInstant();
        bassW = (float) std::clamp (t.bassWidth, 0.0, 1.0); if (instant || ! configured) bwCur = bassW;
        const int e = juce::jlimit (0, kEngines - 1, t.engine);
        if (instant || ! configured) { eng = e; for (int i = 0; i < kEngines; ++i) w[i] = i == e ? 1.0f : 0.0f; if (e == 3) amb.reset(); }
        else if (e != eng)
        {   // an engine that was silent starts clean (only the engine that is heard, and one fading out, run)
            if (w[e] == 0)
            {   // (its glides jump straight to the settings: it was not heard)
                if (e == 0) { fdn.reset(); fdn.setup (t, true); } else if (e == 1) { plate.reset(); plate.setup (t, true); }
                else if (e == 2) { spring.reset(); spring.setup (t, true); } else { amb.reset(); amb.setup (t, true); }
                ramp[e] = 0;                                    // and its input fades in (a running signal starting at once would click)
            }
            eng = e;
        }
        configured = true;
    }
    void process (const float* inL0, const float* inR0, float* outL, float* outR, int n)
    {
        if (! offlineThreads || n <= 1024) { processBlock (inL0, inR0, outL, outR, n); return; }
        if (eng != 0 || w[0] != 1.0f)
        {   // (an engine other than the FDN, or a crossfade: the usual blocks)
            for (int p = 0; p < n; p += 1024) { const int m = std::min (1024, n - p); processBlock (inL0 + p, inR0 + p, outL + p, outR + p, m); }
            return;
        }
        // (IR Fit 0.2.3, offline) the build-up in the usual 1024 blocks, then the FDNs over the whole buffer (per sample: the same numbers)
        attackStage (inL0, inR0, n);
        bigL.resize ((size_t) n); bigR.resize ((size_t) n);
        for (int p = 0; p < n; p += 1024)
        {
            const int m = std::min (1024, n - p); const float *a, *b;
            inputStage (inL0 + p, inR0 + p, m, a, b);
            std::copy (a, a + m, bigL.begin() + p); std::copy (b, b + m, bigR.begin() + p);
        }
        core (bigL.data(), bigR.data(), outL, outR, n);
        outputStage (outL, outR, n);
        attackAdd (outL, outR, n);
    }
    void processBlock (const float* inL0, const float* inR0, float* outL, float* outR, int n)
    {
        attackStage (inL0, inR0, n);                           // (first: the caller may process in place)
        const float *inL, *inR; inputStage (inL0, inR0, n, inL, inR);
        core (inL, inR, outL, outR, n);
        outputStage (outL, outR, n);
        attackAdd (outL, outR, n);
    }
private:
    std::vector<float> bigL, bigR;
    // (core 0.2.6) attack burst: velvet taps, one per 1.25 ms slot, the first one near 0.8 ms; (0.2.7) fading in over atkRise ms
    static constexpr int kAtkTaps = 24;
    std::vector<float> atkBuf[2], atkOut[2]; int atkMask = 0, atkW = 0, atkD[2][kAtkTaps] {}; float atkG[2][kAtkTaps] {};
    float atkCur = 0, atkTarget = 0; bool atkOn = false; double atkRise = 10;
    void attackPrepare (double s)
    {
        int len = 1; while (len < (int) (0.035 * s) + 8) len <<= 1;
        atkMask = len - 1; atkW = 0; atkOn = false;
        for (int c = 0; c < 2; ++c) { atkBuf[c].assign ((size_t) len, 0.0f); atkOut[c].reserve (8192); }
        attackTaps (s);
    }
    void attackTaps (double s)
    {
        for (int c = 0; c < 2; ++c)
        {
            unsigned x = c == 0 ? 0x9e3779b9u : 0x7f4a7c15u;
            auto rnd = [&x] { x ^= x << 13; x ^= x >> 17; x ^= x << 5; return (double) (x >> 8) / 16777216.0; };
            double e = 0;
            for (int k = 0; k < kAtkTaps; ++k)
            {
                const double ms = k == 0 ? 0.8 + 0.2 * c : 0.8 + 1.25 * (k + rnd() * 0.9);
                const double env = ms < atkRise ? ms / atkRise : std::pow (10.0, -4.0 * (ms - atkRise) / std::max (1.0, 30.0 - atkRise) / 20.0);
                const double g = env * (rnd() < 0.5 && k > 0 ? -1.0 : 1.0);
                atkD[c][k] = std::max (1, (int) std::lround (ms * s / 1000.0)); atkG[c][k] = (float) g; e += g * g;
            }
            for (auto& g : atkG[c]) g = (float) (g / std::sqrt (e));
        }
    }
    // the input history is always kept (taps that start on stale samples would click)
    void attackStage (const float* inL, const float* inR, int n)
    {
        atkOn = atkCur > 0.0f || atkTarget > 0.0f;
        if (atkOn) for (auto& v : atkOut) v.assign ((size_t) n, 0.0f);
        const float k = (float) (1.0 - std::exp (-1.0 / (0.02 * sr)));
        for (int i = 0; i < n; ++i)
        {
            atkBuf[0][(size_t) atkW] = inL[i]; atkBuf[1][(size_t) atkW] = inR[i];
            if (atkOn)
            {
                atkCur += k * (atkTarget - atkCur); if (std::abs (atkTarget - atkCur) < 1e-5f) atkCur = atkTarget;
                for (int c = 0; c < 2; ++c)
                {
                    float y = 0;
                    for (int t = 0; t < kAtkTaps; ++t) y += atkG[c][t] * atkBuf[c][(size_t) ((atkW - atkD[c][t]) & atkMask)];
                    atkOut[c][(size_t) i] = y * atkCur;
                }
            }
            atkW = (atkW + 1) & atkMask;
        }
    }
    void attackAdd (float* outL, float* outR, int n)
    {
        if (atkOn) for (int i = 0; i < n; ++i) { outL[i] += atkOut[0][(size_t) i]; outR[i] += atkOut[1][(size_t) i]; }
    }
    void inputStage (const float* inL0, const float* inR0, int n, const float*& inL, const float*& inR)
    {
        // build-up: the input smeared first (Spread / Shape)
        inL = inL0; inR = inR0;
        if (spread.active() && splitOn)
        {   // 0.7.3: split at ~1.5 kHz (Linkwitz-Riley), each band built up over its own time, then added back
            if ((int) sL.size() < n) { sL.resize ((size_t) n); sR.resize ((size_t) n); }
            if ((int) hL.size() < n) { hL.resize ((size_t) n); hR.resize ((size_t) n); }
            for (int i = 0; i < n; ++i)
            {
                sL[(size_t) i] = xLp[0][1].run (xLp[0][0].run (inL0[i])); hL[(size_t) i] = xHp[0][1].run (xHp[0][0].run (inL0[i]));
                sR[(size_t) i] = xLp[1][1].run (xLp[1][0].run (inR0[i])); hR[(size_t) i] = xHp[1][1].run (xHp[1][0].run (inR0[i]));
            }
            spread.process (sL.data(), sR.data(), n); spreadH.process (hL.data(), hR.data(), n);
            for (int i = 0; i < n; ++i) { sL[(size_t) i] += hL[(size_t) i]; sR[(size_t) i] += hR[(size_t) i]; }
            inL = sL.data(); inR = sR.data();
        }
        else if (spread.active())
        {
            if ((int) sL.size() < n) { sL.resize ((size_t) n); sR.resize ((size_t) n); }
            std::copy (inL0, inL0 + n, sL.begin()); std::copy (inR0, inR0 + n, sR.begin());
            spread.process (sL.data(), sR.data(), n); inL = sL.data(); inR = sR.data();
        }
        if (dEqDip || dEqLow)
        {   // (core 0.2.1, dense) the tone correction (see setup)
            if ((int) sL.size() < n) { sL.resize ((size_t) n); sR.resize ((size_t) n); }
            if (inL != sL.data()) { std::copy (inL, inL + n, sL.begin()); std::copy (inR, inR + n, sR.begin()); inL = sL.data(); inR = sR.data(); }
            for (int i = 0; i < n; ++i)
            {
                float l = sL[(size_t) i], r = sR[(size_t) i];
                if (dEqDip) { l = dEq[0][0].run (l); r = dEq[1][0].run (r); }
                if (dEqLow) { l = dEq[0][1].run (l); r = dEq[1][1].run (r); }
                sL[(size_t) i] = l; sR[(size_t) i] = r;
            }
        }
    }
    void outputStage (float* outL, float* outR, int n)
    {
        if (bassW < 0.999f || bwCur < 0.999f)
        {   // the side signal split at 250 Hz (Linkwitz-Riley 24 dB/oct, the halves add back flat); its low half turned down:
            // a narrower low end, as in real rooms. (IR Fit Reverb 0.2.1: the amount glides, ~20 ms; a step clicked on a preset)
            const float k = (float) (1.0 - std::exp (-1.0 / (0.02 * sr)));
            for (int i = 0; i < n; ++i)
            {
                bwCur += k * (bassW - bwCur); if (std::abs (bassW - bwCur) < 1e-5f) bwCur = bassW;
                const float m = 0.5f * (outL[i] + outR[i]), sd = 0.5f * (outL[i] - outR[i]);
                const float lo = bwLp[1].run (bwLp[0].run (sd)), hi = bwHp[1].run (bwHp[0].run (sd));
                const float s2 = hi + bwCur * lo;
                outL[i] = m + s2; outR[i] = m - s2;
            }
        }
    }
public:
private:
    static constexpr double kSplitHz = 1500.0;
    BQ dEq[2][2]; bool dEqDip = false, dEqLow = false;      // (core 0.2.1) dense tone correction
    Spreader spread, spreadH; std::vector<float> sL, sR, hL, hR; float bassW = 1, bwCur = 1; BQ bwLp[2], bwHp[2], xLp[2][2], xHp[2][2]; bool splitOn = false;
    void core (const float* inL, const float* inR, float* outL, float* outR, int n)
    {
        if ((int) tmpL.size() < n) for (auto* v : { &tmpL, &tmpR, &tmp2L, &tmp2R, &tmp3L, &tmp3R }) v->resize ((size_t) n);
        // CPU: each engine runs only while it is heard (selected, or fading out after a switch)
        const bool plOn = eng == 1 || w[1] > 0, spOn = eng == 2 || w[2] > 0, ambOn = eng == 3 || w[3] > 0;
        if ((int) rL.size() < n) { rL.resize ((size_t) n); rR.resize ((size_t) n); }
        // the input of an engine that has just started: ramped in over 20 ms
        auto feed = [&] (int e, const float*& a, const float*& b)
        {
            a = inL; b = inR; if (ramp[e] >= 1.0f) return;
            const float st = (float) (1.0 / (0.02 * sr));
            for (int i = 0; i < n; ++i) { ramp[e] = std::min (1.0f, ramp[e] + st); rL[(size_t) i] = inL[i] * ramp[e]; rR[(size_t) i] = inR[i] * ramp[e]; }
            a = rL.data(); b = rR.data();
        };
        const float *xa, *xb;
        if (plOn) { feed (1, xa, xb); plate.process (xa, xb, tmpL.data(), tmpR.data(), n); } else { std::fill (tmpL.begin(), tmpL.begin() + n, 0.0f); std::fill (tmpR.begin(), tmpR.begin() + n, 0.0f); }
        if (spOn) { feed (2, xa, xb); spring.process (xa, xb, tmp2L.data(), tmp2R.data(), n); } else { std::fill (tmp2L.begin(), tmp2L.begin() + n, 0.0f); std::fill (tmp2R.begin(), tmp2R.begin() + n, 0.0f); }
        if (ambOn) { feed (3, xa, xb); amb.process (xa, xb, tmp3L.data(), tmp3R.data(), n); }
        const bool settled = w[eng] == 1.0f;
        if (settled && eng != 0)
        {
            const auto& L = eng == 1 ? tmpL : eng == 2 ? tmp2L : tmp3L; const auto& R = eng == 1 ? tmpR : eng == 2 ? tmp2R : tmp3R;
            std::copy (L.begin(), L.begin() + n, outL); std::copy (R.begin(), R.begin() + n, outR); return;
        }
        if (w[0] > 0 || eng == 0)
        {
            feed (0, xa, xb);
            const bool two = dual2 || g2c > 1e-4f;
            if (two)
            {   // the second slope: the same input (a little later), its own FDN, added by its level
                if ((int) o2L.size() < n) { o2L.resize ((size_t) n); o2R.resize ((size_t) n); dIL.resize ((size_t) n); dIR.resize ((size_t) n); }
                const int ln = (int) d2L.size();
                for (int i = 0; i < n; ++i)
                {
                    d2L[(size_t) d2w] = xa[i]; d2R[(size_t) d2w] = xb[i];
                    const int r = (d2w - d2len + ln) % ln; dIL[(size_t) i] = d2L[(size_t) r]; dIR[(size_t) i] = d2R[(size_t) r];
                    if (++d2w >= ln) d2w = 0;
                }
            }
            if (two && offlineThreads && n >= 32768)
            {   // (IR Fit 0.2.3, offline renders only) the two FDNs are independent: side by side, same numbers
                // (the new thread takes this one's floating-point mode: flush-to-zero as the render set it)
                fenv_t env; fegetenv (&env);
                std::thread th ([&] { fesetenv (&env); fdn2.process (dIL.data(), dIR.data(), o2L.data(), o2R.data(), n); });
                fdn.process (xa, xb, outL, outR, n);
                th.join();
            }
            else
            {
                fdn.process (xa, xb, outL, outR, n);
                if (two) fdn2.process (dIL.data(), dIR.data(), o2L.data(), o2R.data(), n);
            }
            if (two)
            {
                for (int i = 0; i < n; ++i)
                {
                    g1c += (g1t - g1c) * 0.0005f; g2c += (g2t - g2c) * 0.0005f;
                    outL[i] = outL[i] * g1c + o2L[(size_t) i] * g2c; outR[i] = outR[i] * g1c + o2R[(size_t) i] * g2c;
                }
            }
        }
        else { std::fill (outL, outL + n, 0.0f); std::fill (outR, outR + n, 0.0f); }
        if (settled) return;                                   // (FDN alone)
        // crossfade, 30 ms
        const float st = (float) (1.0 / (0.03 * sr));
        for (int i = 0; i < n; ++i)
        {
            for (int e = 0; e < kEngines; ++e) { const float tg = e == eng ? 1.0f : 0.0f; w[e] += w[e] < tg ? std::min (st, tg - w[e]) : -std::min (st, w[e] - tg); }
            const float a3 = ambOn ? w[3] : 0.0f;
            outL[i] = outL[i] * w[0] + tmpL[(size_t) i] * w[1] + tmp2L[(size_t) i] * w[2] + (ambOn ? tmp3L[(size_t) i] * a3 : 0.0f);
            outR[i] = outR[i] * w[0] + tmpR[(size_t) i] * w[1] + tmp2R[(size_t) i] * w[2] + (ambOn ? tmp3R[(size_t) i] * a3 : 0.0f);
        }
    }
public:
    double sampleRate() const { return fdn.sampleRate(); }
    bool offlineThreads = false;                               // (renderTail sets it for a whole-buffer render)
private:
    FdnCore fdn, fdn2; std::vector<float> d2L, d2R, o2L, o2R, dIL, dIR; int d2w = 0, d2len = 0; bool dual2 = false; float g1c = 1, g2c = 0, g1t = 1, g2t = 0;
    Plate plate; Spring spring; Ambient amb; double sr = 48000; int eng = 0; float w[kEngines] { 1, 0, 0, 0 }; bool configured = false;
    std::vector<float> tmpL, tmpR, tmp2L, tmp2R, tmp3L, tmp3R, rL, rR; float ramp[kEngines] { 1, 1, 1, 1 };
};

// ---------------------------------------------------------------------------
//  Butterworth low / high cut with a slope choice (6 / 12 / 18 / 24 / 36 / 48 dB/oct), stereo
// ---------------------------------------------------------------------------
struct SlopeFilter
{
    std::array<BQ, 4> st[2]; int n = 0; bool on = false;
    float mix = 0, step = 0.004f;                  // switching on / off crossfades (5 ms): a filter starting from silence would click
    void set (bool high, double fc, int slopeIdx, double sr, bool enabled)
    {
        static const int orders[6] = { 1, 2, 3, 4, 6, 8 };
        const int N = orders[std::clamp (slopeIdx, 0, 5)];
        step = (float) (1.0 / (0.005 * sr));
        if (enabled && ! on && mix <= 0) for (auto& c : st) for (auto& b : c) b.reset();
        on = enabled;
        if (! on && mix <= 0) return;                   // keep the sections while fading out
        BQ proto[4]; int m = 0;
        if (N & 1) proto[m++].pass1 (high, fc, sr);
        for (int k = 1; k <= N / 2; ++k)
        {
            const double th = (N & 1) ? kPi * k / N : kPi * (2 * k - 1) / (2 * N);
            proto[m++].pass (high, fc, 1.0 / (2 * std::cos (th)), sr);
        }
        for (int c = 0; c < 2; ++c) for (int i = 0; i < m; ++i) { const float z1 = st[c][(size_t) i].z1, z2 = st[c][(size_t) i].z2; st[c][(size_t) i] = proto[i]; st[c][(size_t) i].z1 = z1; st[c][(size_t) i].z2 = z2; }
        n = m;
    }
    inline float run (float x, int c)
    {
        if (c == 0) { if (on) mix = std::min (1.0f, mix + step); else mix = std::max (0.0f, mix - step); }
        if (mix <= 0) return x;
        float y = x; for (int i = 0; i < n; ++i) y = st[c][(size_t) i].run (y);
        return mix >= 1 ? y : x + mix * (y - x);
    }
    void reset() { for (auto& s : st) for (auto& b : s) b.reset(); mix = on ? 1.0f : 0.0f; }
    int sections() const { return on ? n : 0; }
};

// input filter: low cut, high cut, tilt (pivot 1 kHz)
struct InputFilter
{
    SlopeFilter lc, hc; BQ tilt[2][2]; bool tiltOn = false;
    void set (double lcHz, int lcS, double hcHz, int hcS, double tiltDb, double sr)
    {
        lc.set (true, lcHz, lcS, sr, lcHz > 20.5); hc.set (false, hcHz, hcS, sr, hcHz < 19900);
        tiltOn = std::abs (tiltDb) > 0.05;
        for (int c = 0; c < 2; ++c)
        {
            BQ a, b; a.shelf (false, 250, -tiltDb / 2, sr, 0.6); b.shelf (true, 4000, tiltDb / 2, sr, 0.6);
            for (int i = 0; i < 2; ++i) { auto& t = tilt[c][i]; const float z1 = t.z1, z2 = t.z2; t = i == 0 ? a : b; t.z1 = z1; t.z2 = z2; }
        }
    }
    inline float run (float x, int c) { x = lc.run (x, c); x = hc.run (x, c); if (tiltOn) { x = tilt[c][0].run (x); x = tilt[c][1].run (x); } return x; }
    void reset() { lc.reset(); hc.reset(); for (auto& t : tilt) for (auto& b : t) b.reset(); }
    double magDb (double f, double sr) const
    {
        double d = 0;
        for (int i = 0; i < lc.sections(); ++i) d += lc.st[0][(size_t) i].magDb (f, sr);
        for (int i = 0; i < hc.sections(); ++i) d += hc.st[0][(size_t) i].magDb (f, sr);
        if (tiltOn) d += tilt[0][0].magDb (f, sr) + tilt[0][1].magDb (f, sr);
        return d;
    }
};

// master EQ on the reverb output: HPF, low shelf, 4 peaks, high shelf, LPF
struct EqBand { double f = 1000, g = 0, q = 1; };
struct MasterEQ
{
    static constexpr int NB = 6;
    BQ b[2][NB]; bool bandOn[NB] {}; SlopeFilter hp, lp; bool on = true;
    SlopeFilter bl[4]; double blKHz = 20; bool blOn = false;           // (1.1.2) output band limit: 4 x 8th order (~190 dB/oct, -12 dB at the limit); 20 kHz = off
    void setBandLimit (double kHz, double sr)
    {
        blKHz = kHz; const bool en = kHz < 19.95; const double fc = std::min (kHz * 1000.0, sr * 0.45);
        for (auto& f : bl) f.set (false, fc, 5, sr, en);
        blOn = en || bl[0].mix > 0.0f;
    }
    void set (const EqBand* bands, double hpHz, double lpHz, double sr, bool enabled, int hpSlope = 1, int lpSlope = 1)      // (RAL 1.2: the cut slopes)
    {
        on = enabled;
        for (int i = 0; i < NB; ++i)
        {
            const auto& e = bands[i];
            const bool active = std::abs (e.g) > 1e-4;
            bandOn[i] = active;
            if (! active) { b[0][i] = BQ(); b[1][i] = BQ(); continue; }
            BQ t;
            if (i == 0) t.shelf (false, e.f, e.g, sr, clampd (e.q, 0.3, 1.0));
            else if (i == NB - 1) t.shelf (true, e.f, e.g, sr, clampd (e.q, 0.3, 1.0));
            else t.peak (e.f, e.q, e.g, sr);
            for (int c = 0; c < 2; ++c) { t.z1 = b[c][i].z1; t.z2 = b[c][i].z2; b[c][i] = t; }
        }
        hp.set (true, hpHz, hpSlope, sr, hpHz > 20.5); lp.set (false, lpHz, lpSlope, sr, lpHz < 19900);
    }
    inline float run (float x, int c)
    {
        if (blOn) { for (auto& f : bl) x = f.run (x, c); if (c == 1 && ! bl[0].on && bl[0].mix <= 0.0f) blOn = false; }
        if (! on) return x;
        if (hp.on || hp.mix > 0.0f) x = hp.run (x, c);
        if (lp.on || lp.mix > 0.0f) x = lp.run (x, c);
        for (int i = 0; i < NB; ++i) if (bandOn[i]) x = b[c][i].run (x);
        return x;
    }
    void reset() { for (auto& c : b) for (auto& f : c) f.reset(); hp.reset(); lp.reset(); for (auto& f : bl) f.reset(); }
    double magDb (double f, double sr) const
    {
        if (! on) return 0;
        double d = 0;
        for (int i = 0; i < NB; ++i) d += b[0][i].magDb (f, sr);
        for (int i = 0; i < hp.sections(); ++i) d += hp.st[0][(size_t) i].magDb (f, sr);
        for (int i = 0; i < lp.sections(); ++i) d += lp.st[0][(size_t) i].magDb (f, sr);
        return d;
    }
};

// ---------------------------------------------------------------------------
//  Measurement of an impulse response (Schroeder integration per octave band)
// ---------------------------------------------------------------------------
constexpr int kMBands = 8;                                     // 63 Hz .. 8 kHz
inline double mBandFc (int k) { return 62.5 * std::pow (2.0, k); }
struct Measure
{
    std::array<double, kMBands> t30 {}, edt {};               // seconds (0 = not measurable)
    double t30Wide = 0, edtWide = 0, c80 = 0, d50 = 0, iacc = 0;
    bool valid = false;
};
// (1.2) the tail's match to an IR, as the ER's (er::dist): each part scaled so 1 = clearly different, score = 100 exp (-0.55 total).
// T30 per band (rms of the log ratio; 15 % = 1), EDT (20 % = 1), C80 (3 dB = 1). Both measured from the direct sound.
struct TailDist { double t30 = 0, edt = 0, c80 = 0, total = 0; int score = 0; bool valid = false; };
inline TailDist tailDist (const Measure& ir, const Measure& now)
{
    TailDist d; if (! ir.valid || ! now.valid) return d;
    double s = 0; int n = 0;
    for (int k = 1; k < kMBands - 1; ++k) if (ir.t30[(size_t) k] > 0 && now.t30[(size_t) k] > 0) { const double l = std::log (now.t30[(size_t) k] / ir.t30[(size_t) k]); s += l * l; ++n; }
    if (n == 0) return d;
    d.t30 = std::sqrt (s / n) / std::log (1.15);
    d.edt = ir.edtWide > 0 && now.edtWide > 0 ? std::abs (std::log (now.edtWide / ir.edtWide)) / std::log (1.2) : 0;
    d.c80 = std::abs (now.c80 - ir.c80) / 3.0;
    const double W[3] = { 1.5, 1.0, 1.0 }, v[3] = { d.t30, d.edt, d.c80 };
    double num = 0, den = 0; for (int i = 0; i < 3; ++i) { num += W[i] * v[i] * v[i]; den += W[i]; }
    d.total = std::sqrt (num / den); d.score = (int) std::lround (100 * std::exp (-0.55 * d.total)); d.valid = true;
    return d;
}
// ER and tail together: the two totals in equal parts
inline int combinedScore (double erTotal, double tailTotal) { return (int) std::lround (100 * std::exp (-0.55 * std::sqrt (0.5 * (erTotal * erTotal + tailTotal * tailTotal)))); }

// decay time from the backward-integrated energy: fit between a dB and b dB, scaled to 60 dB
inline double decayFit (const std::vector<double>& edc, double sr, double a, double b)
{
    const double e0 = edc.empty() ? 0 : edc[0]; if (e0 <= 0) return 0;
    int i0 = -1, i1 = -1;
    for (size_t i = 0; i < edc.size(); ++i)
    {
        const double d = 10 * std::log10 (std::max (edc[i] / e0, 1e-30));
        if (i0 < 0 && d <= a) i0 = (int) i;
        if (d <= b) { i1 = (int) i; break; }
    }
    if (i0 < 0 || i1 <= i0 + 2) return 0;
    double sx = 0, sy = 0, sxx = 0, sxy = 0; int m = 0;
    const int step = std::max (1, (i1 - i0) / 400);
    for (int i = i0; i <= i1; i += step)
    {
        const double x = i / sr, y = 10 * std::log10 (std::max (edc[(size_t) i] / e0, 1e-30));
        sx += x; sy += y; sxx += x * x; sxy += x * y; ++m;
    }
    const double den = m * sxx - sx * sx; if (den <= 0) return 0;
    const double slope = (m * sxy - sx * sy) / den;           // dB per second
    return slope < -1e-6 ? -60.0 / slope : 0;
}
inline std::vector<double> schroeder (const std::vector<float>& L, const std::vector<float>& R)
{
    std::vector<double> e (L.size(), 0.0); double acc = 0;
    for (size_t i = L.size(); i-- > 0;) { acc += (double) L[i] * L[i] + (double) R[i] * R[i]; e[i] = acc; }
    return e;
}
// IR starts at sample 0 with the direct sound (or the first energy)
inline Measure measureIR (const std::vector<float>& L, const std::vector<float>& R, double sr)
{
    Measure m; if (L.size() < 256) return m;
    for (int k = 0; k < kMBands; ++k)
    {
        // octave band: 4th-order band pass (2 x high pass + 2 x low pass at the band edges)
        BQ f[4]; const double fc = mBandFc (k), lo = fc / std::sqrt (2.0), hi = std::min (fc * std::sqrt (2.0), sr * 0.45);
        std::vector<float> bl (L.size()), br (R.size());
        for (int c = 0; c < 2; ++c)
        {
            f[0].pass (true, lo, 0.7071, sr); f[1].pass (true, lo, 0.7071, sr); f[2].pass (false, hi, 0.7071, sr); f[3].pass (false, hi, 0.7071, sr);
            const auto& src = c == 0 ? L : R; auto& dst = c == 0 ? bl : br;
            for (size_t i = 0; i < src.size(); ++i) { float x = src[i]; for (auto& q : f) x = q.run (x); dst[i] = x; }
        }
        const auto edc = schroeder (bl, br);
        double t = decayFit (edc, sr, -5, -35); if (t <= 0) t = decayFit (edc, sr, -5, -25);
        m.t30[(size_t) k] = t; m.edt[(size_t) k] = decayFit (edc, sr, -0.01, -10);
    }
    const auto edc = schroeder (L, R);
    m.t30Wide = decayFit (edc, sr, -5, -35); m.edtWide = decayFit (edc, sr, -0.01, -10);
    auto eSum = [&] (size_t a, size_t b) { double s = 0; for (size_t i = a; i < std::min (b, L.size()); ++i) s += (double) L[i] * L[i] + (double) R[i] * R[i]; return s; };
    const size_t n50 = (size_t) (0.05 * sr), n80 = (size_t) (0.08 * sr);
    const double eAll = eSum (0, L.size()), e50 = eSum (0, n50), e80 = eSum (0, n80);
    m.c80 = 10 * std::log10 (std::max (e80, 1e-30) / std::max (eAll - e80, 1e-30));
    m.d50 = eAll > 0 ? e50 / eAll : 0;
    {   // early IACC: max normalised cross-correlation within +-1 ms over 0..80 ms
        const int lag = (int) (0.001 * sr); double el = 0, er2 = 0, best = 0;
        for (size_t i = 0; i < std::min (n80, L.size()); ++i) { el += (double) L[i] * L[i]; er2 += (double) R[i] * R[i]; }
        const double nrm = std::sqrt (el * er2);
        for (int d = -lag; d <= lag; ++d)
        {
            double s = 0;
            for (size_t i = 0; i < std::min (n80, L.size()); ++i) { const long j = (long) i + d; if (j < 0 || j >= (long) R.size()) continue; s += (double) L[i] * R[(size_t) j]; }
            best = std::max (best, std::abs (s));
        }
        m.iacc = nrm > 0 ? best / nrm : 0;
    }
    m.valid = true;
    return m;
}
}
