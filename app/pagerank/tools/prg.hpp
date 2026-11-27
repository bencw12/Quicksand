// Compact pull-PageRank graph file (.prg), derived from a GAP .sg file.
//
// Layout (all little endian):
//   uint64 magic = kPrgMagic
//   uint64 num_nodes (V)
//   uint64 num_edges (E)
//   int64  in_offsets[V + 1]   in-CSR offsets
//   uint32 out_degree[V]
//   uint32 in_neighs[E]        in-CSR neighbors (source vertex ids)
//
// Partitions read only their own slices with pread(), so a proclet never has
// to load the whole graph.
#pragma once

#include <fcntl.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>

namespace prg {

constexpr uint64_t kPrgMagic = 0x3167727052502d51ULL;  // "Q-PRprg1"

struct Header {
  uint64_t magic;
  uint64_t num_nodes;
  uint64_t num_edges;
};

inline uint64_t off_offsets() { return sizeof(Header); }
inline uint64_t off_degrees(uint64_t V) {
  return off_offsets() + (V + 1) * sizeof(int64_t);
}
inline uint64_t off_neighs(uint64_t V) {
  return off_degrees(V) + V * sizeof(uint32_t);
}

inline void pread_full(int fd, void *buf, uint64_t len, uint64_t off) {
  auto *p = static_cast<char *>(buf);
  while (len) {
    auto chunk = len > (1ULL << 30) ? (1ULL << 30) : len;
    auto r = ::pread(fd, p, chunk, off);
    if (r <= 0) {
      perror("pread");
      std::abort();
    }
    p += r;
    off += r;
    len -= r;
  }
}

inline int open_ro(const std::string &path) {
  int fd = ::open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    perror(path.c_str());
    std::abort();
  }
  return fd;
}

inline Header read_header(int fd) {
  Header h;
  pread_full(fd, &h, sizeof(h), 0);
  if (h.magic != kPrgMagic) {
    fprintf(stderr, "bad .prg magic\n");
    std::abort();
  }
  return h;
}

}  // namespace prg
