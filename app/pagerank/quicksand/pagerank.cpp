// GAP PageRank (pull) on Quicksand, three ways.
//
//   remote      Fine-grained partition proclets own their in-edges and their
//               slice of outgoing_contrib (a sharded vector). Each worker
//               gathers the contributions of a chunk's in-neighbors from
//               their owners with batched RPCs (one index list per owner,
//               prefetched one chunk ahead). Gauss-Seidel like GAP: owners
//               update their slice in place.
//   replicated  One proclet per machine. Each holds its in-edges plus a full
//               replica of outgoing_contrib, runs GAP's pull GS over its range,
//               and pushes its updated slice to every other replica after
//               each iteration.
//   blocked     Fine-grained partition proclets, no replica and no mirror
//               metadata. Edges are stored in 2D cache blocks (64K-vertex
//               destination chunk x 64K-vertex source tile, 16-bit indices).
//               Each iteration streams dense 4 MB super-tiles of the
//               previous iteration's contributions from their owners
//               (prefetched), and accumulates block by block (Jacobi).
//   grid        Proclets sized for migration (tens of MB) and a fixed pool of
//               worker threads instead of one thread per proclet: VertPart
//               proclets hold the vertex state of a range, EdgePart proclets
//               hold blocks of a range's in-edges cut by source tile. See the
//               comment above MappedGraph. <P> is ignored, <threads/part> is
//               the number of workers; keys rc=<chunks per vertex range, 29>
//               emb=<MB of edges per EdgePart, 16> gdepth=<prefetch depth, 2>.
//               All proclets are created on the first server.
//
// usage (main server, after `--`):
//   pagerank <mode> <graph.prg> <P> <threads/part> <ip,ip,...> [key=val ...]
//     keys: st=<tiles per super-tile, 16> depth=<prefetch depth, 4>
//           chunk=<remote: dst vertices per gather batch, 4096>
//           iters=<max iterations, 1000> eps=<1e-4>
//           place=<n0,n1,...> proclets per server (default: even split)
#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <iostream>
#include <map>
#include <memory>
#include <numeric>
#include <sstream>
#include <string>
#include <vector>

#include <sys/mman.h>

#include "common.hpp"
#include "nu/cereal.hpp"
#include "nu/proclet.hpp"
#include "nu/runtime.hpp"
#include "nu/utils/future.hpp"
#include "nu/utils/mutex.hpp"
#include "nu/utils/thread.hpp"

using namespace pr;

namespace {

// Run f(tid) on n nu::Threads and join.
template <typename F>
void run_threads(int n, F &&f) {
  if (n == 1) {
    f(0);
    return;
  }
  std::vector<nu::Thread> ths;
  ths.reserve(n);
  for (int t = 0; t < n; t++) ths.emplace_back([&f, t] { f(t); });
  for (auto &th : ths) th.join();
}

uint64_t graph_nodes(const std::string &path) {
  int fd = prg::open_ro(path);
  auto h = prg::read_header(fd);
  ::close(fd);
  return h.num_nodes;
}

std::vector<std::pair<float, uint32_t>> local_top(const ScoreT *score_or_c,
                                                  const uint32_t *deg,
                                                  uint32_t lo, uint32_t n,
                                                  bool is_contrib, double *sum) {
  std::vector<std::pair<float, uint32_t>> top;
  double s = 0;
  for (uint32_t i = 0; i < n; i++) {
    float sc = is_contrib ? score_of(score_or_c[i], deg[i]) : score_or_c[i];
    s += sc;
    if (top.size() < 5 || sc > top.back().first) {
      top.emplace_back(sc, lo + i);
      std::sort(top.begin(), top.end(), std::greater<>());
      if (top.size() > 5) top.pop_back();
    }
  }
  *sum = s;
  return top;
}

}  // namespace

// ===========================================================================
// remote: sharded contributions, batched gathers.
class RemotePart {
 public:
  RemotePart(uint32_t id, std::string path, std::vector<uint32_t> bounds)
      : id_(id), bounds_(std::move(bounds)) {
    P_ = bounds_.size() - 1;
    lo_ = bounds_[id_];
    hi_ = bounds_[id_ + 1];
    V_ = graph_nodes(path);
    load_slice(path, lo_, hi_, &off_, &nb_, &deg_);
    otab_ = owner_table(bounds_, V_);
    uint32_t n = hi_ - lo_;
    scores_.assign(n, 1.0f / V_);
    contrib_.resize(n);
    for (uint32_t i = 0; i < n; i++) contrib_[i] = contrib_of(scores_[i], deg_[i]);
  }

  void set_peers(std::vector<nu::WeakProclet<RemotePart>> peers) {
    peers_ = std::move(peers);
  }

  std::vector<float> gather(std::vector<uint32_t> idx) {
    std::vector<float> out(idx.size());
    const float *c = contrib_.data() - lo_;
    for (size_t i = 0; i < idx.size(); i++) out[i] = c[idx[i]];
    return out;
  }

  IterResult iterate(int it, int nthreads, uint32_t chunk_v) {
    (void)it;
    const ScoreT base = (1.0f - kDamp) / V_;
    const uint32_t n = hi_ - lo_;
    const uint32_t nchunks = (n + chunk_v - 1) / chunk_v;
    std::atomic<uint32_t> next{0};
    std::vector<double> errs(nthreads);
    std::vector<PartStats> sts(nthreads);
    std::vector<bool> is_local(P_);
    for (uint32_t q = 0; q < P_; q++)
      is_local[q] = q == id_ || peers_[q].is_local();

    struct Batch {
      uint32_t c = UINT32_MAX;
      std::vector<nu::Future<std::vector<float>>> futs;  // per owner
      std::vector<std::vector<float>> vals;
    };

    run_threads(nthreads, [&](int t) {
      auto &st = sts[t];
      std::vector<std::vector<uint32_t>> idx(P_);
      auto prepare = [&](uint32_t c, Batch &b) {
        b.c = c;
        b.futs.clear();
        b.futs.resize(P_);
        b.vals.clear();
        b.vals.resize(P_);
        if (c >= nchunks) return;
        uint32_t u0 = c * chunk_v, u1 = std::min(n, u0 + chunk_v);
        for (uint64_t e = off_[u0]; e < off_[u1]; e++) {
          uint32_t v = nb_[e];
          uint32_t o = otab_[v >> kChunkBits];
          if (o != id_) idx[o].push_back(v);
        }
        for (uint32_t o = 0; o < P_; o++) {
          if (idx[o].empty()) continue;
          uint64_t bytes = idx[o].size() * 8ULL;
          (is_local[o] ? st.local_bytes : st.remote_bytes) += bytes;
          st.calls++;
          b.futs[o] = peers_[o].run_async(&RemotePart::gather, std::move(idx[o]));
          idx[o] = {};
        }
      };
      Batch cur, nxt;
      prepare(next.fetch_add(1), cur);
      double err = 0;
      while (cur.c < nchunks) {
        prepare(next.fetch_add(1), nxt);
        double tw = now_s();
        for (uint32_t o = 0; o < P_; o++)
          if (cur.futs[o]) cur.vals[o] = std::move(cur.futs[o].get());
        double tc = now_s();
        st.wait_s += tc - tw;
        std::vector<uint32_t> pos(P_, 0);
        const float *self = contrib_.data() - lo_;
        uint32_t u0 = cur.c * chunk_v, u1 = std::min(n, u0 + chunk_v);
        for (uint32_t u = u0; u < u1; u++) {
          ScoreT in = 0;
          for (uint64_t e = off_[u]; e < off_[u + 1]; e++) {
            uint32_t v = nb_[e];
            uint32_t o = otab_[v >> kChunkBits];
            in += o == id_ ? self[v] : cur.vals[o][pos[o]++];
          }
          ScoreT old = scores_[u];
          scores_[u] = base + kDamp * in;
          err += fabs(scores_[u] - old);
          contrib_[u] = contrib_of(scores_[u], deg_[u]);
        }
        st.compute_s += now_s() - tc;
        std::swap(cur, nxt);
      }
      errs[t] = err;
    });
    IterResult r;
    for (int t = 0; t < nthreads; t++) {
      r.error += errs[t];
      r.st.compute_s += sts[t].compute_s;
      r.st.wait_s += sts[t].wait_s;
      r.st.remote_bytes += sts[t].remote_bytes;
      r.st.local_bytes += sts[t].local_bytes;
      r.st.calls += sts[t].calls;
    }
    return r;
  }

  std::vector<float> final_scores() { return scores_; }

  Summary summary() {
    Summary s;
    s.top = local_top(scores_.data(), deg_.data(), lo_, hi_ - lo_, false, &s.sum);
    s.state_bytes = vbytes(off_) + vbytes(nb_) + vbytes(deg_) + vbytes(scores_) +
                    vbytes(contrib_) + vbytes(otab_);
    return s;
  }

 private:
  uint32_t id_, P_, lo_, hi_;
  uint64_t V_;
  std::vector<uint32_t> bounds_;
  std::vector<uint16_t> otab_;
  std::vector<uint64_t> off_;
  std::vector<uint32_t> nb_, deg_;
  std::vector<ScoreT> scores_, contrib_;
  std::vector<nu::WeakProclet<RemotePart>> peers_;
};

// ===========================================================================
// replicated: one proclet per machine, full replica of contributions.
class ReplicaPart {
 public:
  static constexpr uint32_t kPushPiece = 1u << 20;  // floats per put (4 MB)

  ReplicaPart(uint32_t id, std::string path, std::vector<uint32_t> bounds)
      : id_(id), bounds_(std::move(bounds)) {
    P_ = bounds_.size() - 1;
    lo_ = bounds_[id_];
    hi_ = bounds_[id_ + 1];
    V_ = graph_nodes(path);
    load_slice(path, lo_, hi_, &off_, &nb_, &deg_);
    uint32_t n = hi_ - lo_;
    scores_.assign(n, 1.0f / V_);
    replica_.resize(V_);
    for (uint32_t i = 0; i < n; i++)
      replica_[lo_ + i] = contrib_of(scores_[i], deg_[i]);
  }

  void set_peers(std::vector<nu::WeakProclet<ReplicaPart>> peers) {
    peers_ = std::move(peers);
  }

  void put(uint32_t a, std::vector<float> vals) {
    memcpy(replica_.data() + a, vals.data(), vals.size() * sizeof(float));
  }

  // Send our slice to every other replica.
  PartStats push() {
    PartStats st;
    double t0 = now_s();
    std::vector<nu::Future<void>> futs;
    for (uint32_t q = 0; q < P_; q++) {
      if (q == id_) continue;
      for (uint32_t a = lo_; a < hi_; a += kPushPiece) {
        uint32_t b = std::min(hi_, a + kPushPiece);
        std::vector<float> piece(replica_.data() + a, replica_.data() + b);
        ((peers_[q].is_local()) ? st.local_bytes : st.remote_bytes) +=
            (b - a) * 4ULL;
        st.calls++;
        futs.emplace_back(
            peers_[q].run_async(&ReplicaPart::put, a, std::move(piece)));
        if (futs.size() >= 16) {
          futs.front().get();
          futs.erase(futs.begin());
        }
      }
    }
    for (auto &f : futs) f.get();
    st.wait_s = now_s() - t0;
    return st;
  }

  IterResult iterate(int it, int nthreads) {
    (void)it;
    const ScoreT base = (1.0f - kDamp) / V_;
    const uint32_t n = hi_ - lo_;
    constexpr uint32_t kDyn = 16384;  // GAP's schedule(dynamic, 16384)
    std::atomic<uint32_t> next{0};
    std::vector<double> errs(nthreads);
    double t0 = now_s();
    run_threads(nthreads, [&](int t) {
      double err = 0;
      float *rep = replica_.data();
      for (;;) {
        uint32_t u0 = next.fetch_add(kDyn);
        if (u0 >= n) break;
        uint32_t u1 = std::min(n, u0 + kDyn);
        for (uint32_t u = u0; u < u1; u++) {
          ScoreT in = 0;
          for (uint64_t e = off_[u]; e < off_[u + 1]; e++) in += rep[nb_[e]];
          ScoreT old = scores_[u];
          scores_[u] = base + kDamp * in;
          err += fabs(scores_[u] - old);
          rep[lo_ + u] = contrib_of(scores_[u], deg_[u]);
        }
      }
      errs[t] = err;
    });
    IterResult r;
    r.error = std::accumulate(errs.begin(), errs.end(), 0.0);
    r.st.compute_s = now_s() - t0;
    return r;
  }

  std::vector<float> final_scores() { return scores_; }

  Summary summary() {
    Summary s;
    s.top = local_top(scores_.data(), deg_.data(), lo_, hi_ - lo_, false, &s.sum);
    s.state_bytes = vbytes(off_) + vbytes(nb_) + vbytes(deg_) + vbytes(scores_) +
                    vbytes(replica_);
    return s;
  }

 private:
  uint32_t id_, P_, lo_, hi_;
  uint64_t V_;
  std::vector<uint32_t> bounds_;
  std::vector<uint64_t> off_;
  std::vector<uint32_t> nb_, deg_;
  std::vector<ScoreT> scores_, replica_;
  std::vector<nu::WeakProclet<ReplicaPart>> peers_;
};

// ===========================================================================
// blocked: 2D cache blocks, dense super-tile streaming, Jacobi.
class BlockedPart {
 public:
  BlockedPart(uint32_t id, std::string path, std::vector<uint32_t> bounds)
      : id_(id), bounds_(std::move(bounds)) {
    P_ = bounds_.size() - 1;
    lo_ = bounds_[id_];
    hi_ = bounds_[id_ + 1];
    V_ = graph_nodes(path);
    T_ = (V_ + kChunk - 1) / kChunk;
    otab_ = owner_table(bounds_, V_);
    build_streaming(path);
    uint32_t n = hi_ - lo_;
    for (auto &c : contrib_) c.resize(n);
    for (uint32_t i = 0; i < n; i++)
      contrib_[0][i] = contrib_of(1.0f / V_, deg_[i]);
  }

  void set_peers(std::vector<nu::WeakProclet<BlockedPart>> peers) {
    peers_ = std::move(peers);
  }

  // Contributions [a, b) as of the start of iteration `it`.
  std::vector<float> get_contrib(int it, uint32_t a, uint32_t b) {
    const float *c = contrib_[it & 1].data() - lo_;
    return std::vector<float>(c + a, c + b);
  }

  IterResult iterate(int it, int nthreads, int st_tiles, int depth) {
    const ScoreT base = (1.0f - kDamp) / V_;
    const uint32_t n = hi_ - lo_;
    const float *R = contrib_[it & 1].data();
    float *W = contrib_[(it + 1) & 1].data();
    memset(W, 0, n * sizeof(float));
    const uint32_t NST = (T_ + st_tiles - 1) / st_tiles;
    const uint32_t nlc = (n + kChunk - 1) / kChunk;
    PartStats st;

    // A fetched super-tile: per-tile source pointers, owning storage.
    struct Fetch {
      uint32_t st;
      // (first tile, end tile, future)
      std::vector<std::tuple<uint32_t, uint32_t, nu::Future<std::vector<float>>>>
          futs;
      std::vector<std::vector<float>> bufs;
      std::vector<const float *> tile_ptr;
    };
    auto issue = [&](uint32_t s) {
      auto f = std::make_unique<Fetch>();
      f->st = s;
      uint32_t t0 = s * st_tiles, t1 = std::min<uint32_t>(T_, t0 + st_tiles);
      f->tile_ptr.resize(t1 - t0);
      uint32_t t = t0;
      while (t < t1) {
        uint32_t o = otab_[t];
        uint32_t te = t;
        while (te < t1 && otab_[te] == o) te++;
        uint32_t a = t * kChunk,
                 b = std::min<uint64_t>(V_, (uint64_t)te * kChunk);
        if (o == id_) {
          for (uint32_t x = t; x < te; x++)
            f->tile_ptr[x - t0] = R + (x * kChunk - lo_);
        } else {
          ((peers_[o].is_local()) ? st.local_bytes : st.remote_bytes) +=
              (b - a) * 4ULL;
          st.calls++;
          f->futs.emplace_back(
              t, te, peers_[o].run_async(&BlockedPart::get_contrib, it, a, b));
        }
        t = te;
      }
      return f;
    };
    auto wait = [&](Fetch &f) {
      uint32_t t0 = f.st * st_tiles;
      f.bufs.reserve(f.futs.size());
      for (auto &[ts, te, fut] : f.futs) {
        f.bufs.push_back(std::move(fut.get()));
        const float *p = f.bufs.back().data();
        for (uint32_t x = ts; x < te; x++)
          f.tile_ptr[x - t0] = p + (uint64_t)(x - ts) * kChunk;
      }
    };

    // Rotate the starting super-tile so that owners are not hit in lockstep.
    uint32_t s0 = (uint64_t)id_ * NST / P_;
    std::deque<std::unique_ptr<Fetch>> q;
    uint32_t issued = 0;
    auto issue_next = [&] {
      if (issued < NST) q.push_back(issue((s0 + issued++) % NST));
    };
    for (int d = 0; d < depth; d++) issue_next();

    for (uint32_t k = 0; k < NST; k++) {
      auto f = std::move(q.front());
      q.pop_front();
      issue_next();
      double tw = now_s();
      wait(*f);
      double tc = now_s();
      st.wait_s += tc - tw;
      uint32_t t0 = f->st * st_tiles, t1 = std::min<uint32_t>(T_, t0 + st_tiles);
      std::atomic<uint32_t> next{0};
      run_threads(nthreads, [&](int) {
        for (;;) {
          uint32_t lc = next.fetch_add(1);
          if (lc >= nlc) break;
          float *acc = W + (uint64_t)lc * kChunk;
          // blocks of this chunk with tile in [t0, t1)
          const uint16_t *tb = btile_.data() + cblk_[lc],
                         *te = btile_.data() + cblk_[lc + 1];
          const uint16_t *bi = std::lower_bound(tb, te, (uint16_t)t0);
          for (; bi < te && *bi < t1; bi++) {
            uint32_t i = bi - btile_.data();
            const float *src = f->tile_ptr[*bi - t0];
            const uint32_t *e = edges_.data() + bstart_[i],
                           *ee = edges_.data() + bstart_[i + 1];
            for (; e < ee; e++) acc[*e >> 16] += src[*e & 0xffff];
          }
        }
      });
      st.compute_s += now_s() - tc;
    }

    // Finalize: W becomes the next iteration's contributions.
    double tf = now_s();
    std::vector<double> errs(nthreads);
    run_threads(nthreads, [&](int t) {
      uint32_t a = (uint64_t)n * t / nthreads, b = (uint64_t)n * (t + 1) / nthreads;
      double err = 0;
      for (uint32_t u = a; u < b; u++) {
        ScoreT nw = base + kDamp * W[u];
        err += fabs(nw - score_of(R[u], deg_[u]));
        W[u] = contrib_of(nw, deg_[u]);
      }
      errs[t] = err;
    });
    st.compute_s += now_s() - tf;
    IterResult r;
    r.error = std::accumulate(errs.begin(), errs.end(), 0.0);
    r.st = st;
    last_it_ = it;
    return r;
  }

  std::vector<float> final_scores() {
    const float *c = contrib_[(last_it_ + 1) & 1].data();
    std::vector<float> out(hi_ - lo_);
    for (uint32_t i = 0; i < out.size(); i++) out[i] = score_of(c[i], deg_[i]);
    return out;
  }

  Summary summary() {
    Summary s;
    const float *c = contrib_[(last_it_ + 1) & 1].data();
    s.top = local_top(c, deg_.data(), lo_, hi_ - lo_, true, &s.sum);
    s.state_bytes = vbytes(edges_) + vbytes(btile_) + vbytes(bstart_) +
                    vbytes(cblk_) + vbytes(deg_) + vbytes(contrib_[0]) +
                    vbytes(contrib_[1]) + vbytes(otab_);
    return s;
  }

 private:
  uint32_t id_, P_, lo_, hi_, T_;
  uint64_t V_;
  int last_it_ = 0;
  std::vector<uint32_t> bounds_;
  std::vector<uint16_t> otab_;
  std::vector<uint32_t> deg_;
  std::vector<ScoreT> contrib_[2];
  // Blocks: chunk lc has blocks [cblk_[lc], cblk_[lc+1]); block i has source
  // tile btile_[i] and edges [bstart_[i], bstart_[i+1]) of (dst16<<16|src16).
  std::vector<uint32_t> cblk_, bstart_, edges_;
  std::vector<uint16_t> btile_;
  std::vector<nu::WeakProclet<BlockedPart>> peers_;

  // Read the slice one 64K-vertex chunk at a time and lay its edges out in
  // blocks directly, so the raw CSR never exists in full (proclet heap memory
  // is not returned to the OS, so a transient copy would stay in RSS).
  void build_streaming(const std::string &path) {
    int fd = prg::open_ro(path);
    uint32_t n = hi_ - lo_;
    uint32_t nlc = (n + kChunk - 1) / kChunk;
    std::vector<int64_t> off(n + 1);
    prg::pread_full(fd, off.data(), (n + 1) * 8ULL, prg::off_offsets() + lo_ * 8ULL);
    deg_.resize(n);
    prg::pread_full(fd, deg_.data(), n * 4ULL, prg::off_degrees(V_) + lo_ * 4ULL);
    // Count blocks first so every array is allocated exactly once.
    uint64_t m = off[n] - off[0];
    edges_.resize(m);
    cblk_.reserve(nlc + 1);
    cblk_.push_back(0);
    std::vector<uint32_t> cnt(T_), pos(T_), nb;
    uint64_t base = 0;
    for (uint32_t lc = 0; lc < nlc; lc++) {
      uint32_t u0 = lc * kChunk, u1 = std::min(n, u0 + kChunk);
      uint64_t e0 = off[u0], e1 = off[u1];
      {
        nb.resize(e1 - e0);
        prg::pread_full(fd, nb.data(), (e1 - e0) * 4, prg::off_neighs(V_) + e0 * 4);
      }
      std::fill(cnt.begin(), cnt.end(), 0);
      for (auto v : nb) cnt[v >> kChunkBits]++;
      uint64_t p = base;
      for (uint32_t t = 0; t < T_; t++)
        if (cnt[t]) {
          btile_.push_back(t);
          bstart_.push_back(p);
          pos[t] = p;
          p += cnt[t];
        }
      cblk_.push_back(btile_.size());
      for (uint32_t u = u0; u < u1; u++)
        for (int64_t e = off[u]; e < off[u + 1]; e++) {
          uint32_t v = nb[e - e0];
          edges_[pos[v >> kChunkBits]++] = ((u - u0) << 16) | (v & 0xffff);
        }
      base = p;
    }
    bstart_.push_back(base);
    btile_.shrink_to_fit();
    bstart_.shrink_to_fit();
    ::close(fd);
  }
};

// ===========================================================================
// grid: proclets sized for migration (tens of MB), threads decoupled from
// proclets.
//
// Vertices are cut into ranges of `rc` 64K-vertex chunks. A VertPart proclet
// per range holds its out-degrees, contributions (two generations) and the
// accumulator. The in-edges of a range are cut by source tile into EdgePart
// proclets of about `emb` MB of edges each (2D blocks like "blocked"). A fixed
// pool of worker threads (not one thread per proclet) calls
// EdgePart::iterate() on every EdgePart: it streams the previous iteration's
// contributions of its source tiles from the VertParts, accumulates into a
// local buffer and adds that into its range's VertPart. Then every VertPart
// finalizes (Jacobi, like "blocked").
//
// The graph file is mmap'ed while a proclet is built so that nothing
// transient lands in its heap (heap memory is never returned, and the heap is
// what gets migrated); proclets must not be migrated while they are built.
struct MappedGraph {
  int fd;
  uint8_t *base;
  uint64_t len, V;
  const int64_t *off;
  const uint32_t *deg, *nb;
  explicit MappedGraph(const std::string &path) {
    fd = prg::open_ro(path);
    auto h = prg::read_header(fd);
    V = h.num_nodes;
    len = prg::off_neighs(V) + h.num_edges * 4ULL;
    base = (uint8_t *)mmap(nullptr, len, PROT_READ, MAP_SHARED, fd, 0);
    BUG_ON(base == MAP_FAILED);
    off = (const int64_t *)(base + prg::off_offsets());
    deg = (const uint32_t *)(base + prg::off_degrees(V));
    nb = (const uint32_t *)(base + prg::off_neighs(V));
  }
  ~MappedGraph() {
    munmap(base, len);
    ::close(fd);
  }
};

class VertPart {
 public:
  VertPart(std::string path, uint32_t lo, uint32_t hi) : lo_(lo), hi_(hi) {
    MappedGraph g(path);
    V_ = g.V;
    uint32_t n = hi_ - lo_;
    deg_.assign(g.deg + lo_, g.deg + hi_);
    for (auto &c : contrib_) c.resize(n);
    for (uint32_t i = 0; i < n; i++)
      contrib_[0][i] = contrib_of(1.0f / V_, deg_[i]);
    acc_.assign(n, 0);
  }

  // Contributions [a, b) as of the start of iteration `it`.
  std::vector<float> get_contrib(int it, uint32_t a, uint32_t b) {
    const float *c = contrib_[it & 1].data() - lo_;
    return std::vector<float>(c + a, c + b);
  }

  // Add one EdgePart's partial sums for the whole range.
  void add(std::vector<float> part) {
    mu_.lock();
    for (uint32_t i = 0; i < part.size(); i++) acc_[i] += part[i];
    mu_.unlock();
  }

  double finalize(int it) {
    const ScoreT base = (1.0f - kDamp) / V_;
    const float *R = contrib_[it & 1].data();
    float *W = contrib_[(it + 1) & 1].data();
    double err = 0;
    for (uint32_t u = 0; u < hi_ - lo_; u++) {
      ScoreT nw = base + kDamp * acc_[u];
      err += fabs(nw - score_of(R[u], deg_[u]));
      W[u] = contrib_of(nw, deg_[u]);
      acc_[u] = 0;
    }
    last_it_ = it;
    return err;
  }

  std::vector<float> final_scores() {
    const float *c = contrib_[(last_it_ + 1) & 1].data();
    std::vector<float> out(hi_ - lo_);
    for (uint32_t i = 0; i < out.size(); i++) out[i] = score_of(c[i], deg_[i]);
    return out;
  }

  Summary summary() {
    Summary s;
    const float *c = contrib_[(last_it_ + 1) & 1].data();
    s.top = local_top(c, deg_.data(), lo_, hi_ - lo_, true, &s.sum);
    s.state_bytes = vbytes(deg_) + vbytes(contrib_[0]) + vbytes(contrib_[1]) +
                    vbytes(acc_);
    return s;
  }

 private:
  uint32_t lo_, hi_;
  uint64_t V_;
  int last_it_ = 0;
  std::vector<uint32_t> deg_;
  std::vector<ScoreT> contrib_[2], acc_;
  nu::Mutex mu_;
};

class EdgePart {
 public:
  // In-edges of vertices [lo, hi) (range `r`) whose source is in tiles
  // [ta, tb). `rc` = chunks per vertex range.
  EdgePart(std::string path, uint32_t r, uint32_t lo, uint32_t hi, uint32_t ta,
           uint32_t tb, uint32_t rc)
      : r_(r), lo_(lo), hi_(hi), ta_(ta), tb_(tb), rc_(rc) {
    MappedGraph g(path);
    V_ = g.V;
    const uint32_t n = hi_ - lo_, nlc = (n + kChunk - 1) / kChunk,
                   nt = tb_ - ta_;
    std::vector<uint32_t> cnt(nt), pos(nt);
    auto count_chunk = [&](uint32_t lc) {
      std::fill(cnt.begin(), cnt.end(), 0);
      uint32_t u0 = lo_ + lc * kChunk, u1 = std::min(hi_, u0 + kChunk);
      for (int64_t e = g.off[u0]; e < g.off[u1]; e++) {
        uint32_t t = (g.nb[e] >> kChunkBits) - ta_;  // wraps when below ta_
        if (t < nt) cnt[t]++;
      }
    };
    // Pass 1: sizes, so that every array is allocated exactly once.
    uint64_t m = 0, nblocks = 0;
    for (uint32_t lc = 0; lc < nlc; lc++) {
      count_chunk(lc);
      for (auto c : cnt) m += c, nblocks += !!c;
    }
    edges_.resize(m);
    btile_.reserve(nblocks);
    bstart_.reserve(nblocks + 1);
    cblk_.reserve(nlc + 1);
    cblk_.push_back(0);
    // Pass 2: lay the edges out block by block.
    uint64_t p = 0;
    for (uint32_t lc = 0; lc < nlc; lc++) {
      count_chunk(lc);
      for (uint32_t t = 0; t < nt; t++)
        if (cnt[t]) {
          btile_.push_back(t);
          bstart_.push_back(p);
          pos[t] = p;
          p += cnt[t];
        }
      cblk_.push_back(btile_.size());
      uint32_t u0 = lo_ + lc * kChunk, u1 = std::min(hi_, u0 + kChunk);
      for (uint32_t u = u0; u < u1; u++)
        for (int64_t e = g.off[u]; e < g.off[u + 1]; e++) {
          uint32_t v = g.nb[e], t = (v >> kChunkBits) - ta_;
          if (t < nt) edges_[pos[t]++] = ((u - u0) << 16) | (v & 0xffff);
        }
    }
    bstart_.push_back(p);
    acc_.assign(n, 0);
  }

  void set_peers(std::vector<nu::WeakProclet<VertPart>> verts) {
    verts_ = std::move(verts);
  }

  IterResult iterate(int it, int st_tiles, int depth) {
    const uint32_t n = hi_ - lo_, nlc = (n + kChunk - 1) / kChunk;
    PartStats st;
    double tstart = now_s();
    memset(acc_.data(), 0, n * sizeof(float));

    // A fetched super-tile (tiles [t0, t1) of ours): source pointer per tile.
    struct Fetch {
      uint32_t t0, t1;
      std::vector<std::tuple<uint32_t, uint32_t, nu::Future<std::vector<float>>>>
          futs;
      std::vector<std::vector<float>> bufs;
      std::vector<const float *> tile_ptr;
    };
    auto issue = [&](uint32_t t0) {
      auto f = std::make_unique<Fetch>();
      f->t0 = t0;
      f->t1 = std::min<uint32_t>(tb_, (t0 / st_tiles + 1) * st_tiles);
      f->tile_ptr.resize(f->t1 - t0);
      for (uint32_t t = t0; t < f->t1;) {
        uint32_t o = t / rc_;
        uint32_t te = std::min<uint32_t>(f->t1, (o + 1) * rc_);
        uint32_t a = t * kChunk,
                 b = std::min<uint64_t>(V_, (uint64_t)te * kChunk);
        (verts_[o].is_local() ? st.local_bytes : st.remote_bytes) +=
            (b - a) * 4ULL;
        st.calls++;
        f->futs.emplace_back(
            t, te, verts_[o].run_async(&VertPart::get_contrib, it, a, b));
        t = te;
      }
      return f;
    };
    std::deque<std::unique_ptr<Fetch>> q;
    uint32_t next_t = ta_;
    auto issue_next = [&] {
      if (next_t < tb_) {
        q.push_back(issue(next_t));
        next_t = q.back()->t1;
      }
    };
    for (int d = 0; d < depth; d++) issue_next();

    while (!q.empty()) {
      auto f = std::move(q.front());
      q.pop_front();
      issue_next();
      double tw = now_s();
      f->bufs.reserve(f->futs.size());
      for (auto &[ts, te, fut] : f->futs) {
        f->bufs.push_back(std::move(fut.get()));
        const float *p = f->bufs.back().data();
        for (uint32_t x = ts; x < te; x++)
          f->tile_ptr[x - f->t0] = p + (uint64_t)(x - ts) * kChunk;
      }
      st.wait_s += now_s() - tw;
      const uint16_t b0 = f->t0 - ta_, b1 = f->t1 - ta_;
      for (uint32_t lc = 0; lc < nlc; lc++) {
        float *acc = acc_.data() + (uint64_t)lc * kChunk;
        const uint16_t *tb = btile_.data() + cblk_[lc],
                       *te = btile_.data() + cblk_[lc + 1];
        const uint16_t *bi = std::lower_bound(tb, te, b0);
        for (; bi < te && *bi < b1; bi++) {
          uint32_t i = bi - btile_.data();
          const float *src = f->tile_ptr[*bi - b0];
          const uint32_t *e = edges_.data() + bstart_[i],
                         *ee = edges_.data() + bstart_[i + 1];
          for (; e < ee; e++) acc[*e >> 16] += src[*e & 0xffff];
        }
      }
    }
    double tw = now_s();
    (verts_[r_].is_local() ? st.local_bytes : st.remote_bytes) += n * 4ULL;
    st.calls++;
    verts_[r_].run(&VertPart::add, acc_);
    double tend = now_s();
    st.wait_s += tend - tw;
    st.compute_s = tend - tstart - st.wait_s;
    IterResult res;
    res.st = st;
    return res;
  }

  uint64_t state_bytes() {
    return vbytes(edges_) + vbytes(btile_) + vbytes(bstart_) + vbytes(cblk_) +
           vbytes(acc_);
  }

 private:
  uint32_t r_, lo_, hi_, ta_, tb_, rc_;
  uint64_t V_;
  // Blocks as in BlockedPart; btile_ is relative to ta_.
  std::vector<uint32_t> cblk_, edges_;
  std::vector<uint64_t> bstart_;
  std::vector<uint16_t> btile_;
  std::vector<float> acc_;
  std::vector<nu::WeakProclet<VertPart>> verts_;
};

// ===========================================================================
// Driver.
struct Opts {
  std::string mode, path;
  int P = 1, threads = 1;
  std::vector<uint32_t> ips;
  int st = 16, depth = 4, iters = 1000;
  uint32_t chunk = 4096;
  double eps = 1e-4;
  std::vector<int> place;  // proclets per server (sums to P); default even
  std::string out;         // write final scores (V floats) here
  // grid: chunks per vertex range, MB of edges per EdgePart, prefetch depth
  int rc = 29, emb = 16, gdepth = 2;
};

template <typename Part, typename IterFn>
void drive(const Opts &o, IterFn iter_fn) {
  uint64_t V, E;
  double t0 = now_s();
  auto bounds = partition_bounds(o.path, o.P, &V, &E);
  std::cout << "V=" << V << " E=" << E << " P=" << o.P
            << " threads/part=" << o.threads << " servers=" << o.ips.size()
            << std::endl;
  std::vector<nu::Future<nu::Proclet<Part>>> mk;
  for (int p = 0; p < o.P; p++) {
    uint64_t edges_est = E / o.P + (1 << 20);
    uint64_t cap = edges_est * 4 * 3 + (uint64_t)V * 4 * 2 + (256ULL << 20);
    if constexpr (std::is_same_v<Part, ReplicaPart>) cap += V * 8;
    uint32_t ip;
    if (o.place.empty()) {
      ip = o.ips[(uint64_t)p * o.ips.size() / o.P];
    } else {
      int acc = 0, srv = 0;
      while (p >= acc + o.place[srv]) acc += o.place[srv++];
      ip = o.ips[srv];
    }
    mk.emplace_back(nu::make_proclet_async<Part>(
        std::make_tuple((uint32_t)p, o.path, bounds), false, cap, ip));
  }
  std::vector<nu::Proclet<Part>> parts;
  for (auto &f : mk) parts.emplace_back(std::move(f.get()));
  std::vector<nu::WeakProclet<Part>> weak;
  for (auto &p : parts) weak.emplace_back(p.get_weak());
  {
    std::vector<nu::Future<void>> fs;
    for (auto &p : parts) fs.emplace_back(p.run_async(&Part::set_peers, weak));
    for (auto &f : fs) f.get();
  }
  std::cout << "load+build " << now_s() - t0 << " s" << std::endl;

  double total = 0;
  int it, done = 0;
  double err = 0;
  printf("T_ITER_START %.6f\n", std::chrono::duration<double>(
             std::chrono::system_clock::now().time_since_epoch()).count());
  for (it = 0; it < o.iters; it++) {
    done = it + 1;
    double ti = now_s();
    PartStats agg;
    err = iter_fn(parts, it, &agg);
    double dt = now_s() - ti;
    total += dt;
    printf(
        "iter %3d  err %.6g  time %.4f s  [per-part compute avg %.4f max %.4f wait %.4f]"
        "  remote %.1f MB  local %.1f MB  calls %lu\n",
        it, err, dt, agg.compute_s / o.P, agg.max_compute_s, agg.wait_s / o.P,
        agg.remote_bytes / 1e6, agg.local_bytes / 1e6, agg.calls);
    fflush(stdout);
    if (err < o.eps) break;
  }
  printf("T_ITER_END %.6f\n", std::chrono::duration<double>(
             std::chrono::system_clock::now().time_since_epoch()).count());
  fflush(stdout);
  Summary all;
  for (auto &p : parts) {
    auto s = p.run(&Part::summary);
    all.sum += s.sum;
    all.state_bytes += s.state_bytes;
    merge_top(all.top, s.top);
  }
  printf("DONE mode=%s iters=%d total=%.3f s per_iter=%.4f s sum=%.6f state=%.2f GB\n",
         o.mode.c_str(), done, total, total / done, all.sum,
         all.state_bytes / 1e9);
  for (auto &[s, v] : all.top) printf("  top %u %.8g\n", v, s);
  if (!o.out.empty()) {
    FILE *f = fopen(o.out.c_str(), "wb");
    for (auto &p : parts) {
      auto v = p.run(&Part::final_scores);
      fwrite(v.data(), sizeof(float), v.size(), f);
    }
    fclose(f);
    printf("wrote %s\n", o.out.c_str());
  }
  fflush(stdout);
}

// grid driver: plan the split, create the proclets on the first server, then
// run iterations with o.threads worker threads.
void drive_grid(const Opts &o) {
  double t0 = now_s();
  const int W = o.threads;
  struct EP {
    uint32_t r, lo, hi, ta, tb;
    uint64_t edges;
  };
  std::vector<EP> plan;
  std::vector<std::pair<uint32_t, uint32_t>> ranges;
  uint64_t V, E;
  uint32_t T;
  {
    MappedGraph g(o.path);
    V = g.V;
    E = (g.len - prg::off_neighs(V)) / 4;
    T = (V + kChunk - 1) / kChunk;
    for (uint32_t c = 0; c < T; c += o.rc)
      ranges.emplace_back(c * kChunk,
                          std::min<uint64_t>(V, (uint64_t)(c + o.rc) * kChunk));
    // In-edges of every range per source tile.
    std::vector<std::vector<uint64_t>> cnt(ranges.size(),
                                           std::vector<uint64_t>(T));
    std::atomic<uint32_t> next{0};
    run_threads(W, [&](int) {
      for (uint32_t r; (r = next.fetch_add(1)) < ranges.size();)
        for (int64_t e = g.off[ranges[r].first]; e < g.off[ranges[r].second];
             e++)
          cnt[r][g.nb[e] >> kChunkBits]++;
    });
    const uint64_t target = (uint64_t)o.emb << 18;  // edges per EdgePart
    for (uint32_t r = 0; r < ranges.size(); r++) {
      uint32_t ta = 0;
      uint64_t acc = 0;
      for (uint32_t t = 0; t < T; t++) {
        acc += cnt[r][t];
        if (acc >= target || (t == T - 1 && acc)) {
          plan.push_back({r, ranges[r].first, ranges[r].second, ta, t + 1, acc});
          ta = t + 1;
          acc = 0;
        }
      }
    }
  }
  uint64_t emax = 0;
  for (auto &p : plan) emax = std::max(emax, p.edges);
  std::cout << "V=" << V << " E=" << E << " grid: " << ranges.size()
            << " vertex proclets (" << o.rc << " chunks, "
            << (ranges[0].second - ranges[0].first) * 16 / 1e6
            << " MB), " << plan.size() << " edge proclets (target " << o.emb
            << " MB of edges, largest " << emax * 4 / 1e6 << " MB), workers="
            << W << std::endl;

  const uint32_t ip = o.ips[0];
  std::vector<nu::Future<nu::Proclet<VertPart>>> mkv;
  for (auto &[lo, hi] : ranges)
    mkv.emplace_back(nu::make_proclet_async<VertPart>(
        std::make_tuple(o.path, lo, hi), false,
        (uint64_t)(hi - lo) * 16 + (64ULL << 20), ip));
  std::vector<nu::Proclet<VertPart>> verts;
  for (auto &f : mkv) verts.emplace_back(std::move(f.get()));
  std::vector<nu::WeakProclet<VertPart>> weak;
  for (auto &v : verts) weak.emplace_back(v.get_weak());
  // Build EdgeParts W at a time (each scans its whole range in the file).
  std::vector<nu::Proclet<EdgePart>> edges(plan.size());
  {
    std::atomic<uint32_t> next{0};
    run_threads(W, [&](int) {
      for (uint32_t i; (i = next.fetch_add(1)) < plan.size();) {
        auto &p = plan[i];
        edges[i] = nu::make_proclet<EdgePart>(
            std::make_tuple(o.path, p.r, p.lo, p.hi, p.ta, p.tb,
                            (uint32_t)o.rc),
            false, p.edges * 4 + (uint64_t)(p.hi - p.lo) * 4 + (64ULL << 20),
            ip);
        edges[i].run(&EdgePart::set_peers, weak);
      }
    });
  }
  // Fixed pseudo-random order, so that consecutive tasks hit different ranges.
  std::vector<uint32_t> order(plan.size());
  std::iota(order.begin(), order.end(), 0);
  for (uint32_t i = order.size(); i > 1; i--)
    std::swap(order[i - 1], order[(i * 2654435761u) % i]);
  std::cout << "load+build " << now_s() - t0 << " s" << std::endl;

  double total = 0, err = 0;
  int done = 0;
  printf("T_ITER_START %.6f\n", std::chrono::duration<double>(
             std::chrono::system_clock::now().time_since_epoch()).count());
  for (int it = 0; it < o.iters; it++) {
    done = it + 1;
    double ti = now_s();
    std::vector<PartStats> aggs(W);
    std::vector<double> errs(W);
    std::atomic<uint32_t> next{0};
    run_threads(W, [&](int w) {
      for (uint32_t i; (i = next.fetch_add(1)) < order.size();)
        aggs[w].add(
            edges[order[i]].run(&EdgePart::iterate, it, o.st, o.gdepth).st);
    });
    next = 0;
    run_threads(W, [&](int w) {
      for (uint32_t i; (i = next.fetch_add(1)) < verts.size();)
        errs[w] += verts[i].run(&VertPart::finalize, it);
    });
    PartStats agg;
    for (auto &a : aggs) agg.add(a);
    err = std::accumulate(errs.begin(), errs.end(), 0.0);
    double dt = now_s() - ti;
    total += dt;
    printf(
        "iter %3d  err %.6g  time %.4f s  [per-worker compute avg %.4f max %.4f wait %.4f]"
        "  remote %.1f MB  local %.1f MB  calls %lu\n",
        it, err, dt, agg.compute_s / W, agg.max_compute_s, agg.wait_s / W,
        agg.remote_bytes / 1e6, agg.local_bytes / 1e6, agg.calls);
    fflush(stdout);
    if (err < o.eps) break;
  }
  printf("T_ITER_END %.6f\n", std::chrono::duration<double>(
             std::chrono::system_clock::now().time_since_epoch()).count());
  Summary all;
  for (auto &v : verts) {
    auto s = v.run(&VertPart::summary);
    all.sum += s.sum;
    all.state_bytes += s.state_bytes;
    merge_top(all.top, s.top);
  }
  for (auto &e : edges) all.state_bytes += e.run(&EdgePart::state_bytes);
  printf("DONE mode=%s iters=%d total=%.3f s per_iter=%.4f s sum=%.6f state=%.2f GB\n",
         o.mode.c_str(), done, total, total / done, all.sum,
         all.state_bytes / 1e9);
  for (auto &[s, v] : all.top) printf("  top %u %.8g\n", v, s);
  if (!o.out.empty()) {
    FILE *f = fopen(o.out.c_str(), "wb");
    for (auto &v : verts) {
      auto sc = v.run(&VertPart::final_scores);
      fwrite(sc.data(), sizeof(float), sc.size(), f);
    }
    fclose(f);
    printf("wrote %s\n", o.out.c_str());
  }
  fflush(stdout);
}

void do_work(int argc, char **argv) {
  Opts o;
  if (argc < 6) {
    std::cerr << "usage: pagerank <remote|replicated|blocked> <graph.prg> <P> "
                 "<threads/part> <ip,ip,...> [st=16 depth=4 chunk=4096 "
                 "iters=1000 eps=1e-4]"
              << std::endl;
    return;
  }
  o.mode = argv[1];
  o.path = argv[2];
  o.P = atoi(argv[3]);
  o.threads = atoi(argv[4]);
  {
    std::stringstream ss(argv[5]);
    std::string tok;
    while (std::getline(ss, tok, ',')) o.ips.push_back(nu::str_to_ip(tok));
  }
  for (int i = 6; i < argc; i++) {
    std::string kv = argv[i];
    auto eq = kv.find('=');
    auto k = kv.substr(0, eq), v = kv.substr(eq + 1);
    if (k == "st") o.st = stoi(v);
    else if (k == "depth") o.depth = stoi(v);
    else if (k == "chunk") o.chunk = stoul(v);
    else if (k == "iters") o.iters = stoi(v);
    else if (k == "eps") o.eps = stod(v);
    else if (k == "out") o.out = v;
    else if (k == "rc") o.rc = stoi(v);
    else if (k == "emb") o.emb = stoi(v);
    else if (k == "gdepth") o.gdepth = stoi(v);
    else if (k == "place") {
      std::stringstream ps(v);
      std::string t;
      while (std::getline(ps, t, ',')) o.place.push_back(stoi(t));
    }
  }

  if (!o.place.empty()) {
    int sum = 0;
    for (auto c : o.place) sum += c;
    if (sum != o.P || o.place.size() != o.ips.size()) {
      std::cerr << "place= must list one count per server, summing to P"
                << std::endl;
      return;
    }
  }
  if (o.mode == "grid") {
    drive_grid(o);
    return;
  }
  if (o.mode == "remote") {
    drive<RemotePart>(o, [&](auto &parts, int it, PartStats *agg) {
      std::vector<nu::Future<IterResult>> fs;
      for (auto &p : parts)
        fs.emplace_back(p.run_async(&RemotePart::iterate, it, o.threads, o.chunk));
      double err = 0;
      for (auto &f : fs) {
        auto &r = f.get();
        err += r.error;
        agg->add(r.st);
      }
      return err;
    });
  } else if (o.mode == "replicated") {
    if (o.P != (int)o.ips.size())
      std::cerr << "note: replicated wants one part per server" << std::endl;
    drive<ReplicaPart>(o, [&](auto &parts, int it, PartStats *agg) {
      if (it == 0 && parts.size() > 1) {
        // Initial exchange: every replica starts with the full initial
        // contributions, not just its own slice.
        std::vector<nu::Future<PartStats>> ps;
        for (auto &p : parts) ps.emplace_back(p.run_async(&ReplicaPart::push));
        for (auto &f : ps) f.get();
      }
      std::vector<nu::Future<IterResult>> fs;
      for (auto &p : parts)
        fs.emplace_back(p.run_async(&ReplicaPart::iterate, it, o.threads));
      double err = 0;
      for (auto &f : fs) {
        auto &r = f.get();
        err += r.error;
        agg->add(r.st);
      }
      if (err >= o.eps && parts.size() > 1) {
        std::vector<nu::Future<PartStats>> ps;
        for (auto &p : parts) ps.emplace_back(p.run_async(&ReplicaPart::push));
        for (auto &f : ps) {
          auto &s = f.get();
          s.compute_s = 0;
          agg->add(s);
        }
      }
      return err;
    });
  } else if (o.mode == "blocked") {
    drive<BlockedPart>(o, [&](auto &parts, int it, PartStats *agg) {
      std::vector<nu::Future<IterResult>> fs;
      for (auto &p : parts)
        fs.emplace_back(
            p.run_async(&BlockedPart::iterate, it, o.threads, o.st, o.depth));
      double err = 0;
      for (auto &f : fs) {
        auto &r = f.get();
        err += r.error;
        agg->add(r.st);
      }
      return err;
    });
  } else {
    std::cerr << "unknown mode " << o.mode << std::endl;
  }
}

int main(int argc, char **argv) {
  return nu::runtime_main_init(argc, argv, [](int argc, char **argv) {
    do_work(argc, argv);
  });
}
