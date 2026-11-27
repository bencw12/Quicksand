// Native (OpenMP) prototypes of the PageRank kernels, used to pick the
// Quicksand designs before porting them.
//   prnative <graph.prg> gs|jacobi|blocked [P] [ST]
//     gs       GAP's PageRankPullGS on the compact graph
//     jacobi   same pull kernel, double-buffered contributions
//     blocked  2D cache-blocked Jacobi: dst chunks and src tiles of 64K
//              vertices, edges stored as (dst16, src16) per block. Threads are
//              split into P groups ("proclets"); every group copies each
//              super-tile (ST tiles) of contributions into its own buffer, as
//              a remote fetch would.
#include <omp.h>
#include <sys/resource.h>

#include <algorithm>
#include <barrier>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <vector>

#include "prg.hpp"

using ScoreT = float;
constexpr float kDamp = 0.85;
constexpr int kMaxIters = 1000;
#define kEps g_eps

static double now() {
  return std::chrono::duration<double>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct Graph {
  uint64_t V, E;
  std::vector<int64_t> off;
  std::vector<uint32_t> deg, nb;
};

static Graph load(const char *path) {
  Graph g;
  int fd = prg::open_ro(path);
  auto h = prg::read_header(fd);
  g.V = h.num_nodes;
  g.E = h.num_edges;
  g.off.resize(g.V + 1);
  g.deg.resize(g.V);
  g.nb.resize(g.E);
  prg::pread_full(fd, g.off.data(), (g.V + 1) * 8, prg::off_offsets());
  prg::pread_full(fd, g.deg.data(), g.V * 4, prg::off_degrees(g.V));
  prg::pread_full(fd, g.nb.data(), g.E * 4, prg::off_neighs(g.V));
  return g;
}

static double cpu_s() {
  struct rusage ru;
  getrusage(RUSAGE_SELF, &ru);
  return ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 + ru.ru_stime.tv_sec +
         ru.ru_stime.tv_usec / 1e6;
}
static double g_cpu0;

static const char *g_out = nullptr;
static double g_eps = 1e-4;

static void report(const char *name, int iters, double t, double err,
                   const std::vector<ScoreT> &s) {
  if (g_out) {
    FILE *f = fopen(g_out, "wb");
    fwrite(s.data(), sizeof(ScoreT), s.size(), f);
    fclose(f);
  }
  double cpu = cpu_s() - g_cpu0;
  printf("%s: cpu-s/iter=%.3f cores=%.2f\n", name, cpu / iters, cpu / t);
  double sum = 0;
  for (auto x : s) sum += x;
  printf("%s: iters=%d time=%.3fs per_iter=%.4fs err=%.3g sum=%.6f\n", name,
         iters, t, t / iters, err, sum);
  fflush(stdout);
}

static void run_gs(const Graph &g) {
  const ScoreT init = 1.0f / g.V, base = (1.0f - kDamp) / g.V;
  std::vector<ScoreT> scores(g.V, init), contrib(g.V);
  double t0 = now();
  g_cpu0 = cpu_s();
#pragma omp parallel for
  for (uint64_t n = 0; n < g.V; n++) contrib[n] = init / g.deg[n];
  int it;
  double error = 0;
  for (it = 0; it < kMaxIters; it++) {
    error = 0;
#pragma omp parallel for reduction(+ : error) schedule(dynamic, 16384)
    for (uint64_t u = 0; u < g.V; u++) {
      ScoreT in = 0;
      for (int64_t e = g.off[u]; e < g.off[u + 1]; e++) in += contrib[g.nb[e]];
      ScoreT old = scores[u];
      scores[u] = base + kDamp * in;
      error += fabs(scores[u] - old);
      contrib[u] = scores[u] / g.deg[u];
    }
    if (error < kEps) break;
  }
  report("gs", it + 1, now() - t0, error, scores);
}

static void run_jacobi(const Graph &g) {
  const ScoreT init = 1.0f / g.V, base = (1.0f - kDamp) / g.V;
  std::vector<ScoreT> scores(g.V, init), contrib(g.V);
  double t0 = now();
  g_cpu0 = cpu_s();
  int it;
  double error = 0;
  for (it = 0; it < kMaxIters; it++) {
#pragma omp parallel for
    for (uint64_t n = 0; n < g.V; n++) contrib[n] = scores[n] / g.deg[n];
    error = 0;
#pragma omp parallel for reduction(+ : error) schedule(dynamic, 16384)
    for (uint64_t u = 0; u < g.V; u++) {
      ScoreT in = 0;
      for (int64_t e = g.off[u]; e < g.off[u + 1]; e++) in += contrib[g.nb[e]];
      ScoreT nw = base + kDamp * in;
      error += fabs(nw - scores[u]);
      scores[u] = nw;
    }
    if (error < kEps) break;
  }
  report("jacobi", it + 1, now() - t0, error, scores);
}

// ---------------------------------------------------------------------------
// Blocked layout.
constexpr int kTileBits = 16;
constexpr uint32_t kTile = 1u << kTileBits;

struct Chunk {
  // blocks sorted by tile; block i covers edges[bstart[i], bstart[i+1])
  std::vector<uint32_t> btile;
  std::vector<uint32_t> bstart;
  std::vector<uint32_t> edges;  // (dst16 << 16) | src16
};

static void run_blocked(Graph &g, int P, int ST) {
  const uint64_t V = g.V;
  const uint32_t C = (V + kTile - 1) / kTile;  // chunks == tiles
  double tb = now();
  std::vector<Chunk> chunks(C);
#pragma omp parallel
  {
    std::vector<uint32_t> cnt(C), pos(C);
#pragma omp for schedule(dynamic, 1)
    for (uint32_t c = 0; c < C; c++) {
      uint64_t lo = (uint64_t)c * kTile, hi = std::min<uint64_t>(V, lo + kTile);
      std::fill(cnt.begin(), cnt.end(), 0);
      for (int64_t e = g.off[lo]; e < g.off[hi]; e++) cnt[g.nb[e] >> kTileBits]++;
      auto &ch = chunks[c];
      uint32_t n = 0;
      for (uint32_t t = 0; t < C; t++)
        if (cnt[t]) {
          ch.btile.push_back(t);
          ch.bstart.push_back(n);
          pos[t] = n;
          n += cnt[t];
        }
      ch.bstart.push_back(n);
      ch.edges.resize(n);
      for (uint64_t u = lo; u < hi; u++)
        for (int64_t e = g.off[u]; e < g.off[u + 1]; e++) {
          uint32_t v = g.nb[e];
          ch.edges[pos[v >> kTileBits]++] = ((u - lo) << 16) | (v & (kTile - 1));
        }
    }
  }
  printf("blocked build: %.2fs\n", now() - tb);
  // Free the CSR; the blocked layout replaces it.
  std::vector<int64_t>().swap(g.off);
  std::vector<uint32_t>().swap(g.nb);
  uint64_t nblocks = 0;
  for (auto &c : chunks) nblocks += c.btile.size();
  printf("blocks=%lu (%.1f edges/block)\n", nblocks, (double)g.E / nblocks);

  const ScoreT init = 1.0f / V, base = (1.0f - kDamp) / V;
  std::vector<ScoreT> scores(V, init), next(V, 0);
  int T = omp_get_max_threads();
  if (T % P) {
    fprintf(stderr, "threads must be a multiple of P\n");
    exit(1);
  }
  int TP = T / P;
  const uint32_t NST = (C + ST - 1) / ST;
  std::vector<std::unique_ptr<std::barrier<>>> gbar;
  std::vector<std::vector<ScoreT>> gbuf(P);
  for (int p = 0; p < P; p++) {
    gbar.emplace_back(std::make_unique<std::barrier<>>(TP));
    gbuf[p].resize((size_t)ST * kTile);
  }
  // Edge-balanced chunk ranges per group.
  std::vector<uint32_t> gb(P + 1, C);
  {
    uint64_t tot = 0, acc = 0;
    for (auto &c : chunks) tot += c.edges.size() + kTile / 8;
    int p = 0;
    gb[0] = 0;
    for (uint32_t c = 0; c < C && p < P; c++) {
      if (acc >= tot * p / P) gb[p++] = c;
      acc += chunks[c].edges.size() + kTile / 8;
    }
    gb[P] = C;
  }
  // Owners keep contributions (score / degree); a fetch is a plain copy.
  std::vector<ScoreT> contrib(V), contrib2(V);
  for (uint64_t v = 0; v < V; v++) contrib[v] = init / g.deg[v];
  std::vector<double> errs(T);
  double t0 = now();
  g_cpu0 = cpu_s();
  int it;
  double error = 0;
  double fetch_time = 0;
  for (it = 0; it < kMaxIters; it++) {
#pragma omp parallel
    {
      int tid = omp_get_thread_num(), p = tid / TP, lt = tid % TP;
      uint32_t c0 = gb[p], c1 = gb[p + 1];
      auto &buf = gbuf[p];
      auto &bar = *gbar[p];
      // per-chunk cursor into its block list
      std::vector<uint32_t> cur;
      for (uint32_t c = c0 + lt; c < c1; c += TP) cur.push_back(0);
      for (uint32_t st = 0; st < NST; st++) {
        uint32_t t0_ = st * ST, t1_ = std::min(C, t0_ + ST);
        // fetch: group threads copy slices of the super-tile
        uint64_t vlo = (uint64_t)t0_ * kTile,
                 vhi = std::min<uint64_t>(V, (uint64_t)t1_ * kTile);
        uint64_t n = vhi - vlo, a = vlo + n * lt / TP, b = vlo + n * (lt + 1) / TP;
        memcpy(buf.data() + (a - vlo), contrib.data() + a, (b - a) * sizeof(ScoreT));
        bar.arrive_and_wait();
        int k = 0;
        for (uint32_t c = c0 + lt; c < c1; c += TP, k++) {
          auto &ch = chunks[c];
          ScoreT *acc = next.data() + (uint64_t)c * kTile;
          uint32_t &i = cur[k];
          while (i < ch.btile.size() && ch.btile[i] < t1_) {
            const ScoreT *src = buf.data() + (uint64_t)(ch.btile[i] - t0_) * kTile;
            const uint32_t *e = ch.edges.data() + ch.bstart[i],
                           *ee = ch.edges.data() + ch.bstart[i + 1];
            for (; e < ee; e++) acc[*e >> 16] += src[*e & 0xffff];
            i++;
          }
        }
        bar.arrive_and_wait();
      }
      double err = 0;
      for (uint32_t c = c0 + lt; c < c1; c += TP) {
        uint64_t lo = (uint64_t)c * kTile, hi = std::min<uint64_t>(V, lo + kTile);
        for (uint64_t u = lo; u < hi; u++) {
          ScoreT nw = base + kDamp * next[u];
          err += fabs(nw - scores[u]);
          scores[u] = nw;
          next[u] = 0;
          contrib2[u] = nw / g.deg[u];
        }
      }
      errs[tid] = err;
    }
    error = 0;
    for (auto e : errs) error += e;
    contrib.swap(contrib2);
    if (error < kEps) break;
  }
  (void)fetch_time;
  char name[64];
  snprintf(name, sizeof(name), "blocked(P=%d,ST=%d)", P, ST);
  report(name, it + 1, now() - t0, error, scores);
}

int main(int argc, char **argv) {
  double t = now();
  Graph g = load(argv[1]);
  printf("load %.2fs V=%lu E=%lu threads=%d\n", now() - t, g.V, g.E,
         omp_get_max_threads());
  std::string mode = argv[2];
  if (getenv("PR_OUT")) g_out = getenv("PR_OUT");
  if (getenv("PR_EPS")) g_eps = atof(getenv("PR_EPS"));
  if (mode == "gs") run_gs(g);
  if (mode == "jacobi") run_jacobi(g);
  if (mode == "blocked")
    run_blocked(g, argc > 3 ? atoi(argv[3]) : 1, argc > 4 ? atoi(argv[4]) : 16);
  struct rusage ru;
  getrusage(RUSAGE_SELF, &ru);
  printf("maxrss=%.2fGB\n", ru.ru_maxrss / 1048576.0);
}
