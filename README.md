# Hand evaluator

This tool estimates what a bridge hand is worth by double-dummy Monte Carlo.
You give the cards you know (whole hands, part of a hand, or none), optionally constrain all
four hands (length per suit, HCP), and it does the following:

1. It deals the unknown cards many times, *uniformly among the deals that meet the constraints*.
2. It solves every deal double dummy with DDS 3.1.1, using all CPU threads.
3. It reports the expected tricks and the probability of making any contract, with 95% intervals.

See [DESIGN.md](DESIGN.md) for how it works and what was measured.

## Quick start

**Windows.** The engine is prebuilt (`build/handeval.exe`), so only Python 3.8+ is needed.
Download the repository (*Code → Download ZIP*, or `git clone`), then in its folder:

```
python handeval.py              # opens the UI at http://127.0.0.1:8765
```

**macOS / Linux, or after changing the C++ code.** Build first with g++ 11 or newer (C++20):

```
python build.py                 # once, ~30 s: builds DDS 3.1.1 and the engine
python handeval.py
```

Other entry points:

```
python handeval.py run jobs/raise_vs_overcall.txt    # same engine, tables in the terminal
python handeval.py run jobs/strong_28.txt            # nothing known, North exactly 28 HCP
python build.py test                                 # correctness tests of the sampler (~40 s)
build/handeval.exe run job.txt                       # raw engine, JSON lines on stdout
```

You need g++ 11 or newer (Strawberry/MinGW g++ 13 works) and Python 3.8 or newer. The UI and
CLI use only the Python standard library.

## Using the UI

- **Hands.** Type the cards of each suit (`AKQT2`, `10` also works). Pasting `KQT987.AT2.K4.A5`
  into any suit box fills the whole hand. Any number of cards can be given, in any hand; no
  hand has to be complete. The remaining cards are dealt at random.
- **Constraints.** These are length per suit and HCP per hand, for any or all of the four hands,
  counted on the whole hand (given cards included). They are written as `5+`, `0-2`, `4` or `11-15`; blank means any. Below the
  grid the UI shows the exact fraction of all deals that meet them.
- **Run.** Choose the number of deals, the strains (skipping strains saves time) and the sampler.
  Results update live, and **Stop** keeps what has been solved so far.
- **Contracts.** Enter contracts such as `4S N`, `3NT S` or `6H NS`. `NS` / `EW` means the better
  declarer of the pair on each deal. Each card shows the make probability, its 95% interval,
  down 1 and down 2+. Clicking a card shows its trick distribution.
- **Make-probability grid.** This shows every level and strain for one declarer. Clicking a cell
  focuses that contract.
- **Past runs.** Every finished or stopped run is saved in `runs/`; the dropdown reopens it.
  `http://127.0.0.1:8765/#run=YYYYMMDD-HHMMSS` links to one directly. Ticking *save deals* also
  writes every deal with its DD table to `runs/<time>_deals.txt`.
- **job file ↓.** This downloads the current setup as a job file for the CLI.

## Job file

```
# hands: PBN order S.H.D.C, '-' for a void or for "nothing known"
N KQT987.AT2.K4.A5
# constraints on the whole hand: len <hand> <suit> <min> <max>, hcp <hand> <min> <max>
len S S 3 13
hcp S 6 10
len E H 5 13
hcp E 11 15
samples 1000        # deals to solve
strains SHDCN       # N = notrump
threads 0           # 0 = all hardware threads
seed 0              # 0 = random; the seed used is printed, so a run can be repeated
sampler exact       # exact | reject
contract 4S N       # CLI/UI only: contracts to report
```

## Files

| Path | What it is |
|---|---|
| `engine/sampler.hpp` | the exact (DP, meet-in-the-middle) sampler and the rejection sampler |
| `engine/handeval.cpp` | the engine: job parsing, sampling, batched DDS calls, JSON output |
| `engine/test_sampler.cpp` | tests: DP counts against brute force, uniformity, marginals |
| `handeval.py` | local web server and terminal CLI |
| `ui/index.html` | the UI (one file, no external dependencies) |
| `build.py` | builds `build/libdds3.a`, `build/handeval.exe` and `build/test_sampler.exe` |
| `third_party/dds-3.1.1` | upstream DDS v3.1.1 source (Apache 2.0) |
| `bench/` | the benchmarks behind the numbers in DESIGN.md |
| `jobs/` | example job files |

## Moving from the old programs

| Old | New |
|---|---|
| `evaluate_fixed_one` (input.txt: samples, hands) | `N <hand>` plus `samples`, or the UI |
| `evaluate_test_constraints` (is_fixed, HCP and length limits) | enter the fixed hands' cards; use `len` / `hcp` lines |
| output: expected tricks only | expected tricks, P(make) for every contract, trick distributions, 95% intervals |
