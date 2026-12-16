#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <type_traits>

namespace lob {
inline constexpr std::size_t kCacheLine = 64;

// Each index has a single writer. The writer publishes with release and the
// other side observes with acquire; the owner reads its own index relaxed.
// headCache_/tailCache_ are the producer's/consumer's last seen copy of the
// other index, so the shared line is only reloaded when the queue looks
// full/empty.
template <typename T, std::size_t Capacity> class SpscQueue {
  static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0);
  static_assert(std::is_trivially_copyable_v<T>);

public:
  SpscQueue() : slots_(std::make_unique<T[]>(Capacity)) {}

  SpscQueue(const SpscQueue &) = delete;
  SpscQueue &operator=(const SpscQueue &) = delete;

  bool tryPush(const T &value) noexcept {
    const std::size_t tail = tail_.load(std::memory_order_relaxed);
    if (tail - headCache_ == Capacity) {
      headCache_ = head_.load(std::memory_order_acquire);
      if (tail - headCache_ == Capacity)
        return false;
    }
    slots_[tail & (Capacity - 1)] = value;
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

  bool tryPop(T &out) noexcept {
    const std::size_t head = head_.load(std::memory_order_relaxed);
    if (head == tailCache_) {
      tailCache_ = tail_.load(std::memory_order_acquire);
      if (head == tailCache_)
        return false;
    }
    out = slots_[head & (Capacity - 1)];
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

private:
  alignas(kCacheLine) std::atomic<std::size_t> tail_{0};
  std::size_t headCache_ = 0;
  alignas(kCacheLine) std::atomic<std::size_t> head_{0};
  std::size_t tailCache_ = 0;
  alignas(kCacheLine) std::unique_ptr<T[]> slots_;
};

}
