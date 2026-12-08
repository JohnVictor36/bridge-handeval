// Benchmark: DDS 2.9 vs DDS 3.1.1 on the workload of the hand evaluator
// (North fixed, East/South/West dealt at random, full DD table per deal).
//
//   bench_dds29.exe / bench_dds3.exe  <mode> <threads> <ndeals> <outfile>
//   mode: single  = CalcDDtable one deal at a time (what evaluate.h did)
//         batch40 = CalcAllTables, 40 deals per call
//         batchX  = CalcAllTablesX, all deals in one call (v3 only)
// Each run is a separate process so thread/memory setup never carries over.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#ifdef BENCH_DDS3
#include <api/dll.h>
typedef DdTableDeal TDeal;
typedef DdTableDeals TDeals;
typedef DdTableResults TRes;
typedef DdTablesRes TResAll;
#define RES(r) (r).res_table
#define NTABLES(d) (d).no_of_tables
#else
#include "../../dds/include/dll.h"
typedef ddTableDeal TDeal;
typedef ddTableDeals TDeals;
typedef ddTableResults TRes;
typedef ddTablesRes TResAll;
#define RES(r) (r).resTable
#define NTABLES(d) (d).noOfTables
#endif

// North: KQT987 AT2 K4 A5 (from Examples/input (3).txt). card = suit*13 + rank, rank 0 = '2'.
static std::vector<int> north() {
  const char* h[4] = {"KQT987", "AT2", "K4", "A5"};
  const char* rk = "23456789TJQKA";
  std::vector<int> v;
  for (int s = 0; s < 4; s++)
    for (const char* p = h[s]; *p; p++) v.push_back(s * 13 + int(strchr(rk, *p) - rk));
  return v;
}

static std::vector<TDeal> make_deals(int n) {
  std::mt19937_64 rng(20261203);
  std::vector<int> nh = north();
  std::vector<int> rest;
  for (int c = 0; c < 52; c++) {
    bool in = false;
    for (int x : nh) in |= (x == c);
    if (!in) rest.push_back(c);
  }
  std::vector<TDeal> out(n);
  for (int d = 0; d < n; d++) {
    std::shuffle(rest.begin(), rest.end(), rng);
    TDeal& t = out[d];
    memset(&t, 0, sizeof t);
    for (int c : nh) t.cards[0][c / 13] |= 4u << (c % 13);
    for (int i = 0; i < 39; i++) t.cards[1 + i / 13][rest[i] / 13] |= 4u << (rest[i] % 13);
  }
  return out;
}

int main(int argc, char** argv) {
  if (argc < 5) { fprintf(stderr, "usage: mode threads ndeals outfile\n"); return 2; }
  std::string mode = argv[1];
  int threads = atoi(argv[2]), n = atoi(argv[3]);
  std::vector<TDeal> deals = make_deals(n);
  std::vector<TRes> res(n);
  int filter[5] = {0, 0, 0, 0, 0};

  auto t0 = std::chrono::steady_clock::now();
#ifdef BENCH_DDS3
  InitializeStaticMemory();
#else
  SetMaxThreads(threads);
#endif
  auto t1 = std::chrono::steady_clock::now();

  if (mode == "single") {
    for (int d = 0; d < n; d++) {
#ifdef BENCH_DDS3
      int rc = CalcDDtableN(deals[d], &res[d], threads);
#else
      int rc = CalcDDtable(deals[d], &res[d]);
#endif
      if (rc != 1) { fprintf(stderr, "rc=%d\n", rc); return 1; }
    }
  } else if (mode == "batch40") {
    static TDeals ds;
    static TResAll rs;
    for (int d0 = 0; d0 < n; d0 += 40) {
      int k = std::min(40, n - d0);
      NTABLES(ds) = k;
      for (int i = 0; i < k; i++) ds.deals[i] = deals[d0 + i];
#ifdef BENCH_DDS3
      int rc = CalcAllTablesN(&ds, -1, filter, &rs, nullptr, threads);
#else
      int rc = CalcAllTables(&ds, -1, filter, &rs, nullptr);
#endif
      if (rc != 1) { fprintf(stderr, "rc=%d\n", rc); return 1; }
      for (int i = 0; i < k; i++) res[d0 + i] = rs.results[i];
    }
  } else if (mode == "batchX") {
#ifdef BENCH_DDS3
    int rc = CalcAllTablesX(n, deals.data(), -1, filter, res.data(), nullptr, threads);
    if (rc != 1) { fprintf(stderr, "rc=%d\n", rc); return 1; }
#else
    fprintf(stderr, "batchX is v3 only\n"); return 2;
#endif
  } else if (mode == "nsonly") {
#ifdef BENCH_DDS3
    // Only N/S as declarer: leaders E (decl N) and W (decl S), 5 strains -> 10 boards per deal.
    static Boards bo;
    static SolvedBoards so;
    for (int d0 = 0; d0 < n; d0 += 20) {
      int k = std::min(20, n - d0), b = 0;
      for (int i = 0; i < k; i++)
        for (int st = 0; st < 5; st++)
          for (int lead : {1, 3}) {
            Deal& dl = bo.deals[b];
            memset(&dl, 0, sizeof dl);
            dl.trump = st; dl.first = lead;
            memcpy(dl.remainCards, deals[d0 + i].cards, sizeof dl.remainCards);
            bo.target[b] = -1; bo.solutions[b] = 1; bo.mode[b] = 0; b++;
          }
      bo.no_of_boards = b;
      int rc = SolveAllBoardsBinN(&bo, &so, threads);
      if (rc != 1) { fprintf(stderr, "rc=%d\n", rc); return 1; }
      b = 0;
      for (int i = 0; i < k; i++) {
        memset(&res[d0 + i], 0, sizeof(TRes));
        for (int st = 0; st < 5; st++)
          for (int lead : {1, 3}) {
            int decl = (lead + 3) % 4;  // leader is declarer's LHO
            RES(res[d0 + i])[st][decl] = 13 - so.solved_board[b].score[0];
            b++;
          }
      }
    }
#else
    fprintf(stderr, "nsonly is v3 only\n"); return 2;
#endif
  }
  auto t2 = std::chrono::steady_clock::now();
  double init_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
  double ms = std::chrono::duration<double, std::milli>(t2 - t1).count();

  FILE* f = fopen(argv[4], "w");
  long sum = 0;
  for (int d = 0; d < n; d++) {
    for (int s = 0; s < 5; s++)
      for (int h = 0; h < 4; h++) { fprintf(f, "%d ", RES(res[d])[s][h]); sum += RES(res[d])[s][h]; }
    fprintf(f, "\n");
  }
  fclose(f);
  printf("%-8s threads=%2d deals=%4d  init %.0f ms  solve %.0f ms  -> %.3f ms/deal  (%.1f deals/s)  checksum %ld\n",
         mode.c_str(), threads, n, init_ms, ms, ms / n, 1000.0 * n / ms, sum);
  return 0;
}
