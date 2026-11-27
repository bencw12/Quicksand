// For P edge-balanced vertex-range partitions of a .prg graph, measure the
// 2D block structure that a partitioned pull PageRank would communicate:
//   src_mirrors(s,d) = distinct sources in partition s that have an edge into d
//   dst_mirrors(s,d) = distinct destinations in d with an in-edge from s
// Prints totals (as a fraction of E) and how many blocks fit 16-bit indices.
//   blockstats <graph.prg> P...
#include <omp.h>

#include <algorithm>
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
  printf("V=%lu E=%lu\n", V, E);

  for (int a = 2; a < argc; a++) {
    int P = atoi(argv[a]);
    // Edge-balanced boundaries: weight each vertex by in-degree + 1.
    std::vector<uint32_t> bound(P + 1);
    bound[0] = 0;
    bound[P] = V;
    uint64_t total = E + V, acc = 0;
    int p = 1;
    for (uint64_t v = 0; v < V && p < P; v++) {
      acc += off[v + 1] - off[v] + 1;
      if (acc >= total * p / P) bound[p++] = v + 1;
    }
    std::vector<uint32_t> part_of(V);
    for (int q = 0; q < P; q++)
      for (uint32_t v = bound[q]; v < bound[q + 1]; v++) part_of[v] = q;

    std::vector<uint64_t> src_m(P * (uint64_t)P), dst_m(P * (uint64_t)P),
        edges(P * (uint64_t)P);
#pragma omp parallel
    {
      std::vector<uint32_t> stamp(V, UINT32_MAX);
      std::vector<uint32_t> last_u(P, UINT32_MAX);
#pragma omp for schedule(dynamic, 1)
      for (int d = 0; d < P; d++) {
        for (uint32_t u = bound[d]; u < bound[d + 1]; u++) {
          for (int64_t e = off[u]; e < off[u + 1]; e++) {
            uint32_t v = nb[e];
            uint32_t s = part_of[v];
            edges[s * P + d]++;
            if (stamp[v] != (uint32_t)d) {
              stamp[v] = d;
              src_m[s * P + d]++;
            }
            if (last_u[s] != u) {
              last_u[s] = u;
              dst_m[s * P + d]++;
            }
          }
        }
      }
    }
    uint64_t sum_src = 0, sum_dst = 0, sum_src_off = 0, max_src = 0,
             big16 = 0, big16_edges = 0, max_pe = 0, min_pe = UINT64_MAX;
    for (int d = 0; d < P; d++) {
      uint64_t pe = 0;
      for (int s = 0; s < P; s++) {
        uint64_t i = s * P + d;
        sum_src += src_m[i];
        sum_dst += dst_m[i];
        if (s != d) sum_src_off += src_m[i];
        max_src = std::max(max_src, src_m[i]);
        if (src_m[i] > 65536) {
          big16++;
          big16_edges += edges[i];
        }
        pe += edges[i];
      }
      max_pe = std::max(max_pe, pe);
      min_pe = std::min(min_pe, pe);
    }
    printf(
        "P=%d  src_mirrors=%.3fE (offdiag %.3fE)  dst_mirrors=%.3fE  "
        "max_block_src=%lu  blocks>64K=%lu/%d (%.3fE)  part_edges[min,max]=%.1fM,%.1fM\n",
        P, (double)sum_src / E, (double)sum_src_off / E, (double)sum_dst / E,
        max_src, big16, P * P, (double)big16_edges / E, min_pe / 1e6,
        max_pe / 1e6);
    fflush(stdout);
  }
  return 0;
}
