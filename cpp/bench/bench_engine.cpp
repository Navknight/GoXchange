#include "lob/engine.hpp"
#include "timing.hpp"
#include "workload.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

using namespace lob;

int main(int argc, char **argv) {
  constexpr std::uint32_t kMaxOrders = 1u << 21;
  sim::WorkloadConfig cfg;
  cfg.ops = argc > 1 ? std::strtoull(argv[1], nullptr, 10) : 4'000'000;
  const double rate = argc > 2 ? std::strtod(argv[2], nullptr) : 0;
  std::vector<Command> commands =
      sim::toCommands(sim::generateWorkload(cfg), kMaxOrders);

  const auto gap = static_cast<std::uint64_t>(
      rate > 0 ? bench::ticksPerNs() * 1e9 / rate : 0);
  auto engine = std::make_unique<Engine<>>(kMaxOrders, 4);
  engine->start();

  const auto start = std::chrono::steady_clock::now();
  std::thread gateway([&] {
    pinThisThread(2);
    std::uint64_t due = bench::now();
    for (Command &c : commands) {
      while (gap && bench::now() < due)
        cpuRelax();
      due += gap;
      c.timestamp = bench::now();
      while (!engine->trySend(c))
        cpuRelax();
    }
  });

  pinThisThread(6);
  std::vector<std::uint64_t> latency;
  latency.reserve(commands.size());
  for (Event e; latency.size() < commands.size();)
    if (engine->tryReceive(e) && e.type == Event::Type::Report)
      latency.push_back(bench::now() - e.timestamp);
  const double secs =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
          .count();
  gateway.join();
  engine->stop();

  std::printf("%zu commands, %s: %.2f M commands/s\n", commands.size(),
              rate > 0 ? "paced" : "flat out",
              static_cast<double>(commands.size()) / secs / 1e6);
  bench::printLatencyHeader("gateway -> report (ns)");
  bench::printLatencyRow("round trip", bench::summarize(latency));
}
