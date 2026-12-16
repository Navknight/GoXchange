#pragma once

#include <algorithm>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>
#endif

namespace bench {
inline std::uint64_t now() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  return __rdtsc();
#else
  return static_cast<std::uint64_t>(
      std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}

inline std::uint64_t nowFenced() noexcept {
#if defined(__x86_64__) || defined(__i386__)
  _mm_lfence();
  const std::uint64_t t = __rdtsc();
  _mm_lfence();
  return t;
#else
  return now();
#endif
}

inline double ticksPerNs() {
  static const double rate = [] {
    const auto t0 = std::chrono::steady_clock::now();
    const std::uint64_t c0 = now();
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    const std::uint64_t c1 = now();
    const auto t1 = std::chrono::steady_clock::now();
    return static_cast<double>(c1 - c0) /
           std::chrono::duration<double, std::nano>(t1 - t0).count();
  }();
  return rate;
}

inline std::uint64_t timerOverhead() {
  std::uint64_t best = ~std::uint64_t{0};
  for (int i = 0; i < 100'000; ++i) {
    const std::uint64_t a = nowFenced();
    const std::uint64_t b = nowFenced();
    best = std::min(best, b - a);
  }
  return best;
}

template <typename T> inline void doNotOptimize(const T &value) {
  asm volatile("" : : "r,m"(value) : "memory");
}

struct Summary {
  std::size_t count = 0;
  double mean = 0, p50 = 0, p90 = 0, p99 = 0, p999 = 0, p9999 = 0, max = 0;
};

inline Summary summarize(std::vector<std::uint64_t> &ticks,
                         std::uint64_t overhead = 0) {
  Summary s;
  s.count = ticks.size();
  if (ticks.empty())
    return s;
  for (auto &t : ticks)
    t = t > overhead ? t - overhead : 0;
  std::sort(ticks.begin(), ticks.end());
  const double perNs = ticksPerNs();
  auto at = [&](double q) {
    const auto i =
        static_cast<std::size_t>(q * static_cast<double>(ticks.size() - 1));
    return static_cast<double>(ticks[i]) / perNs;
  };
  double sum = 0;
  for (auto t : ticks)
    sum += static_cast<double>(t);
  s.mean = sum / static_cast<double>(ticks.size()) / perNs;
  s.p50 = at(0.50);
  s.p90 = at(0.90);
  s.p99 = at(0.99);
  s.p999 = at(0.999);
  s.p9999 = at(0.9999);
  s.max = static_cast<double>(ticks.back()) / perNs;
  return s;
}

class Histogram {
public:
  static constexpr unsigned kSubBits = 10;
  static constexpr std::uint64_t kSub = 1u << kSubBits;
  static constexpr std::size_t kBuckets = kSub + (64 - kSubBits) * (kSub / 2);

  void record(std::uint64_t v) noexcept {
    ++counts_[index(v)];
    ++total_;
    max_ = std::max(max_, v);
  }

  std::uint64_t count() const noexcept { return total_; }
  std::uint64_t max() const noexcept { return max_; }

  std::uint64_t percentile(double q) const noexcept {
    if (total_ == 0)
      return 0;
    const auto rank = std::max<std::uint64_t>(
        1, static_cast<std::uint64_t>(q * static_cast<double>(total_) + 0.5));
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < kBuckets; ++i)
      if ((seen += counts_[i]) >= rank)
        return std::min(highest(i), max_);
    return max_;
  }

  template <typename F> void forEach(F &&f) const {
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < kBuckets; ++i)
      if (counts_[i]) {
        seen += counts_[i];
        f(std::min(highest(i), max_), seen);
      }
  }

private:
  static std::size_t index(std::uint64_t v) noexcept {
    if (v < kSub)
      return static_cast<std::size_t>(v);
    const unsigned shift = static_cast<unsigned>(std::bit_width(v)) - kSubBits;
    return static_cast<std::size_t>(kSub + (shift - 1) * (kSub / 2) +
                                    ((v >> shift) - kSub / 2));
  }

  static std::uint64_t highest(std::size_t i) noexcept {
    if (i < kSub)
      return i;
    const std::size_t j = i - kSub;
    const unsigned shift = static_cast<unsigned>(j / (kSub / 2)) + 1;
    const std::uint64_t sub = kSub / 2 + j % (kSub / 2);
    return ((sub + 1) << shift) - 1;
  }

  std::vector<std::uint64_t> counts_ = std::vector<std::uint64_t>(kBuckets);
  std::uint64_t total_ = 0, max_ = 0;
};

inline double toNs(std::uint64_t ticks) { return ticks / ticksPerNs(); }

inline void printDistribution(std::FILE *out, const char *title,
                              const Histogram &h) {
  std::fprintf(out, "# %s (%llu samples)\n%12s %12s %12s %14s\n", title,
               static_cast<unsigned long long>(h.count()), "value_ns",
               "percentile", "total_count", "1/(1-pct)");
  const double n = static_cast<double>(h.count());
  h.forEach([&](std::uint64_t v, std::uint64_t seen) {
    const double p = static_cast<double>(seen) / n;
    std::fprintf(out, "%12.1f %12.6f %12llu ", toNs(v), p,
                 static_cast<unsigned long long>(seen));
    if (seen == h.count())
      std::fprintf(out, "%14s\n", "inf");
    else
      std::fprintf(out, "%14.2f\n", 1.0 / (1.0 - p));
  });
}

inline void printLatencyHeader(const char *title) {
  std::printf("\n%-28s %10s %8s %8s %8s %8s %8s %8s %10s\n", title, "count",
              "mean", "p50", "p90", "p99", "p99.9", "p99.99", "max");
}

inline void printLatencyRow(const std::string &name, const Summary &s) {
  std::printf("%-28s %10zu %8.1f %8.1f %8.1f %8.1f %8.1f %8.1f %10.1f\n",
              name.c_str(), s.count, s.mean, s.p50, s.p90, s.p99, s.p999,
              s.p9999, s.max);
}

}
