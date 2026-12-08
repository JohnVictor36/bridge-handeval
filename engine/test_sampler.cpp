// test_sampler.cpp -- correctness checks for the exact (DP / meet-in-the-middle) sampler.
//
//  1. Brute force: small cases are enumerated exhaustively and the DP count must
//     match exactly.  Cases with 3 receivers (North complete), 4 receivers (no
//     hand complete, constraints on all four hands), 2, 1 and 0 receivers.
//  2. Uniformity: cases with a few thousand valid deals are sampled ~100x per
//     deal; chi-square over every single valid deal.
//  3. Full deals: only North known (39 unknown cards) and nothing known (52).
//     The DP is checked against independent counts where one exists (no
//     constraints; exactly 28 HCP by subset sums; HCP windows on all four hands
//     by a separate card-by-card DP over the 16 honours) and against the
//     rejection sampler's acceptance rate otherwise.
//  4. Marginals: exact (one DP per value) vs exact-sampler frequencies.
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>
#include <unordered_map>

#include "sampler.hpp"

using namespace he;

static std::mt19937_64 rng(20261203);
static int failures = 0;

static void check(bool ok, const char* what) {
  printf("  [%s] %s\n", ok ? " ok " : "FAIL", what);
  if (!ok) failures++;
}

static double ms_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
}

static double binom(int n, int k) {
  double c = 1;
  for (int i = 1; i <= k; i++) c = c * (n - k + i) / i;
  return c;
}

static Holdings random_full_deal() {
  std::vector<int> c(52);
  for (int i = 0; i < 52; i++) c[i] = i;
  std::shuffle(c.begin(), c.end(), rng);
  Holdings d{};
  for (int i = 0; i < 52; i++) d[i / 13][c[i] / 13] |= uint16_t(1u << (c[i] % 13));
  return d;
}

// Keep k[h] random cards of each hand of d.
static Problem partial(const Holdings& d, const int k[4]) {
  Problem p;
  for (int h = 0; h < 4; h++) {
    std::vector<std::pair<int, int>> cards;
    for (int s = 0; s < 4; s++)
      for (int r = 0; r < 13; r++)
        if ((d[h][s] >> r) & 1) cards.push_back({s, r});
    std::shuffle(cards.begin(), cards.end(), rng);
    for (int i = 0; i < k[h]; i++) p.known[h][cards[i].first] |= uint16_t(1u << cards[i].second);
  }
  return p;
}

// Constraints centred on the features of d (so they are feasible) with random slack.
static void constrain_around(Problem& p, const Holdings& d, int lslack, int hslack, int first = 1) {
  for (int h = first; h < 4; h++) {
    int hc = 0;
    for (int s = 0; s < 4; s++) {
      int l = popc(d[h][s]);
      hc += hcp_mask(d[h][s]);
      int a = int(rng() % (lslack + 1)), b = int(rng() % (lslack + 1));
      p.con.len_lo[h][s] = std::max(0, l - a);
      p.con.len_hi[h][s] = std::min(13, l + b);
    }
    int a = int(rng() % (hslack + 1)), b = int(rng() % (hslack + 1));
    p.con.hcp_lo[h] = std::max(0, hc - a);
    p.con.hcp_hi[h] = hc + b;
  }
}

// Enumerate every completion: each unknown card in turn goes to any hand that still needs cards.
template <class F>
static void enumerate(const Problem& p, F&& visit) {
  unsigned used[4] = {0, 0, 0, 0};
  for (int h = 0; h < 4; h++)
    for (int s = 0; s < 4; s++) used[s] |= p.known[h][s];
  std::vector<int> unk;
  for (int s = 0; s < 4; s++)
    for (int r = 0; r < 13; r++)
      if (!((used[s] >> r) & 1)) unk.push_back(s * 16 + r);
  const int U = int(unk.size());
  int need[4];
  for (int h = 0; h < 4; h++) need[h] = 13 - known_count(p, h);
  Holdings d = p.known;
  auto go = [&](auto&& self, int i) -> void {
    if (i == U) {
      visit(d);
      return;
    }
    const int s = unk[i] >> 4;
    const uint16_t b = uint16_t(1u << (unk[i] & 15));
    for (int h = 0; h < 4; h++) {
      if (!need[h]) continue;
      need[h]--;
      d[h][s] |= b;
      self(self, i + 1);
      d[h][s] &= uint16_t(~b);
      need[h]++;
    }
  };
  go(go, 0);
}

static uint64_t key_of(const Holdings& d) {  // N, E and S holdings identify a completion
  uint64_t k = 0;
  for (int h = 0; h < 3; h++)
    for (int s = 0; s < 4; s++) k = (k ^ d[h][s]) * 0x9E3779B97F4A7C15ULL + 0x632BE59BD9B4E019ULL;
  return k;
}

static void brute_case(const char* tag, int t, const Problem& p) {
  double brute = 0;
  enumerate(p, [&](const Holdings& x) { brute += p.con.satisfied(x); });
  ExactSampler ex(p);
  char buf[200];
  snprintf(buf, sizeof buf, "%s case %2d: brute force %.0f, DP %.0f (%d receivers, %d HCP dims%s)", tag, t, brute,
           ex.valid_count(), ex.receivers(), ex.hcp_dims(), ex.slab() ? " + slab" : "");
  check(std::fabs(brute - ex.valid_count()) <= 1e-9 * std::max(1.0, brute), buf);
}

static void uniformity_case(const Problem& p, int n_valid_max) {
  std::unordered_map<uint64_t, int> id;
  enumerate(p, [&](const Holdings& x) {
    if (p.con.satisfied(x)) id.emplace(key_of(x), int(id.size()));
  });
  ExactSampler ex(p);
  const int n = int(id.size()), draws = 100 * n;
  std::vector<int> cnt(n, 0);
  int bad = 0;
  for (int i = 0; i < draws; i++) {
    Holdings x = ex.sample(rng);
    auto it = id.find(key_of(x));
    if (it == id.end() || !p.con.satisfied(x)) bad++;
    else cnt[it->second]++;
  }
  double chi = 0;
  for (int c : cnt) chi += (c - 100.0) * (c - 100.0) / 100.0;
  const double z = (chi - (n - 1)) / std::sqrt(2.0 * (n - 1));
  char buf[200];
  snprintf(buf, sizeof buf, "%d receivers: %d valid deals, %d draws, invalid draws %d, chi2/df %.3f (z = %+.2f)",
           ex.receivers(), n, draws, bad, chi / (n - 1), z);
  check(bad == 0 && std::fabs(z) < 4 && n <= n_valid_max, buf);
}

static int count_valid(const Problem& p) {
  int n = 0;
  enumerate(p, [&](const Holdings& x) { n += p.con.satisfied(x); });
  return n;
}

// DP probability vs rejection-sampler acceptance rate.
static void vs_rejection(const char* name, const Problem& p) {
  auto t0 = std::chrono::steady_clock::now();
  ExactSampler ex(p);
  const double setup_ms = ms_since(t0);
  const double pr = ex.probability();
  RejectSampler rj(p);
  const uint64_t tries = pr > 0 ? uint64_t(std::min(4e7, std::max(2e6, 400.0 / pr))) : uint64_t(2e7);
  uint64_t acc = 0;
  Holdings x;
  for (uint64_t i = 0; i < tries; i++) acc += rj.draw(rng, x);
  const double ph = double(acc) / double(tries), se = std::sqrt(pr * (1 - pr) / double(tries));
  char buf[300];
  snprintf(buf, sizeof buf, "%-40s DP p = %.4e, rejection %.4e (%llu/%llu, %+.1f se), setup %.1f ms", name, pr, ph,
           (unsigned long long)acc, (unsigned long long)tries, se > 0 ? (ph - pr) / se : 0.0, setup_ms);
  check(pr == 0 ? (acc == 0 && !ex.feasible()) : std::fabs(ph - pr) < 4.5 * se, buf);
}

// Independent count with nothing known and HCP windows only: place the 16 honours one by
// one (state = honours and HCP of each hand), then deal the 36 spot cards to fill each hand.
static double honour_dp(const Constraints& c) {
  const int val[16] = {4, 4, 4, 4, 3, 3, 3, 3, 2, 2, 2, 2, 1, 1, 1, 1};
  auto pack = [](const int k[4], const int h[4]) {
    uint64_t x = 0;
    for (int i = 0; i < 4; i++) x = x * 64 + uint64_t(h[i]), x = x * 16 + uint64_t(k[i]);
    return x;
  };
  auto unpack = [](uint64_t x, int k[4], int h[4]) {
    for (int i = 3; i >= 0; i--) k[i] = int(x % 16), x /= 16, h[i] = int(x % 64), x /= 64;
  };
  std::unordered_map<uint64_t, double> cur, nxt;
  {
    int k[4] = {0, 0, 0, 0}, h[4] = {0, 0, 0, 0};
    cur[pack(k, h)] = 1;
  }
  for (int i = 0; i < 16; i++) {
    nxt.clear();
    int rest = 0;  // HCP still to come after this honour
    for (int j = i + 1; j < 16; j++) rest += val[j];
    for (const auto& [key, w] : cur) {
      int k[4], h[4];
      unpack(key, k, h);
      for (int r = 0; r < 4; r++) {
        if (k[r] == 13 || h[r] + val[i] > c.hcp_hi[r]) continue;
        k[r]++, h[r] += val[i];
        bool ok = true;  // every hand can still reach its minimum
        for (int q = 0; q < 4; q++) ok &= h[q] + rest >= c.hcp_lo[q];
        if (ok) nxt[pack(k, h)] += w;
        k[r]--, h[r] -= val[i];
      }
    }
    std::swap(cur, nxt);
  }
  double Z = 0;
  for (const auto& [key, w] : cur) {
    int k[4], h[4];
    unpack(key, k, h);
    bool ok = true;
    for (int q = 0; q < 4; q++) ok &= h[q] >= c.hcp_lo[q];
    if (!ok) continue;
    double spots = 1;
    for (int q = 0, rem = 36; q < 4; rem -= 13 - k[q], q++) spots *= binom(rem, 13 - k[q]);
    Z += w * spots;
  }
  return Z;
}

static Problem with_hcp(int nlo, int nhi, int elo, int ehi, int slo, int shi, int wlo, int whi) {
  Problem p;
  p.con.hcp_lo[0] = nlo, p.con.hcp_hi[0] = nhi, p.con.hcp_lo[1] = elo, p.con.hcp_hi[1] = ehi;
  p.con.hcp_lo[2] = slo, p.con.hcp_hi[2] = shi, p.con.hcp_lo[3] = wlo, p.con.hcp_hi[3] = whi;
  return p;
}

int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  printf("1. DP count vs brute-force enumeration\n");
  for (int t = 0; t < 8; t++) {  // North complete; East and South 4 unknown, West 13
    const int k[4] = {13, 9, 9, 0};
    Holdings d = random_full_deal();
    Problem p = partial(d, k);
    if (t > 0) constrain_around(p, d, t % 3 + 1, t % 4 + 2);
    brute_case("3 rcv", t, p);
  }
  for (int t = 0; t < 10; t++) {  // nobody complete: 3+3+3+4 unknown, constraints on all four hands
    const int k[4] = {10, 10, 10, 9};
    Holdings d = random_full_deal();
    Problem p = partial(d, k);
    if (t > 0) constrain_around(p, d, t % 3, t % 4 + 1, 0);
    if (t >= 7) p.con.hcp_lo[t - 7] = p.con.hcp_hi[t - 7] = [&] {  // one hand pinned to its exact HCP
      int hc = 0;
      for (int s = 0; s < 4; s++) hc += hcp_mask(d[t - 7][s]);
      return hc;
    }();
    brute_case("4 rcv", t, p);
  }
  for (int t = 0; t < 4; t++) {  // North and South complete; East and West 9 unknown each
    const int k[4] = {13, 4, 13, 4};
    Holdings d = random_full_deal();
    Problem p = partial(d, k);
    if (t > 0) constrain_around(p, d, 1, t + 1, 0);
    brute_case("2 rcv", t, p);
  }
  {
    const int k1[4] = {13, 13, 13, 3}, k0[4] = {13, 13, 13, 13};
    Holdings d = random_full_deal();
    Problem p1 = partial(d, k1), p0 = partial(d, k0);
    constrain_around(p1, d, 0, 0, 0);
    brute_case("1 rcv", 0, p1);
    p1.con.hcp_lo[3] = p1.con.hcp_hi[3] + 1, p1.con.hcp_hi[3] = 40;  // West's HCP cannot be met
    brute_case("1 rcv", 1, p1);
    brute_case("0 rcv", 0, p0);
  }

  printf("2. Uniformity over every valid deal (chi-square, ~100 draws per deal)\n");
  for (int rcv : {3, 4}) {
    for (int t = 0, done = 0; done < 2 && t < 80; t++) {
      const int k3[4] = {13, 9, 9, 0}, k4[4] = {10, 10, 10, 9};
      Holdings d = random_full_deal();
      Problem p = partial(d, rcv == 3 ? k3 : k4);
      constrain_around(p, d, 1, rcv == 3 ? 1 : 2, rcv == 3 ? 1 : 0);
      const int n = count_valid(p);
      if (n < 300 || n > 20000) continue;
      uniformity_case(p, 20000);
      done++;
    }
  }

  printf("3a. Full case: North known, 39 cards unknown\n");
  Problem base;
  {  // North: KQT987 AT2 K4 A5
    const char* hs[4] = {"KQT987", "AT2", "K4", "A5"};
    const char* rk = "23456789TJQKA";
    for (int s = 0; s < 4; s++) {
      base.known[0][s] = 0;
      for (const char* c = hs[s]; *c; c++) base.known[0][s] |= uint16_t(1u << (strchr(rk, *c) - rk));
    }
  }
  {
    ExactSampler ex(base);
    char buf[200];
    snprintf(buf, sizeof buf, "no constraints: DP %.6e vs 39!/(13!)^3 = %.6e", ex.valid_count(), ex.total_count());
    check(std::fabs(ex.valid_count() / ex.total_count() - 1) < 1e-12, buf);
  }
  struct Cfg {
    const char* name;
    void (*set)(Constraints&);
  };
  const Cfg cfgs[] = {
      {"E 11-15 HCP with 5+ spades", [](Constraints& c) { c.hcp_lo[1] = 11, c.hcp_hi[1] = 15, c.len_lo[1][0] = 5; }},
      {"S 4+ hearts, 6-9 HCP; W 0-2 spades",
       [](Constraints& c) { c.len_lo[2][1] = 4, c.hcp_lo[2] = 6, c.hcp_hi[2] = 9, c.len_hi[3][0] = 2; }},
      {"E 6+ diamonds & 6+ clubs", [](Constraints& c) { c.len_lo[1][2] = 6, c.len_lo[1][3] = 6; }},
      {"W 16+ HCP, E 7+ HCP", [](Constraints& c) { c.hcp_lo[3] = 16, c.hcp_lo[1] = 7; }},
      {"W 18+ HCP, E 8+ HCP (impossible)", [](Constraints& c) { c.hcp_lo[3] = 18, c.hcp_lo[1] = 8; }},
      {"E 5-5 reds 8-11 HCP, W 4-4 blacks",
       [](Constraints& c) {
         c.len_lo[1][1] = c.len_hi[1][1] = 5, c.len_lo[1][2] = c.len_hi[1][2] = 5, c.hcp_lo[1] = 8, c.hcp_hi[1] = 11;
         c.len_lo[3][0] = c.len_hi[3][0] = 4, c.len_lo[3][3] = c.len_hi[3][3] = 4;
       }},
  };
  for (const Cfg& cfg : cfgs) {
    Problem p = base;
    cfg.set(p.con);
    vs_rejection(cfg.name, p);
  }

  printf("3b. Full case: nothing known, 52 cards unknown\n");
  {
    Problem p;
    ExactSampler ex(p);
    const double t = binom(52, 13) * binom(39, 13) * binom(26, 13);
    char buf[200];
    snprintf(buf, sizeof buf, "no constraints: DP %.10e vs 52!/(13!)^4 = %.10e", ex.valid_count(), t);
    check(std::fabs(ex.valid_count() / t - 1) < 1e-12 && std::fabs(ex.total_count() / t - 1) < 1e-12, buf);
  }
  {  // exactly 28 HCP for North: sum over honour subsets worth 28 of C(36, 13 - size)
    const int val[16] = {4, 4, 4, 4, 3, 3, 3, 3, 2, 2, 2, 2, 1, 1, 1, 1};
    double cnt = 0;
    for (int m = 0; m < (1 << 16); m++) {
      int hc = 0, k = 0;
      for (int i = 0; i < 16; i++)
        if ((m >> i) & 1) hc += val[i], k++;
      if (hc == 28 && k <= 13) cnt += binom(36, 13 - k);
    }
    const double expect = cnt / binom(52, 13);
    for (int h = 0; h < 4; h++) {
      Problem p;
      p.con.hcp_lo[h] = p.con.hcp_hi[h] = 28;
      auto t0 = std::chrono::steady_clock::now();
      ExactSampler ex(p);
      char buf[200];
      snprintf(buf, sizeof buf, "%s exactly 28 HCP: DP p = %.10e, subset sums %.10e (setup %.1f ms)", hand_name(h),
               ex.probability(), expect, ms_since(t0));
      check(std::fabs(ex.probability() / expect - 1) < 1e-12, buf);
    }
  }
  {  // HCP windows on all four hands vs the separate honour DP
    struct W { const char* name; Problem p; };
    const W ws[] = {
        {"N 28, E/S/W 0-4", with_hcp(28, 28, 0, 4, 0, 4, 0, 4)},
        {"N 20-22, E/S/W 5-8", with_hcp(20, 22, 5, 8, 5, 8, 5, 8)},
        {"everyone exactly 10", with_hcp(10, 10, 10, 10, 10, 10, 10, 10)},
        {"N 15-17, E 8-12, S 6-10, W 3-11", with_hcp(15, 17, 8, 12, 6, 10, 3, 11)},
        {"N 0-3, S 0-3 (E, W free)", with_hcp(0, 3, 0, 40, 0, 3, 0, 40)},
        {"N 37, E 3 (S and W void of HCP)", with_hcp(37, 37, 3, 3, 0, 40, 0, 40)},
    };
    for (const W& w : ws) {
      auto t0 = std::chrono::steady_clock::now();
      ExactSampler ex(w.p);
      const double ms = ms_since(t0);
      t0 = std::chrono::steady_clock::now();
      const double z = honour_dp(w.p.con);
      const double ms2 = ms_since(t0);
      char buf[300];
      snprintf(buf, sizeof buf, "%-32s DP %.10e, honour DP %.10e (setup %.1f ms vs %.0f ms; %d HCP dims%s)", w.name,
               ex.valid_count(), z, ms, ms2, ex.hcp_dims(), ex.slab() ? " + slab" : "");
      check(z == 0 ? !ex.feasible() : std::fabs(ex.valid_count() / z - 1) < 1e-11, buf);
    }
  }
  {  // lengths and HCP on several hands, nothing or little known: vs rejection
    Problem a;
    a.con.hcp_lo[0] = 15, a.con.hcp_hi[0] = 17, a.con.len_lo[0][0] = 5;  // N 1S opening
    a.con.hcp_lo[1] = 8, a.con.hcp_hi[1] = 16, a.con.len_lo[1][1] = 5;   // E heart overcall
    a.con.len_hi[2][0] = 2;                                               // S short spades
    vs_rejection("N 15-17 5+S; E 8-16 5+H; S 0-2 S", a);
    Problem b;
    for (int h = 0; h < 4; h++) b.con.hcp_lo[h] = 7, b.con.hcp_hi[h] = 13;
    b.con.len_lo[3][3] = 4;
    vs_rejection("everyone 7-13 HCP, W 4+ clubs", b);
    Problem c;  // North holds AKQ of spades and the ace of hearts, nothing else known
    c.known[0][0] = uint16_t(7u << 10), c.known[0][1] = uint16_t(1u << 12);
    c.con.hcp_lo[0] = 20, c.con.hcp_hi[0] = 22, c.con.len_lo[0][0] = 5, c.con.len_hi[0][0] = 6;
    c.con.hcp_lo[2] = 0, c.con.hcp_hi[2] = 5;
    vs_rejection("N AKQ+A known, 20-22 5-6S; S 0-5", c);
  }

  printf("4. Exact marginals (one DP per value) vs exact-sampler frequencies, 400k draws\n");
  auto marginals = [](const char* tag, const Problem& p, int hh, int lh, int ls) {
    ExactSampler ex(p);
    const int M = 400000;
    std::vector<int> fH(41, 0), fL(14, 0);
    for (int i = 0; i < M; i++) {
      Holdings x = ex.sample(rng);
      int hc = 0;
      for (int s = 0; s < 4; s++) hc += hcp_mask(x[hh][s]);
      fH[hc]++;
      fL[popc(x[lh][ls])]++;
    }
    double chiH = 0, chiL = 0;
    int dfH = -1, dfL = -1;
    for (int v = 0; v <= 40; v++) {
      Problem q = p;
      q.con.hcp_lo[hh] = std::max(q.con.hcp_lo[hh], v);
      q.con.hcp_hi[hh] = std::min(q.con.hcp_hi[hh], v);
      if (q.con.hcp_lo[hh] > q.con.hcp_hi[hh]) continue;
      const double e = M * ExactSampler(q).valid_count() / ex.valid_count();
      if (e > 5) chiH += (fH[v] - e) * (fH[v] - e) / e, dfH++;
    }
    for (int v = 0; v <= 13; v++) {
      Problem q = p;
      q.con.len_lo[lh][ls] = std::max(q.con.len_lo[lh][ls], v);
      q.con.len_hi[lh][ls] = std::min(q.con.len_hi[lh][ls], v);
      if (q.con.len_lo[lh][ls] > q.con.len_hi[lh][ls]) continue;
      const double e = M * ExactSampler(q).valid_count() / ex.valid_count();
      if (e > 5) chiL += (fL[v] - e) * (fL[v] - e) / e, dfL++;
    }
    char buf[200];
    snprintf(buf, sizeof buf, "%s: %s HCP marginal: chi2 %.1f on %d df", tag, hand_name(hh), chiH, dfH);
    check(chiH < dfH + 5 * std::sqrt(2.0 * std::max(1, dfH)), buf);
    snprintf(buf, sizeof buf, "%s: %s %c-length marginal: chi2 %.1f on %d df", tag, hand_name(lh), "SHDC"[ls], chiL, dfL);
    check(chiL < dfL + 5 * std::sqrt(2.0 * std::max(1, dfL)), buf);
  };
  {
    Problem p = base;
    cfgs[1].set(p.con);  // S 4+ hearts 6-9 HCP, W 0-2 spades
    marginals("North known", p, 1, 3, 0);
  }
  {
    Problem p = with_hcp(15, 17, 8, 12, 6, 10, 3, 11);
    p.con.len_lo[0][0] = 5;
    marginals("nothing known", p, 3, 1, 0);
  }

  printf("%s\n", failures ? "SOME CHECKS FAILED" : "all checks passed");
  return failures ? 1 : 0;
}
