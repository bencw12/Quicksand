// Greedy chunking of destination vertices: a chunk grows (in vertex order)
// until its distinct-source set would exceed CAP; a vertex whose own sources
// exceed CAP is split into pieces. Reports sum of distinct sources over
// chunks (the size of all request lists) relative to E.
//   chunkstats <graph.prg> CAP...
#include <omp.h>

#include <vector>

#include "prg.hpp"

int main(int argc, char **argv) {
  int fd = prg::open_ro(argv[1]);
  auto h = prg::read_header(fd);
  uint64_t V = h.num_nodes, E = h.num_edges;
  std::vector<int64_t> off(V + 1);
  prg::pread_full(fd, off.data(), (V + 1) * 8, prg::off_offsets());
  std::vector<uint32_t> nb(E);
  prg::pread_full(fd, nb.data(), E * 4, prg::off_neighs(V));
  for (int a = 2; a < argc; a++) {
    uint64_t cap = atoll(argv[a]);
    int T = omp_get_max_threads();
    std::vector<uint64_t> sum_d(T), nchunks(T), nsplit(T);
#pragma omp parallel
    {
      int t = omp_get_thread_num();
      // Each thread handles a contiguous vertex range; chunks never cross it.
      uint64_t lo = V * t / T, hi = V * (t + 1) / T;
      std::vector<uint32_t> stamp(V, UINT32_MAX);
      uint32_t cid = 0;
      uint64_t cur = 0;
      for (uint64_t u = lo; u < hi; u++) {
        // Count new sources u would add.
        uint64_t add = 0;
        for (int64_t e = off[u]; e < off[u + 1]; e++)
          if (stamp[nb[e]] != cid) add++;
        // (overcounts duplicates within u; fine for a stats tool)
        if (cur + add > cap && cur > 0) {
          sum_d[t] += cur;
          nchunks[t]++;
          cid++;
          cur = 0;
        }
        for (int64_t e = off[u]; e < off[u + 1]; e++) {
          uint32_t v = nb[e];
          if (stamp[v] != cid) {
            stamp[v] = cid;
            cur++;
            if (cur == cap) {
              sum_d[t] += cur;
              nchunks[t]++;
              nsplit[t]++;
              cid++;
              cur = 0;
            }
          }
        }
      }
      sum_d[t] += cur;
      nchunks[t]++;
    }
    uint64_t s = 0, n = 0, sp = 0;
    for (int t = 0; t < T; t++) s += sum_d[t], n += nchunks[t], sp += nsplit[t];
    printf("cap=%lu  sum_distinct=%.3fE  chunks=%lu  forced_splits=%lu\n", cap,
           (double)s / E, n, sp);
    fflush(stdout);
  }
}
