// sampler.hpp -- uniform sampling of deals under length / HCP constraints.
//
// Two samplers with the same contract: every completion of the known cards
// that satisfies the constraints is equally likely.
//
//  * RejectSampler: shuffle the unknown cards, deal, keep if constraints hold.
//    Cost per accepted deal = (cost of one try) / (acceptance probability).
//
//  * ExactSampler: counts all valid completions with a per-suit DP joined
//    meet-in-the-middle ({spades,hearts} x {diamonds,clubs}), then samples
//    directly from the counts.  No rejection: cost per deal is independent
//    of how rare the constraint set is.  See DESIGN.md for the derivation.
//
// Conventions (same as DDS): hands 0 N, 1 E, 2 S, 3 W; suits 0 S, 1 H, 2 D,
// 3 C; ranks 0..12 = 2..A; a holding is a 13-bit mask of ranks.
#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cmath>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <vector>

namespace he {

using Holdings = std::array<std::array<uint16_t, 4>, 4>;  // [hand][suit]

inline int popc(unsigned x) { return __builtin_popcount(x); }
inline int hcp_rank(int r) { return r >= 9 ? r - 8 : 0; }  // J=1 Q=2 K=3 A=4
inline int hcp_mask(unsigned m) {
  return 4 * ((m >> 12) & 1) + 3 * ((m >> 11) & 1) + 2 * ((m >> 10) & 1) + ((m >> 9) & 1);
}

inline const char* hand_name(int h) {
  static const char* n[4] = {"North", "East", "South", "West"};
  return n[h];
}

struct Constraints {
  int len_lo[4][4], len_hi[4][4];  // [hand][suit], whole-hand length (known cards included)
  int hcp_lo[4], hcp_hi[4];
  Constraints() {
    for (int h = 0; h < 4; h++) {
      for (int s = 0; s < 4; s++) len_lo[h][s] = 0, len_hi[h][s] = 13;
      hcp_lo[h] = 0;
      hcp_hi[h] = 40;
    }
  }
  bool satisfied(const Holdings& d) const {
    for (int h = 0; h < 4; h++) {
      int hc = 0;
      for (int s = 0; s < 4; s++) {
        int l = popc(d[h][s]);
        if (l < len_lo[h][s] || l > len_hi[h][s]) return false;
        hc += hcp_mask(d[h][s]);
      }
      if (hc < hcp_lo[h] || hc > hcp_hi[h]) return false;
    }
    return true;
  }
};

struct Problem {
  Holdings known{};  // cards fixed in each hand; 13 of them = a complete hand
  Constraints con;
};

inline int known_count(const Problem& p, int h) {
  int c = 0;
  for (int s = 0; s < 4; s++) c += popc(p.known[h][s]);
  return c;
}

inline void validate(const Problem& p) {
  for (int s = 0; s < 4; s++) {
    unsigned seen = 0;
    for (int h = 0; h < 4; h++) {
      if (seen & p.known[h][s]) throw std::runtime_error("a card is given to two hands");
      seen |= p.known[h][s];
    }
  }
  for (int h = 0; h < 4; h++)
    if (known_count(p, h) > 13) throw std::runtime_error(std::string(hand_name(h)) + " has more than 13 cards");
}

// Unbiased enough for n <= 52: multiply-shift on a 64-bit draw (bias < 2^-58).
template <class R>
inline uint32_t bounded(R& rng, uint32_t n) {
  return uint32_t((static_cast<unsigned __int128>(rng()) * n) >> 64);
}
template <class R>
inline double unif(R& rng) {
  return double(rng() >> 11) * 0x1.0p-53;
}

// ---------------------------------------------------------------- rejection
class RejectSampler {
 public:
  explicit RejectSampler(const Problem& p) : p_(p) {
    validate(p);
    unsigned used[4] = {0, 0, 0, 0};
    for (int h = 0; h < 4; h++)
      for (int s = 0; s < 4; s++) used[s] |= p.known[h][s];
    for (int s = 0; s < 4; s++)
      for (int r = 0; r < 13; r++)
        if (!((used[s] >> r) & 1)) unk_.push_back(uint8_t(s * 16 + r));
    for (int h = 0; h < 4; h++) need_[h] = 13 - known_count(p, h);
    last_ = 3;
    while (last_ > 0 && need_[last_] == 0) last_--;
  }
  // One try.  Returns true (and the deal in `out`) when the constraints hold.
  template <class R>
  bool draw(R& rng, Holdings& out) {
    ++tries;
    const int U = int(unk_.size());
    const int fill = U - need_[last_];  // the last receiving hand takes the rest
    for (int i = 0; i < fill; i++) std::swap(unk_[i], unk_[i + bounded(rng, uint32_t(U - i))]);
    out = p_.known;
    int k = 0;
    for (int h = 0; h < 4; h++)
      for (int j = 0; j < need_[h]; j++, k++) out[h][unk_[k] >> 4] |= uint16_t(1u << (unk_[k] & 15));
    return p_.con.satisfied(out);
  }
  uint64_t tries = 0;

 private:
  Problem p_;
  std::vector<uint8_t> unk_;  // suit*16 + rank
  int need_[4];
  int last_;
};

// -------------------------------------------------------------------- exact
//
// Receivers are the hands that still need cards: 0 to 4 of them; no hand has
// to be complete.  Everything below is about the unknown cards only: every
// window is a constraint minus what the known cards already give.
//
//  * A suit is summarised by (cards, HCP) per receiver.  The last receiver's
//    cards follow from the others.  HCP is kept only for receivers whose HCP
//    window can bind; if all of them bind, the widest is implied by the
//    others and its window becomes a limit on their sum (the "slab").
//  * Suit table = honour placements x spot splits.  Grouping placements by
//    how many honours each receiver holds (<= 35 classes), it is a sum of
//    (spot splits given the class) x (placements in the class by HCP).
//  * Half tables {S,H} and {D,C} are built class pair by class pair, so the
//    length part and the HCP part are convolved separately and the product
//    of two full suit tables is never formed.
//  * Join: lengths must add up exactly; HCP is summed over a box (and slab)
//    with prefix sums along the widest kept HCP dimension.
// DESIGN.md section 2 has the derivation and the sizes.
class ExactSampler {
 public:
  explicit ExactSampler(const Problem& p);

  bool feasible() const { return Z_ > 0; }
  const std::string& reason() const { return reason_; }  // why infeasible
  double valid_count() const { return Z_; }  // completions meeting the constraints
  double total_count() const { return T_; }  // completions with no constraints
  double probability() const { return T_ > 0 ? Z_ / T_ : 0.0; }
  int receivers() const { return R_; }       // hands that still receive cards
  int hcp_dims() const { return t_; }        // HCP dimensions kept in the tables
  bool slab() const { return sl_ >= 0; }     // one more HCP window enforced through the sum
  size_t table_entries() const { return half_[0].v.size() + half_[1].v.size(); }
  size_t table_bytes() const {  // memory kept for sampling: half tables and suit tables
    size_t b = 0;
    for (const Half& h : half_)
      b += h.v.size() * sizeof(double) + h.rows.size() * sizeof(Row) + h.sl.size() * sizeof(Slice) +
           h.slot.size() * sizeof(int);
    for (const Suit& s : su_)
      b += (s.Tc.size() + s.Pc.size() + s.w.size()) * sizeof(double) +
           (s.uix.size() + s.hix.size() + s.wcol.size()) * sizeof(int);
    return b;
  }

  template <class Rng>
  Holdings sample(Rng& rng) const;

 private:
  static constexpr int LR = 27;  // radix of one length component (two suits: <= 26)
  static constexpr int HR = 21;  // radix of one HCP component (two suits: <= 20)
  using KV = std::pair<int, double>;

  struct Suit {
    int hon[4], nh = 0, spot[9], ns = 0, n = 0;
    int nc = 0, nu = 0, nhk = 0;
    std::vector<std::array<int, 4>> cv;  // honours each receiver holds, per class
    std::vector<double> csize;           // placements per class
    std::vector<std::vector<KV>> T, P;   // per class: (length key, spot splits), (HCP key, placements)
    int ng = 0;                          // groups: classes equal on the receivers whose HCP is kept
    std::vector<std::vector<KV>> gT, gP; // per group: sum of K(c) T_c, and G_g (P_c = K(c) G_g)
    std::vector<double> gsz;             // sum of G_g
    std::vector<int> gof, ckey;          // per class: its group; its counts as a length key
    std::vector<double> Kc;              // per class: K(c)
    bool free = false;                   // no length limits in this suit
    std::vector<KV> M;                   // if free: spot splits (length key, count), honours aside
    std::vector<int> ul, hl, uix, hix;   // distinct length / HCP keys, key -> position or -1
    std::vector<std::array<int8_t, 4>> ulc, hlc;  // components of those keys
    std::vector<double> Tc, Pc, w;       // [class][u], [class][h], [u][h]
    std::vector<int> wrow, wcol;         // CSR over u: the h with w > 0
    std::vector<std::vector<uint8_t>> codes;  // [class][h] -> placements (receiver digits, base R_)
  };
  struct Row { int lo, n, off; };  // a line along the last HCP dimension
  struct Slice {                    // the HCP entries of one length vector of a half
    int L, off, row0, nrow;
    int lo[3], hi[3], str[3];
  };
  struct Half {
    int n = 0, H = 0, nhon = 0, top[9] = {0};
    std::vector<int> slot;  // length key -> slice, or -1
    std::vector<Slice> sl;
    std::vector<Row> rows;
    std::vector<double> v;  // A: cumulative join weight; B: prefix sums along each row
    int topk(int k) const { return top[std::min(k, nhon)]; }
  };

  Problem p_;
  int R_ = 0, rc_[4] = {0, 0, 0, 0}, need_[4] = {0, 0, 0, 0};
  int ulo_[4][4], uhi_[4][4], hlo_[4], hhi_[4];
  int H_ = 0, nhon_ = 0, top_[17] = {0};  // unknown HCP; HCP of the k best unknown honours
  int t_ = 0, D_ = 1, sl_ = -1;
  int tr_[3] = {-1, -1, -1}, dlo_[3] = {0, 0, 0}, dhi_[3] = {0, 0, 0};  // kept HCP dimensions
  int lpow_[4] = {1, 1, 1, 1}, hpow_[4] = {1, 1, 1, 1}, LK_ = 1, HK_ = 1, needKey_ = 0;
  std::string reason_;
  Suit su_[4];
  Half half_[2];
  Holdings fixed_{};  // R_ <= 1: the only completion
  double Z_ = 0, T_ = 0;

  int topk(int k) const { return top_[std::min(k, nhon_)]; }
  int lcomp(int key, int r) const { return key / lpow_[r] % LR; }
  int hcomp(int key, int d) const { return key / hpow_[d] % HR; }
  int len_of(int key, int r, int n) const {  // cards of receiver r in a length key adding up to n
    if (r < R_ - 1) return lcomp(key, r);
    for (int q = 0; q < R_ - 1; q++) n -= lcomp(key, q);
    return n;
  }
  bool build_suit(int s);
  void fill_half(int x, const std::vector<int>& keys, bool prefix);
  template <class F>
  void visit_region(const Slice& b, const int* ha, F&& f) const;
  double region_mass(const Slice& b, const int* ha) const;
  template <class Rng>
  void split(int x, int L, int Hk, double total, Rng& rng, int* ui, int* hi) const;
  template <class Rng>
  void deal_suit(int s, int ui, int hi, Rng& rng, Holdings& d) const;
};

#ifdef HE_PROFILE  // -DHE_PROFILE: time each setup phase on stderr
inline void he_prof(std::chrono::steady_clock::time_point& t0, const char* what) {
  const auto t = std::chrono::steady_clock::now();
  fprintf(stderr, "  %-26s %8.2f ms\n", what, std::chrono::duration<double, std::milli>(t - t0).count());
  t0 = t;
}
#define HE_PROF(what) he_prof(prof_, what)
#else
#define HE_PROF(what) ((void)0)
#endif

inline ExactSampler::ExactSampler(const Problem& p) : p_(p) {
#ifdef HE_PROFILE
  auto prof_ = std::chrono::steady_clock::now();
#endif
  validate(p);
  // Complete hands receive nothing: check them against their own constraints once.
  for (int h = 0; h < 4; h++) {
    if (known_count(p, h) != 13) continue;
    Holdings only{};
    only[h] = p.known[h];
    Constraints c1;
    for (int s = 0; s < 4; s++) c1.len_lo[h][s] = p.con.len_lo[h][s], c1.len_hi[h][s] = p.con.len_hi[h][s];
    c1.hcp_lo[h] = p.con.hcp_lo[h];
    c1.hcp_hi[h] = p.con.hcp_hi[h];
    if (!c1.satisfied(only)) {
      reason_ = std::string(hand_name(h)) + "'s given cards break its own constraints";
      return;
    }
  }

  unsigned used[4] = {0, 0, 0, 0};
  for (int h = 0; h < 4; h++)
    for (int s = 0; s < 4; s++) used[s] |= p.known[h][s];
  std::vector<int> hv;  // HCP of each unknown honour
  for (int s = 0; s < 4; s++) {
    Suit& S = su_[s];
    for (int r = 12; r >= 0; r--) {
      if ((used[s] >> r) & 1) continue;
      if (r >= 9) S.hon[S.nh++] = r, hv.push_back(hcp_rank(r));
      else S.spot[S.ns++] = r;
    }
    S.n = S.nh + S.ns;
  }
  std::sort(hv.rbegin(), hv.rend());
  nhon_ = int(hv.size());
  for (int k = 0; k < nhon_; k++) top_[k + 1] = top_[k] + hv[k];
  H_ = top_[nhon_];

  // Receivers; the one needing the most cards goes last, its lengths are implied.
  int U = 0;
  for (int h = 0; h < 4; h++) {
    const int nd = 13 - known_count(p, h);
    if (nd > 0) rc_[R_] = h, need_[R_] = nd, R_++, U += nd;
  }
  if (R_ > 1) {
    int m = R_ - 1;
    for (int i = 0; i < R_; i++)
      if (need_[i] > need_[m]) m = i;
    std::swap(rc_[m], rc_[R_ - 1]);
    std::swap(need_[m], need_[R_ - 1]);
  }
  T_ = 1;  // U! / prod need!, as a product of binomials (each exact in a double)
  for (int i = 0, rem = U; i < R_; rem -= need_[i], i++) {
    double c = 1;
    for (int k = 1; k <= need_[i]; k++) c = c * (rem - need_[i] + k) / k;
    T_ *= c;
  }

  if (R_ <= 1) {  // nothing to choose: at most one hand takes every unknown card
    fixed_ = p.known;
    if (R_ == 1)
      for (int s = 0; s < 4; s++) fixed_[rc_[0]][s] |= uint16_t(~used[s] & 0x1FFF);
    if (p.con.satisfied(fixed_)) Z_ = 1;
    else reason_ = "the only possible deal breaks the constraints";
    return;
  }

  int width[4];
  for (int i = 0; i < R_; i++) {
    const int h = rc_[i];
    int kh = 0;
    for (int s = 0; s < 4; s++) {
      const int kl = popc(p.known[h][s]);
      kh += hcp_mask(p.known[h][s]);
      ulo_[i][s] = std::max(0, p.con.len_lo[h][s] - kl);
      uhi_[i][s] = std::min({need_[i], p.con.len_hi[h][s] - kl, su_[s].n});
      if (uhi_[i][s] < ulo_[i][s]) {
        reason_ = std::string(hand_name(h)) + "'s length limits cannot be met in " + "SHDC"[s];
        return;
      }
    }
    // The HCP this receiver can get at all: the best / worst honours its card count allows.
    const int mx = topk(need_[i]), mn = H_ - topk(U - need_[i]);
    hlo_[i] = std::max(mn, p.con.hcp_lo[h] - kh);
    hhi_[i] = std::min(mx, p.con.hcp_hi[h] - kh);
    if (hhi_[i] < hlo_[i]) {
      reason_ = std::string(hand_name(h)) + "'s HCP limits cannot be met";
      return;
    }
    width[i] = (hlo_[i] > mn || hhi_[i] < mx) ? hhi_[i] - hlo_[i] + 1 : 0;  // 0: cannot bind
  }

  // Kept HCP dimensions, narrowest window first; the widest is the prefix-sum dimension.
  int bind[4], nb = 0;
  for (int i = 0; i < R_; i++)
    if (width[i] > 0) bind[nb++] = i;
  for (int i = 1; i < nb; i++)  // insertion sort by width (at most 4)
    for (int j = i; j > 0 && width[bind[j]] < width[bind[j - 1]]; j--) std::swap(bind[j], bind[j - 1]);
  if (nb == R_) sl_ = bind[--nb];  // every window binds: the widest one becomes the slab
  t_ = nb;
  D_ = std::max(1, t_);
  for (int d = 0; d < t_; d++) tr_[d] = bind[d], dlo_[d] = hlo_[bind[d]], dhi_[d] = hhi_[bind[d]];
  for (int r = 1; r < R_; r++) lpow_[r] = lpow_[r - 1] * LR;
  LK_ = lpow_[R_ - 1];
  for (int d = 1; d <= D_; d++) hpow_[d] = hpow_[d - 1] * HR;
  HK_ = hpow_[D_];
  for (int r = 0; r < R_ - 1; r++) needKey_ += need_[r] * lpow_[r];

  for (int s = 0; s < 4; s++)
    if (!build_suit(s)) {
      reason_ = std::string("the length limits cannot all be met in ") + "SHDC"[s];
      return;
    }

  for (int x = 0; x < 2; x++) {
    Half& X = half_[x];
    std::vector<int> v;
    for (int s = 2 * x; s < 2 * x + 2; s++) {
      X.n += su_[s].n;
      for (int i = 0; i < su_[s].nh; i++) v.push_back(hcp_rank(su_[s].hon[i]));
    }
    std::sort(v.rbegin(), v.rend());
    X.nhon = int(v.size());
    for (int k = 0; k < X.nhon; k++) X.top[k + 1] = X.top[k] + v[k];
    X.H = X.top[X.nhon];
  }

  // Length marginals of each half (HCP ignored) decide which length vectors can pair up.
  std::vector<double> marg[2];
  for (int x = 0; x < 2; x++) {
    std::vector<double> m[2];
    for (int k = 0; k < 2; k++) {
      const Suit& S = su_[2 * x + k];
      m[k].assign(LK_, 0.0);
      for (int g = 0; g < S.ng; g++)
        for (const KV& e : S.gT[g]) m[k][e.first] += S.gsz[g] * e.second;
    }
    marg[x].assign(LK_, 0.0);
    for (int a : su_[2 * x].ul)
      for (int b : su_[2 * x + 1].ul) marg[x][a + b] += m[0][a] * m[1][b];
  }
  std::vector<int> keys[2];
  for (int L = 0; L < LK_; L++) {
    if (marg[0][L] <= 0) continue;
    bool ok = true;
    int sum = 0;
    for (int r = 0; r < R_ - 1; r++) ok &= lcomp(L, r) <= need_[r], sum += lcomp(L, r);
    const int last = half_[0].n - sum;
    if (!ok || last < 0 || last > need_[R_ - 1] || marg[1][needKey_ - L] <= 0) continue;
    keys[0].push_back(L);
    keys[1].push_back(needKey_ - L);
  }
  if (keys[0].empty()) {
    reason_ = "the length limits cannot all be met together";
    return;
  }
  HE_PROF("suits + length marginals");
  fill_half(0, keys[0], false);
  HE_PROF("half A");
  fill_half(1, keys[1], true);
  HE_PROF("half B");

  // Join: every A entry times the B mass it is compatible with; kept as a running total.
  Half& A = half_[0];
  const Half& B = half_[1];
  for (const Slice& a : A.sl) {
    const int bi = B.slot[needKey_ - a.L];
    for (int ri = 0; ri < a.nrow; ri++) {
      const Row& row = A.rows[a.row0 + ri];
      int ha[3] = {0, 0, 0};
      for (int d = 0; d < D_ - 1; d++) ha[d] = a.lo[d] + (ri / a.str[d]) % (a.hi[d] - a.lo[d] + 1);
      for (int k = 0; k < row.n; k++) {
        double& v = A.v[size_t(row.off) + k];
        double w = 0;
        if (v > 0 && bi >= 0) {
          ha[D_ - 1] = row.lo + k;
          w = v * region_mass(B.sl[bi], ha);
        }
        Z_ += w;
        v = Z_;
      }
    }
  }
  if (Z_ <= 0) reason_ = "no deal satisfies all the constraints together";
  HE_PROF("join");
}

inline bool ExactSampler::build_suit(int s) {
  static const double fact[14] = {1, 1, 2, 6, 24, 120, 720, 5040, 40320, 362880, 3628800,
                                  39916800, 479001600, 6227020800.0};
  Suit& S = su_[s];
  int ncode = 1;
  for (int i = 0; i < S.nh; i++) ncode *= R_;
  // Honour placements: class = honours per receiver; key = kept HCP.
  std::vector<int> cls(625, -1);
  struct Pl { int c, hk, code; };
  std::vector<Pl> pl;
  for (int code = 0; code < ncode; code++) {
    std::array<int, 4> c{0, 0, 0, 0};
    int hc[4] = {0, 0, 0, 0};
    for (int i = 0, x = code; i < S.nh; i++, x /= R_) c[x % R_]++, hc[x % R_] += hcp_rank(S.hon[i]);
    const int ck = c[0] + 5 * c[1] + 25 * c[2] + 125 * c[3];
    if (cls[ck] < 0) cls[ck] = int(S.cv.size()), S.cv.push_back(c);
    int hk = 0;
    for (int d = 0; d < t_; d++) hk += hc[tr_[d]] * hpow_[d];
    pl.push_back({cls[ck], hk, code});
  }
  S.nc = int(S.cv.size());
  for (const Pl& x : pl) S.hl.push_back(x.hk);
  std::sort(S.hl.begin(), S.hl.end());
  S.hl.erase(std::unique(S.hl.begin(), S.hl.end()), S.hl.end());
  S.nhk = int(S.hl.size());
  S.hix.assign(HK_, -1);
  for (int i = 0; i < S.nhk; i++) {
    S.hix[S.hl[i]] = i;
    std::array<int8_t, 4> cc{0, 0, 0, 0};
    for (int d = 0; d < D_; d++) cc[d] = int8_t(hcomp(S.hl[i], d));
    S.hlc.push_back(cc);
  }
  S.csize.assign(S.nc, 0.0);
  S.Pc.assign(size_t(S.nc) * S.nhk, 0.0);
  S.codes.assign(size_t(S.nc) * S.nhk, {});
  for (const Pl& x : pl) {
    const size_t i = size_t(x.c) * S.nhk + S.hix[x.hk];
    S.Pc[i] += 1;
    S.codes[i].push_back(uint8_t(x.code));
    S.csize[x.c] += 1;
  }
  S.P.assign(S.nc, {});
  for (int c = 0; c < S.nc; c++)
    for (int h = 0; h < S.nhk; h++)
      if (S.Pc[size_t(c) * S.nhk + h] > 0) S.P[c].push_back({S.hl[h], S.Pc[size_t(c) * S.nhk + h]});

  // Spot splits for each class: u cards per receiver, of which c are honours.
  S.T.assign(S.nc, {});
  const int last = R_ - 1;
  for (int c = 0; c < S.nc; c++) {
    const std::array<int, 4>& cv = S.cv[c];
    int lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
    for (int r = 0; r < last; r++) lo[r] = std::max(ulo_[r][s], cv[r]), hi[r] = uhi_[r][s];
    for (int u0 = lo[0]; u0 <= hi[0]; u0++)
      for (int u1 = lo[1]; u1 <= hi[1]; u1++)
        for (int u2 = lo[2]; u2 <= hi[2]; u2++) {
          const int u[3] = {u0, u1, u2};
          const int ulast = S.n - u0 - u1 - u2;
          if (ulast < std::max(ulo_[last][s], cv[last]) || ulast > uhi_[last][s]) continue;
          double den = fact[ulast - cv[last]];
          int key = 0;
          for (int r = 0; r < last; r++) den *= fact[u[r] - cv[r]], key += u[r] * lpow_[r];
          S.T[c].push_back({key, fact[S.ns] / den});
        }
  }
  for (int c = 0; c < S.nc; c++)
    for (const KV& e : S.T[c]) S.ul.push_back(e.first);
  std::sort(S.ul.begin(), S.ul.end());
  S.ul.erase(std::unique(S.ul.begin(), S.ul.end()), S.ul.end());
  S.nu = int(S.ul.size());
  if (S.nu == 0) return false;
  S.uix.assign(LK_, -1);
  for (int i = 0; i < S.nu; i++) {
    S.uix[S.ul[i]] = i;
    std::array<int8_t, 4> cc{0, 0, 0, 0};
    for (int r = 0; r < last; r++) cc[r] = int8_t(lcomp(S.ul[i], r));
    S.ulc.push_back(cc);
  }
  S.Tc.assign(size_t(S.nc) * S.nu, 0.0);
  S.w.assign(size_t(S.nu) * S.nhk, 0.0);
  for (int c = 0; c < S.nc; c++)
    for (const KV& e : S.T[c]) {
      const int ui = S.uix[e.first];
      S.Tc[size_t(c) * S.nu + ui] = e.second;
      for (const KV& f : S.P[c]) S.w[size_t(ui) * S.nhk + S.hix[f.first]] += e.second * f.second;
    }
  S.wrow.assign(S.nu + 1, 0);
  for (int i = 0; i < S.nu; i++) {
    for (int h = 0; h < S.nhk; h++)
      if (S.w[size_t(i) * S.nhk + h] > 0) S.wcol.push_back(h);
    S.wrow[i + 1] = int(S.wcol.size());
  }

  // Groups.  Given the honours of the receivers whose HCP is kept, the other honours can go
  // to the other receivers in K(c) = (rest)! / prod c_r! ways, whatever their HCP.  So
  // P_c = K(c) G_g, with g the kept receivers' counts, and sum_c T_c P_c = sum_g (sum_c
  // K(c) T_c) G_g: the half tables need only group pairs (1 group if no HCP is kept, 5 for
  // one kept receiver, 15 for two, all classes for three).
  static const double sf[5] = {1, 1, 2, 6, 24};
  std::vector<int> gid(625, -1), rep;
  std::vector<double> tl(LK_, 0.0);
  std::vector<std::vector<int>> members;
  for (int c = 0; c < S.nc; c++) {
    int gk = 0;
    for (int d = 0; d < t_; d++) gk = gk * 5 + S.cv[c][tr_[d]];
    if (gid[gk] < 0) gid[gk] = S.ng++, rep.push_back(c), members.emplace_back();
    members[gid[gk]].push_back(c);
  }
  auto K = [&](int c) {
    bool kept[4] = {false, false, false, false};
    for (int d = 0; d < t_; d++) kept[tr_[d]] = true;
    int rest = 0;
    double k = 1;
    for (int r = 0; r < R_; r++)
      if (!kept[r]) rest += S.cv[c][r], k /= sf[S.cv[c][r]];
    return k * sf[rest];
  };
  S.gT.assign(S.ng, {});
  S.gP.assign(S.ng, {});
  S.gsz.assign(S.ng, 0.0);
  S.gof.assign(S.nc, 0);
  S.Kc.assign(S.nc, 0.0);
  S.ckey.assign(S.nc, 0);
  for (int g = 0; g < S.ng; g++)
    for (int c : members[g]) S.gof[c] = g;
  for (int c = 0; c < S.nc; c++) {
    S.Kc[c] = K(c);
    for (int r = 0; r < last; r++) S.ckey[c] += S.cv[c][r] * lpow_[r];
  }
  // A suit without length limits (caps at what a hand needs never bind in a half table)
  // has the same spot table for every class, shifted by the honour counts.
  S.free = true;
  for (int r = 0; r < R_; r++) S.free &= ulo_[r][s] == 0 && uhi_[r][s] == std::min(need_[r], S.n);
  if (S.free) {
    int hi[3] = {0, 0, 0};
    for (int r = 0; r < last; r++) hi[r] = S.ns;
    for (int v0 = 0; v0 <= hi[0]; v0++)
      for (int v1 = 0; v1 <= hi[1]; v1++)
        for (int v2 = 0; v2 <= hi[2]; v2++) {
          const int v[3] = {v0, v1, v2};
          const int vl = S.ns - v0 - v1 - v2;
          if (vl < 0) continue;
          double den = fact[vl];
          int key = 0;
          for (int r = 0; r < last; r++) den *= fact[v[r]], key += v[r] * lpow_[r];
          S.M.push_back({key, fact[S.ns] / den});
        }
  }
  for (int g = 0; g < S.ng; g++) {
    const double k0 = K(rep[g]);
    for (const KV& f : S.P[rep[g]]) S.gP[g].push_back({f.first, f.second / k0}), S.gsz[g] += f.second / k0;
    std::vector<int> keys;
    for (int c : members[g]) {
      const double k = K(c);
      for (const KV& e : S.T[c]) {
        if (tl[e.first] == 0) keys.push_back(e.first);
        tl[e.first] += k * e.second;
      }
    }
    std::sort(keys.begin(), keys.end());
    for (int u : keys) S.gT[g].push_back({u, tl[u]}), tl[u] = 0;
  }
  return true;
}

inline void ExactSampler::fill_half(int x, const std::vector<int>& keys, bool prefix) {
  Half& X = half_[x];
  const Half& Y = half_[1 - x];
  const Suit& a = su_[2 * x];
  const Suit& b = su_[2 * x + 1];
  std::vector<int> want(LK_, -1);
  for (size_t i = 0; i < keys.size(); i++) want[keys[i]] = int(i);
#ifdef HE_PROFILE
  auto prof_ = std::chrono::steady_clock::now();
#endif

  // For every length vector L of this half that can pair with the other half: a list of
  // (pair, spot splits S(L; pair)); for every pair, its table of half HCP.  A pair is a
  // pair of groups, or, when neither suit has length limits, a total of honour counts.
  std::vector<std::vector<KV>> SL(keys.size()), Q(size_t(a.ng) * b.ng);
  std::vector<double> tl(LK_, 0.0), th(HK_, 0.0);
  std::vector<int> touched;
  auto fits = [&](const std::array<int, 4>& cv, const int* Lc) {  // honour counts within L
    for (int r = 0; r < R_ - 1; r++)
      if (cv[r] > Lc[r]) return false;
    return true;
  };
  auto comps = [&](int L, int* Lc) {
    Lc[0] = Lc[1] = Lc[2] = 0;
    for (int r = 0; r < R_ - 1; r++) Lc[r] = lcomp(L, r);
  };
  size_t nq = 0;
  for (int ga = 0; ga < a.ng; ga++)
    for (int gb = 0; gb < b.ng; gb++) {
      const int al = ga * b.ng + gb;
      touched.clear();
      for (const KV& e : a.gP[ga])
        for (const KV& f : b.gP[gb]) {
          const int k = e.first + f.first;
          if (th[k] == 0) touched.push_back(k);
          th[k] += e.second * f.second;
        }
      for (int k : touched) Q[al].push_back({k, th[k]}), th[k] = 0;
      nq += Q[al].size();
    }

  // Neither suit has length limits: S(L; ca, cb) = MM(L - ca - cb) with MM = M_a * M_b, so
  // class pairs with the same honour counts in total share one length column.  Merged, the
  // HCP lists are fewer and longer; used when their total is shorter.
  bool merged = false;
  if (a.free && b.free) {
    std::vector<int> cid(6561, -1), ckey;
    std::vector<std::array<int, 4>> ccv;
    std::vector<std::vector<std::pair<int, int>>> pairs;
    for (int ca = 0; ca < a.nc; ca++)
      for (int cb = 0; cb < b.nc; cb++) {
        int k9 = 0;
        for (int r = 0; r < R_; r++) k9 = k9 * 9 + a.cv[ca][r] + b.cv[cb][r];
        if (cid[k9] < 0) {
          cid[k9] = int(pairs.size());
          pairs.emplace_back();
          ckey.push_back(a.ckey[ca] + b.ckey[cb]);
          std::array<int, 4> cv{0, 0, 0, 0};
          for (int r = 0; r < R_; r++) cv[r] = a.cv[ca][r] + b.cv[cb][r];
          ccv.push_back(cv);
        }
        pairs[cid[k9]].push_back({ca, cb});
      }
    std::vector<std::vector<KV>> QC(pairs.size());
    size_t nqc = 0;
    for (size_t c = 0; c < pairs.size(); c++) {
      touched.clear();
      for (auto [ca, cb] : pairs[c])
        for (const KV& e : a.P[ca])
          for (const KV& f : b.P[cb]) {
            const int k = e.first + f.first;
            if (th[k] == 0) touched.push_back(k);
            th[k] += e.second * f.second;
          }
      for (int k : touched) QC[c].push_back({k, th[k]}), th[k] = 0;
      nqc += QC[c].size();
    }
    if (nqc < nq) {
      merged = true;
      std::vector<double> MM(LK_, 0.0);
      for (const KV& e : a.M)
        for (const KV& f : b.M) MM[e.first + f.first] += e.second * f.second;
      for (size_t i = 0; i < keys.size(); i++) {
        int Lc[3];
        comps(keys[i], Lc);
        for (size_t c = 0; c < pairs.size(); c++) {
          if (!fits(ccv[c], Lc)) continue;
          const double m = MM[keys[i] - ckey[c]];
          if (m > 0) SL[i].push_back({int(c), m});
        }
      }
      Q.swap(QC);
    }
  }

  // Otherwise per group pair, either convolving the group length tables, or, when one
  // suit has no length limits, convolving once per class of the other suit and looking
  // the rest up: Y_c = T_c * M, S(L; c, c') = Y_c(L - c').
  double cost_conv = 0, cost_free = 1e300;
  if (!merged) {
    double na = 0, nb = 0;
    for (int g = 0; g < a.ng; g++) na += double(a.gT[g].size());
    for (int g = 0; g < b.ng; g++) nb += double(b.gT[g].size());
    cost_conv = na * nb;
    if (a.free || b.free) {
      const Suit& o = b.free ? a : b;
      const Suit& f = b.free ? b : a;
      double no = 0;
      for (int c = 0; c < o.nc; c++) no += double(o.T[c].size());
      cost_free = no * double(f.M.size()) + 2.0 * double(keys.size()) * o.nc * f.nc;
    }
  }
  if (!merged && cost_free < cost_conv) {
    const bool bfree = b.free;
    const Suit& o = bfree ? a : b;
    const Suit& f = bfree ? b : a;
    std::vector<std::vector<double>> Yc(o.nc);
    for (int c = 0; c < o.nc; c++) {
      Yc[c].assign(LK_, 0.0);
      for (const KV& e : o.T[c])
        for (const KV& m : f.M) Yc[c][e.first + m.first] += e.second * m.second;
    }
    std::vector<double> acc(Q.size(), 0.0);
    for (size_t i = 0; i < keys.size(); i++) {
      int Lc[3];
      comps(keys[i], Lc);
      for (int cf = 0; cf < f.nc; cf++) {
        if (!fits(f.cv[cf], Lc)) continue;
        const int V = keys[i] - f.ckey[cf], gf = f.gof[cf];
        const double kf = f.Kc[cf];
        for (int co = 0; co < o.nc; co++) {
          const double y = Yc[co][V];
          if (y <= 0) continue;
          acc[bfree ? o.gof[co] * b.ng + gf : gf * b.ng + o.gof[co]] += kf * o.Kc[co] * y;
        }
      }
      for (size_t al = 0; al < acc.size(); al++)
        if (acc[al] > 0) SL[i].push_back({int(al), acc[al]}), acc[al] = 0;
    }
  } else if (!merged) {
    for (int ga = 0; ga < a.ng; ga++)
      for (int gb = 0; gb < b.ng; gb++) {
        const int al = ga * b.ng + gb;
        touched.clear();
        for (const KV& e : a.gT[ga])
          for (const KV& f : b.gT[gb]) {
            const int k = e.first + f.first;
            if (tl[k] == 0) touched.push_back(k);
            tl[k] += e.second * f.second;
          }
        for (int k : touched) {
          if (want[k] >= 0) SL[want[k]].push_back({al, tl[k]});
          tl[k] = 0;
        }
      }
  }

#ifdef HE_PROFILE
  {
    HE_PROF(merged ? "  length x HCP (merged)" : cost_free < cost_conv ? "  length x HCP (shifted)" : "  length x HCP (convolved)");
    size_t nsl = 0;
    nq = 0;
    for (auto& v : SL) nsl += v.size();
    for (auto& v : Q) nq += v.size();
    fprintf(stderr, "    %zu pairs: %zu length entries, %zu HCP entries\n", Q.size(), nsl, nq);
  }
#endif
  // One slice per length vector: a box of HCP values that can still lead to a valid
  // deal, stored as rows along the last kept dimension.
  X.slot.assign(LK_, -1);
  for (size_t i = 0; i < keys.size(); i++) {
    const int L = keys[i];
    Slice s;
    s.L = L;
    bool empty = false;
    for (int d = 0; d < D_; d++) {
      if (tr_[d] < 0) {
        s.lo[d] = s.hi[d] = 0;
        continue;
      }
      const int r = tr_[d], lx = len_of(L, r, X.n), ly = need_[r] - lx;
      s.lo[d] = std::max(0, dlo_[d] - std::min(Y.H, Y.topk(ly)));
      s.hi[d] = std::min({dhi_[d], X.H, X.topk(lx)});
      empty |= s.lo[d] > s.hi[d];
    }
    if (empty) {
      std::vector<KV>().swap(SL[i]);
      continue;
    }
    touched.clear();
    for (const KV& e : SL[i])
      for (const KV& f : Q[e.first]) {
        if (th[f.first] == 0) touched.push_back(f.first);
        th[f.first] += e.second * f.second;
      }
    std::vector<KV>().swap(SL[i]);
    s.nrow = 1;
    for (int d = 0; d < D_ - 1; d++) s.str[d] = s.nrow, s.nrow *= s.hi[d] - s.lo[d] + 1;
    s.row0 = int(X.rows.size());
    s.off = int(X.v.size());
    for (int ri = 0; ri < s.nrow; ri++) {
      int sf = 0, kf = 0;
      for (int d = 0; d < D_ - 1; d++) {
        const int f = s.lo[d] + (ri / s.str[d]) % (s.hi[d] - s.lo[d] + 1);
        sf += f;
        kf += f * hpow_[d];
      }
      int lo = s.lo[D_ - 1], hi = std::min(s.hi[D_ - 1], X.H - sf);
      if (sl_ >= 0) {
        lo = std::max(lo, H_ - hhi_[sl_] - Y.H - sf);
        hi = std::min(hi, H_ - hlo_[sl_] - sf);
      }
      const Row row{lo, std::max(0, hi - lo + 1), int(X.v.size())};
      if (prefix && row.n > 0) X.v.push_back(0.0);
      double acc = 0;
      for (int k = 0; k < row.n; k++) {
        const double w = th[kf + (lo + k) * hpow_[D_ - 1]];
        if (prefix) acc += w, X.v.push_back(acc);
        else X.v.push_back(w);
      }
      X.rows.push_back(row);
    }
    for (int k : touched) th[k] = 0;
    X.slot[L] = int(X.sl.size());
    X.sl.push_back(s);
  }
  HE_PROF("  slices");
}

// Calls f(row, lo, hi) for each B row segment compatible with A-side HCP `ha`.
template <class F>
void ExactSampler::visit_region(const Slice& b, const int* ha, F&& f) const {
  const Half& B = half_[1];
  int xl[3], xh[3], sa = 0;
  for (int d = 0; d < D_; d++) {
    xl[d] = std::max(b.lo[d], dlo_[d] - ha[d]);
    xh[d] = std::min(b.hi[d], dhi_[d] - ha[d]);
    if (xl[d] > xh[d]) return;
    sa += ha[d];
  }
  int slo = -1000, shi = 1000;  // limits on the B side's sum of kept HCP (the slab)
  if (sl_ >= 0) slo = H_ - hhi_[sl_] - sa, shi = H_ - hlo_[sl_] - sa;
  const int z = D_ - 1;
  auto line = [&](int ri, int sf) {
    const Row& row = B.rows[b.row0 + ri];
    const int lo = std::max({xl[z], row.lo, slo - sf});
    const int hi = std::min({xh[z], row.lo + row.n - 1, shi - sf});
    if (lo <= hi) f(row, lo, hi);
  };
  if (D_ == 1) {
    line(0, 0);
  } else if (D_ == 2) {
    for (int f0 = xl[0]; f0 <= xh[0]; f0++) line(f0 - b.lo[0], f0);
  } else {
    for (int f0 = xl[0]; f0 <= xh[0]; f0++)
      for (int f1 = xl[1]; f1 <= xh[1]; f1++) line((f0 - b.lo[0]) + (f1 - b.lo[1]) * b.str[1], f0 + f1);
  }
}

inline double ExactSampler::region_mass(const Slice& b, const int* ha) const {
  const double* P = half_[1].v.data();
  double m = 0;
  visit_region(b, ha, [&](const Row& row, int lo, int hi) {
    m += P[row.off + hi - row.lo + 1] - P[row.off + lo - row.lo];
  });
  return m;
}

// Split half x's entry (length key L, HCP key Hk, weight total) into its two suits.
template <class Rng>
void ExactSampler::split(int x, int L, int Hk, double total, Rng& rng, int* ui, int* hi) const {
  const Suit& a = su_[2 * x];
  const Suit& b = su_[2 * x + 1];
  int Lc[4] = {0, 0, 0, 0}, Hc[4] = {0, 0, 0, 0};
  for (int r = 0; r < R_ - 1; r++) Lc[r] = lcomp(L, r);
  for (int d = 0; d < D_; d++) Hc[d] = hcomp(Hk, d);
  const double t = unif(rng) * total;
  double acc = 0;
  for (int i = 0; i < a.nu; i++) {
    const auto& uc = a.ulc[i];
    if (uc[0] > Lc[0] || uc[1] > Lc[1] || uc[2] > Lc[2]) continue;
    const int j = b.uix[L - a.ul[i]];
    if (j < 0) continue;
    for (int e = a.wrow[i]; e < a.wrow[i + 1]; e++) {
      const int h = a.wcol[e];
      const auto& hc = a.hlc[h];
      if (hc[0] > Hc[0] || hc[1] > Hc[1] || hc[2] > Hc[2]) continue;
      const int g = b.hix[Hk - a.hl[h]];
      if (g < 0) continue;
      const double w = a.w[size_t(i) * a.nhk + h] * b.w[size_t(j) * b.nhk + g];
      if (w <= 0) continue;
      ui[0] = i, hi[0] = h, ui[1] = j, hi[1] = g;  // the last positive one is the fallback
      acc += w;
      if (t < acc) return;
    }
  }
}

template <class Rng>
void ExactSampler::deal_suit(int s, int ui, int hi, Rng& rng, Holdings& d) const {
  const Suit& S = su_[s];
  // class ~ spot splits x placements; then a placement of that class and HCP, uniformly
  double tot = 0;
  for (int c = 0; c < S.nc; c++) tot += S.Tc[size_t(c) * S.nu + ui] * S.Pc[size_t(c) * S.nhk + hi];
  double t = unif(rng) * tot;
  int cl = -1;
  for (int c = 0; c < S.nc; c++) {
    const double w = S.Tc[size_t(c) * S.nu + ui] * S.Pc[size_t(c) * S.nhk + hi];
    if (w <= 0) continue;
    cl = c;
    if (t < w) break;
    t -= w;
  }
  const auto& codes = S.codes[size_t(cl) * S.nhk + hi];
  int code = codes[bounded(rng, uint32_t(codes.size()))];
  int cnt[4] = {0, 0, 0, 0};
  for (int i = 0; i < S.nh; i++, code /= R_) {
    d[rc_[code % R_]][s] |= uint16_t(1u << S.hon[i]);
    cnt[code % R_]++;
  }
  int give[4], sum = 0;
  for (int r = 0; r < R_ - 1; r++) give[r] = S.ulc[ui][r] - cnt[r], sum += S.ulc[ui][r];
  give[R_ - 1] = S.n - sum - cnt[R_ - 1];
  int sp[9];
  for (int i = 0; i < S.ns; i++) sp[i] = S.spot[i];
  const int fill = S.ns - give[R_ - 1];
  for (int i = 0; i < fill; i++) std::swap(sp[i], sp[i + bounded(rng, uint32_t(S.ns - i))]);
  for (int r = 0, k = 0; r < R_; r++)
    for (int j = 0; j < give[r]; j++, k++) d[rc_[r]][s] |= uint16_t(1u << sp[k]);
}

template <class Rng>
Holdings ExactSampler::sample(Rng& rng) const {
  if (Z_ <= 0) throw std::runtime_error("no deal satisfies the constraints");
  if (R_ <= 1) return fixed_;
  const Half& A = half_[0];
  const Half& B = half_[1];
  // 1. A-side entry ({S,H}: lengths and kept HCP), weight A x (compatible B mass)
  size_t pos = size_t(std::upper_bound(A.v.begin(), A.v.end(), unif(rng) * Z_) - A.v.begin());
  if (pos >= A.v.size()) {  // rounding: the last entry with weight
    pos = A.v.size() - 1;
    while (pos > 0 && A.v[pos - 1] >= A.v[pos]) pos--;
  }
  const double wJ = A.v[pos] - (pos ? A.v[pos - 1] : 0.0);
  const int si = int(std::upper_bound(A.sl.begin(), A.sl.end(), pos,
                                      [](size_t q, const Slice& s) { return q < size_t(s.off); }) -
                     A.sl.begin()) - 1;
  const Slice& a = A.sl[si];
  const auto r0 = A.rows.begin() + a.row0;
  const int ri = int(std::upper_bound(r0, r0 + a.nrow, pos, [](size_t q, const Row& r) { return q < size_t(r.off); }) -
                     r0) - 1;
  const Row& ar = A.rows[a.row0 + ri];
  int ha[3] = {0, 0, 0};
  for (int d = 0; d < D_ - 1; d++) ha[d] = a.lo[d] + (ri / a.str[d]) % (a.hi[d] - a.lo[d] + 1);
  ha[D_ - 1] = ar.lo + int(pos - size_t(ar.off));

  // 2. B-side entry ({D,C}) among the compatible ones, weight B
  const int Ls = needKey_ - a.L;
  const Slice& b = B.sl[B.slot[Ls]];
  struct Cand { const Row* row; int lo, hi; double m; };
  Cand cand[441];
  int nc = 0;
  double tot = 0;
  const double* P = B.v.data();
  visit_region(b, ha, [&](const Row& row, int lo, int hi) {
    const double m = P[row.off + hi - row.lo + 1] - P[row.off + lo - row.lo];
    if (m > 0) cand[nc++] = {&row, lo, hi, m}, tot += m;
  });
  double t = unif(rng) * tot;
  int ci = nc - 1;
  for (int i = 0; i < nc; i++) {
    if (t < cand[i].m) { ci = i; break; }
    t -= cand[i].m;
  }
  const Cand& cc = cand[ci];
  const double* pr = P + cc.row->off;  // pr[k]: mass of the row before value row.lo + k
  const int lr = cc.row->lo;
  const double target = pr[cc.lo - lr] + unif(rng) * cc.m;
  int xb = int(std::upper_bound(pr + cc.lo - lr + 1, pr + cc.hi - lr + 2, target) - pr) - 1 + lr;
  if (xb > cc.hi) xb = cc.hi;
  while (xb > cc.lo && pr[xb - lr + 1] <= pr[xb - lr]) xb--;
  const int rb = int(cc.row - &B.rows[b.row0]);
  int hb[3] = {0, 0, 0};
  for (int d = 0; d < D_ - 1; d++) hb[d] = b.lo[d] + (rb / b.str[d]) % (b.hi[d] - b.lo[d] + 1);
  hb[D_ - 1] = xb;

  // 3. split each half into its two suits, 4. deal honours and spots
  int Hka = 0, Hkb = 0;
  for (int d = 0; d < D_; d++) Hka += ha[d] * hpow_[d], Hkb += hb[d] * hpow_[d];
  int ui[4], hi[4];
  split(0, a.L, Hka, wJ / tot, rng, ui, hi);
  split(1, Ls, Hkb, pr[xb - lr + 1] - pr[xb - lr], rng, ui + 2, hi + 2);
  Holdings d = p_.known;
  for (int s = 0; s < 4; s++) deal_suit(s, ui[s], hi[s], rng, d);
  return d;
}

}  // namespace he
