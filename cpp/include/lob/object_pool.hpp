#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <new>
#include <type_traits>
#include <utility>
#include <vector>

namespace lob {
template <typename T> class ObjectPool {
  static_assert(std::is_trivially_destructible_v<T>);

public:
  using Index = std::uint32_t;

  explicit ObjectPool(Index capacity) : slots_(capacity), free_(capacity) {
    for (Index i = 0; i < capacity; ++i)
      free_[i] = capacity - 1 - i;
  }

  ObjectPool(const ObjectPool &) = delete;
  ObjectPool &operator=(const ObjectPool &) = delete;

  template <typename... Args> T *allocate(Args &&...args) {
    if (free_.empty()) [[unlikely]]
      return nullptr;
    const Index i = free_.back();
    free_.pop_back();
    return std::construct_at(at(i), std::forward<Args>(args)...);
  }

  void deallocate(T *p) noexcept { free_.push_back(indexOf(p)); }

  T *at(Index i) noexcept {
    return std::launder(reinterpret_cast<T *>(slots_[i].bytes));
  }

  Index indexOf(const T *p) const noexcept {
    return static_cast<Index>(reinterpret_cast<const Slot *>(p) -
                              slots_.data());
  }

  Index size() const noexcept {
    return static_cast<Index>(slots_.size() - free_.size());
  }

private:
  struct Slot {
    alignas(T) std::byte bytes[sizeof(T)];
  };
  std::vector<Slot> slots_;
  std::vector<Index> free_;
};

}
