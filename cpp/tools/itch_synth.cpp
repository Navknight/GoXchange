// itch_synth: writes a deterministic synthetic ITCH 5.0 file (test tool, not
// market data; see support/itch_synth.hpp) for the synthetic benchmark.

#include "itch_synth.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char **argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: itch_synth <out> [--symbols N] "
                         "[--messages M] [--seed S] [--live L]\n");
    return 1;
  }
  itch::synth::Config cfg;
  for (int i = 2; i + 1 < argc; i += 2) {
    const std::string a = argv[i];
    const unsigned long long v = std::strtoull(argv[i + 1], nullptr, 10);
    if (a == "--symbols")
      cfg.symbols = static_cast<std::uint32_t>(v);
    else if (a == "--messages")
      cfg.messages = v;
    else if (a == "--seed")
      cfg.seed = v;
    else if (a == "--live")
      cfg.targetLive = static_cast<std::uint32_t>(v);
    else {
      std::fprintf(stderr, "unknown option %s\n", a.c_str());
      return 1;
    }
  }
  if (cfg.symbols == 0 || cfg.symbols > 65535) {
    std::fprintf(stderr, "--symbols must be 1..65535\n");
    return 1;
  }
  const itch::synth::Stream st = itch::synth::generate(cfg);
  std::FILE *f = std::fopen(argv[1], "wb");
  if (!f ||
      std::fwrite(st.bytes.data(), 1, st.bytes.size(), f) != st.bytes.size()) {
    std::fprintf(stderr, "cannot write %s\n", argv[1]);
    return 1;
  }
  std::fclose(f);
  std::printf("wrote %s: %llu messages, %zu bytes, %u symbols, seed %llu, "
              "peak live %u, final live %zu\n",
              argv[1], static_cast<unsigned long long>(st.messages),
              st.bytes.size(), cfg.symbols,
              static_cast<unsigned long long>(cfg.seed), st.peakLive,
              st.live.size());
}
