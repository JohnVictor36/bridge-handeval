// handeval.cpp -- Monte-Carlo double-dummy evaluation of a bridge hand.
//
//   handeval run   <job.txt | ->   sample deals, solve them with DDS, stream JSON lines
//   handeval check <job.txt | ->   only set up the sampler: feasibility + probability
//   handeval bench <job.txt | ->   time the exact and the rejection sampler
//
// Job file: one setting per line, '#' starts a comment.
//   N KQT987.AT2.K4.A5      known cards of a hand, PBN order S.H.D.C ('-' = none)
//   len E S 5 13            East holds 5..13 spades (whole hand, known cards included)
//   hcp E 11 15             East holds 11..15 HCP
//   samples 1000            deals to solve
//   strains SHDCN           strains to solve (N = notrump)
//   threads 0               DDS worker threads, 0 = all hardware threads
//   seed 0                  0 = random seed (the seed used is reported)
//   sampler exact           exact | reject
//   batch 0                 deals per DDS call, 0 = automatic
//   progress 1              seconds between progress lines
//   dump deals.txt          also write every deal with its DD table
//   contract 4S N           ignored here; the UI / CLI report these contracts
//
// Output (one JSON object per line):
//   setup    -> sampler, constraint probability, seed, DDS version
//   progress -> done, timing, hist[strain][declarer][tricks]
//   done     -> same as progress, final
//   error    -> message
// strain: S H D C N; declarer: N E S W, NS = max(N,S), EW = max(E,W); tricks 0..13.
#include <api/dll.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <random>
#include <sstream>
#include <thread>
#include <string>
#include <vector>

#include "sampler.hpp"

namespace {

using Clock = std::chrono::steady_clock;
double secs(Clock::time_point a, Clock::time_point b) { return std::chrono::duration<double>(b - a).count(); }

struct Job {
  he::Problem prob;
  long long samples = 1000;
  unsigned long long seed = 0;
  int threads = 0;
  int filter[5] = {0, 0, 0, 0, 0};  // DDS trumpFilter: 1 = skip the strain
  std::string sampler = "exact";
  int batch = 0;
  double progress = 1.0;
  std::string dump;
  double max_tries = 1e10;
};

std::string json_str(const std::string& s) {
  std::string o = "\"";
  for (char c : s) {
    if (c == '"' || c == '\\') o += '\\', o += c;
    else if (c == '\n') o += "\\n";
    else if (static_cast<unsigned char>(c) < 0x20) o += ' ';
    else o += c;
  }
  return o + "\"";
}

[[noreturn]] void fail(const std::string& msg) {
  printf("{\"type\":\"error\",\"message\":%s}\n", json_str(msg).c_str());
  fflush(stdout);
  exit(1);
}

int index_of(const char* set, char c, const char* what) {
  const char* p = strchr(set, toupper(static_cast<unsigned char>(c)));
  if (!c || !p) fail(std::string("unknown ") + what + " '" + c + "'");
  return int(p - set);
}

int hand_of(const std::string& t) {
  if (t.empty()) fail("missing hand");
  return index_of("NESW", t[0], "hand");
}

uint16_t parse_suit(const std::string& s) {
  static const char* rk = "23456789TJQKA";
  uint16_t m = 0;
  if (s == "-") return 0;
  for (size_t i = 0; i < s.size(); i++) {
    char c = char(toupper(static_cast<unsigned char>(s[i])));
    if (c == '1' && i + 1 < s.size() && s[i + 1] == '0') c = 'T', i++;
    const char* p = strchr(rk, c);
    if (!c || !p) fail(std::string("unknown card '") + s[i] + "' in " + s);
    const uint16_t b = uint16_t(1u << (p - rk));
    if (m & b) fail("card repeated in " + s);
    m |= b;
  }
  return m;
}

void parse_hand(const std::string& txt, std::array<uint16_t, 4>& out) {
  out = {0, 0, 0, 0};
  if (txt.empty() || txt == "-" || txt == "?") return;
  std::vector<std::string> parts(1);
  for (char c : txt) {
    if (c == '.') parts.emplace_back();
    else parts.back() += c;
  }
  if (parts.size() != 4) fail("hand '" + txt + "' must have four suits separated by dots (S.H.D.C)");
  for (int s = 0; s < 4; s++) out[s] = parse_suit(parts[s]);
}

Job parse_job(std::istream& in) {
  Job j;
  std::string line;
  int ln = 0;
  while (std::getline(in, line)) {
    ln++;
    if (auto h = line.find('#'); h != std::string::npos) line.erase(h);
    std::istringstream ss(line);
    std::string key;
    if (!(ss >> key)) continue;
    std::string k = key;
    for (char& c : k) c = char(tolower(static_cast<unsigned char>(c)));
    auto need_int = [&](int& v) {
      if (!(ss >> v)) fail("line " + std::to_string(ln) + ": expected a number");
    };
    if (k == "n" || k == "e" || k == "s" || k == "w" || k == "north" || k == "east" || k == "south" ||
        k == "west") {
      std::string h;
      ss >> h;
      parse_hand(h, j.prob.known[hand_of(k)]);
    } else if (k == "len") {
      std::string h, s;
      int lo, hi;
      ss >> h >> s;
      need_int(lo);
      need_int(hi);
      const int hh = hand_of(h), su = index_of("SHDC", s.empty() ? 0 : s[0], "suit");
      j.prob.con.len_lo[hh][su] = std::max(0, lo);
      j.prob.con.len_hi[hh][su] = std::min(13, hi);
    } else if (k == "hcp") {
      std::string h;
      int lo, hi;
      ss >> h;
      need_int(lo);
      need_int(hi);
      const int hh = hand_of(h);
      j.prob.con.hcp_lo[hh] = std::max(0, lo);
      j.prob.con.hcp_hi[hh] = std::min(40, hi);
    } else if (k == "samples") {
      ss >> j.samples;
    } else if (k == "seed") {
      ss >> j.seed;
    } else if (k == "threads") {
      need_int(j.threads);
    } else if (k == "strains") {
      std::string st;
      ss >> st;
      for (int i = 0; i < 5; i++) j.filter[i] = 1;
      for (char c : st) j.filter[index_of("SHDCN", c, "strain")] = 0;
    } else if (k == "sampler") {
      ss >> j.sampler;
      if (j.sampler != "exact" && j.sampler != "reject") fail("sampler must be exact or reject");
    } else if (k == "batch") {
      need_int(j.batch);
    } else if (k == "progress") {
      ss >> j.progress;
    } else if (k == "dump") {
      std::getline(ss >> std::ws, j.dump);
    } else if (k == "maxtries") {
      ss >> j.max_tries;
    } else if (k == "contract") {
      // read by the UI / CLI (handeval.py), not by the engine
    } else {
      fail("line " + std::to_string(ln) + ": unknown setting '" + key + "'");
    }
  }
  try {
    he::validate(j.prob);
  } catch (const std::exception& e) {
    fail(e.what());
  }
  if (j.samples < 1) fail("samples must be at least 1");
  return j;
}

std::string pbn(const he::Holdings& d) {
  static const char* rk = "23456789TJQKA";
  std::string o = "N:";
  for (int h = 0; h < 4; h++) {
    if (h) o += ' ';
    for (int s = 0; s < 4; s++) {
      if (s) o += '.';
      for (int r = 12; r >= 0; r--)
        if ((d[h][s] >> r) & 1) o += rk[r];
    }
  }
  return o;
}

long long hist[5][6][14];

void emit(const char* type, long long done, const Job& j, double elapsed, double sample_s, double dd_s,
          unsigned long long tries) {
  std::string o;
  o.reserve(8000);
  char buf[256];
  snprintf(buf, sizeof buf,
           "{\"type\":\"%s\",\"done\":%lld,\"samples\":%lld,\"elapsed\":%.3f,\"sample_s\":%.4f,\"dd_s\":%.3f,"
           "\"tries\":%llu,\"hist\":[",
           type, done, j.samples, elapsed, sample_s, dd_s, tries);
  o += buf;
  for (int st = 0; st < 5; st++) {
    o += st ? ",[" : "[";
    for (int dc = 0; dc < 6; dc++) {
      o += dc ? ",[" : "[";
      for (int t = 0; t < 14; t++) {
        if (t) o += ',';
        o += std::to_string(hist[st][dc][t]);
      }
      o += ']';
    }
    o += ']';
  }
  o += "]}\n";
  fputs(o.c_str(), stdout);
  fflush(stdout);
}

struct Samplers {
  std::unique_ptr<he::ExactSampler> exact;
  std::unique_ptr<he::RejectSampler> reject;
  std::string name;
  double setup_ms = 0;
};

Samplers make_sampler(const Job& j) {
  Samplers s;
  auto t0 = Clock::now();
  s.name = j.sampler;
  try {
    if (j.sampler == "exact") s.exact = std::make_unique<he::ExactSampler>(j.prob);
    else s.reject = std::make_unique<he::RejectSampler>(j.prob);
  } catch (const std::exception& e) {
    fail(e.what());
  }
  s.setup_ms = 1000 * secs(t0, Clock::now());
  return s;
}

// The exact sampler's tables, for the setup and check lines.
std::string table_info(const he::ExactSampler& ex) {
  char b[200];
  snprintf(b, sizeof b, "\"receivers\":%d,\"hcp_dims\":%d,\"slab\":%s,\"entries\":%zu", ex.receivers(), ex.hcp_dims(),
           ex.slab() ? "true" : "false", ex.table_entries());
  return b;
}

int cmd_check(const Job& j) {
  // Exact probability of the constraint set: the exact sampler's setup, without sampling.
  auto t0 = Clock::now();
  try {
    he::ExactSampler ex(j.prob);
    const double ms = 1000 * secs(t0, Clock::now());
    printf("{\"type\":\"check\",\"feasible\":%s,\"exact\":true,\"probability\":%.10g,\"valid\":%.10g,"
           "\"total\":%.10g,\"setup_ms\":%.2f,%s,\"reason\":%s}\n",
           ex.feasible() ? "true" : "false", ex.probability(), ex.valid_count(), ex.total_count(), ms,
           table_info(ex).c_str(), json_str(ex.reason()).c_str());
  } catch (const std::exception& e) {
    fail(e.what());
  }
  return 0;
}

int cmd_bench(const Job& j) {
  std::mt19937_64 rng(j.seed ? j.seed : 12345);
  he::Holdings d;
  try {
    auto t0 = Clock::now();
    he::ExactSampler ex(j.prob);
    auto t1 = Clock::now();
    printf("exact sampler : setup %.2f ms, constraint probability %.4e\n", 1000 * secs(t0, t1), ex.probability());
    printf("                %d receiving hands, %d HCP dimensions%s, %zu table entries\n", ex.receivers(),
           ex.hcp_dims(), ex.slab() ? " + 1 through their sum" : "", ex.table_entries());
    if (ex.feasible()) {
      const int n = 200000;
      unsigned sink = 0;
      for (int i = 0; i < n; i++) sink += ex.sample(rng)[1][0];
      printf("                %.3f us per deal (%d deals, sink %u)\n", 1e6 * secs(t1, Clock::now()) / n, n, sink & 1);
    }
  } catch (const std::exception& e) {
    printf("exact sampler : %s\n", e.what());
  }
  he::RejectSampler rj(j.prob);
  const long long n = 20000000;
  long long acc = 0;
  auto t0 = Clock::now();
  for (long long i = 0; i < n; i++) acc += rj.draw(rng, d);
  const double us = 1e6 * secs(t0, Clock::now()) / n;
  printf("reject sampler: %.4f us per try, acceptance %.4e (%lld of %lld)", us, double(acc) / n, acc, n);
  if (acc) printf(" -> %.3f us per accepted deal", us * n / acc);
  printf("\n");
  return 0;
}

int cmd_run(const Job& j) {
  Samplers sm = make_sampler(j);
  if (sm.exact && !sm.exact->feasible()) fail(sm.exact->reason());

  unsigned long long seed = j.seed;
  if (!seed) seed = (static_cast<unsigned long long>(std::random_device{}()) << 32) ^
                    static_cast<unsigned long long>(Clock::now().time_since_epoch().count());
  seed &= (1ULL << 53) - 1;  // exact in JSON / JavaScript, so a run can be repeated
  if (!seed) seed = 1;
  std::mt19937_64 rng(seed);

  InitializeStaticMemory();
  DDSInfo info;
  GetDDSInfo(&info);
  int workers = j.threads > 0 ? j.threads : int(std::thread::hardware_concurrency());

  printf("{\"type\":\"setup\",\"sampler\":\"%s\",\"seed\":%llu,\"setup_ms\":%.2f,\"threads\":%d,"
         "\"dds\":\"%d.%d.%d\"",
         sm.name.c_str(), seed, sm.setup_ms, workers, info.major, info.minor, info.patch);
  if (sm.exact)
    printf(",\"probability\":%.10g,\"valid\":%.10g,\"total\":%.10g,%s", sm.exact->probability(),
           sm.exact->valid_count(), sm.exact->total_count(), table_info(*sm.exact).c_str());
  printf("}\n");
  fflush(stdout);

  FILE* dump = nullptr;
  if (!j.dump.empty()) {
    dump = fopen(j.dump.c_str(), "w");
    if (!dump) fail("cannot write " + j.dump);
    fprintf(dump, "# deal (PBN, N E S W) | DD tricks per strain S H D C N, each as declarer N E S W\n");
  }

  memset(hist, 0, sizeof hist);
  std::vector<DdTableDeal> deals;
  std::vector<DdTableResults> res;
  std::vector<he::Holdings> hold;
  const auto start = Clock::now();
  auto last = start;
  double sample_s = 0, dd_s = 0;
  long long done = 0;
  int batch = j.batch > 0 ? j.batch : std::max(16, 2 * workers);
  unsigned long long tries = 0;

  while (done < j.samples) {
    const int k = int(std::min<long long>(batch, j.samples - done));
    deals.resize(k);
    res.resize(k);
    hold.resize(k);
    auto t0 = Clock::now();
    for (int i = 0; i < k; i++) {
      if (sm.exact) {
        hold[i] = sm.exact->sample(rng);
      } else {
        while (!sm.reject->draw(rng, hold[i])) {
          if ((sm.reject->tries & 0xFFFFF) == 0) {
            if (double(sm.reject->tries) > j.max_tries)
              fail("rejection sampler gave up after " + std::to_string(sm.reject->tries) + " tries");
            auto now = Clock::now();
            if (secs(last, now) >= j.progress) {
              emit("progress", done, j, secs(start, now), sample_s + secs(t0, now), dd_s, sm.reject->tries);
              last = now;
            }
          }
        }
      }
      for (int h = 0; h < 4; h++)
        for (int s = 0; s < 4; s++) deals[i].cards[h][s] = unsigned(hold[i][h][s]) << 2;
    }
    if (sm.reject) tries = sm.reject->tries;
    auto t1 = Clock::now();
    const int rc = CalcAllTablesX(k, deals.data(), -1, j.filter, res.data(), nullptr, j.threads);
    if (rc != RETURN_NO_FAULT) {
      char msg[80];
      ErrorMessage(rc, msg);
      fail(std::string("DDS error: ") + msg);
    }
    auto t2 = Clock::now();
    sample_s += secs(t0, t1);
    dd_s += secs(t1, t2);

    for (int i = 0; i < k; i++) {
      for (int st = 0; st < 5; st++) {
        if (j.filter[st]) continue;
        const int* t = res[i].res_table[st];
        for (int h = 0; h < 4; h++) hist[st][h][t[h]]++;
        hist[st][4][std::max(t[0], t[2])]++;
        hist[st][5][std::max(t[1], t[3])]++;
      }
      if (dump) {
        fprintf(dump, "%s |", pbn(hold[i]).c_str());
        for (int st = 0; st < 5; st++) {
          fprintf(dump, " %c", "SHDCN"[st]);
          for (int h = 0; h < 4; h++) {
            if (j.filter[st]) fprintf(dump, " -");
            else fprintf(dump, " %d", res[i].res_table[st][h]);
          }
        }
        fprintf(dump, "\n");
      }
    }
    done += k;

    // Small DDS calls lose time on the tail (the last boards run on few threads):
    // 64 deals per call cost ~13% more per deal than 256.  So after a quick first
    // call, aim for ~4 s per call and at least 8 deals per thread.
    if (j.batch <= 0 && dd_s > 0) {
      const double rate = done / dd_s;
      batch = int(std::clamp(rate * std::max(4.0, j.progress), 8.0 * workers, 1000.0));
    }
    auto now = Clock::now();
    if (done < j.samples && secs(last, now) >= j.progress) {
      emit("progress", done, j, secs(start, now), sample_s, dd_s, tries);
      last = now;
    }
  }
  if (dump) fclose(dump);
  emit("done", done, j, secs(start, Clock::now()), sample_s, dd_s, tries);
  return 0;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 3) {
    fprintf(stderr, "usage: handeval run|check|bench <job.txt | ->\n");
    return 2;
  }
  const std::string cmd = argv[1], path = argv[2];
  Job job;
  if (path == "-") {
    job = parse_job(std::cin);
  } else {
    std::ifstream f(path);
    if (!f) fail("cannot open " + path);
    job = parse_job(f);
  }
  if (cmd == "run") return cmd_run(job);
  if (cmd == "check") return cmd_check(job);
  if (cmd == "bench") return cmd_bench(job);
  fail("unknown command " + cmd);
}
