// bench_exact.cpp -- setup time, table size and sampling speed of the exact sampler.
//
//   g++ -std=c++20 -O3 -DNDEBUG -I../engine bench_exact.cpp -o bench_exact.exe -static
//   ./bench_exact.exe
//
// For comparison it prints the size of the plain DP over suits whose state is every
// receiver's length and HCP so far (what a direct table would hold), and the cost per
// usable deal of rejection sampling (time per try / acceptance probability).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

#include "sampler.hpp"

using namespace he;
using Clock = std::chrono::steady_clock;

static double ms(Clock::time_point a, Clock::time_point b) {
  return std::chrono::duration<double, std::milli>(b - a).count();
}

static uint16_t holding(const char* s) {
  const char* rk = "23456789TJQKA";
  uint16_t m = 0;
  for (; *s; s++) m |= uint16_t(1u << (strchr(rk, *s) - rk));
  return m;
}

static Problem hcp4(int a, int b, int c, int d, int e, int f, int g, int h) {
  Problem p;
  const int v[8] = {a, b, c, d, e, f, g, h};
  for (int i = 0; i < 4; i++) p.con.hcp_lo[i] = v[2 * i], p.con.hcp_hi[i] = v[2 * i + 1];
  return p;
}

int main() {
  struct Case {
    const char* name;
    Problem p;
  };
  std::vector<Case> cs;
  cs.push_back({"nothing known, no constraints", Problem()});
  {
    Problem p;
    p.con.hcp_lo[0] = p.con.hcp_hi[0] = 28;
    cs.push_back({"nothing known; N exactly 28", p});
  }
  cs.push_back({"nothing known; N 28, E/S/W 0-6", hcp4(28, 28, 0, 6, 0, 6, 0, 6)});
  cs.push_back({"nothing known; N 15-17 E 8-12 S 6-10 W 3-11", hcp4(15, 17, 8, 12, 6, 10, 3, 11)});
  {
    Problem p = hcp4(7, 13, 7, 13, 7, 13, 7, 13);
    p.con.len_lo[3][3] = 4;
    cs.push_back({"nothing known; all 7-13, W 4+ clubs", p});
  }
  {
    Problem p;
    p.con.hcp_lo[0] = 15, p.con.hcp_hi[0] = 17, p.con.len_lo[0][0] = 5;
    p.con.hcp_lo[1] = 8, p.con.hcp_hi[1] = 16, p.con.len_lo[1][1] = 5;
    p.con.len_hi[2][0] = 2;
    cs.push_back({"nothing known; N 15-17 5+S, E 8-16 5+H, S 0-2S", p});
  }
  {
    Problem p;
    p.known[0][0] = holding("AKQ"), p.known[0][1] = holding("A");
    p.con.hcp_lo[0] = 20, p.con.hcp_hi[0] = 22, p.con.len_lo[0][0] = 5, p.con.len_hi[0][0] = 6;
    p.con.hcp_lo[2] = 0, p.con.hcp_hi[2] = 5;
    cs.push_back({"N AKQ/A known; N 20-22 5-6S, S 0-5", p});
  }
  {
    Problem p;
    const char* hs[4] = {"KQT987", "AT2", "K4", "A5"};
    for (int s = 0; s < 4; s++) p.known[0][s] = holding(hs[s]);
    p.con.len_lo[2][0] = 3, p.con.hcp_lo[2] = 6, p.con.hcp_hi[2] = 10;
    p.con.len_lo[1][1] = 5, p.con.hcp_lo[1] = 11, p.con.hcp_hi[1] = 15;
    cs.push_back({"North complete; raise vs overcall", p});
  }
  cs.push_back({"nothing known; everyone 0-20 (worst case)", hcp4(0, 20, 0, 20, 0, 20, 0, 20)});

  std::mt19937_64 rng(1);
  printf("%-48s %4s %5s %9s %10s %8s %9s %10s %11s %12s\n", "case", "rcv", "dims", "setup ms", "entries", "MB",
         "us/deal", "p", "reject us", "plain DP");
  for (const Case& c : cs) {
    double best = 1e300;
    for (int k = 0; k < 3; k++) {
      auto t0 = Clock::now();
      ExactSampler ex(c.p);
      best = std::min(best, ms(t0, Clock::now()));
    }
    ExactSampler ex(c.p);
    const int n = 20000;
    unsigned sink = 0;
    auto t0 = Clock::now();
    for (int i = 0; i < n; i++) sink += ex.sample(rng)[1][0];
    const double us = 1000 * ms(t0, Clock::now()) / n;
    RejectSampler rj(c.p);
    Holdings d;
    const int m = 2000000;
    t0 = Clock::now();
    for (int i = 0; i < m; i++) rj.draw(rng, d);
    const double try_us = 1000 * ms(t0, Clock::now()) / m;
    // plain DP: lengths of all receivers but one (0..need) x HCP of all but one (0..40)
    double plain = 1;
    for (int r = 0; r < ex.receivers() - 1; r++) plain *= 14;
    for (int r = 0; r < ex.receivers() - 1; r++) plain *= 41;
    char dims[8];
    snprintf(dims, sizeof dims, "%d%s", ex.hcp_dims(), ex.slab() ? "+s" : "");
    printf("%-48s %4d %5s %9.1f %10zu %8.1f %9.1f %10.3e %11.3g %12.2e%s\n", c.name, ex.receivers(), dims, best,
           ex.table_entries(), ex.table_bytes() / 1048576.0, us, ex.probability(), try_us / ex.probability(), plain,
           sink == 12345 ? "!" : "");
  }
  return 0;
}
