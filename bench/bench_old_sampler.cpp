// Time the original rejection sampler (generatesuit in dds/examples/evaluate.h).
// Unconstrained, every call is exactly one try, so time per call = time per try.
#include <chrono>

#include "../../dds/examples/evaluate.h"

int main() {
  srand(12345);
  constraints c;
  c.initialize();  // North fixed, no other limits
  // North: KQT987 AT2 K4 A5 in the old encoding (suit*13 + rank, rank 0 = '2')
  int nh[13] = {0 * 13 + 11, 0 * 13 + 10, 0 * 13 + 8, 0 * 13 + 7, 0 * 13 + 6, 0 * 13 + 5, 1 * 13 + 12,
                1 * 13 + 8,  1 * 13 + 0,  2 * 13 + 11, 2 * 13 + 2, 3 * 13 + 12, 3 * 13 + 3};
  vector<int> a(nh, nh + 13);
  a = complementdeck(a);
  const int n = 1000000;
  long sink = 0;
  auto t0 = std::chrono::steady_clock::now();
  for (int i = 0; i < n; i++) sink += generatesuit(c, a)[20];
  double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() / n;
  printf("original generatesuit: %.3f us per try (%d tries, sink %ld)\n", us, n, sink % 2);
  return 0;
}
