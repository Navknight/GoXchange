// itch_replay: replays an uncompressed NASDAQ TotalView-ITCH 5.0 file through
// itch::Reader + itch::BookBuilder (one lob::OrderBook per symbol) and
// reports throughput, per-message latency and memory.
//
// Method:
//   1. mmap the file read-only; a plan scan (not timed) finds each symbol's
//      peak live-order count so every book is sized up front and the replay
//      loop does not allocate. The scan also faults the file's pages in.
//   2. Throughput: fresh books, then the whole replay is timed as one batch
//      (no per-message timer), best of --passes. Perf counters cover the same
//      batch.
//   3. Latency: fresh books, every message bracketed by lfence+rdtsc (the
//      repo's bench::nowFenced), the timer's own cost (bench::timerOverhead)
//      subtracted, recorded in bench::Histogram, overall and per type.
//   4. --pipeline: the same batch-timed replay with two threads, a reader on
//      --reader-core that decodes and pushes each message through a
//      lob::SpscQueue, and the book builder on --core (itch/pipeline.hpp).
//      Its stats must equal the single-threaded pass exactly.
// Run pinned (--core, default 2), as with the repo's other benchmarks.

#include "itch/book_builder.hpp"
#include "itch/itch.hpp"
#include "itch/pipeline.hpp"
#include "lob/engine.hpp" // pinThisThread
#include "perf_counters.hpp"
#include "timing.hpp"

#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

constexpr const char *kGunzipHint =
    "NASDAQ publishes its ITCH 5.0 sample files gzip-compressed, several GB\n"
    "each, under https://emi.nasdaq.com/ITCH/ (names like\n"
    "<MMDDYYYY>.NASDAQ_ITCH50.gz). itch_replay reads the uncompressed file.\n"
    "Decompress first, keeping the original, and check free disk space (the\n"
    "uncompressed file is larger than the .gz):\n"
    "    gunzip -k <file>.NASDAQ_ITCH50.gz        # or: pigz -dk ...\n"
    "    ./build/itch_replay <file>.NASDAQ_ITCH50\n";

void usage() {
  std::fprintf(stderr,
               "usage: itch_replay <file> [--symbols N] [--limit-msgs M]\n"
               "                   [--core C] [--passes P] [--no-latency]\n"
               "                   [--pipeline [--reader-core R]]\n"
               "       itch_replay --gunzip-hint\n"
               "  --symbols N     build books only for the N most active "
               "symbols (by adds); default all\n"
               "  --limit-msgs M  stop after M messages\n"
               "  --core C        pin to core C (default 2, -1 = no pinning)\n"
               "  --passes P      throughput passes, best reported (default "
               "3)\n"
               "  --no-latency    skip the per-message latency pass\n"
               "  --pipeline      also time the two-thread replay (reader "
               "thread + book thread)\n"
               "  --reader-core R pin the pipeline's reader to core R "
               "(default 4)\n");
}

struct Mapped {
  const std::uint8_t *data = nullptr;
  std::size_t size = 0;
  ~Mapped() {
    if (data && size)
      munmap(const_cast<std::uint8_t *>(data), size);
  }
};

bool mapFile(const char *path, Mapped &m) {
  const int fd = open(path, O_RDONLY);
  if (fd < 0) {
    std::fprintf(stderr, "cannot open %s: %s\n", path, std::strerror(errno));
    return false;
  }
  struct stat st{};
  if (fstat(fd, &st) != 0 || st.st_size == 0) {
    std::fprintf(stderr, "%s: empty or unreadable\n", path);
    close(fd);
    return false;
  }
  void *p = mmap(nullptr, static_cast<std::size_t>(st.st_size), PROT_READ,
                 MAP_PRIVATE, fd, 0);
  close(fd);
  if (p == MAP_FAILED) {
    std::fprintf(stderr, "mmap %s: %s\n", path, std::strerror(errno));
    return false;
  }
  madvise(p, static_cast<std::size_t>(st.st_size), MADV_SEQUENTIAL);
  m.data = static_cast<const std::uint8_t *>(p);
  m.size = static_cast<std::size_t>(st.st_size);
  return true;
}

// Values in kB from /proc/self/status (Linux).
long procStatusKb(const char *key) {
  std::FILE *f = std::fopen("/proc/self/status", "r");
  if (!f)
    return -1;
  char line[256];
  long v = -1;
  const std::size_t n = std::strlen(key);
  while (std::fgets(line, sizeof line, f))
    if (std::strncmp(line, key, n) == 0 && line[n] == ':') {
      v = std::strtol(line + n + 1, nullptr, 10);
      break;
    }
  std::fclose(f);
  return v;
}

bool checkReader(const itch::Reader &r) {
  if (r.error() == itch::Error::None)
    return true;
  std::fprintf(stderr,
               "parse error after %zu messages at byte offset %zu: %s\n",
               r.count(), r.offset(), itch::describe(r.error()));
  return false;
}

// Message types reported in the per-type latency table.
constexpr char kTimedTypes[] = "AFECXDUPSR";

}

int main(int argc, char **argv) {
  const char *path = nullptr;
  std::size_t symbols = 0;
  std::size_t limit = ~std::size_t{0};
  int core = 2, readerCore = 4, passes = 3;
  bool latency = true, pipeline = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto value = [&]() -> const char * {
      if (i + 1 >= argc) {
        usage();
        std::exit(1);
      }
      return argv[++i];
    };
    if (a == "--gunzip-hint") {
      std::fputs(kGunzipHint, stdout);
      return 0;
    } else if (a == "--symbols") {
      symbols = std::strtoull(value(), nullptr, 10);
    } else if (a == "--limit-msgs") {
      limit = std::strtoull(value(), nullptr, 10);
    } else if (a == "--core") {
      core = std::atoi(value());
    } else if (a == "--passes") {
      passes = std::max(1, std::atoi(value()));
    } else if (a == "--no-latency") {
      latency = false;
    } else if (a == "--pipeline") {
      pipeline = true;
    } else if (a == "--reader-core") {
      readerCore = std::atoi(value());
    } else if (a == "-h" || a == "--help") {
      usage();
      return 0;
    } else if (!path && a[0] != '-') {
      path = argv[i];
    } else {
      usage();
      return 1;
    }
  }
  if (!path) {
    usage();
    return 1;
  }

  Mapped file;
  if (!mapFile(path, file))
    return 1;
  if (file.size >= 2 && file.data[0] == 0x1f && file.data[1] == 0x8b) {
    std::fprintf(stderr, "%s is gzip-compressed.\n\n%s", path, kGunzipHint);
    return 2;
  }
  lob::pinThisThread(core);

  // ---- 1. plan scan (untimed) ---------------------------------------------
  itch::Plan plan;
  std::size_t scanned = 0;
  {
    itch::PlanScan scan;
    itch::Reader r(file.data, file.size);
    scanned = r.run(scan, limit);
    if (!checkReader(r))
      return 3;
    plan = scan.plan(symbols);
  }
  std::size_t books = 0, capacity = 0;
  for (std::uint32_t c : plan.capacity)
    books += c > 0, capacity += c;
  std::printf("file %s: %.1f MB, %zu messages\n", path,
              static_cast<double>(file.size) / 1e6, scanned);
  std::printf("books: %zu symbols, %zu order slots total, order map for %zu "
              "live orders\n",
              books, capacity, plan.maxLiveOrders);

  // ---- 2. throughput: whole replay as one timed batch ---------------------
  bench::PerfCounters perf;
  double best = 1e300;
  bench::PerfCounts counts;
  itch::Stats stats;
  std::size_t live = 0;
  // One builder alive at a time (reset before the next is built), so peak
  // memory reflects one set of books.
  std::unique_ptr<itch::BookBuilder> builder;
  for (int p = 0; p < passes; ++p) {
    builder.reset();
    builder = std::make_unique<itch::BookBuilder>(plan);
    itch::Reader r(file.data, file.size);
    perf.reset();
    perf.start();
    const auto t0 = std::chrono::steady_clock::now();
    r.run(*builder, limit);
    const auto t1 = std::chrono::steady_clock::now();
    perf.stop();
    if (!checkReader(r))
      return 3;
    const double s = std::chrono::duration<double>(t1 - t0).count();
    if (s < best) {
      best = s;
      counts = perf.read();
    }
    stats = builder->stats();
    live = builder->liveOrders();
  }
  const double n = static_cast<double>(scanned);

  std::printf("\nmessages by type:\n");
  for (int t = 0; t < 256; ++t)
    if (stats.byType[t])
      std::printf("  %c %12llu\n", t,
                  static_cast<unsigned long long>(stats.byType[t]));
  std::printf("total %llu\n", static_cast<unsigned long long>(stats.total()));
  std::printf("live orders at end %zu, best bid/ask changes %llu, executed "
              "shares %llu\n",
              live, static_cast<unsigned long long>(stats.bboChanges),
              static_cast<unsigned long long>(stats.executedShares));
  std::printf("anomalies: unknown ref %llu, duplicate ref %llu, overfill %llu, "
              "rejected %llu, untracked-symbol msgs %llu\n",
              static_cast<unsigned long long>(stats.unknownRef),
              static_cast<unsigned long long>(stats.duplicateRef),
              static_cast<unsigned long long>(stats.overfill),
              static_cast<unsigned long long>(stats.rejected),
              static_cast<unsigned long long>(stats.untracked));

  std::printf("\nthroughput (batch-timed, best of %d, core %d): %.3f s, "
              "%.2f M msgs/s, %.1f ns/msg mean\n",
              passes, core, best, n / best / 1e6, best * 1e9 / n);
  if (perf.available())
    std::printf("per msg: %.1f cycles, %.1f instructions, %.3f branch misses, "
                "%.3f cache misses\n",
                static_cast<double>(counts.cycles) / n,
                static_cast<double>(counts.instructions) / n,
                static_cast<double>(counts.branchMisses) / n,
                static_cast<double>(counts.cacheMisses) / n);
  else
    std::printf("perf unavailable: %s\n", perf.reason().c_str());

  // ---- 3. latency: every message timed ------------------------------------
  if (latency) {
    const std::uint64_t overhead = bench::timerOverhead();
    builder.reset();
    builder = std::make_unique<itch::BookBuilder>(plan);
    bench::Histogram all;
    std::array<std::unique_ptr<bench::Histogram>, 256> byType;
    for (const char *t = kTimedTypes; *t; ++t)
      byType[static_cast<std::uint8_t>(*t)] =
          std::make_unique<bench::Histogram>();
    long double sum = 0;
    itch::Reader r(file.data, file.size);
    for (std::size_t i = 0; i < limit && r.offset() < file.size; ++i) {
      // Peek the type byte (after the 2-byte length) outside the timed span.
      const std::uint8_t type =
          r.offset() + 2 < file.size ? file.data[r.offset() + 2] : 0;
      const std::uint64_t t0 = bench::nowFenced();
      const bool ok = r.next(*builder);
      const std::uint64_t dt = bench::nowFenced() - t0;
      if (!ok)
        break;
      const std::uint64_t v = dt > overhead ? dt - overhead : 0;
      all.record(v);
      sum += v;
      if (byType[type])
        byType[type]->record(v);
    }
    if (!checkReader(r))
      return 3;
    std::printf("\nlatency per message (lfence+rdtsc around Reader::next, "
                "timer overhead %.1f ns subtracted)\n",
                bench::toNs(overhead));
    std::printf("%-6s %12s %8s %8s %8s %8s %10s\n", "type", "count", "mean",
                "p50", "p99", "p99.9", "max");
    std::printf("%-6s %12llu %8.1f %8.1f %8.1f %8.1f %10.1f\n", "all",
                static_cast<unsigned long long>(all.count()),
                bench::toNs(static_cast<std::uint64_t>(
                    sum / static_cast<long double>(all.count()))),
                bench::toNs(all.percentile(0.5)),
                bench::toNs(all.percentile(0.99)),
                bench::toNs(all.percentile(0.999)), bench::toNs(all.max()));
    for (const char *t = kTimedTypes; *t; ++t) {
      const bench::Histogram &h = *byType[static_cast<std::uint8_t>(*t)];
      if (h.count() == 0)
        continue;
      std::printf("%-6c %12llu %8s %8.1f %8.1f %8.1f %10.1f\n", *t,
                  static_cast<unsigned long long>(h.count()), "",
                  bench::toNs(h.percentile(0.5)),
                  bench::toNs(h.percentile(0.99)),
                  bench::toNs(h.percentile(0.999)), bench::toNs(h.max()));
    }
    std::printf("(p50 values are near the timer's resolution; see README)\n");
  }

  // ---- 4. pipeline: reader thread -> SPSC queue -> book thread -----------
  if (pipeline) {
    double bestPipe = 1e300;
    bool parity = true;
    for (int p = 0; p < passes; ++p) {
      builder.reset();
      builder = std::make_unique<itch::BookBuilder>(plan);
      const auto t0 = std::chrono::steady_clock::now();
      const itch::PipelineResult res =
          itch::runPipeline(file.data, file.size, *builder, readerCore, limit);
      const auto t1 = std::chrono::steady_clock::now();
      if (res.error != itch::Error::None) {
        std::fprintf(stderr, "pipeline: parse error at byte offset %zu: %s\n",
                     res.offset, itch::describe(res.error));
        return 3;
      }
      bestPipe =
          std::min(bestPipe, std::chrono::duration<double>(t1 - t0).count());
      parity &= res.messages == scanned && builder->stats() == stats &&
                builder->liveOrders() == live;
    }
    std::printf("pipeline (reader core %d -> SPSC queue -> book core %d, best "
                "of %d): %.3f s, %.2f M msgs/s, %.1f ns/msg mean, %.2fx the "
                "single-threaded replay\n",
                readerCore, core, passes, bestPipe, n / bestPipe / 1e6,
                bestPipe * 1e9 / n, best / bestPipe);
    std::printf("pipeline parity with single-threaded replay (message counts, "
                "anomalies, executed shares, best bid/ask changes, live "
                "orders): %s\n",
                parity ? "identical" : "MISMATCH");
    if (!parity)
      return 4;
  }

  // ---- memory --------------------------------------------------------------
  // Measured here, with the last pass's books still alive. VmHWM (peak RSS)
  // also counts the mmap'd file pages the process touched and the plan scan.
  rusage ru{};
  getrusage(RUSAGE_SELF, &ru);
  std::printf("\nmemory (MiB): peak RSS %.1f (counts the mmap'd file, %.1f, "
              "and the plan scan); with books alive: anon %.1f, "
              "file-backed %.1f\n",
              static_cast<double>(ru.ru_maxrss) / 1024.0,
              static_cast<double>(file.size) / 1048576.0,
              static_cast<double>(procStatusKb("RssAnon")) / 1024.0,
              static_cast<double>(procStatusKb("RssFile")) / 1024.0);
  return 0;
}
