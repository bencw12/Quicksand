// Memory grower for testing memory-pressure detection: NUM_PROCLETS migratable
// proclets grow their heaps by RATE_MB per second in total (touching every
// page) until they hold TARGET_MB, then hold it. Prints one line per second:
//   <unix_us> held_mb=<MB>
// Usage: bench_memcg_grow [nu args] -- NUM_PROCLETS RATE_MB TARGET_MB HOLD_S

#include <time.h>

#include <cstdint>
#include <cstring>
#include <iostream>
#include <memory>
#include <vector>

#include "nu/commons.hpp"
#include "nu/proclet.hpp"
#include "nu/runtime.hpp"

extern "C" {
#include <runtime/timer.h>
}

static uint64_t realtime_us() {
  timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  return ts.tv_sec * 1'000'000ULL + ts.tv_nsec / 1000;
}

constexpr uint64_t kTickUs = 100 * 1000;  // grow in 10 steps per second

struct Grower {
  std::vector<std::unique_ptr<char[]>> chunks;
  uint64_t held = 0;

  uint64_t grow(uint64_t bytes) {
    auto p = std::make_unique<char[]>(bytes);
    memset(p.get(), 0xab, bytes);
    chunks.emplace_back(std::move(p));
    return held += bytes;
  }
};

void real_main(int argc, char **argv) {
  if (argc != 5) {
    std::cerr << "usage: ... -- NUM_PROCLETS RATE_MB TARGET_MB HOLD_S"
              << std::endl;
    return;
  }
  uint64_t n = atoll(argv[1]), rate_mb = atoll(argv[2]),
           target = atoll(argv[3]) * nu::kOneMB, hold_s = atoll(argv[4]);
  uint64_t step = rate_mb * nu::kOneMB / n / (1'000'000 / kTickUs);

  std::vector<nu::Proclet<Grower>> growers;
  for (uint64_t i = 0; i < n; i++) growers.emplace_back(nu::make_proclet<Grower>());

  uint64_t held = 0, last_print = 0, end_us = 0;
  auto next = microtime();
  while (!end_us || microtime() < end_us) {
    if (held < target) {
      std::vector<nu::Future<uint64_t>> fs;
      for (auto &g : growers) fs.emplace_back(g.run_async(&Grower::grow, step));
      held = 0;
      for (auto &f : fs) held += f.get();
      if (held >= target) end_us = microtime() + hold_s * 1'000'000;
    }
    if (microtime() - last_print >= 1'000'000) {
      last_print = microtime();
      std::cout << realtime_us() << " held_mb=" << held / nu::kOneMB
                << std::endl;
    }
    next += kTickUs;
    auto now = microtime();
    if (next > now) timer_sleep(next - now);
  }
  std::cout << realtime_us() << " done" << std::endl;
}

int main(int argc, char **argv) {
  return nu::runtime_main_init(argc, argv, real_main);
}
