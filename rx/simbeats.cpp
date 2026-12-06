// simbeats: a synthetic FPV transmitter as the WCN3990 PHY debug capture would deliver it.
//   simbeats OUT.beats SECONDS [--pal|--ntsc] [--offset HZ] [--snr DB] [--dev SCALE] [--invert]
// Colour bars (kepyur's test-signal generator: MHz of deviation at 20 MS/s), upsampled to 120 MS/s, FM-modulated
// at OFFSET Hz from the LO, noise added, quantized to 10-bit I/Q and packed 3 samples per 16-byte beat
// (20-bit fields at lo bits 0, 40 and hi bits 20; each field I = bits 0-9, Q = bits 10-19, two's complement).
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "decoder_tests.h"

struct Yuv {
  double y, u, v;
};
// (as kepyur's decoder_tests.cpp: colour on the grey test picture, with a burst)
static Signal colour_video(const Tv &tv, double seconds, const std::function<Yuv(double)> &paint) {
  const double sub = 2 * M_PI * tv.sub_hz / kFs;
  const double burst = 0.5 * (kBlank - kTip);
  return video(seconds, on_the_grid, [&](Signal &s, int64_t line, double start) {
    const auto at = [&](double us) {
      return std::min(static_cast<int64_t>(s.d.size()), static_cast<int64_t>(std::llround(start + us * kUs)));
    };
    const double sw = tv.v_switch && line % 2 ? -1 : 1;
    const double swing = tv.v_switch ? sw * M_PI / 4 : 0;
    for (int64_t i = at(tv.burst0); i < at(tv.burst1); i++) s.d[i] += static_cast<float>(burst * std::cos(sub * i - swing));
    for (int64_t i = at(tv.pic0); i < at(tv.pic1); i++) {
      const Yuv c = paint((static_cast<double>(i) - start) / kUs);
      s.d[i] = static_cast<float>(c.y - c.u * std::cos(sub * i) + sw * c.v * std::sin(sub * i));
    }
  }, tv);
}

int main(int argc, char **argv) {
  if (argc < 3) { std::fprintf(stderr, "simbeats OUT SECONDS [--pal|--ntsc] [--offset HZ] [--snr DB] [--dev SCALE] [--invert]\n"); return 2; }
  const char *out = argv[1];
  const double secs = std::atof(argv[2]);
  const Tv *tv = &kPalTv;
  double offset = 0, snr = 30, dev = 1.5, amp = 300;
  bool invert = false;
  for (int i = 3; i < argc; i++) {
    std::string k = argv[i];
    if (k == "--pal") tv = &kPalTv;
    else if (k == "--ntsc") tv = &kNtscTv;
    else if (k == "--offset") offset = std::atof(argv[++i]);
    else if (k == "--snr") snr = std::atof(argv[++i]);
    else if (k == "--dev") dev = std::atof(argv[++i]);
    else if (k == "--amp") amp = std::atof(argv[++i]);
    else if (k == "--invert") invert = true;
  }
  // bars: white, yellow, cyan, green, magenta, red, blue, black (Y 0..1 scaled into the test levels)
  static const double R[] = {1, 1, 0, 0, 1, 1, 0, 0}, G[] = {1, 1, 1, 1, 0, 0, 0, 0}, B[] = {1, 0, 1, 0, 1, 0, 1, 0};
  const double pic0 = tv->pic0, w = (tv->pic1 - tv->pic0) / 8;
  const Signal s = colour_video(*tv, secs, [&](double us) {
    int b = static_cast<int>((us - pic0) / w);
    if (b < 0) b = 0;
    if (b > 7) b = 7;
    const double r = 0.75 * R[b], g = 0.75 * G[b], bl = 0.75 * B[b];
    const double y = 0.299 * r + 0.587 * g + 0.114 * bl, u = 0.492 * (bl - y), v = 0.877 * (r - y);
    const double span = 3.5;  // MHz from blank (0) to white
    return Yuv{0.3 + y * span, u * span, v * span};
  });
  // upsample x6 (linear), FM modulate, noise, quantize, pack
  const double fs = 120e6;
  const size_t n_in = s.d.size(), n = n_in * 6 / 3 * 3;
  std::vector<uint8_t> beats(n / 3 * 16);
  Noise nz{0x9e3779b97f4a7c15ULL};
  const double sd = amp / std::sqrt(2.0) * std::pow(10.0, -snr / 20);
  double ph = 0;
  uint32_t f[3];
  for (size_t i = 0; i < n; i++) {
    const double x = static_cast<double>(i) / 6;
    const size_t a = static_cast<size_t>(x);
    const double fr = x - a;
    const double d0 = s.d[std::min(a, n_in - 1)], d1 = s.d[std::min(a + 1, n_in - 1)];
    double mhz = (d0 + (d1 - d0) * fr) * dev;
    if (invert) mhz = -mhz;
    ph += 2 * M_PI * (mhz * 1e6 + offset) / fs;
    if (ph > M_PI) ph -= 2 * M_PI;
    if (ph < -M_PI) ph += 2 * M_PI;
    const auto [ni, nq] = nz.normal2(sd);
    int iv = static_cast<int>(std::lround(amp * std::cos(ph) + ni)), qv = static_cast<int>(std::lround(amp * std::sin(ph) + nq));
    iv = std::max(-512, std::min(511, iv));
    qv = std::max(-512, std::min(511, qv));
    f[i % 3] = (static_cast<uint32_t>(iv) & 0x3ff) | ((static_cast<uint32_t>(qv) & 0x3ff) << 10);
    if (i % 3 == 2) {
      // as the chip writes them: each u64 = three 20-bit fields + 4 spare bits (0); sample, tag, sample | tag, ...
      const uint64_t tag = 0x3f42;
      const uint64_t lo = f[0] | (tag << 20) | (static_cast<uint64_t>(f[1]) << 40);
      const uint64_t hi = tag | (static_cast<uint64_t>(f[2]) << 20) | (tag << 40);
      std::memcpy(&beats[(i / 3) * 16], &lo, 8);
      std::memcpy(&beats[(i / 3) * 16 + 8], &hi, 8);
    }
  }
  FILE *o = std::fopen(out, "wb");
  if (!o) { std::perror(out); return 1; }
  std::fwrite(beats.data(), 1, beats.size(), o);
  std::fclose(o);
  std::fprintf(stderr, "%s: %.3f s of %s bars, %zu beats (%.1f MB), offset %.0f Hz, snr %.0f dB\n", out, secs, tv->std.name,
               n / 3, beats.size() / 1e6, offset, snr);
  return 0;
}
