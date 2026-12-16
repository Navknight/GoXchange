package engine

import (
	"errors"
	"math"
	"testing"
)

func buildLevel(t *testing.T, n int) (*PriceLevel, []*Order) {
	t.Helper()
	pl := &PriceLevel{Price: 100}
	orders := make([]*Order, 0, n)
	for i := 1; i <= n; i++ {
		o := &Order{ID: uint64(i), Price: 100, Quantity: 10, Remaining: 10}
		pl.pushBack(o)
		orders = append(orders, o)
	}

	return pl, orders
}

func TestRemoveHead(t *testing.T) {
	pl, orders := buildLevel(t, 3)
	o1, o2, o3 := orders[0], orders[1], orders[2]

	pl.remove(o1)

	if pl.head != o2 {
		t.Errorf("head = %v, want = %v", pl.head, o2)
	}
	if pl.tail != o3 {
		t.Errorf("tail = %v, want = %v", pl.tail, o3)
	}
	if o2.prev != nil {
		t.Errorf("new head's prev = %v, want nil", o2.prev)
	}
	if pl.OrderCount != 2 {
		t.Errorf("ordercount = %d, want = 2", pl.OrderCount)
	}
	if pl.TotalQty != 20 {
		t.Errorf("totalquantity = %d, want = 20", pl.TotalQty)
	}
}

func TestRemoveTail(t *testing.T) {
	pl, orders := buildLevel(t, 3)
	o1, o2, o3 := orders[0], orders[1], orders[2]

	pl.remove(o3)

	if pl.head != o1 {
		t.Errorf("head = %v, want = %v", pl.head, o1)
	}
	if pl.tail != o2 {
		t.Errorf("tail = %v, want = %v", pl.tail, o2)
	}
	if o2.next != nil {
		t.Errorf("new tail's next = %v, want nil", o2.next)
	}
	if pl.OrderCount != 2 {
		t.Errorf("ordercount = %d, want = 2", pl.OrderCount)
	}
	if pl.TotalQty != 20 {
		t.Errorf("totalquantity = %d, want = 20", pl.TotalQty)
	}
}

func TestRemoveMiddle(t *testing.T) {
	pl, orders := buildLevel(t, 3)
	o1, o2, o3 := orders[0], orders[1], orders[2]

	pl.remove(o2)

	if pl.head != o1 {
		t.Errorf("head = %v, want = %v", pl.head, o1)
	}
	if pl.tail != o3 {
		t.Errorf("tail = %v, want = %v", pl.tail, o3)
	}
	if o1.next != o3 {
		t.Errorf("new head's next = %v, want = %v", o1.next, o3)
	}
	if o3.prev != o1 {
		t.Errorf("new tial's prev = %v, want = %v", o3.prev, o1)
	}
	if pl.OrderCount != 2 {
		t.Errorf("ordercount = %d, want = 2", pl.OrderCount)
	}
	if pl.TotalQty != 20 {
		t.Errorf("totalquantity = %d, want = 20", pl.TotalQty)
	}
}

func TestRemoveOnlyElement(t *testing.T) {
	pl, orders := buildLevel(t, 1)
	o1 := orders[0]

	pl.remove(o1)

	if pl.head != nil {
		t.Errorf("head = %v, want nil", pl.head)
	}
	if pl.tail != nil {
		t.Errorf("tail = %v, want nil", pl.tail)
	}
	if pl.OrderCount != 0 {
		t.Errorf("ordercount = %d, want 0", pl.OrderCount)
	}
	if pl.TotalQty != 0 {
		t.Errorf("totalQuantity = %d, want 0", pl.TotalQty)
	}
}

func TestPushBackSingleOrder(t *testing.T) {
	pl := &PriceLevel{
		Price: 100,
	}
	o := &Order{ID: 1, Price: 100, Quantity: 10, Remaining: 10}

	pl.pushBack(o)

	if pl.head != o {
		t.Errorf("head = %v, want = %v", pl.head, o)
	}
	if pl.OrderCount != 1 {
		t.Errorf("ordercount = %d, want = 1", pl.OrderCount)
	}
}

func restingOrder(t *testing.T, ob *OrderBook, id uint64, side OrderSide, price, quantity int64) *Order {
	t.Helper()
	o := &Order{
		ID:        id,
		Side:      side,
		Price:     price,
		Quantity:  quantity,
		Remaining: quantity,
	}

	if err := ob.restOrder(o); err != nil {
		t.Fatalf("restOrder: %v", err)
	}

	return o
}

func TestMatch(t *testing.T) {
	orders := []struct {
		price    int64
		quantity int64
	}{
		{price: 100, quantity: 10},
		{price: 101, quantity: 5},
		{price: 102, quantity: 3},
	}

	t.Run("full match", func(t *testing.T) {
		ob := NewOrderBook("orders")

		for i, o := range orders {
			restingOrder(t, ob, uint64(i+1), Sell, o.price, o.quantity)
		}

		o := &Order{
			Price:     100,
			Quantity:  10,
			Remaining: 10,
			Side:      Buy,
		}

		trades, err := ob.match(o)
		if err != nil {
			t.Fatalf("match: %v", err)
		}

		if len(trades) != 1 {
			t.Fatalf("trades = %d, want 1", len(trades))
		}
		if trades[0].Price != 100 {
			t.Errorf("trade price = %d, want 100", trades[0].Price)
		}
		if trades[0].Quantity != 10 {
			t.Errorf("trade quantity = %d, want 10", trades[0].Quantity)
		}
		if o.Remaining != 0 {
			t.Errorf("remaining = %d, want 0", o.Remaining)
		}
		if ob.asks[100] != nil {
			t.Errorf("asks = %v, want nil", ob.asks[100])
		}
		if ob.bestAsk != 101 {
			t.Errorf("bestAsk = %d, want 101", ob.bestAsk)
		}
	})

	t.Run("incoming larger", func(t *testing.T) {
		ob := NewOrderBook("orders")

		for i, o := range orders {
			restingOrder(t, ob, uint64(i+1), Sell, o.price, o.quantity)
		}

		o := &Order{
			Price:     100,
			Quantity:  100,
			Remaining: 100,
			Side:      Buy,
		}

		trades, err := ob.match(o)
		if err != nil {
			t.Fatalf("match: %v", err)
		}

		// Only 10 lots are available at 100; the rest of the book is more
		// expensive than the incoming limit price, so the sweep stops there.
		if len(trades) != 1 {
			t.Fatalf("trades = %d, want 1", len(trades))
		}
		if trades[0].Quantity != 10 {
			t.Errorf("trade quantity = %d, want 10", trades[0].Quantity)
		}
		if o.Remaining != 90 {
			t.Errorf("remaining = %d, want 90", o.Remaining)
		}
		if ob.asks[100] != nil {
			t.Errorf("asks = %v, want nil", ob.asks[100])
		}
	})

	t.Run("incoming smaller", func(t *testing.T) {
		ob := NewOrderBook("orders")

		for i, o := range orders {
			restingOrder(t, ob, uint64(i+1), Sell, o.price, o.quantity)
		}

		o := &Order{
			Price:     100,
			Quantity:  5,
			Remaining: 5,
			Side:      Buy,
		}

		trades, err := ob.match(o)
		if err != nil {
			t.Fatalf("match: %v", err)
		}

		if len(trades) != 1 {
			t.Fatalf("trades = %d, want 1", len(trades))
		}
		if trades[0].Quantity != 5 {
			t.Errorf("trade quantity = %d, want 5", trades[0].Quantity)
		}
		if o.Remaining != 0 {
			t.Errorf("remaining = %d, want 0", o.Remaining)
		}
		if ob.asks[100] == nil {
			t.Fatalf("asks[100] = nil, want the level to survive")
		}
		if ob.asks[100].TotalQty != 5 {
			t.Errorf("asks[100].TotalQty = %d, want 5", ob.asks[100].TotalQty)
		}
		if ob.asks[100].head.Remaining != 5 {
			t.Errorf("remaining = %d, want 5", ob.asks[100].head.Remaining)
		}
	})

	t.Run("multi level sweep", func(t *testing.T) {
		ob := NewOrderBook("orders")

		for i, o := range orders {
			restingOrder(t, ob, uint64(i+1), Sell, o.price, o.quantity)
		}

		o := &Order{
			Price:     102,
			Quantity:  16,
			Remaining: 16,
			Side:      Buy,
		}

		trades, err := ob.match(o)
		if err != nil {
			t.Fatalf("match: %v", err)
		}

		if len(trades) != 3 {
			t.Fatalf("trades = %d, want 3", len(trades))
		}
		if o.Remaining != 0 {
			t.Errorf("remaining = %d, want 0", o.Remaining)
		}
		if ob.asks[100] != nil {
			t.Errorf("asks[100] = %v, want nil", ob.asks[100])
		}
		if ob.asks[101] != nil {
			t.Errorf("asks[101] = %v, want nil", ob.asks[101])
		}
		if ob.asks[102] == nil {
			t.Fatalf("asks[102] = nil, want the level to survive")
		}
		// 16 lots taken as 10 + 5 + 1, so 2 of the 3 lots at 102 remain.
		if ob.asks[102].head.Remaining != 2 {
			t.Errorf("remaining = %d, want 2", ob.asks[102].head.Remaining)
		}
		if ob.bestAsk != 102 {
			t.Errorf("bestAsk = %d, want 102", ob.bestAsk)
		}
		// Price priority: the sweep consumes levels cheapest-first, so trade
		// prices are ordered. An unordered check would pass even if the engine
		// matched 102 before 100.
		wantPrices := []int64{100, 101, 102}
		wantQtys := []int64{10, 5, 1}
		for i := range wantPrices {
			if trades[i].Price != wantPrices[i] {
				t.Errorf("trades[%d].Price = %d, want %d", i, trades[i].Price, wantPrices[i])
			}
			if trades[i].Quantity != wantQtys[i] {
				t.Errorf("trades[%d].Quantity = %d, want %d", i, trades[i].Quantity, wantQtys[i])
			}
		}
	})

	t.Run("price improvement", func(t *testing.T) {
		ob := NewOrderBook("orders")

		for i, o := range orders {
			restingOrder(t, ob, uint64(i+1), Sell, o.price, o.quantity)
		}

		o := &Order{
			Price:     101,
			Quantity:  1,
			Remaining: 1,
			Side:      Buy,
		}

		trades, err := ob.match(o)
		if err != nil {
			t.Fatalf("match: %v", err)
		}

		if len(trades) != 1 {
			t.Fatalf("trades = %d, want 1", len(trades))
		}
		// The buyer was willing to pay 101 but fills at the resting order's
		// price of 100 — that 1 tick is the price improvement.
		if trades[0].Price != 100 {
			t.Errorf("price = %d, want 100", trades[0].Price)
		}
		if trades[0].Quantity != 1 {
			t.Errorf("quantity = %d, want 1", trades[0].Quantity)
		}
		if o.Remaining != 0 {
			t.Errorf("remaining = %d, want 0", o.Remaining)
		}
		// Only 1 of the 10 lots at 100 was taken, so the level survives with 9.
		if ob.asks[100] == nil {
			t.Fatalf("asks[100] = nil, want the level to survive")
		}
		if ob.asks[100].TotalQty != 9 {
			t.Errorf("asks[100].TotalQty = %d, want 9", ob.asks[100].TotalQty)
		}
		if ob.bestAsk != 100 {
			t.Errorf("bestAsk = %d, want 100", ob.bestAsk)
		}
		// Deeper levels are untouched.
		if ob.asks[102] == nil {
			t.Fatalf("asks[102] = nil, want the level to survive")
		}
		if ob.asks[102].head.Remaining != 3 {
			t.Errorf("remaining = %d, want 3", ob.asks[102].head.Remaining)
		}
	})

	t.Run("no cross", func(t *testing.T) {
		ob := NewOrderBook("orders")

		for i, o := range orders {
			restingOrder(t, ob, uint64(i+1), Sell, o.price, o.quantity)
		}

		// 99 is below the best ask of 100, so nothing should trade.
		o := &Order{
			Price:     99,
			Quantity:  1,
			Remaining: 1,
			Side:      Buy,
		}

		trades, err := ob.match(o)
		if err != nil {
			t.Fatalf("match: %v", err)
		}

		if len(trades) != 0 {
			t.Errorf("trades = %d, want 0", len(trades))
		}
		if o.Remaining != 1 {
			t.Errorf("remaining = %d, want 1", o.Remaining)
		}
		// The whole book is untouched.
		if ob.asks[100] == nil {
			t.Fatalf("asks[100] = nil, want the level to survive")
		}
		if ob.asks[100].TotalQty != 10 {
			t.Errorf("asks[100].TotalQty = %d, want 10", ob.asks[100].TotalQty)
		}
		if ob.asks[102] == nil {
			t.Fatalf("asks[102] = nil, want the level to survive")
		}
		if ob.asks[102].head.Remaining != 3 {
			t.Errorf("remaining = %d, want 3", ob.asks[102].head.Remaining)
		}
		if ob.bestAsk != 100 {
			t.Errorf("bestAsk = %d, want 100", ob.bestAsk)
		}
	})
}

func TestSubmitOrderMarket(t *testing.T) {
	ob := NewOrderBook("orders")
	restingOrder(t, ob, 1, Sell, 100, 30)

	// Market buy for more than the book holds: fills what's there (30),
	// and per PLANNING.md a market order NEVER rests the remainder.
	o := &Order{TraderID: "trader-b", Quantity: 100, Remaining: 100, Side: Buy, Type: Market}

	trades, err := ob.SubmitOrder(o)
	if err != nil {
		t.Fatalf("SubmitOrder: %v", err)
	}
	if len(trades) != 1 {
		t.Fatalf("trades = %d, want 1", len(trades))
	}
	if trades[0].Quantity != 30 {
		t.Errorf("trade quantity = %d, want 30", trades[0].Quantity)
	}
	if o.Remaining != 70 {
		t.Errorf("remaining = %d, want 70 (unfilled remainder must be reported, not hidden)", o.Remaining)
	}
	if len(ob.asks) != 0 {
		t.Errorf("asks = %v, want empty (fully consumed level removed)", ob.asks)
	}
	if ob.bestAsk != math.MaxInt64 {
		t.Errorf("bestAsk = %d, want MaxInt64 (market order must not rest and poison the book)", ob.bestAsk)
	}
}

func TestSubmitOrderLimitRests(t *testing.T) {
	ob := NewOrderBook("orders")
	restingOrder(t, ob, 1, Sell, 100, 5)

	// GTC limit buy larger than what's resting: fills 5, then rests the
	// remaining 5 as a new bid.
	o := &Order{TraderID: "trader-b", Price: 100, Quantity: 10, Remaining: 10, Side: Buy, Type: Limit, Tif: GTC}

	trades, err := ob.SubmitOrder(o)
	if err != nil {
		t.Fatalf("SubmitOrder: %v", err)
	}
	if len(trades) != 1 {
		t.Fatalf("trades = %d, want 1", len(trades))
	}
	if o.ID == 0 {
		t.Errorf("ID = 0, want SubmitOrder to assign a nonzero ID")
	}
	if o.Remaining != 5 {
		t.Errorf("remaining = %d, want 5", o.Remaining)
	}
	if ob.bids[100] == nil {
		t.Fatalf("bids[100] = nil, want the leftover 5 to rest")
	}
	if ob.bids[100].TotalQty != 5 {
		t.Errorf("bids[100].TotalQty = %d, want 5", ob.bids[100].TotalQty)
	}
	if ob.bestBid != 100 {
		t.Errorf("bestBid = %d, want 100", ob.bestBid)
	}
}

func TestSubmitOrderIOCDoesNotRest(t *testing.T) {
	ob := NewOrderBook("orders")
	restingOrder(t, ob, 1, Sell, 100, 3)

	// IOC buy for 10 when only 3 are available: fills 3, cancels the rest
	// immediately. Remaining must reflect the true unfilled amount (7),
	// not be zeroed out.
	o := &Order{TraderID: "trader-b", Price: 100, Quantity: 10, Remaining: 10, Side: Buy, Type: Limit, Tif: IOC}

	trades, err := ob.SubmitOrder(o)
	if err != nil {
		t.Fatalf("SubmitOrder: %v", err)
	}
	if len(trades) != 1 {
		t.Fatalf("trades = %d, want 1", len(trades))
	}
	if o.Remaining != 7 {
		t.Errorf("remaining = %d, want 7 (true unfilled quantity)", o.Remaining)
	}
	if len(ob.bids) != 0 {
		t.Errorf("bids = %v, want empty (IOC must never rest)", ob.bids)
	}
}

func TestSubmitOrderFOKInsufficientLiquidity(t *testing.T) {
	ob := NewOrderBook("orders")
	restingOrder(t, ob, 1, Sell, 100, 5)

	// FOK buy for 10 when only 5 are available: must reject the WHOLE
	// order with zero trades, and the book must be untouched (atomicity).
	o := &Order{TraderID: "trader-b", Price: 100, Quantity: 10, Remaining: 10, Side: Buy, Type: Limit, Tif: FOK}

	trades, err := ob.SubmitOrder(o)
	if !errors.Is(err, ErrInsuffecientLiquidity) {
		t.Errorf("err = %v, want ErrInsuffecientLiquidity", err)
	}
	if len(trades) != 0 {
		t.Errorf("trades = %d, want 0", len(trades))
	}
	if ob.asks[100] == nil {
		t.Fatalf("asks[100] = nil, want the level untouched")
	}
	if ob.asks[100].TotalQty != 5 {
		t.Errorf("asks[100].TotalQty = %d, want 5 (unchanged)", ob.asks[100].TotalQty)
	}
}

func TestSubmitOrderInvalidQuantity(t *testing.T) {
	ob := NewOrderBook("orders")

	o := &Order{TraderID: "trader-b", Price: 100, Quantity: 0, Remaining: 0, Side: Buy, Type: Limit, Tif: GTC}

	trades, err := ob.SubmitOrder(o)
	if !errors.Is(err, ErrInvalidOrder) {
		t.Errorf("err = %v, want ErrInvalidOrder", err)
	}
	if len(trades) != 0 {
		t.Errorf("trades = %d, want 0", len(trades))
	}
}

func TestCancelOrder(t *testing.T) {
	t.Run("cancelOrder", func(t *testing.T) {

		ob := NewOrderBook("orders")

		o := &Order{TraderID: "trader-b", Price: 100, Quantity: 10, Remaining: 10, Side: Buy, Type: Limit, Tif: GTC}
		trades, err := ob.SubmitOrder(o)
		if err != nil {
			t.Fatalf("err = %v, want nil", err)
		}
		if len(trades) != 0 {
			t.Errorf("trades = %d, want 0", len(trades))
		}

		err = ob.CancelOrder(o.ID, "trader-b")
		if err != nil {
			t.Errorf("err = %v, want nil", err)
		}

		if ob.orders[o.ID] != nil {
			t.Errorf("orders[%d] = %v, want nil", o.ID, ob.orders[o.ID])
		}
		if ob.bids[100] != nil {
			t.Errorf("bids[100] = %v, want nil", ob.bids[100])
		}
		if ob.bestBid != math.MinInt64 {
			t.Errorf("bestBid = %d, want %d", ob.bestBid, math.MinInt64)
		}
	})

	t.Run("cancel non existent ID", func(t *testing.T) {
		ob := NewOrderBook("orders")
		err := ob.CancelOrder(1234234, "trader-b")

		if !errors.Is(err, ErrOrderNotFound) {
			t.Errorf("error is %v, want %v", err, ErrOrderNotFound)
		}
	})

	t.Run("cancel wrong trader", func(t *testing.T) {
		ob := NewOrderBook("orders")

		o := &Order{TraderID: "trader-b", Price: 100, Quantity: 10, Remaining: 10, Side: Buy, Type: Limit, Tif: GTC}
		if _, err := ob.SubmitOrder(o); err != nil {
			t.Fatalf("SubmitOrder: %v", err)
		}

		err := ob.CancelOrder(o.ID, "trader-a")
		if !errors.Is(err, ErrNotAuthorized) {
			t.Errorf("err = %v, want ErrNotAuthorized", err)
		}

		// The order must be untouched — a rejected cancel is not a partial cancel.
		if ob.orders[o.ID] == nil {
			t.Errorf("orders[%d] = nil, want the order to survive", o.ID)
		}
	})
}

func TestModifyOrder(t *testing.T) {
	t.Run("modify-price", func(t *testing.T) {
		ob := NewOrderBook("orders")
		sell := &Order{
			TraderID:  "trader-a",
			Price:     100,
			Quantity:  100,
			Remaining: 100,
			Side:      Sell,
			Type:      Limit,
			Tif:       GTC,
		}
		ob.SubmitOrder(sell)

		buy := &Order{
			TraderID:  "trader-b",
			Price:     100,
			Quantity:  110,
			Remaining: 110,
			Side:      Buy,
			Type:      Limit,
			Tif:       GTC,
		}
		ob.SubmitOrder(buy)

		// buy fills 100 against the resting sell, leaving 10 to modify.
		ob.ModifyOrder(buy.ID, "trader-b", 120, 0)

		if ob.orders[buy.ID].Price != 120 {
			t.Errorf("orders[%d].Price = %d, want 120", buy.ID, ob.orders[buy.ID].Price)
		}
		if ob.orders[buy.ID].Quantity != 110 {
			t.Errorf("orders[%d].Quantity = %d, want 110", buy.ID, ob.orders[buy.ID].Quantity)
		}
		if ob.orders[buy.ID].Remaining != 10 {
			t.Errorf("orders[%d].Remaining = %d, want 10", buy.ID, ob.orders[buy.ID].Remaining)
		}
	})

	t.Run("modify-quantity-down", func(t *testing.T) {
		ob := NewOrderBook("orders")
		o := &Order{
			TraderID:  "trader-b",
			Price:     100,
			Quantity:  100,
			Remaining: 100,
			Side:      Buy,
			Type:      Limit,
			Tif:       GTC,
		}
		ob.SubmitOrder(o)

		ob.ModifyOrder(o.ID, "trader-b", 100, 90)

		if ob.orders[o.ID].Price != 100 {
			t.Errorf("orders[%d].Price = %d, want 100", o.ID, ob.orders[o.ID].Price)
		}
		if ob.orders[o.ID].Quantity != 90 {
			t.Errorf("orders[%d].Quantity = %d, want 90", o.ID, ob.orders[o.ID].Quantity)
		}
		if ob.orders[o.ID].Remaining != 90 {
			t.Errorf("orders[%d].Remaining = %d, want 90", o.ID, ob.orders[o.ID].Remaining)
		}
	})

	t.Run("modify-quantity-up", func(t *testing.T) {
		ob := NewOrderBook("orders")
		o := &Order{
			TraderID:  "trader-b",
			Price:     100,
			Quantity:  100,
			Remaining: 100,
			Side:      Buy,
			Type:      Limit,
			Tif:       GTC,
		}
		ob.SubmitOrder(o)

		ob.ModifyOrder(o.ID, "trader-b", 100, 110)

		if ob.orders[o.ID].Price != 100 {
			t.Errorf("orders[%d].Price = %d, want 100", o.ID, ob.orders[o.ID].Price)
		}
		if ob.orders[o.ID].Quantity != 110 {
			t.Errorf("orders[%d].Quantity = %d, want 110", o.ID, ob.orders[o.ID].Quantity)
		}
		if ob.orders[o.ID].Remaining != 110 {
			t.Errorf("orders[%d].Remaining = %d, want 110", o.ID, ob.orders[o.ID].Remaining)
		}
	})

	t.Run("modify-wrong-trader", func(t *testing.T) {
		ob := NewOrderBook("orders")
		o := &Order{
			TraderID:  "trader-b",
			Price:     100,
			Quantity:  100,
			Remaining: 100,
			Side:      Buy,
			Type:      Limit,
			Tif:       GTC,
		}
		if _, err := ob.SubmitOrder(o); err != nil {
			t.Fatalf("SubmitOrder: %v", err)
		}

		_, err := ob.ModifyOrder(o.ID, "trader-a", 100, 90)
		if !errors.Is(err, ErrNotAuthorized) {
			t.Errorf("err = %v, want ErrNotAuthorized", err)
		}

		// The order must be untouched — a rejected modify is not a partial modify.
		if ob.orders[o.ID].Remaining != 100 {
			t.Errorf("orders[%d].Remaining = %d, want 100 (unchanged)", o.ID, ob.orders[o.ID].Remaining)
		}
	})
}

func TestSnapshot(t *testing.T) {
	t.Run("aggregates and sorts levels", func(t *testing.T) {
		ob := NewOrderBook("orders")

		restingOrder(t, ob, 1, Buy, 100, 10)
		restingOrder(t, ob, 2, Buy, 100, 5)
		restingOrder(t, ob, 3, Buy, 99, 20)
		restingOrder(t, ob, 4, Sell, 101, 7)
		restingOrder(t, ob, 5, Sell, 102, 3)

		snap := ob.Snapshot(10)

		if len(snap.Bids) != 2 {
			t.Fatalf("len(Bids) = %d, want 2", len(snap.Bids))
		}
		// Bids sorted descending: best (100) before worse (99).
		if snap.Bids[0].Price != 100 {
			t.Errorf("Bids[0].Price = %d, want 100", snap.Bids[0].Price)
		}
		if snap.Bids[0].TotalQuantity != 15 {
			t.Errorf("Bids[0].TotalQuantity = %d, want 15", snap.Bids[0].TotalQuantity)
		}
		if snap.Bids[0].OrderCount != 2 {
			t.Errorf("Bids[0].OrderCount = %d, want 2", snap.Bids[0].OrderCount)
		}
		if snap.Bids[1].Price != 99 {
			t.Errorf("Bids[1].Price = %d, want 99", snap.Bids[1].Price)
		}

		if len(snap.Asks) != 2 {
			t.Fatalf("len(Asks) = %d, want 2", len(snap.Asks))
		}
		// Asks sorted ascending: best (101) before worse (102).
		if snap.Asks[0].Price != 101 {
			t.Errorf("Asks[0].Price = %d, want 101", snap.Asks[0].Price)
		}
		if snap.Asks[1].Price != 102 {
			t.Errorf("Asks[1].Price = %d, want 102", snap.Asks[1].Price)
		}
	})

	t.Run("clamps each side independently", func(t *testing.T) {
		ob := NewOrderBook("orders")

		// One bid level, three ask levels.
		restingOrder(t, ob, 1, Buy, 100, 10)
		restingOrder(t, ob, 2, Sell, 101, 1)
		restingOrder(t, ob, 3, Sell, 102, 1)
		restingOrder(t, ob, 4, Sell, 103, 1)

		snap := ob.Snapshot(10)

		// Regression check: clamping bids down to 1 available level must not
		// leak into clamping asks down to 1 as well.
		if len(snap.Bids) != 1 {
			t.Fatalf("len(Bids) = %d, want 1", len(snap.Bids))
		}
		if len(snap.Asks) != 3 {
			t.Fatalf("len(Asks) = %d, want 3", len(snap.Asks))
		}
	})

	t.Run("truncates to requested depth", func(t *testing.T) {
		ob := NewOrderBook("orders")

		restingOrder(t, ob, 1, Buy, 100, 1)
		restingOrder(t, ob, 2, Buy, 99, 1)
		restingOrder(t, ob, 3, Buy, 98, 1)

		snap := ob.Snapshot(2)

		if len(snap.Bids) != 2 {
			t.Fatalf("len(Bids) = %d, want 2", len(snap.Bids))
		}
		if snap.Bids[0].Price != 100 || snap.Bids[1].Price != 99 {
			t.Errorf("Bids = %+v, want top 2 by price descending", snap.Bids)
		}
	})

	t.Run("empty book does not panic", func(t *testing.T) {
		ob := NewOrderBook("orders")

		snap := ob.Snapshot(10)

		if len(snap.Bids) != 0 {
			t.Errorf("len(Bids) = %d, want 0", len(snap.Bids))
		}
		if len(snap.Asks) != 0 {
			t.Errorf("len(Asks) = %d, want 0", len(snap.Asks))
		}
	})
}

func TestSelfTradePrevention(t *testing.T) {
	t.Run("self-trade-prevention", func(t *testing.T) {
		ob := NewOrderBook("orders")
		o := &Order{
			TraderID:  "trader-b",
			Price:     100,
			Quantity:  100,
			Remaining: 100,
			Side:      Buy,
			Type:      Limit,
			Tif:       GTC,
		}
		ob.SubmitOrder(o)

		_, err := ob.SubmitOrder(&Order{
			TraderID:  "trader-b",
			Price:     100,
			Quantity:  10,
			Remaining: 10,
			Side:      Sell,
			Type:      Limit,
			Tif:       GTC,
		})
		if !errors.Is(err, ErrSelfTrade) {
			t.Errorf("err = %v, want ErrSelfTrade", err)
		}
	})

	t.Run("prevent-on-later-stp-hit", func(t *testing.T) {
		ob := NewOrderBook("orders")

		// Two resting buys at the same price: trader-a's is submitted first
		// (head of the queue), trader-b's second (behind it).
		ob.SubmitOrder(&Order{
			TraderID:  "trader-a",
			Price:     100,
			Quantity:  10,
			Remaining: 10,
			Side:      Buy,
			Type:      Limit,
			Tif:       GTC,
		})
		ob.SubmitOrder(&Order{
			TraderID:  "trader-b",
			Price:     100,
			Quantity:  90,
			Remaining: 90,
			Side:      Buy,
			Type:      Limit,
			Tif:       GTC,
		})

		// Incoming sell from trader-b: big enough (50 > 10) to fully drain
		// trader-a's resting order first (a real trade) before the sweep
		// reaches trader-b's own resting order behind it (self-trade).
		trades, err := ob.SubmitOrder(&Order{
			TraderID:  "trader-b",
			Price:     100,
			Quantity:  50,
			Remaining: 50,
			Side:      Sell,
			Type:      Limit,
			Tif:       GTC,
		})

		if !errors.Is(err, ErrSelfTrade) {
			t.Errorf("err = %v, want ErrSelfTrade", err)
		}

		// The fill against trader-a, which happened before the sweep ever
		// reached the self-trade, must still stand.
		if len(trades) != 1 {
			t.Fatalf("trades = %d, want 1", len(trades))
		}
		if trades[0].Quantity != 10 {
			t.Errorf("trades[0].Quantity = %d, want 10", trades[0].Quantity)
		}

		// trader-a's order is gone; trader-b's resting order is untouched;
		// the incoming order's unfilled remainder must NOT rest.
		if ob.bids[100] == nil {
			t.Fatalf("bids[100] = nil, want trader-b's resting order to survive")
		}
		if ob.bids[100].OrderCount != 1 {
			t.Errorf("bids[100].OrderCount = %d, want 1", ob.bids[100].OrderCount)
		}
		if ob.bids[100].TotalQty != 90 {
			t.Errorf("bids[100].TotalQty = %d, want 90 (untouched)", ob.bids[100].TotalQty)
		}
	})
}

func submitLimit(ob *OrderBook, trader string, side OrderSide, tif TimeInForce, price, qty int64) ([]*Trade, error, *Order) {
	o := &Order{TraderID: trader, Price: price, Quantity: qty, Side: side, Type: Limit, Tif: tif}
	trades, err := ob.SubmitOrder(o)
	return trades, err, o
}

func TestFOKStopsAtOwnOrder(t *testing.T) {
	ob := NewOrderBook("orders")
	submitLimit(ob, "b", Sell, GTC, 100, 5)
	submitLimit(ob, "a", Sell, GTC, 100, 5)

	// a's FOK buy for 10 would fill b's 5, then hit a's own order: must kill with no trades.
	trades, err, _ := submitLimit(ob, "a", Buy, FOK, 100, 10)
	if !errors.Is(err, ErrInsuffecientLiquidity) {
		t.Errorf("err = %v, want ErrInsuffecientLiquidity", err)
	}
	if len(trades) != 0 {
		t.Errorf("trades = %d, want 0", len(trades))
	}
	if ob.asks[100].TotalQty != 10 {
		t.Errorf("asks[100].TotalQty = %d, want 10 (untouched)", ob.asks[100].TotalQty)
	}
}

func TestModifySelfTradeKeepsOrder(t *testing.T) {
	ob := NewOrderBook("orders")
	_, _, bid := submitLimit(ob, "a", Buy, GTC, 100, 10)
	submitLimit(ob, "a", Sell, GTC, 101, 5)

	_, err := ob.ModifyOrder(bid.ID, "a", 101, 0)
	if !errors.Is(err, ErrSelfTrade) {
		t.Fatalf("err = %v, want ErrSelfTrade", err)
	}
	if ob.orders[bid.ID] == nil {
		t.Fatalf("original order lost after failed modify")
	}
	if ob.bids[100] == nil || ob.bids[100].TotalQty != 10 {
		t.Errorf("bids[100] = %+v, want 10 resting at the old price", ob.bids[100])
	}
}

func TestCancelFarLevelKeepsBest(t *testing.T) {
	ob := NewOrderBook("orders")
	submitLimit(ob, "a", Buy, GTC, 100, 5)
	_, _, far := submitLimit(ob, "a", Buy, GTC, 90, 5)
	submitLimit(ob, "a", Sell, GTC, 110, 5)

	if err := ob.CancelOrder(far.ID, "a"); err != nil {
		t.Fatal(err)
	}
	if ob.bestBid != 100 || ob.bestAsk != 110 {
		t.Errorf("best = %d/%d, want 100/110", ob.bestBid, ob.bestAsk)
	}
}
