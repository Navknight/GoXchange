package engine

import "testing"

// handler only — no channel, no goroutine. Direct call on the book.
func BenchmarkHandlerOnlyResting(b *testing.B) {
	ob := &OrderBook{symbol: "x", bids: map[int64]*PriceLevel{}, asks: map[int64]*PriceLevel{},
		orders: map[uint64]*Order{}, bestBid: -1 << 62, bestAsk: 1 << 62}
	reply := make(chan submitOrderResult, 1)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		ob.handleSubmitOrder(submitOrderRequest{
			order: &Order{TraderID: "t", Price: int64(100 + i), Quantity: 10, Side: Buy, Type: Limit, Tif: GTC},
			reply: reply})
		<-reply
	}
}

// crossing, handler only, book stays at 1 level
func BenchmarkHandlerOnlyCrossing(b *testing.B) {
	ob := &OrderBook{symbol: "x", bids: map[int64]*PriceLevel{}, asks: map[int64]*PriceLevel{},
		orders: map[uint64]*Order{}, bestBid: -1 << 62, bestAsk: 1 << 62}
	reply := make(chan submitOrderResult, 1)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		ob.handleSubmitOrder(submitOrderRequest{order: &Order{TraderID: "m", Price: 100, Quantity: 10, Side: Sell, Type: Limit, Tif: GTC}, reply: reply})
		<-reply
		ob.handleSubmitOrder(submitOrderRequest{order: &Order{TraderID: "t", Price: 100, Quantity: 10, Side: Buy, Type: Limit, Tif: GTC}, reply: reply})
		<-reply
	}
}

// bare channel round-trip to a select-loop goroutine — the floor cost of the design
func BenchmarkChannelRoundTripFloor(b *testing.B) {
	ch := make(chan chan struct{})
	go func() {
		for r := range ch {
			r <- struct{}{}
		}
	}()
	reply := make(chan struct{}, 1)
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		ch <- reply
		<-reply
	}
}

// steady-state book: fixed 1000 price levels, cross into it. No unbounded growth.
func BenchmarkSteadyStateCrossing(b *testing.B) {
	ob := NewOrderBook("x")
	for i := 0; i < 1000; i++ {
		ob.SubmitOrder(&Order{TraderID: "seed", Price: int64(1000 + i), Quantity: 1000000, Side: Sell, Type: Limit, Tif: GTC})
	}
	b.ReportAllocs()
	b.ResetTimer()
	for i := 0; i < b.N; i++ {
		ob.SubmitOrder(&Order{TraderID: "taker", Price: 1000, Quantity: 1, Side: Buy, Type: Limit, Tif: GTC})
	}
}
