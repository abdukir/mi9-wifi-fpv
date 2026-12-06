// fpvrx - analog FPV video receiver on the Xiaomi Mi 9's own WCN3990 (PHY debug I/Q stream via wcss.ko)
//
//   fpvrx [options]
//     --file F.beats       play a capture/simulation file instead of the chip (real-time paced unless --fast)
//     --fast               (file) as fast as possible
//     --shift HZ|auto      carrier offset from the LO (Hz) to bring to 0. auto (default): measured from the stream
//     --std auto|pal|ntsc
//     --serve PORT         TCP frame server on all interfaces (default 5800; 0: off). Protocol: per picture a 16-byte
//                          header "FPV1", u32 width, u32 height, u32 seq, then width*height RGBA bytes
//     --raw                serve bare RGBA frames without headers (for: ffplay -f rawvideo -pixel_format rgba
//                          -video_size 720x576 tcp://127.0.0.1:5800)
//     --frames F N         write the first N pictures after lock (RGBA, header as above) to F
//     --rec F SECS         record SECS of 40 MS/s complex int16 (I,Q) to F (taken in RAM, written at the end)
//     --secs S             stop after S seconds
//     --woven              woven frames instead of line-doubled fields
//     --comb               comb filter (sharper colour on still pictures, more latency)
//     --no-strips          send whole pictures only (default: 32-row strips as soon as decoded, lowest latency)
//     --quiet
// Threads: capture (busy-polls the ring, unpacks 3 samples a beat and sums them: 120 -> 40 MS/s), trigger
// (re-arms the capture before it runs out), demod and decode (kepyur's FrontEnd halves), frame server.
#include <atomic>
#include <cmath>
#include <complex>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <sched.h>
#include <sys/socket.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <unistd.h>

#include "video.h"
#include "tbc.h"
#ifdef __aarch64__
#include "../kmod/wcss/wstream.h"
#else
#include <time.h>
static inline double ws_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
#endif

using cf = std::complex<float>;

static std::atomic<bool> g_stop{false};

template <class T> struct Spsc {
  std::vector<T> b;
  size_t mask;
  alignas(64) std::atomic<size_t> w{0};
  alignas(64) std::atomic<size_t> r{0};
  explicit Spsc(size_t n_pow2) : b(n_pow2), mask(n_pow2 - 1) {}
  size_t push(const T *p, size_t n) {
    const size_t wr = w.load(std::memory_order_relaxed), rd = r.load(std::memory_order_acquire);
    const size_t fr = b.size() - (wr - rd);
    if (n > fr) n = fr;
    for (size_t i = 0; i < n; i++) b[(wr + i) & mask] = p[i];
    w.store(wr + n, std::memory_order_release);
    return n;
  }
  size_t pop(T *p, size_t n) {
    const size_t rd = r.load(std::memory_order_relaxed), wr = w.load(std::memory_order_acquire);
    if (n > wr - rd) n = wr - rd;
    for (size_t i = 0; i < n; i++) p[i] = b[(rd + i) & mask];
    r.store(rd + n, std::memory_order_release);
    return n;
  }
  size_t size() const { return w.load(std::memory_order_acquire) - r.load(std::memory_order_acquire); }
};

static void pin(int cpu) {
  cpu_set_t s;
  CPU_ZERO(&s);
  CPU_SET(cpu, &s);
  sched_setaffinity(0, sizeof s, &s);
}
// Priority for the pipeline threads: the viewer app (GL, ~0.6 core) otherwise shares their big cores and the
// latency goes from ~0.6 ms to 2-3 ms (peaks 20+). Not SCHED_FIFO: busy ~70%, they would starve the kernel's
// per-CPU workers on those cores, and the Wi-Fi command path the re-trigger needs (runouts, broken capture).
// A strong nice value gives them most of the core and leaves the kernel its turn.
static void boost(int nice) { setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), nice); }

// ---------------------------------------------------------------- beats -> 40 MS/s
static inline int sx10(uint32_t v) { return static_cast<int>(v << 22) >> 22; }
// One beat = two 64-bit words, each three 20-bit fields (+4 spare bits): lo = f0 f1 f2, hi = f3 f4 f5. The stream
// alternates sample, tag, sample, ... so a beat is either S T S | T S T (phase 0: samples f0 f2 f4) or, when a
// capture started a field later, T S T | S T S (phase 1: samples f1 f3 f5). Tags are status words that mostly end
// in 0x42; the phase is taken per block from which fields look like tags.
static std::atomic<uint64_t> g_phase1_blocks{0};
static inline int beats_phase(const uint8_t *p, size_t nbeats) {
  // tags hold still from beat to beat, samples do not: whichever of f0 / f1 repeats more is the tag
  const uint64_t *q = reinterpret_cast<const uint64_t *>(p);
  int c0 = 0, c1 = 0;
  for (size_t i = 0; i + 1 < nbeats; i += 4) {
    const uint64_t a = q[2 * i], b = q[2 * i + 2];
    c0 += ((a ^ b) & 0xfffff) == 0;
    c1 += (((a ^ b) >> 20) & 0xfffff) == 0;
  }
  return c0 > c1;
}
// beats -> the sum of their 3 samples (boxcar /3: 120 -> 40 MS/s), scaled to about +-1
// Unpacking. Each u64 of a beat holds three 20-bit fields (+4 spare bits): sample tag sample, or tag sample tag;
// the halves alternate, so a beat is 3 samples at 120 MS/s. The capture drops fields now and then (its FIFO
// overflows), so the pattern can shift anywhere, also mid-beat; and the tag's value changes now and then (AGC
// state?). So each u64 is read on its own, following the tag (see below). The samples go into one 120 MS/s stream, summed in threes (boxcar /3 ->
// 40 MS/s, scaled to about +-1): a lost field shortens the stream by what was lost and nothing else.
static uint32_t g_last_tag = 0;
static int g_acc_n = 0, g_acc_i = 0, g_acc_q = 0;
static std::atomic<uint64_t> g_cut_beats{0};
// --unpack-beat: the older way, for comparison: one output per beat, phase from the beat's three equal tags, a beat
// with neither pattern carried on from the last two outputs
static bool g_unpack_beat = false;
static int g_beat_phase = 0;
static cf g_last1(0, 0), g_last2(0, 0);
static inline size_t beats_to_cf_beat(const uint8_t *p, size_t nbeats, cf *out) {
  const uint64_t *q = reinterpret_cast<const uint64_t *>(p);
  constexpr float k = 1.0f / (3 * 512);
  int ph = g_beat_phase;
  for (size_t i = 0; i < nbeats; i++) {
    const uint64_t lo = q[2 * i], hi = q[2 * i + 1];
    const uint32_t f0 = lo & 0xfffff, f1 = (lo >> 20) & 0xfffff, f2 = (lo >> 40) & 0xfffff;
    const uint32_t f3 = hi & 0xfffff, f4 = (hi >> 20) & 0xfffff, f5 = (hi >> 40) & 0xfffff;
    const bool A = f0 == f2 && f2 == f4, B = f1 == f3 && f3 == f5;
    if (A != B) ph = A;
    const uint32_t a = ph ? f1 : f0, b = ph ? f3 : f2, c = ph ? f5 : f4;
    cf y((sx10(a) + sx10(b) + sx10(c)) * k, (sx10(a >> 10) + sx10(b >> 10) + sx10(c >> 10)) * k);
    if (!A && !B) {
      const float m1 = std::abs(g_last1), m2 = std::abs(g_last2);
      y = m1 > 0 && m2 > 0 ? g_last1 * (g_last1 / g_last2) * (m2 / m1) : g_last1;
      g_cut_beats++;
    }
    out[i] = y;
    g_last2 = g_last1;
    g_last1 = y;
  }
  g_beat_phase = ph;
  return nbeats;
}
static inline size_t beats_to_cf(const uint8_t *p, size_t nbeats, cf *out) {
  if (g_unpack_beat) return beats_to_cf_beat(p, nbeats, out);
  const uint64_t *q = reinterpret_cast<const uint64_t *>(p);
  constexpr float k = 1.0f / (3 * 512);
  size_t o = 0;
  uint32_t tag = g_last_tag;
  int an = g_acc_n, ai = g_acc_i, aq = g_acc_q;
  uint64_t odd = 0;
  auto add = [&](uint32_t v) {
    ai += sx10(v);
    aq += sx10(v >> 10);
    if (++an == 3) { out[o++] = cf(ai * k, aq * k); an = ai = aq = 0; }
  };
  for (size_t i = 0; i < nbeats; i++) {
    int ns = 0;
    for (int h = 0; h < 2; h++) {
      const uint64_t w = q[2 * i + h];
      const uint32_t f0 = w & 0xfffff, f1 = (w >> 20) & 0xfffff, f2 = (w >> 40) & 0xfffff;
      // the tag goes on: s-t-s when the middle is the tag; else t-s-t when the outer ones match (or the first is
      // the tag and the last a new one); else s-t-s with a new tag
      const bool tst = f1 != tag && (f0 == f2 || f0 == tag);
      if (tst) { add(f1); tag = f2; ns += 1; }
      else { add(f0); add(f2); tag = f1; ns += 2; }
    }
    odd += ns != 3;
  }
  g_last_tag = tag;
  g_acc_n = an; g_acc_i = ai; g_acc_q = aq;
  g_cut_beats += odd;
  return o;
}

// ---------------------------------------------------------------- shared state
struct Stats {
  std::atomic<uint64_t> samples{0}, restarts{0}, runouts{0}, dropped{0}, kicks{0};
  std::atomic<float> power{0};
};
static Stats g_st;
static Spsc<cf> *g_iq;           // capture -> demod
static Spsc<float> *g_disc;      // demod -> decode

// restarts: where in the sample stream each one is (recorded next to --rec as <file>.marks), and padding
static std::vector<uint64_t> g_marks;
static std::atomic<uint64_t> g_delivered{0};
static int g_pad = 0;  // --pad N: samples (40 MS/s) to put in for the time a restart loses
static uint64_t g_salvaged = 0;

// --rawrec F SECS: the beats as the chip wrote them (16 B per 40 MS/s sample), marks in F.marks (beat index)
static std::vector<uint8_t> g_raw;
static size_t g_raw_have = 0;
static void raw_put(const uint8_t *p, size_t bytes) {
  if (g_raw_have >= g_raw.size()) return;
  const size_t n = std::min(bytes, g_raw.size() - g_raw_have);
  std::memcpy(g_raw.data() + g_raw_have, p, n);
  g_raw_have += n;
}

// recording
static std::vector<int16_t> g_rec;
static size_t g_rec_want = 0;
static std::atomic<size_t> g_rec_have{0};

// sample clock for latency: after each block, (samples pushed so far, steady time it was taken)
struct Stamp { uint64_t n; double t; };
static Stamp g_stamps[4096];
static std::atomic<uint64_t> g_nstamps{0};
static uint64_t g_pushed = 0;
static double stamp_time(uint64_t idx) {  // when input sample idx was taken (0: not known)
  const uint64_t k = g_nstamps.load(std::memory_order_acquire);
  for (uint64_t j = k; j > 0 && j + 4096 > k + 8; j--) {
    const Stamp &a = g_stamps[(j - 1) % 4096];
    if (a.n < idx) return j < k ? g_stamps[j % 4096].t : a.t;
  }
  return 0;
}
static std::atomic<double> g_lat_sum{0}, g_lat_max{0};
static std::atomic<uint64_t> g_tbc_ins{0}, g_tbc_drops{0};
static bool use_tbc = true;
static std::atomic<uint64_t> g_lat_n{0};

// what to put in for a restart's lost samples: zeros by default; --pad-copy repeats the stream from two NTSC
// lines back instead, phase-continued
static bool g_pad_copy = false;
static std::vector<cf> g_hist(1 << 16);
static size_t g_hist_pos = 0;
static void hist_put(const cf *x, size_t n) {
  for (size_t i = 0; i < n; i++) { g_hist[g_hist_pos] = x[i]; g_hist_pos = (g_hist_pos + 1) & (g_hist.size() - 1); }
}
static void make_pad(std::vector<cf> &pad, int n) {
  pad.assign(n, cf(0, 0));
  if (!g_pad_copy) return;
  const size_t P = 5084, H = g_hist.size();
  const cf last = g_hist[(g_hist_pos + H - 1) & (H - 1)];
  const cf first = g_hist[(g_hist_pos + H - P - 1) & (H - 1)];
  cf r(1, 0);
  if (std::abs(first) > 0 && std::abs(last) > 0) { r = last / first; r /= std::abs(r); }
  for (int i = 0; i < n; i++) pad[i] = g_hist[(g_hist_pos + H - P + (i % P)) & (H - 1)] * r;
}

static void deliver(const cf *x, size_t n) {
  float pw = 0;
  for (size_t i = 0; i < n; i += 64) pw += std::norm(x[i]);
  g_st.power.store(pw / ((n + 63) / 64), std::memory_order_relaxed);
  if (g_rec_want) {
    size_t h = g_rec_have.load(std::memory_order_relaxed);
    for (size_t i = 0; i < n && h < g_rec_want; i++, h++) {
      g_rec[2 * h] = static_cast<int16_t>(std::lround(x[i].real() * 3 * 512 * 16));
      g_rec[2 * h + 1] = static_cast<int16_t>(std::lround(x[i].imag() * 3 * 512 * 16));
    }
    g_rec_have.store(h, std::memory_order_relaxed);
  }
  g_delivered += n;
  if (g_pad_copy) hist_put(x, n);
  const size_t m = g_iq->push(x, n);
  if (m < n) g_st.dropped += n - m;
  g_st.samples += n;
  g_pushed += m;
  const uint64_t k = g_nstamps.load(std::memory_order_relaxed);
  g_stamps[k % 4096] = {g_pushed, ws_now()};
  g_nstamps.store(k + 1, std::memory_order_release);
}

// ---------------------------------------------------------------- tuning
// The chip tunes only to Wi-Fi channel centres (20 MHz channels; with country GB: 5180-5320, 5500-5720,
// 5745-5865). An FPV channel is received on the nearest centre, the rest is a digital shift (passband about
// +-10.8 MHz; the FM signal needs ~+-4 of it, so offsets up to ~6 MHz are good, ~8 marginal).
// TUNE requests come from a client ("TUNE 5800\n" on the frame socket) or --freq; the trigger thread does it
// (restore table 3, iw set freq, settle) and remembers the frequency in fpv.freq for restarts and relink.sh.
static const char *kFreqFile = "/data/local/tmp/fpv.freq";
static std::atomic<int> g_tune_req{0};     // FPV MHz wanted (0: nothing pending)
static std::atomic<int> g_fpv_mhz{0}, g_centre_mhz{0};
static std::atomic<double> g_nominal_shift{NAN};  // Hz, the shift the tuning implies (NaN: unknown)
static std::atomic<bool> g_shift_req{false};      // demod: take g_nominal_shift now
static int pick_centre(int mhz) {
  static const int lo[] = {5180, 5500, 5745}, hi[] = {5320, 5720, 5865};
  int best = 5745;
  for (int b = 0; b < 3; b++)
    for (int c = lo[b]; c <= hi[b]; c += 20)
      if (std::abs(mhz - c) < std::abs(mhz - best)) best = c;
  return best;
}
// The channel the chip is on: mon.sh / relink.sh tune to fpv.freq's centre (default 5745), so take it from there.
// (Setting the channel the vdev is already on fails with -110: never do that.)
static void read_freq_file() {
  int f = 0, c = 0;
  if (FILE *fp = std::fopen(kFreqFile, "r")) {
    if (std::fscanf(fp, "%d %d", &f, &c) != 2) f = c = 0;
    std::fclose(fp);
  }
  if (c < 4900 || c > 6000 || f < 4900 || f > 6000) { g_centre_mhz = 5745; return; }
  g_fpv_mhz = f;
  g_centre_mhz = c;
  g_nominal_shift = (f - c) * 1e6;
  g_shift_req = true;
}

// ---------------------------------------------------------------- live source (the chip)
#ifdef __aarch64__
static ws_t W;
static std::atomic<double> g_bstart{0};
static std::atomic<int> g_bseq{0};

static std::atomic<double> g_last_data{0};
static std::atomic<uint64_t> g_relinks{0};
// WCSS registers (CE7 for the injection) may only be touched while the WLAN firmware is up: with wlan0 down the
// subsystem is powered off and an MMIO access resets the whole SoC. Ready = wlan0 up and in monitor mode
// (ARPHRD_IEEE80211_RADIOTAP), for at least 3 s.
static bool wlan_ready() {
  unsigned flags = 0, type = 0;
  FILE *f = std::fopen("/sys/class/net/wlan0/flags", "r");
  if (!f) return false;
  if (std::fscanf(f, "%x", &flags) != 1) flags = 0;
  std::fclose(f);
  f = std::fopen("/sys/class/net/wlan0/type", "r");
  if (!f) return false;
  if (std::fscanf(f, "%u", &type) != 1) type = 0;
  std::fclose(f);
  return (flags & 1) && type == 803;
}

static void trigger_thread(double after_s) {
  pin(1);
  int seen = -1;
  double t_last = 0, ready_since = 0, relinked = 0, t_check = 0, not_ready_since = 0;
  bool ready = false;
  double settle = 3.0;  // after the interface comes up (a retune needs less)
  while (!g_stop) {
    const int s = g_bseq.load();
    const double t = ws_now(), bs = g_bstart.load();
    if (const int want = g_tune_req.load(); want && wlan_ready()) {
      g_tune_req = 0;
      const int c = pick_centre(want);
      if (want != g_fpv_mhz.load()) {
        bool ok = true;
        if (c != g_centre_mhz.load()) {
          std::fprintf(stderr, "tune: %d MHz on the %d MHz channel (offset %+d MHz)\n", want, c, want - c);
          ws_restore_table3(&W);  // the vdev start must find the firmware's own table 3
          char cmd[96];
          std::snprintf(cmd, sizeof cmd, "iw dev wlan0 set freq %d >/dev/null 2>&1", c);
          ok = std::system(cmd) == 0;
          if (!ok) std::fprintf(stderr, "tune: iw set freq %d failed, staying on %d\n", c, g_centre_mhz.load());
          ready = false;  // re-arm after a short settle
          t_check = 0;
          settle = 0.5;
          relinked = ws_now();  // no "stuck" relink right after
        } else {
          std::fprintf(stderr, "tune: %d MHz, same channel (%d MHz), offset %+d MHz\n", want, c, want - c);
        }
        if (ok) {
          if (FILE *fp = std::fopen(kFreqFile, "w")) { std::fprintf(fp, "%d %d\n", want, c); std::fclose(fp); }
          g_fpv_mhz = want;
          g_centre_mhz = c;
          g_nominal_shift = (want - c) * 1e6;
          g_shift_req = true;
        }
        continue;
      }
    }
    if (t - t_check > 0.05) {  // check the interface every 50 ms
      t_check = t;
      const bool r = wlan_ready();
      if (r && !ready) ready_since = t;
      if (!r) settle = 3.0;
      if (!r && (ready || not_ready_since == 0)) not_ready_since = t;
      if (!r && ready) std::fprintf(stderr, "wlan0 not up / not in monitor mode: capture paused\n");
      ready = r;
    }
    // relink when the interface has been unusable for 5 s, or usable (and armed) without data for 2 s
    const bool stuck = ready ? t - std::max(g_last_data.load(), ready_since + settle) > 2.0 : t - not_ready_since > 5.0;
    if (stuck && t - relinked > 10) {
      // no data for 2 s (interface down, firmware restart): wlan0 down/up and retune, as after a reboot
      std::fprintf(stderr, "no data: relinking wlan0\n");
      g_relinks++;
      if (wlan_ready()) ws_restore_table3(&W);  // else the vdev start that follows makes the firmware assert
      if (std::system("sh /data/local/tmp/relink.sh >/dev/null 2>&1")) {}
      relinked = ws_now();
      ready = false;
      not_ready_since = relinked;
      t_check = 0;
      continue;
    }
    if (!ready || t - ready_since < settle) { usleep(5000); continue; }
    if ((s != seen && t >= bs + after_s) || (t - t_last > 0.25 && t - bs > 0.25)) {
      if (s == seen) g_st.kicks++;
      seen = s;
      if (!ws_inject(&W)) ws_set_rxmask(&W, 3);
      t_last = ws_now();
      continue;
    }
    usleep(300);
  }
}

static void capture_live(double secs) {
  pin(7);
  sched_param sp{};
  sp.sched_priority = 50;
  sched_setscheduler(0, SCHED_FIFO, &sp);
  ws_arm_all(&W);
  g_bstart = ws_now() - 1;
  g_last_data = ws_now();
  std::thread trig(trigger_thread, 0.015);
  std::vector<cf> buf(WS_BLK / 16 * 2);  // a beat can give up to 4/3 samples
  const double t0 = ws_now();
  double last = 0;
  unsigned k = 0;
  bool in_burst = false;
  while (!g_stop && (secs <= 0 || ws_now() - t0 < secs)) {
    const double t = ws_now();
    if (ws_done(&W, k)) {
      if (!in_burst) { in_burst = true; g_bseq++; g_bstart = t; }
      const size_t m = beats_to_cf(ws_block(&W, k), WS_BLK / 16, buf.data());
      if (g_raw.size()) raw_put(ws_block(&W, k), WS_BLK);
      g_last_data.store(t, std::memory_order_relaxed);
      ws_arm(&W, k);
      deliver(buf.data(), m);
      k = (k + 1) % WS_NBLK;
      last = t;
      continue;
    }
    if (in_burst && k != 0 && ws_done(&W, 0) && t - last > 0.0003) {
      // the capture restarted at the ring start: keep what it wrote of block k before it stopped (the new run
      // reaches block k only k * 102 us later), then pad for the time between the runs
      if (k >= 4) {
        const uint32_t got = ws_written(&W, k);
        if (got >= 1024) {
          const size_t m = beats_to_cf(ws_block(&W, k), got / 16, buf.data());
          raw_put(ws_block(&W, k), got);
          deliver(buf.data(), m);
          g_salvaged += m;
        }
      }
      if ((g_rec_want && g_rec_have.load() < g_rec_want) || (g_raw.size() && g_raw_have < g_raw.size()))
        g_marks.push_back(g_delivered.load());
      if (g_pad > 0) {
        static std::vector<cf> pad;
        make_pad(pad, g_pad);
        deliver(pad.data(), pad.size());
      }
      for (unsigned j = k; j < WS_NBLK; j++) ws_arm(&W, j);
      k = 0;
      g_st.restarts++;
      g_bseq++;
      g_bstart = t;
      continue;
    }
    if (in_burst && t - last > 0.005) {
      in_burst = false;
      k = 0;
      ws_arm_all(&W);
      g_st.runouts++;
    }
    {  // nothing ready: a block takes 102 us to fill and the ring holds 26 ms, so a short nap costs nothing
      timespec ts{0, 40000};
      nanosleep(&ts, nullptr);
    }
  }
  g_stop = true;
  trig.join();
  // leave the firmware's table as it was, so a later relink / channel change works
  if (wlan_ready()) {
    usleep(50000);
    ws_restore_table3(&W);
    std::fprintf(stderr, "table 3 restored\n");
  }
}
#endif

// ---------------------------------------------------------------- file source
static int g_gap_beats = 0;
static bool g_loop = false;  // --loop: play the file over and over  // --gaps: drop this many beats every 60 ms (the live stream's restarts)
static void capture_file(const char *fn, bool fast, double secs) {
  FILE *f = std::fopen(fn, "rb");
  if (!f) { std::perror(fn); g_stop = true; return; }
  std::vector<uint8_t> raw(65536);
  std::vector<cf> buf(8192);
  const double t0 = ws_now();
  uint64_t n = 0;
  const size_t L = std::strlen(fn);
  const bool cs16 = L > 5 && !std::strcmp(fn + L - 5, ".cs16");  // fpvrx --rec output: I,Q int16 (x16) at 40 MS/s
  const size_t unit = cs16 ? 4 : 16;
  while (!g_stop) {
    size_t got = std::fread(raw.data(), unit, 4096, f);
    if (!got && g_loop) { std::rewind(f); got = std::fread(raw.data(), unit, 4096, f); }
    if (!got) break;
    if (g_gap_beats && (n / 4096) % 586 == 585) {  // every ~60 ms
      std::fseek(f, static_cast<long>(g_gap_beats) * unit, SEEK_CUR);
      g_st.restarts++;
    }
    if (cs16) {
      const int16_t *v = reinterpret_cast<const int16_t *>(raw.data());
      constexpr float k = 1.0f / (16 * 3 * 512);
      for (size_t i = 0; i < got; i++) buf[i] = cf(v[2 * i] * k, v[2 * i + 1] * k);
    } else {
      got = beats_to_cf(raw.data(), got, buf.data());
    }
    if (fast)
      while (!g_stop && g_iq->b.size() - g_iq->size() < got) usleep(200);
    deliver(buf.data(), got);
    n += got;
    if (!fast) {
      const double due = t0 + n / 40e6;
      while (ws_now() < due) usleep(100);
    }
    if (secs > 0 && ws_now() - t0 > secs) break;
  }
  std::fclose(f);
  // let the pipeline drain
  for (int i = 0; i < 200 && (g_iq->size() || g_disc->size()); i++) usleep(5000);
  g_stop = true;
}

// ---------------------------------------------------------------- frames out
// The picture as last drawn. With strips (default), the decoder hands over 32-row strips as they are decoded and
// each row carries the stamp of its last update, so a client can send just the rows that changed: the viewer paints
// them at once (a rolling picture, as on a CRT) instead of waiting for the field to end.
// A priority-inheritance mutex: the sender (normal priority) holds g_fb's lock while it copies rows; preempted
// there by the viewer app, it would stall the real-time decode thread (2-3 ms mean, 20+ ms peaks). With PI the
// holder runs at the waiter's priority until it lets go.
struct PiMutex {
  pthread_mutex_t m;
  PiMutex() {
    pthread_mutexattr_t a;
    pthread_mutexattr_init(&a);
    pthread_mutexattr_setprotocol(&a, PTHREAD_PRIO_INHERIT);
    pthread_mutex_init(&m, &a);
    pthread_mutexattr_destroy(&a);
  }
  void lock() { pthread_mutex_lock(&m); }
  void unlock() { pthread_mutex_unlock(&m); }
};
struct FrameBox {
  PiMutex m;
  std::vector<uint8_t> px;
  std::vector<uint64_t> stamp;
  int w = 0, h = 0;
  uint64_t seq = 0, stamp_now = 0;
};
static FrameBox g_fb;
static FILE *g_frames_f = nullptr;
static int g_frames_left = 0;
static bool g_strips = true;
static std::mutex g_status_m;
static std::string g_status;  // one line, refreshed every second, sent to clients as "FPVS" len text

static void put_frame(const kp::Frame &f) {
  if (!g_strips && !f.finished()) return;
  if (f.times.t_last > 0) {  // how old the newest line of this strip/picture is now
    const double lat = ws_now() - f.times.t_last;
    g_lat_sum = g_lat_sum + lat;
    g_lat_n++;
    if (lat > g_lat_max) g_lat_max = lat;
  }
  std::lock_guard<PiMutex> l(g_fb.m);
  if (g_fb.w != f.width || g_fb.h != f.height) {
    g_fb.w = f.width;
    g_fb.h = f.height;
    g_fb.px.assign(static_cast<size_t>(f.width) * f.height * 4, 0);
    g_fb.stamp.assign(f.height, 0);
  }
  const int y0 = g_strips ? std::max(0, f.y0) : 0, y1 = g_strips ? std::min(f.height, f.y1) : f.height;
  const size_t row = static_cast<size_t>(f.width);
  g_fb.stamp_now++;
  for (int y = y0; y < y1; y++) {
    const uint32_t *s = reinterpret_cast<const uint32_t *>(f.data) + y * row;
    uint32_t *d = reinterpret_cast<uint32_t *>(g_fb.px.data()) + y * row;
    for (size_t x = 0; x < row; x++) d[x] = s[x] | 0xff000000u;
    g_fb.stamp[y] = g_fb.stamp_now;
  }
  if (!f.finished()) return;
  g_fb.seq++;
  if (g_frames_f && g_frames_left > 0) {
    const uint32_t hd[4] = {0x31565046u, static_cast<uint32_t>(f.width), static_cast<uint32_t>(f.height), static_cast<uint32_t>(g_fb.seq)};
    std::fwrite(hd, 4, 4, g_frames_f);
    std::fwrite(g_fb.px.data(), 1, g_fb.px.size(), g_frames_f);
    if (--g_frames_left == 0) { std::fclose(g_frames_f); g_frames_f = nullptr; }
  }
}

static bool send_all(int c, const void *p, size_t n) {
  const uint8_t *b = static_cast<const uint8_t *>(p);
  while (n) {
    const ssize_t r = send(c, b, n, MSG_NOSIGNAL);
    if (r <= 0) return false;
    b += r;
    n -= r;
  }
  return true;
}

// one client. raw: whole finished pictures, bare RGBA. Otherwise messages:
//   "FPV1" w h seq            (w = 0: no signal)                      16 bytes
//   "FPV2" w h seq y0 y1 + rows y0..y1-1 of RGBA                    24 bytes + rows
//   "FPVS" len 0 0 + len bytes of status text                         16 bytes + text
// commands from a client, one per line: "TUNE <MHz>"
static void client_commands(int c, std::string &in) {
  char b[256];
  for (;;) {
    const ssize_t n = recv(c, b, sizeof b, MSG_DONTWAIT);
    if (n <= 0) break;
    in.append(b, static_cast<size_t>(n));
    if (in.size() > 4096) in.clear();
  }
  for (size_t e; (e = in.find('\n')) != std::string::npos; in.erase(0, e + 1)) {
    const std::string l = in.substr(0, e);
    int mhz = 0;
    if (std::sscanf(l.c_str(), "TUNE %d", &mhz) == 1 && mhz >= 4900 && mhz <= 6000) g_tune_req = mhz;
  }
}

static void client(int c, bool raw) {
  boost(-15);
  std::string cmd_in;
  uint64_t sent_seq = 0, sent_stamp = 0;
  double last_tx = ws_now();
  std::string last_status;
  std::vector<uint8_t> buf;
  struct Range { int y0, y1; };
  std::vector<Range> rs;
  while (!g_stop) {
    client_commands(c, cmd_in);
    int w = 0, h = 0;
    uint64_t seq = 0;
    rs.clear();
    buf.clear();
    {
      std::lock_guard<PiMutex> l(g_fb.m);
      w = g_fb.w;
      h = g_fb.h;
      seq = g_fb.seq;
      if (w && raw && seq != sent_seq) {
        buf = g_fb.px;
        sent_seq = seq;
        rs.push_back({0, h});
      } else if (w && !raw && g_fb.stamp_now != sent_stamp) {
        for (int y = 0; y < h;) {
          if (g_fb.stamp[y] <= sent_stamp) { y++; continue; }
          int e = y;
          while (e < h && g_fb.stamp[e] > sent_stamp) e++;
          rs.push_back({y, e});
          buf.insert(buf.end(), g_fb.px.begin() + static_cast<size_t>(y) * w * 4, g_fb.px.begin() + static_cast<size_t>(e) * w * 4);
          y = e;
        }
        sent_stamp = g_fb.stamp_now;
      }
    }
    if (!raw) {
      std::string st;
      {
        std::lock_guard<std::mutex> l(g_status_m);
        st = g_status;
      }
      if (!st.empty() && st != last_status) {
        const uint32_t hd[4] = {0x53565046u, static_cast<uint32_t>(st.size()), 0, 0};
        if (!send_all(c, hd, 16) || !send_all(c, st.data(), st.size())) break;
        last_status = st;
      }
    }
    if (rs.empty()) {
      if (!raw && ws_now() - last_tx > 0.25) {  // nothing new for 250 ms: "no signal"
        const uint32_t hd[4] = {0x31565046u, 0, 0, static_cast<uint32_t>(seq)};
        if (!send_all(c, hd, 16)) break;
        last_tx = ws_now();
      }
      usleep(300);
      continue;
    }
    last_tx = ws_now();
    if (raw) {
      if (!send_all(c, buf.data(), buf.size())) break;
      continue;
    }
    size_t o = 0;
    bool ok = true;
    for (const Range &r : rs) {
      const uint32_t hd[6] = {0x32565046u, static_cast<uint32_t>(w), static_cast<uint32_t>(h), static_cast<uint32_t>(seq),
                              static_cast<uint32_t>(r.y0), static_cast<uint32_t>(r.y1)};
      const size_t n = static_cast<size_t>(r.y1 - r.y0) * w * 4;
      if (!send_all(c, hd, sizeof hd) || !send_all(c, buf.data() + o, n)) { ok = false; break; }
      o += n;
    }
    if (!ok) break;
  }
  close(c);
}

static void serve_thread(int port, bool raw) {
  const int s = socket(AF_INET, SOCK_STREAM, 0);
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in a{};
  a.sin_family = AF_INET;
  a.sin_port = htons(port);
  a.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(s, reinterpret_cast<sockaddr *>(&a), sizeof a) || listen(s, 4)) { std::perror("serve"); return; }
  std::fprintf(stderr, "serving frames on tcp port %d%s\n", port, raw ? " (raw)" : "");
  while (!g_stop) {
    fd_set rset;
    FD_ZERO(&rset);
    FD_SET(s, &rset);
    timeval tv{0, 200000};
    if (select(s + 1, &rset, nullptr, nullptr, &tv) <= 0) continue;
    const int c = accept(s, nullptr, nullptr);
    if (c < 0) continue;
    setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    int sb = 4 << 20;
    setsockopt(c, SOL_SOCKET, SO_SNDBUF, &sb, sizeof sb);
    std::thread(client, c, raw).detach();
  }
  close(s);
}

// ---------------------------------------------------------------- carrier offset from the stream
// mean instantaneous frequency over ~n samples: an FM carrier's mean (carrier + mean picture deviation)
static double mean_freq(const cf *x, size_t n, double fs) {
  double acc = 0;
  for (size_t i = 1; i < n; i++) acc += std::arg(x[i] * std::conj(x[i - 1]));
  return acc / (n - 1) * fs / (2 * M_PI);
}

int main(int argc, char **argv) {
  const char *file = nullptr, *frames_fn = nullptr, *rec_fn = nullptr, *raw_fn = nullptr;
  bool fast = false, raw = false, quiet = false, auto_shift = true;
  double shift = 0, secs = 0, rec_secs = 0;
  int port = 5800, frames_n = 0;
  kp::DecoderOpts o;
  kp::PictureOpts po;
  for (int i = 1; i < argc; i++) {
    const std::string k = argv[i];
    auto v = [&] { if (i + 1 >= argc) { std::fprintf(stderr, "%s: missing value\n", k.c_str()); std::exit(2); } return argv[++i]; };
    if (k == "--file") file = v();
    else if (k == "--fast") fast = true;
    else if (k == "--gaps") g_gap_beats = std::atoi(v());
    else if (k == "--pad") g_pad = std::atoi(v());
    else if (k == "--pad-copy") g_pad_copy = true;
    else if (k == "--no-tbc") use_tbc = false;
    else if (k == "--unpack-beat") g_unpack_beat = true;
    else if (k == "--loop") g_loop = true;
    else if (k == "--freq") g_tune_req = std::atoi(v());
    else if (k == "--shift") { const std::string s = v(); if (s == "auto") auto_shift = true; else { auto_shift = false; shift = std::atof(s.c_str()); } }
    else if (k == "--std") { const std::string s = v(); o.std_force = s == "ntsc" ? 1 : s == "pal" ? 2 : 0; }
    else if (k == "--serve") port = std::atoi(v());
    else if (k == "--raw") raw = true;
    else if (k == "--frames") { frames_fn = v(); frames_n = std::atoi(v()); }
    else if (k == "--rec") { rec_fn = v(); rec_secs = std::atof(v()); }
    else if (k == "--rawrec") { raw_fn = v(); g_raw.resize(static_cast<size_t>(std::atof(v()) * 40e6) * 16); }
    else if (k == "--secs") secs = std::atof(v());
    else if (k == "--woven") o.fields = false;
    else if (k == "--comb") po.comb = true;
    else if (k == "--no-strips") g_strips = false;
    else if (k == "--quiet") quiet = true;
    else { std::fprintf(stderr, "unknown option %s\n", k.c_str()); return 2; }
  }
  std::signal(SIGPIPE, SIG_IGN);
  std::signal(SIGINT, [](int) { g_stop = true; });
  std::signal(SIGTERM, [](int) { g_stop = true; });
  const double fs = 40e6;
  if (raw) g_strips = false;
  po.strips = g_strips;
  g_iq = new Spsc<cf>(1u << 23);       // 0.2 s
  g_disc = new Spsc<float>(1u << 22);  // 0.2 s at 20 MS/s
  if (rec_fn) { g_rec_want = static_cast<size_t>(rec_secs * fs); g_rec.resize(2 * g_rec_want); }
  if (frames_fn) { g_frames_f = std::fopen(frames_fn, "wb"); g_frames_left = frames_n; }

#ifdef __aarch64__
  if (!file && ws_open(&W, 0xffff)) return 1;
#else
  if (!file) { std::fprintf(stderr, "no chip here: --file needed\n"); return 2; }
#endif

  if (!file) read_freq_file();  // the channel the chip is on; --freq retunes from there
  kp::FrontEnd fe(fs, shift, put_frame, o, po);
  std::atomic<double> want_shift{shift};
  std::atomic<bool> shift_changed{false};

  // demod thread: also measures the carrier offset (auto) during the first 0.1 s, and again while not locked
  std::thread demod([&] {
    pin(6);
    boost(-15);
    std::vector<cf> x(16384);
    std::vector<float> d;
    std::vector<cf> meas;
    double meas_at = 0;
    Tbc tbc;
    std::vector<float> d2;
    kp::DecoderStats tbc_st{};
    uint64_t tbc_tick = 0;
    while (!g_stop) {
      const size_t n = g_iq->pop(x.data(), x.size());
      if (!n) { usleep(200); continue; }
      if (auto_shift) {
        const double t = ws_now();
        // the first 0.1 s, then again only while searching: the measurement (atan2 over 4 M samples) takes the
        // demod thread 20-40 ms, a latency spike every 2 s if done while locked (the decoder follows a carrier
        // that moves a little by itself)
        if (g_shift_req.exchange(false)) {  // retuned: the tuning's own shift now, measured again in a moment
          want_shift = g_nominal_shift.load();
          shift_changed = true;
          meas.clear();
          meas_at = 0;
        }
        if (meas.size() < 4000000 && (meas_at == 0 || (t - meas_at > 2 && (meas.size() > 0 || tbc_st.acquiring)))) {
          meas.insert(meas.end(), x.begin(), x.begin() + n);
          if (meas.size() >= 4000000) {
            const auto st = fe.stats();
            const double f = mean_freq(meas.data(), meas.size(), fs);
            // with a known channel, take the measurement only when it is near it (a VTX is within ~1-2 MHz;
            // with nothing on the channel the mean of the noise would pull the shift anywhere)
            const double nom = g_nominal_shift.load();
            if ((meas_at == 0 || st.acquiring) && (std::isnan(nom) || std::fabs(f - nom) < 3e6)) {
              want_shift = f;
              shift_changed = true;
            }
            meas.clear();
            meas_at = t;
          }
        }
      }
      if (shift_changed.exchange(false)) fe.set_shift(want_shift);
      fe.demod(x.data(), n, d);
      if (++tbc_tick % 32 == 1) tbc_st = fe.stats();
      if (use_tbc) {
        const bool lv = !tbc_st.acquiring && tbc_st.lock_recent > 0.5f;
        tbc.process(d.data(), d.size(), d2, lv ? tbc_st.tip : 0.f, lv ? tbc_st.blank : 0.f, tbc_st.line_us * fs / 2e6);
        g_tbc_ins.store(tbc.inserted, std::memory_order_relaxed);
        g_tbc_drops.store(tbc.drops, std::memory_order_relaxed);
        d.swap(d2);
      }
      size_t o2 = 0;
      while (o2 < d.size() && !g_stop) {
        o2 += g_disc->push(d.data() + o2, d.size() - o2);
        if (o2 < d.size()) usleep(100);
      }
    }
  });
  std::thread decode([&] {
    pin(5);
    boost(-15);
    std::vector<float> d(8192);
    uint64_t consumed = 0;  // discriminator samples (fs/2): input sample = 2x
    while (!g_stop) {
      d.resize(8192);
      const size_t n = g_disc->pop(d.data(), d.size());
      if (!n) { usleep(200); continue; }
      d.resize(n);
      consumed += n;
      fe.decode(d, stamp_time((consumed - g_tbc_ins.load(std::memory_order_relaxed)) * 2));
    }
  });
  std::thread server;
  if (port) server = std::thread(serve_thread, port, raw);

  std::thread cap([&] {
    if (file) capture_file(file, fast, secs);
#ifdef __aarch64__
    else capture_live(secs);
#endif
  });

#ifdef __aarch64__
#define RELINKS g_relinks.load()
#else
#define RELINKS 0
#endif
  const double t0 = ws_now();
  uint64_t last_s = 0;
  double last_t = t0;
  while (!g_stop) {
    usleep(100000);
    const double t = ws_now();
    if (t - last_t < 1 && !g_stop) continue;
    const auto st = fe.stats();
    const uint64_t s = g_st.samples;
    if (!quiet)
      std::fprintf(stderr,
                   "[%5.1f] %.1f MS/s pwr %.3f shift %+.2f MHz | %s %s lock %.0f%% line %.3f us colour %s snr %.1f "
                   "tip %.2f blank %.2f | fields %llu restarts %llu runouts %llu kicks %llu relinks %llu drop %llu cut %llu | rephase %llu tbc %llu/%llu\n",
                   t - t0, (s - last_s) / (t - last_t) / 1e6, g_st.power.load(), want_shift.load() / 1e6,
                   st.acquiring ? "ACQ" : "LOCK", st.std_name, 100 * st.lock_recent, st.line_us, st.colour ? "yes" : "no",
                   st.sync_snr, st.tip, st.blank, (unsigned long long)st.fields, (unsigned long long)g_st.restarts.load(),
                   (unsigned long long)g_st.runouts.load(), (unsigned long long)g_st.kicks.load(),
                   (unsigned long long)RELINKS, (unsigned long long)g_st.dropped.load(), (unsigned long long)g_cut_beats.load(),
                   (unsigned long long)st.rephases, (unsigned long long)g_tbc_drops.load(), (unsigned long long)g_tbc_ins.load());
    {
      char line[300];
      char fq[48] = "";
      const bool searching = st.acquiring || st.lock_recent < 0.3f;  // (the decoder keeps its grid a while after the signal goes)
      if (g_fpv_mhz) std::snprintf(fq, sizeof fq, "%d MHz (ch %d %+d)  ", g_fpv_mhz.load(), g_centre_mhz.load(), g_fpv_mhz.load() - g_centre_mhz.load());
      std::snprintf(line, sizeof line, "%s%s %s  lock %.0f%%  colour %s  sync snr %.0f  in %.3f  carrier %+.2f MHz  %.1f MS/s  lat %.1f ms",
                    fq, searching ? "SEARCHING" : "LOCKED", searching ? "" : st.std_name, 100 * st.lock_recent,
                    st.colour ? "on" : "off", st.sync_snr, g_st.power.load(), want_shift.load() / 1e6,
                    (s - last_s) / (t - last_t) / 1e6, g_lat_n ? g_lat_sum / g_lat_n * 1e3 : 0.0);
      std::lock_guard<std::mutex> l(g_status_m);
      g_status = line;
    }
    if (!quiet && g_lat_n) {
      std::fprintf(stderr, "        latency sample->picture sent: mean %.2f ms, max %.2f ms\n", g_lat_sum / g_lat_n * 1e3, g_lat_max * 1e3);
      g_lat_sum = 0; g_lat_n = 0; g_lat_max = 0;
    }
    last_s = s;
    last_t = t;
  }
  cap.join();
  demod.join();
  decode.join();
  if (server.joinable()) server.join();
  if (g_frames_f) std::fclose(g_frames_f);
  if (raw_fn) {
    if (FILE *f = std::fopen(raw_fn, "wb")) { std::fwrite(g_raw.data(), 1, g_raw_have, f); std::fclose(f); }
    const std::string mf = std::string(raw_fn) + ".marks";
    if (FILE *m = std::fopen(mf.c_str(), "w")) {
      for (uint64_t v : g_marks) std::fprintf(m, "%llu\n", (unsigned long long)v);
      std::fclose(m);
    }
    std::fprintf(stderr, "raw: %zu beats to %s, %zu restarts\n", g_raw_have / 16, raw_fn, g_marks.size());
  }
  if (rec_fn) {
    FILE *f = std::fopen(rec_fn, "wb");
    if (f) {
      std::fwrite(g_rec.data(), 4, g_rec_have, f);
      std::fclose(f);
      std::fprintf(stderr, "recorded %.2f s to %s (cs16, 40 MS/s, value*16)\n", g_rec_have / fs, rec_fn);
      const std::string mf = std::string(rec_fn) + ".marks";
      if (FILE *m = std::fopen(mf.c_str(), "w")) {
        for (uint64_t v : g_marks) std::fprintf(m, "%llu\n", (unsigned long long)v);
        std::fclose(m);
      }
      std::fprintf(stderr, "restarts in the recording: %zu (pad %d, salvaged %llu samples)\n", g_marks.size(), g_pad,
                   (unsigned long long)g_salvaged);
    }
  }
  return 0;
}
