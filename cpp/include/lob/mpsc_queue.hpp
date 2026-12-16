#pragma once

#include "lob/spsc_queue.hpp"

#include <atomic>
#include <cstddef>
#include <memory>
#include <type_traits>

namespace lob {

// Vyukov bounded MPMC ring restricted to one consumer. Slot i carries a
// sequence: i + k*Capacity means free for lap k, +1 means full. Producers
// claim a position with a relaxed CAS on enqueue_; the CAS only arbitrates
// among producers and orders no data. The data is published by the release
// store of the slot sequence and observed by the acquire load of it. The
// consumer is the only writer of dequeue_, so it reads it relaxed.
template <typename T, std::size_t Capacity> class MpscQueue {
  static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0);
  static_assert(std::is_trivially_copyable_v<T>);

  struct Slot {
    std::atomic<std::size_t> seq;
    T value;
  };

public:
  MpscQueue() : slots_(std::make_unique<Slot[]>(Capacity)) {
    for (std::size_t i = 0; i < Capacity; ++i)
      slots_[i].seq.store(i, std::memory_order_relaxed);
  }

  MpscQueue(const MpscQueue &) = delete;
  MpscQueue &operator=(const MpscQueue &) = delete;

  bool tryPush(const T &value) noexcept {
    std::size_t pos = enqueue_.load(std::memory_order_relaxed);
    for (;;) {
      Slot &slot = slots_[pos & (Capacity - 1)];
      const std::size_t seq = slot.seq.load(std::memory_order_acquire);
      const auto diff =
          static_cast<std::ptrdiff_t>(seq) - static_cast<std::ptrdiff_t>(pos);
      if (diff == 0) {
        if (enqueue_.compare_exchange_weak(pos, pos + 1,
                                           std::memory_order_relaxed)) {
          slot.value = value;
          slot.seq.store(pos + 1, std::memory_order_release);
          return true;
        }
      } else if (diff < 0) {
        return false;
      } else {
        pos = enqueue_.load(std::memory_order_relaxed);
      }
    }
  }

  bool tryPop(T &out) noexcept {
    const std::size_t pos = dequeue_.load(std::memory_order_relaxed);
    Slot &slot = slots_[pos & (Capacity - 1)];
    if (slot.seq.load(std::memory_order_acquire) != pos + 1)
      return false;
    out = slot.value;
    slot.seq.store(pos + Capacity, std::memory_order_release);
    dequeue_.store(pos + 1, std::memory_order_relaxed);
    return true;
  }

private:
  alignas(kCacheLine) std::atomic<std::size_t> enqueue_{0};
  alignas(kCacheLine) std::atomic<std::size_t> dequeue_{0};
  alignas(kCacheLine) std::unique_ptr<Slot[]> slots_;
};

}
