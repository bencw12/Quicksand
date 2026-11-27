#pragma once

#include <cstdint>

#include "nu/commons.hpp"
#include "nu/utils/caladan.hpp"
#include "nu/utils/mutex.hpp"
#include "nu/utils/scoped_lock.hpp"

namespace nu {

class RCULock {
 public:
  constexpr static uint32_t kWriterWaitFastPathMaxUs = 20;
  constexpr static uint32_t kWriterWaitSlowPathSleepUs = 10;

  RCULock();
  ~RCULock();
  uint32_t reader_lock();
  void reader_unlock();
  uint32_t reader_lock(const Caladan::PreemptGuard &g);
  void reader_unlock(const Caladan::PreemptGuard &g);
  // With nowait, fails immediately if any reader is present instead of waiting
  // for (and, with poll, prioritizing) the readers.
  bool writer_sync(bool poll = false, uint64_t timeout_us = 0,
                   bool nowait = false);

 private:
  struct alignas(kCacheLineBytes) AlignedCnt {
    union Cnt {
      struct {
        int32_t val;
        int32_t ver;
      };
      uint64_t raw;
    } cnt;
  };

  bool flag_;
  Mutex mutex_;
  AlignedCnt aligned_cnts_[2][kNumCores];

  bool flip_and_wait(bool poll, uint64_t deaedline_us, bool nowait);
};
}  // namespace nu

#include "nu/impl/rcu_lock.ipp"
