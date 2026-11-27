// prcheck <graph.prg> <reference.bin> <name=scores.bin>...
// For each score vector (V floats): sum, GAP verifier residual (L1 change of
// one more exact iteration), L1 / max-abs distance to the reference, and
// top-k agreement with the reference.
#include <omp.h>
#include <algorithm>
#include <cmath>
#include <numeric>
#include <string>
#include <vector>
#include "prg.hpp"

static std::vector<float> readf(const std::string &p, uint64_t V) {
  std::vector<float> v(V);
  FILE *f = fopen(p.c_str(), "rb");
  if (!f || fread(v.data(), 4, V, f) != V) { fprintf(stderr, "bad %s\n", p.c_str()); exit(1); }
  fclose(f);
  return v;
}
static std::vector<uint32_t> topk(const std::vector<float> &s, size_t k) {
  std::vector<uint32_t> idx(s.size());
  std::iota(idx.begin(), idx.end(), 0);
  std::partial_sort(idx.begin(), idx.begin() + k, idx.end(),
                    [&](uint32_t a, uint32_t b) { return s[a] > s[b] || (s[a] == s[b] && a < b); });
  idx.resize(k);
  return idx;
}
int main(int argc, char **argv) {
  int fd = prg::open_ro(argv[1]);
  auto h = prg::read_header(fd);
  uint64_t V = h.num_nodes, E = h.num_edges;
  std::vector<int64_t> off(V + 1);
  std::vector<uint32_t> deg(V), nb(E);
  prg::pread_full(fd, off.data(), (V + 1) * 8, prg::off_offsets());
  prg::pread_full(fd, deg.data(), V * 4, prg::off_degrees(V));
  prg::pread_full(fd, nb.data(), E * 4, prg::off_neighs(V));
  auto ref = readf(argv[2], V);
  auto rtop = topk(ref, 1000);
  printf("%-22s %9s %11s %11s %11s %9s %9s %9s\n", "version", "sum", "residual", "L1_vs_ref", "maxabs", "top10=", "top100=", "top1000~");
  for (int a = 2; a < argc; a++) {
    std::string arg = argv[a];
    auto eq = arg.find('=');
    std::string name = eq == std::string::npos ? arg : arg.substr(0, eq);
    auto s = readf(eq == std::string::npos ? arg : arg.substr(eq + 1), V);
    const float base = (1.0f - 0.85f) / V;
    double sum = 0, res = 0, l1 = 0, mx = 0;
#pragma omp parallel for reduction(+ : sum, res, l1) reduction(max : mx)
    for (uint64_t u = 0; u < V; u++) {
      double in = 0;
      for (int64_t e = off[u]; e < off[u + 1]; e++) in += (double)s[nb[e]] / deg[nb[e]];
      res += fabs(base + 0.85 * in - s[u]);
      sum += s[u];
      double d = fabs((double)s[u] - ref[u]);
      l1 += d;
      mx = std::max(mx, d);
    }
    auto t = topk(s, 1000);
    int e10 = 0, e100 = 0, ov = 0;
    for (int i = 0; i < 10; i++) e10 += t[i] == rtop[i];
    for (int i = 0; i < 100; i++) e100 += t[i] == rtop[i];
    std::vector<uint32_t> a1(t), b1(rtop);
    std::sort(a1.begin(), a1.end()); std::sort(b1.begin(), b1.end());
    std::vector<uint32_t> inter;
    std::set_intersection(a1.begin(), a1.end(), b1.begin(), b1.end(), std::back_inserter(inter));
    ov = inter.size();
    printf("%-22s %9.6f %11.3e %11.3e %11.3e %6d/10 %5d/100 %5d/1000\n", name.c_str(), sum, res, l1, mx, e10, e100, ov);
    fflush(stdout);
  }
}
