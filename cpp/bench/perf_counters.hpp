#pragma once

#include <cstdint>
#include <cstdio>
#include <string>

#if defined(__linux__)
#include <cerrno>
#include <cstring>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace bench {
struct PerfCounts {
  std::uint64_t cycles = 0, instructions = 0, branchMisses = 0, cacheMisses = 0;
};

class PerfCounters {
public:
  PerfCounters() {
#if defined(__linux__)
    constexpr std::uint64_t configs[kEvents] = {
        PERF_COUNT_HW_CPU_CYCLES, PERF_COUNT_HW_INSTRUCTIONS,
        PERF_COUNT_HW_BRANCH_MISSES, PERF_COUNT_HW_CACHE_MISSES};
    for (int i = 0; i < kEvents; ++i) {
      perf_event_attr attr{};
      attr.type = PERF_TYPE_HARDWARE;
      attr.size = sizeof(attr);
      attr.config = configs[i];
      attr.disabled = i == 0;
      attr.exclude_kernel = 1;
      attr.exclude_hv = 1;
      attr.read_format = PERF_FORMAT_GROUP;
      fd_[i] = static_cast<int>(
          syscall(SYS_perf_event_open, &attr, 0, -1, i ? fd_[0] : -1, 0));
      if (fd_[i] < 0) {
        fail(errno);
        return;
      }
    }
    ok_ = true;
#else
    why_ = "not linux";
#endif
  }

  ~PerfCounters() {
#if defined(__linux__)
    for (int fd : fd_)
      if (fd >= 0)
        close(fd);
#endif
  }

  PerfCounters(const PerfCounters &) = delete;
  PerfCounters &operator=(const PerfCounters &) = delete;

  bool available() const noexcept { return ok_; }
  const std::string &reason() const noexcept { return why_; }

  void start() noexcept {
#if defined(__linux__)
    if (ok_)
      ioctl(fd_[0], PERF_EVENT_IOC_ENABLE, PERF_IOC_FLAG_GROUP);
#endif
  }

  void stop() noexcept {
#if defined(__linux__)
    if (ok_)
      ioctl(fd_[0], PERF_EVENT_IOC_DISABLE, PERF_IOC_FLAG_GROUP);
#endif
  }

  void reset() noexcept {
#if defined(__linux__)
    if (ok_)
      ioctl(fd_[0], PERF_EVENT_IOC_RESET, PERF_IOC_FLAG_GROUP);
#endif
  }

  PerfCounts read() const noexcept {
    PerfCounts c;
#if defined(__linux__)
    std::uint64_t buf[1 + kEvents] = {};
    if (ok_ && ::read(fd_[0], buf, sizeof(buf)) == sizeof(buf)) {
      c.cycles = buf[1];
      c.instructions = buf[2];
      c.branchMisses = buf[3];
      c.cacheMisses = buf[4];
    }
#endif
    return c;
  }

private:
  static constexpr int kEvents = 4;

#if defined(__linux__)
  void fail(int err) {
    int paranoid = 0;
    if (std::FILE *f = std::fopen("/proc/sys/kernel/perf_event_paranoid", "r")) {
      if (std::fscanf(f, "%d", &paranoid) != 1)
        paranoid = 0;
      std::fclose(f);
    }
    why_ = std::string(std::strerror(err)) +
           ", perf_event_paranoid=" + std::to_string(paranoid);
    for (int &fd : fd_)
      if (fd >= 0) {
        close(fd);
        fd = -1;
      }
  }

  int fd_[kEvents] = {-1, -1, -1, -1};
#endif
  bool ok_ = false;
  std::string why_;
};

}
