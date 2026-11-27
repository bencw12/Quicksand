// antag CONFIG THREADS MODE [MB]: synthetic best-effort antagonist on the Caladan runtime, runs until killed.
//   spin: no memory traffic; scan: sequential 8-byte reads of a private buffer;
//   copy: memcpy between two private buffers; set: memset of a private buffer.
extern "C" {
#include <base/log.h>
#undef min
#undef max
}
#include <cstring>
#include <iostream>
#include <string>
#include "runtime.h"
#include "sync.h"
#include "thread.h"

namespace {
int threads;
std::string mode;
size_t n;

void MainHandler(void *arg) {
  rt::WaitGroup wg(1);
  for (int i = 0; i < threads; ++i) {
    rt::Spawn([&] {
      char *a = nullptr, *b = nullptr;
      if (mode != "spin") { a = static_cast<char *>(malloc(n)); memset(a, 1, n); }
      if (mode == "copy") { b = static_cast<char *>(malloc(n)); memset(b, 2, n); }
      volatile uint64_t sink = 0;
      for (uint64_t s = 0;; s++) {
        if (mode == "spin") { for (volatile long k = 0; k < 100000000; k++); }
        else if (mode == "scan") { auto *p = reinterpret_cast<uint64_t *>(a); uint64_t t = 0; for (size_t k = 0; k < n / 8; k++) t += p[k]; sink += t; }
        else if (mode == "copy") memcpy(b, a, n);
        else memset(a, static_cast<int>(s), n);
        rt::Yield();
      }
    });
  }
  log_info("antagonist %s started, %d threads", mode.c_str(), threads);
  wg.Wait();
}
}  // namespace

int main(int argc, char *argv[]) {
  if (argc < 4) { std::cerr << "usage: antag CONFIG THREADS spin|scan|copy|set [MB]" << std::endl; return 1; }
  threads = std::stoi(argv[2]);
  mode = argv[3];
  n = (argc > 4 ? std::stoul(argv[4]) : 1024) << 20;
  return runtime_init(argv[1], MainHandler, NULL);
}
