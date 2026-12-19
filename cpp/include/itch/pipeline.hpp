#pragma once

// Two-thread ITCH replay: a reader thread frames and decodes messages with
// itch::Reader and pushes each decoded message through a lob::SpscQueue; the
// calling thread pops them and hands them to the handler (a BookBuilder in
// itch_replay). The handler sees the same calls in the same order as with
// Reader::run, so the result must be identical to the single-threaded replay.
//
// Decoded messages hold pointers into the input buffer (stock, mpid, the raw
// bytes for onOther), so the buffer must outlive the call. It does: the call
// returns only after the reader thread has joined and the queue is drained.

#include "itch/itch.hpp"
#include "lob/engine.hpp" // cpuRelax, pinThisThread
#include "lob/spsc_queue.hpp"

#include <cstddef>
#include <cstdint>
#include <thread>

namespace itch {

struct Other {
  char type;
  const std::uint8_t *msg;
  std::size_t len;
};

// One decoded message. Fits one cache line, so each push moves one line from
// the reader's core to the book core.
struct Decoded {
  enum class Kind : std::uint8_t {
    End, // pushed once after the last message
    SystemEvent,
    StockDirectory,
    AddOrder,
    OrderExecuted,
    OrderExecutedWithPrice,
    OrderCancel,
    OrderDelete,
    OrderReplace,
    Trade,
    Other,
  };
  Kind kind = Kind::End;
  union {
    SystemEvent s;
    StockDirectory r;
    AddOrder a;
    OrderExecuted e;
    OrderExecutedWithPrice c;
    OrderCancel x;
    OrderDelete d;
    OrderReplace u;
    Trade p;
    Other o;
  };
};
static_assert(sizeof(Decoded) <= lob::kCacheLine);

template <typename Queue> struct Forwarder {
  Queue &q;
  void push(const Decoded &m) noexcept {
    while (!q.tryPush(m))
      lob::cpuRelax();
  }
  void onSystemEvent(const SystemEvent &m) {
    Decoded d{Decoded::Kind::SystemEvent, {}};
    d.s = m;
    push(d);
  }
  void onStockDirectory(const StockDirectory &m) {
    Decoded d{Decoded::Kind::StockDirectory, {}};
    d.r = m;
    push(d);
  }
  void onAddOrder(const AddOrder &m) {
    Decoded d{Decoded::Kind::AddOrder, {}};
    d.a = m;
    push(d);
  }
  void onOrderExecuted(const OrderExecuted &m) {
    Decoded d{Decoded::Kind::OrderExecuted, {}};
    d.e = m;
    push(d);
  }
  void onOrderExecutedWithPrice(const OrderExecutedWithPrice &m) {
    Decoded d{Decoded::Kind::OrderExecutedWithPrice, {}};
    d.c = m;
    push(d);
  }
  void onOrderCancel(const OrderCancel &m) {
    Decoded d{Decoded::Kind::OrderCancel, {}};
    d.x = m;
    push(d);
  }
  void onOrderDelete(const OrderDelete &m) {
    Decoded d{Decoded::Kind::OrderDelete, {}};
    d.d = m;
    push(d);
  }
  void onOrderReplace(const OrderReplace &m) {
    Decoded d{Decoded::Kind::OrderReplace, {}};
    d.u = m;
    push(d);
  }
  void onTrade(const Trade &m) {
    Decoded d{Decoded::Kind::Trade, {}};
    d.p = m;
    push(d);
  }
  void onOther(char type, const std::uint8_t *msg, std::size_t len) {
    Decoded d{Decoded::Kind::Other, {}};
    d.o = Other{type, msg, len};
    push(d);
  }
};

template <typename H> void deliver(const Decoded &d, H &h) {
  using K = Decoded::Kind;
  switch (d.kind) {
  case K::SystemEvent:
    if constexpr (requires { h.onSystemEvent(d.s); })
      h.onSystemEvent(d.s);
    break;
  case K::StockDirectory:
    if constexpr (requires { h.onStockDirectory(d.r); })
      h.onStockDirectory(d.r);
    break;
  case K::AddOrder:
    if constexpr (requires { h.onAddOrder(d.a); })
      h.onAddOrder(d.a);
    break;
  case K::OrderExecuted:
    if constexpr (requires { h.onOrderExecuted(d.e); })
      h.onOrderExecuted(d.e);
    break;
  case K::OrderExecutedWithPrice:
    if constexpr (requires { h.onOrderExecutedWithPrice(d.c); })
      h.onOrderExecutedWithPrice(d.c);
    break;
  case K::OrderCancel:
    if constexpr (requires { h.onOrderCancel(d.x); })
      h.onOrderCancel(d.x);
    break;
  case K::OrderDelete:
    if constexpr (requires { h.onOrderDelete(d.d); })
      h.onOrderDelete(d.d);
    break;
  case K::OrderReplace:
    if constexpr (requires { h.onOrderReplace(d.u); })
      h.onOrderReplace(d.u);
    break;
  case K::Trade:
    if constexpr (requires { h.onTrade(d.p); })
      h.onTrade(d.p);
    break;
  case K::Other:
    if constexpr (requires { h.onOther(d.o.type, d.o.msg, d.o.len); })
      h.onOther(d.o.type, d.o.msg, d.o.len);
    break;
  case K::End:
    break;
  }
}

struct PipelineResult {
  std::size_t messages = 0;
  Error error = Error::None;
  std::size_t offset = 0; // of the failing frame, as Reader::offset()
};

// Runs the reader on `readerCpu` (-1 = not pinned) and the handler on the
// calling thread. Returns after every decoded message has been delivered.
template <std::size_t Capacity = 1024, typename H>
PipelineResult runPipeline(const void *data, std::size_t size, H &h,
                           int readerCpu,
                           std::size_t limit = ~std::size_t{0}) {
  using Queue = lob::SpscQueue<Decoded, Capacity>;
  Queue q;
  PipelineResult res;
  std::thread reader([&] {
    lob::pinThisThread(readerCpu);
    Reader r(data, size);
    Forwarder<Queue> f{q};
    res.messages = r.run(f, limit);
    res.error = r.error();
    res.offset = r.offset();
    f.push(Decoded{});
  });
  for (Decoded d;;) {
    if (!q.tryPop(d)) {
      lob::cpuRelax();
      continue;
    }
    if (d.kind == Decoded::Kind::End)
      break;
    deliver(d, h);
  }
  reader.join(); // res is read only after this
  return res;
}

} // namespace itch
