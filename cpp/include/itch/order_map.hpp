#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace itch {

// Fixed-capacity hash map from an ITCH order reference number to a small
// value, sized once up front so the replay loop never allocates.
//
// Open addressing with linear probing: a key lives in the first free slot at
// or after its hash, so a lookup is a short scan of adjacent slots (usually
// the same cache line). Erase uses backward-shift deletion instead of
// tombstones: after emptying a slot, later entries of the same probe run are
// moved back into the hole, so lookups never have to skip dead slots and the
// table does not degrade over a day of adds and deletes.
//
// Key 0 marks an empty slot, so reference number 0 cannot be stored; NASDAQ
// does not use it (the book builder counts it as an unknown order).
template <typename V> class OrderMap {
public:
  explicit OrderMap(std::size_t maxEntries)
      : mask_(std::bit_ceil(maxEntries * 2 + 2) - 1), slots_(mask_ + 1) {}

  // Returns false if the key is 0, already present, or the table is too full
  // (load above 3/4; only possible if it was sized too small).
  bool insert(std::uint64_t key, const V &value) noexcept {
    if (key == 0 || full()) [[unlikely]]
      return false;
    for (std::size_t i = home(key);; i = (i + 1) & mask_) {
      Slot &s = slots_[i];
      if (s.key == key)
        return false;
      if (s.key == 0) {
        s = {key, value};
        ++size_;
        return true;
      }
    }
  }

  // Returns a pointer to the value, or nullptr if absent.
  V *find(std::uint64_t key) noexcept {
    if (key == 0) [[unlikely]]
      return nullptr;
    for (std::size_t i = home(key);; i = (i + 1) & mask_) {
      Slot &s = slots_[i];
      if (s.key == key)
        return &s.value;
      if (s.key == 0)
        return nullptr;
    }
  }

  bool erase(std::uint64_t key) noexcept {
    if (key == 0) [[unlikely]]
      return false;
    std::size_t i = home(key);
    while (slots_[i].key != key) {
      if (slots_[i].key == 0)
        return false;
      i = (i + 1) & mask_;
    }
    // Backward shift: walk the rest of the probe run; an entry at j may move
    // into the hole at i only if its home slot is not inside (i, j], i.e. the
    // hole lies on its probe path. Distances are taken modulo the table size.
    for (std::size_t j = (i + 1) & mask_; slots_[j].key != 0;
         j = (j + 1) & mask_) {
      const std::size_t h = home(slots_[j].key);
      if (((j - h) & mask_) >= ((j - i) & mask_)) {
        slots_[i] = slots_[j];
        i = j;
      }
    }
    slots_[i] = {};
    --size_;
    return true;
  }

  // Doubles the table and reinserts everything. Allocates, so it is for setup
  // code (the plan scan) only, never the replay loop.
  void grow() {
    std::vector<Slot> old(2 * (mask_ + 1));
    old.swap(slots_);
    mask_ = slots_.size() - 1;
    size_ = 0;
    for (const Slot &s : old)
      if (s.key != 0)
        insert(s.key, s.value);
  }
  bool full() const noexcept { return size_ * 4 >= (mask_ + 1) * 3; }

  std::size_t size() const noexcept { return size_; }
  std::size_t capacity() const noexcept { return mask_ + 1; }

private:
  struct Slot {
    std::uint64_t key = 0;
    V value{};
  };

  // Fibonacci hashing: multiply by 2^64/phi and keep the top bits. Reference
  // numbers are close to sequential, and this spreads them evenly.
  std::size_t home(std::uint64_t key) const noexcept {
    return static_cast<std::size_t>((key * 0x9E3779B97F4A7C15ull) >>
                                    (64 - std::countr_one(mask_))) &
           mask_;
  }

  std::size_t mask_;
  std::vector<Slot> slots_;
  std::size_t size_ = 0;
};

}
