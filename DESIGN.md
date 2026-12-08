# Design notes and measurements

All timings were taken on this laptop: Intel i7-1260P (4 P-cores + 8 E-cores, 16 threads),
g++ 13.2 -O3, on mains power unless noted. On battery the double-dummy times are about 1.5x
slower (27.8 → 44 ms per deal on the same benchmark).

## 1. Which DDS, and how to call it

The old copy in `dds/` is **DDS 2.9.0** (2018, `DDS_VERSION 20900`). Upstream has since released
**v3.0.0** (May 2026) and **v3.1.0** (Aug 2026), and tagged **v3.1.1**. The release notes say 3.0
was much slower than 2.9 and that 3.1 restored 2.9 speed. 3.1's correctness fixes are in
`AnalysePlay` and par output, which this tool does not use. Upstream builds with Bazel (MSVC
on Windows); `build.py` compiles the 39 library sources directly with g++, with no source changes.

Benchmark: the same 320 deals (North KQT987 AT2 K4 A5, the rest random), full 5×4 table each
(`bench/bench_dds.cpp`):

| Calling pattern | ms per deal | deals/s |
|---|---|---|
| one thread, either version | 298 (2.9) / 308 (3.1.1) | 3.3 |
| **old code**: `CalcDDtable` one deal at a time, 2.9, 16 threads | 127.5 | 7.8 |
| `CalcAllTables`, 40 deals per call, 2.9 | 32.5 | 30.7 |
| `CalcAllTables`, 40 deals per call, 3.1.1 | 33.8 | 29.6 |
| **`CalcAllTablesX`, all deals in one call, 3.1.1** (used now) | **27.8** | **36.0** |
| N/S declarer only: `SolveAllBoards`, 2 leaders × 5 strains, 3.1.1 | 35.1 | 28.5 |

- **All configurations return identical trick counts** (320 deals × 20 results).
- **The calling pattern matters, not the version.** `CalcDDtable` solves one deal's 5 strains, so
  at most 5 threads are busy and the rest wait. Batching many deals keeps all 16 busy. That is
  4x, and 3.1's unbounded `CalcAllTablesX` with a work-stealing pool adds 17%.
- **Smaller batches lose time** waiting for the slowest deal at the end of each call. 64 deals per
  call cost 13% more per deal than 256, so the engine sizes calls to about 4 s each.
- **Solving only the N/S declarers is slower**, not faster. A full table reuses the transposition
  table across the four opening leaders, so the engine always solves full tables and lets you
  skip whole strains instead.

## 2. Exact sampling under constraints

### The problem

Any cards may be known: whole hands, part of a hand, or nothing at all. The *receivers* are the
hands still missing cards (up to four); receiver r needs n_r of the U unknown cards. Every hand
can have a length window per suit and an HCP window. These are stated on the whole hand and
turned into windows on the *unknown part* by subtracting what the known cards already give. We
want each valid completion with probability exactly 1/Z, where Z is the number of valid
completions.

### Why it factorises by suit

A completion is fixed suit by suit: who gets each unknown card of that suit. For suit s, let
u_{r,s} be the number of unknown cards receiver r gets in that suit, and h_{r,s} the HCP among
them. Then:

- **local constraints:** each u_{r,s} must lie in its per-suit length window;
- **global constraints:** Σ_s u_{r,s} = n_r (13 cards per hand), and Σ_s h_{r,s} must lie in r's HCP window.

So each suit is summarised by its vectors (u_s, h_s), and

    Z = Σ_{(u,h) per suit}  w_♠ · w_♥ · w_♦ · w_♣ · [global constraints on the sums]

    w_s(u, h) = Σ over placements φ of the suit's unknown honours (A K Q J) with HCP h
                of  m_s! / Π_r (u_r − c_r(φ))!      (c_r = honours r gets, m_s = unknown spot cards)

### Why a direct table is too big, and what shrinks it

The direct DP goes suit by suit and keeps every receiver's cards and HCP so far. With four
receivers, one length and one HCP follow from the totals, so the state is 14³ lengths × 41³ HCP
≈ 1.9×10⁸, and each suit has about 4×10⁴ options. That is the "10⁹ table". Five reductions bring
it down to at most 5×10⁶ stored entries and well under a second of setup:

1. **Keep only HCP windows that can bind.** A receiver's HCP is at most that of the best
   honours its card count allows, and at least what the others cannot absorb. A window covering
   that whole range costs nothing. "North exactly 28, the rest free" keeps one HCP dimension.
2. **One HCP is implied.** The total HCP is fixed. If every receiver's window binds, the tables
   keep all but the widest, and the widest is enforced on the sum of the others (the *slab*).
   That leaves at most 3 length and 3 HCP dimensions.
3. **Meet in the middle.** Half tables A = {♠,♥} and B = {♦,♣} are keyed by (lengths, HCP) of
   two suits: ≤ 1834 length vectors × ≤ 1771 HCP vectors. They are pruned further: a receiver
   holding k cards of a half has at most the HCP of the k best honours in it, and at least its
   minimum minus what the other half can supply. HCP is stored as rows along the widest kept
   dimension, holding only the values inside those limits.
4. **Join with prefix sums.** Lengths must add up exactly, so each A length vector meets one B
   length vector. The compatible HCP form a box, cut by the slab if there is one. The join loops
   over the two narrowest kept dimensions and reads prefix sums along the widest. Its cost is
   (A entries) × (width of window 1) × (width of window 2).
5. **Never multiply two suit tables.** That product would be ~4×10⁴ × 4×10⁴ again. See below.

### Building the half tables

- **Honour classes.** Group the placements of a suit's honours by *class*: how many honours
  each receiver holds (≤ 35 classes for 4 honours among 4 receivers). Within a class the spot
  cards depend only on the lengths, so the suit table is a sum over classes of a length table
  times an HCP table:

      w_s(u, h) = Σ_c T_c(u) P_c(h),   T_c(u) = m_s! / Π_r (u_r − c_r)!  within the windows,
                                       P_c(h) = placements in class c with HCP h.

  A half table is then Σ over class pairs of (T_ca ⊛ T_cb)(L) × (P_ca ⊛ P_cb)(H). Lengths and HCP
  are convolved separately and the results multiplied.
- **Groups.** If a receiver's HCP is not kept, its honours matter only through how many it has.
  So P_c = K(c) G_g: g is the class restricted to the kept receivers, and K(c) is the number of
  ways to share the remaining honours among the others. Classes collapse to 1 group when no HCP
  is kept, 5 for one kept receiver and 15 for two. For the "28 HCP" case that is 25 group pairs
  instead of 1225.
- **Suits without length limits.** There T_c(u) = M(u − c), one spot table shifted by the
  honour counts, so most convolutions become lookups:
  - one free suit in a half: one convolution per class of the other suit, then lookups;
  - both suits free: only the total counts ca + cb matter, which gives 165 merged pairs
    instead of 1225, each with one shared length column.

  The setup picks whichever of these does the least work.

### Sampling

1. Draw an A entry (L, H_A) with probability ∝ A(L, H_A) · (B mass compatible with it): binary
   search on the running total kept from the join.
2. Draw a compatible B entry ∝ B: first a row by its prefix-sum mass, then a value in the row.
3. Split each half entry into its two suits ∝ w_s1 · w_s2.
4. In each suit, draw the class ∝ T_c(u) P_c(h). Then draw a placement of that class and HCP
   uniformly, since they all have the same number of spot splits. Then shuffle the spot cards
   and hand them out.

Multiplying the conditional probabilities telescopes to 1/Z for every valid deal, so the
sampler is exactly uniform and never rejects. The setup also gives the **exact probability of
the constraint set** (Z / total), which the UI shows as you type.

### Measurements (`bench/bench_exact.cpp`)

| Case | Kept HCP dims | Setup | Entries | Memory | Per deal | p | Rejection per usable deal |
|---|---|---|---|---|---|---|---|
| nothing known, no constraints | 0 | 3 ms | 5.5k | 1 MB | 2.4 µs | 1 | 0.07 µs |
| nothing known; N exactly 28 HCP | 1 | 10 ms | 19k | 2 MB | 6.7 µs | 1.9×10⁻⁵ | 3.9 ms |
| nothing known; N 28, E/S/W 0–6 | 3 + slab | 32 ms | 0.41M | 10 MB | 58 µs | 1.0×10⁻⁵ | 7.7 ms |
| nothing known; N 15–17, E 8–12, S 6–10, W 3–11 | 3 + slab | 79 ms | 2.6M | 31 MB | 78 µs | 2.4×10⁻² | 2.9 µs |
| nothing known; all 7–13, W 4+ clubs | 3 + slab | 134 ms | 2.5M | 29 MB | 67 µs | 7.8×10⁻² | 0.9 µs |
| nothing known; N 15–17 5+♠, E 8–16 5+♥, S 0–2♠ | 2 | 11 ms | 0.21M | 4 MB | 18 µs | 9.0×10⁻⁴ | 89 µs |
| N ♠AKQ ♥A known; N 20–22 5–6♠, S 0–5 | 2 | 7 ms | 85k | 3 MB | 11 µs | 4.5×10⁻² | 1.6 µs |
| North complete; raise vs overcall | 2 | 0.4 ms | 9k | 0.2 MB | 3.0 µs | 9.6×10⁻³ | 5.5 µs |
| worst case: nothing known, everyone 0–20 | 3 + slab | 0.79 s | 4.8M | 53 MB | 96 µs | 0.97 | 0.08 µs |

- **Worst case.** The last row is the worst case found: four wide windows that all bind (each
  hand at most 20 of a possible 37). There the join visits about 21 × 21 rows per A entry. Such
  a set holds 97% of deals, so rejection would be the sensible sampler for it; the exact one
  still works.
- **Earlier version.** On the North-complete job, setup is now 0.4 ms instead of 10 ms and a
  deal 3 µs instead of 6 µs.

### Are tables on disk needed?

No. Everything depends on the known cards and the constraints. The longest setup above is under
a second and realistic ones take 0.1 s, which is less than five DD tables, so there is nothing
worth storing. The DD results cannot be tabled either: with North fixed there are 8.4×10¹⁶ deals
of the other 39 cards, so samples never repeat.

### Verification (`python build.py test`)

1. **Counts against brute force.** Every completion of a small case is enumerated and the DP count
   must match exactly:
   - North complete, 13 + 4 + 4 unknown cards (8 cases, up to 14.2M completions);
   - **no hand complete**, 3 + 3 + 3 + 4 unknown cards, with constraints on all four hands,
     including one hand pinned to an exact HCP (10 cases, 1.2M completions each);
   - two receivers (4 cases), one receiver and none (3 cases).
2. **Uniformity over individual deals.** Four cases (3 and 4 receivers, 360 to 8,370 valid deals)
   are sampled about 100 times per deal, with chi-square over every deal: chi²/df between 0.94
   and 1.08. No draw was ever invalid.
3. **Full deals.**
   - **No constraints:** the DP gives exactly 39!/(13!)³ (North known) and 52!/(13!)⁴ (nothing known).
   - **Exactly 28 HCP**, for each hand in turn: P = 1.8567729495×10⁻⁵. This matches to 10 digits
     a count over the 2¹⁶ subsets of the honours worth 28, Σ C(36, 13 − |S|) / C(52, 13).
   - **HCP windows on all four hands** (six sets, one impossible): Z matches to 11 digits a
     separate DP that places the 16 honours one at a time and then counts the spot-card fills.
   - **Length and HCP windows together:** nine sets, nothing known or North known, from
     3.5×10⁻⁴ to 9.8%. The DP probability agrees with 2M-try rejection sampling within
     1.8 standard errors, and both find the impossible set impossible.
4. **Marginals.** HCP and suit-length marginals from 400k exact draws match exact marginals
   computed with one DP per value. This was checked with North known and with nothing known
   (chi² at or below its degrees of freedom).

## 3. Sampling versus solving: is "rare = below 1/1000" the right line?

The cost per *usable* deal for each part:

| Part | Cost |
|---|---|
| rejection, original `generatesuit` (allocates vectors, `random_shuffle` with `rand()`) | 1.67 µs per try ÷ p |
| rejection, lean (`sampler.hpp`) | 0.18–0.22 µs per try ÷ p |
| exact DP sampler | 2–100 µs, plus 0.4–134 ms once (0.8 s in the worst case found) |
| double dummy, full table: old pattern / new batched | 127.5 ms / 27.8 ms |

With rejection, sampling takes (t_try/p) / (t_try/p + T_DD) of the total time:

| p (fraction of deals meeting the constraints) | 10^-2 | 10^-3 | 10^-4 | 10^-5 | 10^-6 |
|---|---|---|---|---|---|
| old code (1.67 µs, 127.5 ms) | 0.13% | 1.3% | 11.6% | 57% | 93% |
| lean rejection + new DD (0.2 µs, 27.8 ms) | 0.07% | 0.7% | 6.7% | 42% | 88% |

**Sampling and solving cost the same at p\* = t_try / T_DD.** That is ≈ 1.3×10^-5 for the old code
and ≈ 7×10^-6 for the new engine. A DD table costs as much as about 10^5 rejection tries, so
**1/1000 is about 100x too cautious.** At 1/1000 rejection is still only about 1% of the run.

In practice no threshold is needed, because the exact sampler is cheap in every regime. At most
100 µs per deal is 0.4% of a DD solve, and a realistic setup costs a few DD tables at most. So
the engine always uses it, whichever cards are known. Rejection remains as an option for
cross-checking.

**The bottleneck is double-dummy solving: over 99.9% of the time whatever the constraints.** The
remaining levers are all on that side:

- skip strains you do not need (time is roughly proportional to the number of strains);
- stop when the intervals are tight enough. At 1,000 deals a make probability is within about
  ±3 percentage points (95%) and expected tricks within about ±0.1;
- run on mains power (1.5x).

## 4. What is reported

- `hist[strain][declarer][tricks]`, accumulated over the solved deals. Strains are S H D C NT;
  declarers are N E S W, plus NS = max(N, S) and EW = max(E, W) per deal (the better-placed
  declarer). Everything else is derived from it.
- **Expected tricks:** mean ± 1.96·standard error.
- **P(make a contract at level L)** = P(tricks ≥ L + 6), with a 95% Wilson interval; also P(down 1)
  and P(down 2+).
- **Timing split:** time spent sampling and time spent in DDS, and the exact constraint probability.

## 5. Reproducing the numbers

```
# DDS 2.9 static library (from ../dds/src) for the comparison
mkdir -p build/dds29/obj && for f in ../dds/src/*.cpp; do g++ -std=c++11 -O3 -DNDEBUG -pthread -DDDS_THREADS_STL -I../dds/src -c $f -o build/dds29/obj/$(basename $f .cpp).o; done
ar rcs build/dds29/libdds29.a build/dds29/obj/*.o

cd bench
g++ -std=c++20 -O2 -DBENCH_DDS3 -I../third_party/dds-3.1.1/library/src bench_dds.cpp ../build/libdds3.a -o bench_dds3.exe -static -pthread
g++ -std=c++17 -O2 bench_dds.cpp ../build/dds29/libdds29.a -o bench_dds29.exe -static -pthread
./bench_dds29.exe single 0 320 v29.txt;  ./bench_dds3.exe batchX 0 320 v3.txt;  cmp v29.txt v3.txt
g++ -std=c++11 -O3 bench_old_sampler.cpp ../build/dds29/libdds29.a -o bench_old_sampler.exe -static -pthread
../build/handeval.exe bench ../jobs/raise_vs_overcall.txt    # exact vs lean rejection
g++ -std=c++20 -O3 -DNDEBUG -I../engine bench_exact.cpp -o bench_exact.exe -static
./bench_exact.exe                                            # the table in section 2
# -DHE_PROFILE on any program that includes sampler.hpp prints the time of each setup phase
```
