// tbc.h - time-base corrector for the chip's capture: puts back the samples the capture loses.
//
// The PHYDBG capture drops samples now and then (its FIFO overflows while the bus is busy: a few to ~140
// discriminator samples, several times per 65 ms run, plus the restart between runs). A drop moves everything
// after it earlier; the video decoder then sees the hsyncs jump, misses them for a few lines and re-phases its
// grid. This sits between the discriminator and the decoder: it follows the hsync grid, and when the syncs come
// early by r samples and the next one confirms the new grid, it puts r samples back where the line was cut
// (the sharpest one-sample spike between the two syncs: an FM phase break), filled with the signal of two lines
// before (same picture content, and in NTSC the same subcarrier phase, so the colour decoder does not stumble).
// Samples go out once no insertion can land before them: up to the last hsync on the grid (~1 line of delay).
#pragma once
#include <cmath>
#include <cstdint>
#include <algorithm>
#include <deque>
#include <vector>

struct Tbc {
  // settings (discriminator samples)
  double tol = 1.0;       // an hsync this close to the grid is on it (edge jitter ~0.2 rms)
  double alpha = 0.2, beta = 0.005;  // grid phase / period tracking gains
  double max_drop = 320;  // larger early jumps are not a drop (half-line pulses in vertical blanking: ~L/2)
  int smooth = 12;        // moving average for the edge finder (0.6 us at 20 MS/s)
  int patch = 7;          // samples each side of a phase break bridged over

  // counters
  uint64_t inserted = 0, drops = 0, out_n = 0;

  void process(const float *x, size_t n, std::vector<float> &out, float tip, float blank, double line_samples) {
    out.clear();
    if (line_samples > 100) L0 = line_samples;
    if (L <= 0) L = L0;
    const bool levels = std::fabs(tip - blank) > 0.3f;
    if (!levels) { have = false; pend = false; }
    thr = 0.5f * (tip + blank);
    pol = tip < blank ? 1.f : -1.f;
    out.reserve(n + 4096);
    const float inv = 1.f / smooth;
    for (size_t i = 0; i < n; i++) {
      ring[I & RM] = x[i];
      // smoothed value (moving average over the ring)
      acc += x[i];
      if (I >= static_cast<uint64_t>(smooth)) acc -= ring[(I - smooth) & RM];
      const double idx = static_cast<double>(I) - 0.5 * (smooth - 1);  // the average's centre
      const float v = levels ? (acc * inv - thr) * pol : 1.f;           // < 0: in a sync pulse
      if (v < 0 && pv >= 0) fall = idx - 1 + pv / (pv - v);
      if (v >= 0 && pv < 0 && fall > 0) {
        const double w = idx - 1 + pv / (pv - v) - fall;
        if (w > 30) edge(fall);
        fall = -1;
      }
      pv = v;
      I++;
    }
    if (have && static_cast<double>(I) - phi > 8 * L) { have = false; pend = false; }  // syncs gone
    if (I - B0 > RB - 8192) release(static_cast<int64_t>(I - (RB - 8192)), out);  // never let the ring overrun
    // release: up to the last hsync on the grid (no insertion can land before it); without a grid, all but a little
    double safe = have ? phi - 4 : static_cast<double>(I) - 64;
    if (pend) safe = std::min(safe, pend_phi - 4);
    release(static_cast<int64_t>(safe), out);
    out_n += out.size();
  }

 private:
  double L0 = 1271.1, L = 0;
  float thr = 0, pol = 1, pv = 1;
  double acc = 0;
  double fall = -1;
  uint64_t I = 0;              // input samples seen
  static constexpr uint64_t RB = 1u << 15, RM = RB - 1;
  float ring[RB] = {};         // the input; samples not yet released are I-B0 .. I-1 (index & RM)
  uint64_t B0 = 0;
  struct Ins { uint64_t at; int n; double frac; };  // frac: the fractional delay from here on
  std::deque<Ins> ins;         // insertions not yet released (input index: before sample 'at')
  static constexpr size_t OH = 8192;  // output history (> 2 lines)
  float oh[OH] = {};
  size_t oh_n = 0;
  double frac = 0;              // fractional delay decided so far (0..1 sample)
  double frac_out = 0;          // ... and the one the output stage applies now
  float taps[8] = {0, 0, 0, 1, 0, 0, 0, 0};
  float fd[8] = {};             // fractional-delay filter input history (ring)
  unsigned fdp = 0;
  bool have = false;
  double phi = 0, last_edge = -1e18;
  bool pend = false;
  double pend_e = 0, pend_r = 0, pend_phi = 0, pend_n = 0;
  int misses = 0;

  float at(uint64_t i) const { return ring[i & RM]; }

  // fractional delay: 8-tap windowed sinc, a fixed 3-sample delay plus frac_out (0..1)
  void set_frac(double f) {
    frac_out = f;
    double sum = 0;
    for (int t = 0; t < 8; t++) {
      const double x = t - 3 - f;  // tap t takes input (newest - 7 + t) ... centred on 3 + f samples back
      const double sinc = std::fabs(x) < 1e-9 ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
      const double win = 0.5 + 0.5 * std::cos(M_PI * x / 4.5);
      taps[t] = static_cast<float>(sinc * win);
      sum += taps[t];
    }
    for (float &t : taps) t = static_cast<float>(t / sum);
  }
  void emit(float v, std::vector<float> &out) {
    fdp = (fdp + 1) & 7;
    fd[fdp] = v;
    float y = 0;
    for (unsigned d = 0; d < 8; d++) y += taps[d] * fd[(fdp - d) & 7];  // delay d
    out.push_back(y);
  }

  // The grid: phi = where the last line started, smoothed over lines (edge jitter ~0.2 samples rms, the grid's
  // ~0.06), L = line period. An edge within tol of the grid moves it a little; one early by more is a candidate
  // drop, confirmed when the next edge is early by the same amount.
  void edge(double e) {
    if (!have) {
      const double d = e - last_edge;
      if (std::fabs(d - L0) < 3) { have = true; phi = e; L = L0; misses = 0; pend = false; }
      last_edge = e;
      return;
    }
    const double n = std::round((e - phi) / L);
    if (n < 1) return;
    const double r = e - phi - n * L;
    if (pend) {
      if (n > pend_n && std::fabs(r - pend_r) <= tol && r < -tol) {  // the samples were lost before pend_e
        const double drop = -0.5 * (pend_r + r);
        const double tot = frac + drop;
        const int k = static_cast<int>(std::floor(tot));
        const double nfrac = tot - k;
        const uint64_t a = static_cast<uint64_t>(std::max(0.0, pend_phi)) + 20, b = static_cast<uint64_t>(pend_e) - 8;
        uint64_t where = b;
        float best = 0;
        if (a >= B0 + 1 && b < I - 1)
          for (uint64_t j = a; j < b; j++) {
            const float s = std::fabs(at(j) - 0.5f * (at(j - 1) + at(j + 1)));
            if (s > best) { best = s; where = j; }
          }
        if (where < B0 + 1) where = B0 + 1;
        // the phase break's click (spread by the demod's half-band filter over ~+-6 samples): bridge it
        if (where >= B0 + patch + 1 && where + patch + 1 < I) {
          const float u = at(where - patch - 1), v = at(where + patch + 1);
          for (int j = -patch; j <= patch; j++)
            ring[(where + j) & RM] = u + (v - u) * (j + patch + 1) / (2.f * patch + 2);
        }
        ins.push_back({where, k, nfrac});
        frac = nfrac;
        drops++;
        const double res = r + drop;  // vs the moved grid
        phi = phi + n * L - drop + alpha * res;
        pend = false; misses = 0;
        return;
      }
      if (e - pend_e > 2.5 * L || std::fabs(r) <= tol) pend = false;  // the early edge was a bad one
    }
    if (std::fabs(r) <= tol) {
      phi += n * L + alpha * r;
      if (n <= 2) { L += beta * r / n; if (std::fabs(L - L0) > 3) L = L0; }
      misses = 0;
      return;
    }
    if (r < -tol && r > -max_drop && n <= 8) { pend = true; pend_e = e; pend_r = r; pend_n = n; pend_phi = phi; return; }
    if (++misses > 40) { have = false; pend = false; last_edge = e; }  // lost the grid: start again
  }

  void release(int64_t upto, std::vector<float> &out) {
    if (upto <= static_cast<int64_t>(B0)) return;
    const uint64_t end = std::min<uint64_t>(static_cast<uint64_t>(upto), I);
    while (B0 < end) {
      if (!ins.empty() && ins.front().at <= B0) {
        const size_t back = static_cast<size_t>(std::lround(2 * L));
        for (int j = 0; j < ins.front().n; j++) {
          const float v = oh_n >= back ? oh[(oh_n - back) & (OH - 1)] : at(B0);
          oh[oh_n & (OH - 1)] = v;
          oh_n++;
          emit(v, out);
        }
        inserted += ins.front().n;
        set_frac(ins.front().frac);
        ins.pop_front();
        continue;
      }
      const float v = at(B0);
      oh[oh_n & (OH - 1)] = v;
      oh_n++;
      emit(v, out);
      B0++;
    }
  }
};
