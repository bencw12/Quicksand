// Shared pieces of the Quicksand PageRank variants.
#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "../tools/prg.hpp"

namespace pr {

using ScoreT = float;
constexpr float kDamp = 0.85f;

// Vertex ranges are aligned to 64K-vertex chunks so that every variant uses
// the same partitions (the blocked variant needs the alignment).
constexpr int kChunkBits = 16;
constexpr uint32_t kChunk = 1u << kChunkBits;

inline double now_s() {
  return std::chrono::duration<double>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Chunk-aligned, edge-balanced boundaries for P parts (weight = in-edges +
// vertices/8). Reads only the offsets array of the .prg file.
inline std::vector<uint32_t> partition_bounds(const std::string &path, int P,
                                              uint64_t *V_out,
                                              uint64_t *E_out) {
  int fd = prg::open_ro(path);
  auto h = prg::read_header(fd);
  uint64_t V = h.num_nodes;
  uint64_t C = (V + kChunk - 1) / kChunk;
  // offsets at chunk boundaries
  std::vector<int64_t> coff(C + 1);
  for (uint64_t c = 0; c <= C; c++) {
    uint64_t v = std::min<uint64_t>(c * kChunk, V);
    prg::pread_full(fd, &coff[c], 8, prg::off_offsets() + v * 8);
  }
  ::close(fd);
  auto weight = [&](uint64_t c) {
    uint64_t nv = std::min<uint64_t>(V, (c + 1) * kChunk) - c * kChunk;
    return (uint64_t)(coff[c + 1] - coff[c]) + nv / 8;
  };
  uint64_t tot = 0;
  for (uint64_t c = 0; c < C; c++) tot += weight(c);
  std::vector<uint32_t> b(P + 1);
  b[0] = 0;
  uint64_t acc = 0;
  int p = 1;
  for (uint64_t c = 0; c < C && p < P; c++) {
    acc += weight(c);
    while (p < P && acc >= tot * p / P) b[p++] = (c + 1) * kChunk;
  }
  while (p < P) b[p++] = std::min<uint64_t>(V, (C)*kChunk);
  b[P] = V;
  for (int i = 1; i <= P; i++) b[i] = std::min<uint64_t>(b[i], V);
  *V_out = V;
  *E_out = h.num_edges;
  return b;
}

// Owner of vertex v given chunk-aligned bounds: table indexed by chunk.
inline std::vector<uint16_t> owner_table(const std::vector<uint32_t> &b,
                                         uint64_t V) {
  uint64_t C = (V + kChunk - 1) / kChunk;
  std::vector<uint16_t> t(C);
  int P = b.size() - 1;
  for (int p = 0; p < P; p++)
    for (uint64_t c = b[p] >> kChunkBits;
         c < ((uint64_t)b[p + 1] + kChunk - 1) >> kChunkBits; c++)
      t[c] = p;
  return t;
}

// Load the in-CSR slice [lo, hi): local offsets (relative to the first edge)
// and global source ids; plus out-degrees of [lo, hi).
inline void load_slice(const std::string &path, uint32_t lo, uint32_t hi,
                       std::vector<uint64_t> *off, std::vector<uint32_t> *nb,
                       std::vector<uint32_t> *deg) {
  int fd = prg::open_ro(path);
  auto h = prg::read_header(fd);
  uint64_t V = h.num_nodes;
  uint64_t n = hi - lo;
  std::vector<int64_t> o(n + 1);
  prg::pread_full(fd, o.data(), (n + 1) * 8, prg::off_offsets() + lo * 8ULL);
  off->resize(n + 1);
  for (uint64_t i = 0; i <= n; i++) (*off)[i] = o[i] - o[0];
  deg->resize(n);
  prg::pread_full(fd, deg->data(), n * 4, prg::off_degrees(V) + lo * 4ULL);
  uint64_t m = o[n] - o[0];
  nb->resize(m);
  prg::pread_full(fd, nb->data(), m * 4, prg::off_neighs(V) + o[0] * 4ULL);
  ::close(fd);
}

// Contribution slots hold score/deg, or the score itself for deg == 0
// (those vertices have no out-edges, so nobody reads their slot).
inline ScoreT contrib_of(ScoreT score, uint32_t deg) {
  return deg ? score / deg : score;
}
inline ScoreT score_of(ScoreT contrib, uint32_t deg) {
  return deg ? contrib * deg : contrib;
}

struct PartStats {
  double compute_s = 0, wait_s = 0, max_compute_s = 0;
  uint64_t remote_bytes = 0, local_bytes = 0, calls = 0;
  template <class A>
  void serialize(A &ar) {
    ar(compute_s, wait_s, max_compute_s, remote_bytes, local_bytes, calls);
  }
  void add(const PartStats &o) {
    compute_s += o.compute_s;
    wait_s += o.wait_s;
    max_compute_s = std::max(max_compute_s, o.compute_s);
    remote_bytes += o.remote_bytes;
    local_bytes += o.local_bytes;
    calls += o.calls;
  }
};

struct IterResult {
  double error = 0;
  PartStats st;
  template <class A>
  void serialize(A &ar) {
    ar(error, st);
  }
};

struct Summary {
  double sum = 0;
  std::vector<std::pair<float, uint32_t>> top;  // (score, vertex)
  uint64_t state_bytes = 0;
  template <class A>
  void serialize(A &ar) {
    ar(sum, top, state_bytes);
  }
};

inline void merge_top(std::vector<std::pair<float, uint32_t>> &into,
                      const std::vector<std::pair<float, uint32_t>> &from,
                      size_t k = 5) {
  into.insert(into.end(), from.begin(), from.end());
  std::sort(into.begin(), into.end(), std::greater<>());
  if (into.size() > k) into.resize(k);
}

template <class T>
inline uint64_t vbytes(const std::vector<T> &v) {
  return v.capacity() * sizeof(T);
}

}  // namespace pr
