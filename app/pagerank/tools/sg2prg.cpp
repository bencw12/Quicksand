// Convert a directed GAP .sg file into the compact pull-PageRank .prg format.
//   sg2prg <in.sg> <out.prg>
#include <fcntl.h>
#include <unistd.h>

#include <cstring>
#include <vector>

#include "prg.hpp"

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "usage: %s in.sg out.prg\n", argv[0]);
    return 1;
  }
  int fd = prg::open_ro(argv[1]);
  bool directed;
  int64_t E, V;
  prg::pread_full(fd, &directed, 1, 0);
  prg::pread_full(fd, &E, 8, 1);
  prg::pread_full(fd, &V, 8, 9);
  if (!directed) {
    fprintf(stderr, "need a directed graph\n");
    return 1;
  }
  uint64_t base = 17;
  uint64_t idx_bytes = (V + 1) * 8, nb_bytes = E * 4;
  std::vector<int64_t> out_off(V + 1), in_off(V + 1);
  prg::pread_full(fd, out_off.data(), idx_bytes, base);
  uint64_t in_base = base + idx_bytes + nb_bytes;
  prg::pread_full(fd, in_off.data(), idx_bytes, in_base);
  std::vector<uint32_t> deg(V);
  for (int64_t v = 0; v < V; v++) deg[v] = out_off[v + 1] - out_off[v];
  std::vector<uint32_t> in_nb(E);
  prg::pread_full(fd, in_nb.data(), nb_bytes, in_base + idx_bytes);

  FILE *f = fopen(argv[2], "wb");
  prg::Header h{prg::kPrgMagic, (uint64_t)V, (uint64_t)E};
  fwrite(&h, sizeof(h), 1, f);
  fwrite(in_off.data(), 8, V + 1, f);
  fwrite(deg.data(), 4, V, f);
  fwrite(in_nb.data(), 4, E, f);
  fclose(f);
  printf("V=%ld E=%ld\n", V, E);
  return 0;
}
