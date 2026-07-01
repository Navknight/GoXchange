package engine

import "testing"

// BenchmarkSubmitOrderResting measures SubmitOrder's cost when every order
// always rests (never crosses) — isolates validation + channel round-trip +
// book-insertion cost from match()'s sweep logic. Every order is a Buy at a
// strictly increasing price, and no Sell orders are ever introduced, so
// nothing can ever cross.
func BenchmarkSubmitOrderResting(b *testing.B) {
	ob := NewOrderBook("orders")

	b.ResetTimer()

	for i := 0; i < b.N; i++ {
		ob.SubmitOrder(&Order{
			TraderID: "bench-trader",
			Price:    int64(100 + i),
			Quantity: 10,
			Side:     Buy,
			Type:     Limit,
			Tif:      GTC,
		})
	}
}

// BenchmarkSubmitOrderCrossing measures SubmitOrder's cost when every
// incoming order immediately crosses and fully fills a single resting
// counter-order at the same price, then a fresh resting order is placed for
// the next iteration to cross against — isolates match()'s cost on top of
// the channel round-trip.
func BenchmarkSubmitOrderCrossing(b *testing.B) {
	ob := NewOrderBook("orders")

	b.ResetTimer()

	for i := 0; i < b.N; i++ {
		ob.SubmitOrder(&Order{
			TraderID: "bench-maker",
			Price:    100,
			Quantity: 10,
			Side:     Sell,
			Type:     Limit,
			Tif:      GTC,
		})
		ob.SubmitOrder(&Order{
			TraderID: "bench-taker",
			Price:    100,
			Quantity: 10,
			Side:     Buy,
			Type:     Limit,
			Tif:      GTC,
		})
	}
}
