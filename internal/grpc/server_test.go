package grpc

import (
	"context"
	"testing"
	"time"

	"github.com/navknight/goxchange/internal/engine"
	"github.com/navknight/goxchange/internal/publisher"
	pb "github.com/navknight/goxchange/proto/engine"
)

// fakeEngine is a stub implementation of engine.MatchingEngine so these tests
// exercise only the gRPC translation layer, not the real order book logic
// (which already has its own tests in internal/engine).
type fakeEngine struct {
	submitOrder func(o *engine.Order) ([]*engine.Trade, error)
	cancelOrder func(id uint64, traderID string) error
	modifyOrder func(id uint64, traderID string, newPrice, newQuantity int64) ([]*engine.Trade, error)
	snapshot    func(levels int64) engine.BookSnapshot
}

func (f *fakeEngine) SubmitOrder(o *engine.Order) ([]*engine.Trade, error) {
	return f.submitOrder(o)
}

func (f *fakeEngine) CancelOrder(id uint64, traderID string) error {
	return f.cancelOrder(id, traderID)
}

func (f *fakeEngine) ModifyOrder(id uint64, traderID string, newPrice, newQuantity int64) ([]*engine.Trade, error) {
	return f.modifyOrder(id, traderID, newPrice, newQuantity)
}

func (f *fakeEngine) Snapshot(levels int64) engine.BookSnapshot {
	return f.snapshot(levels)
}

var _ engine.MatchingEngine = (*fakeEngine)(nil)

// fakePublisher is a stub EventPublisher that just records every event handed
// to it, so tests can assert on what got published without a real Publisher.
type fakePublisher struct {
	published []publisher.Event
}

func (f *fakePublisher) Publish(e publisher.Event) {
	f.published = append(f.published, e)
}

func (f *fakePublisher) Subscribe() <-chan publisher.Event {
	ch := make(chan publisher.Event)
	close(ch)
	return ch
}

func (f *fakePublisher) Unsubscribe(<-chan publisher.Event) {}

var _ EventPublisher = (*fakePublisher)(nil)

func TestSubmitOrder(t *testing.T) {
	t.Run("limit order type translates correctly", func(t *testing.T) {
		// Regression guard: proto OrderType and engine.OrderType do not share
		// the same numeric values for LIMIT/MARKET, so this must go through
		// toEngineOrderType, never a raw numeric cast.
		var captured *engine.Order
		fake := &fakeEngine{
			submitOrder: func(o *engine.Order) ([]*engine.Trade, error) {
				captured = o
				o.ID = 42
				o.Remaining = 0
				return nil, nil
			},
		}
		srv := NewServer(fake, &fakePublisher{})

		resp, err := srv.SubmitOrder(context.Background(), &pb.SubmitOrderRequest{
			Symbol:   "BTCUSDT",
			Price:    100,
			Quantity: 10,
			Side:     pb.Side_SIDE_BUY,
			Type:     pb.OrderType_ORDER_TYPE_LIMIT,
			Tif:      pb.TimeInForce_TIME_IN_FORCE_GTC,
			TraderId: "trader-a",
		})
		if err != nil {
			t.Fatalf("SubmitOrder: %v", err)
		}
		if captured == nil {
			t.Fatal("engine.SubmitOrder was never called")
		}
		if captured.Type != engine.Limit {
			t.Errorf("captured.Type = %v, want engine.Limit", captured.Type)
		}
		if captured.Side != engine.Buy {
			t.Errorf("captured.Side = %v, want engine.Buy", captured.Side)
		}
		if captured.Tif != engine.GTC {
			t.Errorf("captured.Tif = %v, want engine.GTC", captured.Tif)
		}
		if resp.Id != 42 {
			t.Errorf("resp.Id = %d, want 42", resp.Id)
		}
		if resp.State != pb.OrderState_ORDER_STATE_FILLED {
			t.Errorf("resp.State = %v, want ORDER_STATE_FILLED", resp.State)
		}
	})

	t.Run("market order type translates correctly", func(t *testing.T) {
		var captured *engine.Order
		fake := &fakeEngine{
			submitOrder: func(o *engine.Order) ([]*engine.Trade, error) {
				captured = o
				o.Remaining = 0
				return nil, nil
			},
		}
		srv := NewServer(fake, &fakePublisher{})

		_, err := srv.SubmitOrder(context.Background(), &pb.SubmitOrderRequest{
			Quantity: 10,
			Side:     pb.Side_SIDE_SELL,
			Type:     pb.OrderType_ORDER_TYPE_MARKET,
			TraderId: "trader-a",
		})
		if err != nil {
			t.Fatalf("SubmitOrder: %v", err)
		}
		if captured.Type != engine.Market {
			t.Errorf("captured.Type = %v, want engine.Market", captured.Type)
		}
	})

	t.Run("business rejection returns populated response, not an RPC error", func(t *testing.T) {
		fake := &fakeEngine{
			submitOrder: func(o *engine.Order) ([]*engine.Trade, error) {
				return nil, engine.ErrSelfTrade
			},
		}
		srv := NewServer(fake, &fakePublisher{})

		resp, err := srv.SubmitOrder(context.Background(), &pb.SubmitOrderRequest{
			Quantity: 10,
			Side:     pb.Side_SIDE_BUY,
			Type:     pb.OrderType_ORDER_TYPE_LIMIT,
			Price:    100,
			Tif:      pb.TimeInForce_TIME_IN_FORCE_GTC,
			TraderId: "trader-a",
		})
		if err != nil {
			t.Fatalf("err = %v, want nil (business rejection must not be an RPC error)", err)
		}
		if resp.State != pb.OrderState_ORDER_STATE_REJECTED {
			t.Errorf("resp.State = %v, want ORDER_STATE_REJECTED", resp.State)
		}
		if resp.Reason == nil || *resp.Reason != pb.RejectReason_REJECT_REASON_SELF_TRADE_PREVENTION {
			t.Errorf("resp.Reason = %v, want REJECT_REASON_SELF_TRADE_PREVENTION", resp.Reason)
		}
	})

	t.Run("trades are translated to proto trades", func(t *testing.T) {
		fake := &fakeEngine{
			submitOrder: func(o *engine.Order) ([]*engine.Trade, error) {
				o.Remaining = 0
				return []*engine.Trade{
					{Price: 100, Quantity: 5, BuyOrderID: 1, SellOrderID: 2, Timestamp: time.Now()},
				}, nil
			},
		}
		pub := &fakePublisher{}
		srv := NewServer(fake, pub)

		resp, err := srv.SubmitOrder(context.Background(), &pb.SubmitOrderRequest{
			Quantity: 5,
			Side:     pb.Side_SIDE_BUY,
			Type:     pb.OrderType_ORDER_TYPE_LIMIT,
			Price:    100,
			Tif:      pb.TimeInForce_TIME_IN_FORCE_GTC,
			TraderId: "trader-a",
		})
		if err != nil {
			t.Fatalf("SubmitOrder: %v", err)
		}
		if len(resp.Trades) != 1 {
			t.Fatalf("len(Trades) = %d, want 1", len(resp.Trades))
		}
		if resp.Trades[0].Price != 100 || resp.Trades[0].Quantity != 5 {
			t.Errorf("Trades[0] = %+v, want price 100 qty 5", resp.Trades[0])
		}
		if len(pub.published) != 1 {
			t.Fatalf("len(pub.published) = %d, want 1", len(pub.published))
		}
		tradeEvent, ok := pub.published[0].(publisher.TradeEvent)
		if !ok {
			t.Fatalf("published event = %T, want publisher.TradeEvent", pub.published[0])
		}
		if tradeEvent.Trade.Price != 100 || tradeEvent.Trade.Quantity != 5 {
			t.Errorf("published TradeEvent = %+v, want price 100 qty 5", tradeEvent.Trade)
		}
	})
}

func TestCancelOrder(t *testing.T) {
	t.Run("success", func(t *testing.T) {
		fake := &fakeEngine{
			cancelOrder: func(id uint64, traderID string) error {
				if id != 7 || traderID != "trader-a" {
					t.Errorf("CancelOrder called with (%d, %q), want (7, \"trader-a\")", id, traderID)
				}
				return nil
			},
		}
		srv := NewServer(fake, &fakePublisher{})

		resp, err := srv.CancelOrder(context.Background(), &pb.CancelOrderRequest{OrderId: 7, TraderId: "trader-a"})
		if err != nil {
			t.Fatalf("CancelOrder: %v", err)
		}
		if !resp.Success {
			t.Errorf("Success = false, want true")
		}
	})

	t.Run("business rejection returns populated response, not an RPC error", func(t *testing.T) {
		fake := &fakeEngine{
			cancelOrder: func(id uint64, traderID string) error {
				return engine.ErrNotAuthorized
			},
		}
		srv := NewServer(fake, &fakePublisher{})

		resp, err := srv.CancelOrder(context.Background(), &pb.CancelOrderRequest{OrderId: 7, TraderId: "trader-a"})
		if err != nil {
			t.Fatalf("err = %v, want nil (business rejection must not be an RPC error)", err)
		}
		if resp.Success {
			t.Errorf("Success = true, want false")
		}
		if resp.Reason != engine.ErrNotAuthorized.Error() {
			t.Errorf("Reason = %q, want %q", resp.Reason, engine.ErrNotAuthorized.Error())
		}
	})
}

func TestModifyOrder(t *testing.T) {
	t.Run("success", func(t *testing.T) {
		fake := &fakeEngine{
			modifyOrder: func(id uint64, traderID string, newPrice, newQuantity int64) ([]*engine.Trade, error) {
				if id != 3 || traderID != "trader-a" || newPrice != 150 || newQuantity != 20 {
					t.Errorf("ModifyOrder called with (%d, %q, %d, %d), want (3, \"trader-a\", 150, 20)",
						id, traderID, newPrice, newQuantity)
				}
				return nil, nil
			},
		}
		srv := NewServer(fake, &fakePublisher{})

		resp, err := srv.ModifyOrder(context.Background(), &pb.ModifyOrderRequest{
			OrderId: 3, TraderId: "trader-a", NewPrice: 150, NewQuantity: 20,
		})
		if err != nil {
			t.Fatalf("ModifyOrder: %v", err)
		}
		if !resp.Success {
			t.Errorf("Success = false, want true")
		}
	})

	t.Run("business rejection returns populated response, not an RPC error", func(t *testing.T) {
		fake := &fakeEngine{
			modifyOrder: func(id uint64, traderID string, newPrice, newQuantity int64) ([]*engine.Trade, error) {
				return nil, engine.ErrOrderNotFound
			},
		}
		srv := NewServer(fake, &fakePublisher{})

		resp, err := srv.ModifyOrder(context.Background(), &pb.ModifyOrderRequest{OrderId: 999, TraderId: "trader-a"})
		if err != nil {
			t.Fatalf("err = %v, want nil (business rejection must not be an RPC error)", err)
		}
		if resp.Success {
			t.Errorf("Success = true, want false")
		}
	})

	t.Run("trades are published", func(t *testing.T) {
		fake := &fakeEngine{
			modifyOrder: func(id uint64, traderID string, newPrice, newQuantity int64) ([]*engine.Trade, error) {
				return []*engine.Trade{
					{Price: 200, Quantity: 3, BuyOrderID: 1, SellOrderID: 2, Timestamp: time.Now()},
				}, nil
			},
		}
		pub := &fakePublisher{}
		srv := NewServer(fake, pub)

		_, err := srv.ModifyOrder(context.Background(), &pb.ModifyOrderRequest{OrderId: 3, TraderId: "trader-a"})
		if err != nil {
			t.Fatalf("ModifyOrder: %v", err)
		}
		if len(pub.published) != 1 {
			t.Fatalf("len(pub.published) = %d, want 1", len(pub.published))
		}
		tradeEvent, ok := pub.published[0].(publisher.TradeEvent)
		if !ok {
			t.Fatalf("published event = %T, want publisher.TradeEvent", pub.published[0])
		}
		if tradeEvent.Trade.Price != 200 || tradeEvent.Trade.Quantity != 3 {
			t.Errorf("published TradeEvent = %+v, want price 200 qty 3", tradeEvent.Trade)
		}
	})
}

func TestSnapshot(t *testing.T) {
	fixedTime := time.Now()
	fake := &fakeEngine{
		snapshot: func(levels int64) engine.BookSnapshot {
			if levels != 5 {
				t.Errorf("levels = %d, want 5", levels)
			}
			return engine.BookSnapshot{
				Bids: []*engine.PriceLevelSnapshot{
					{Price: 100, TotalQuantity: 10, OrderCount: 2},
				},
				Asks: []*engine.PriceLevelSnapshot{
					{Price: 101, TotalQuantity: 5, OrderCount: 1},
				},
				Timestamp: fixedTime,
			}
		},
	}
	srv := NewServer(fake, &fakePublisher{})

	resp, err := srv.Snapshot(context.Background(), &pb.SnapshotRequest{Levels: 5})
	if err != nil {
		t.Fatalf("Snapshot: %v", err)
	}
	if len(resp.Bids) != 1 || resp.Bids[0].Price != 100 || resp.Bids[0].TotalQuantity != 10 || resp.Bids[0].OrderCount != 2 {
		t.Errorf("Bids = %+v, want [{100 10 2}]", resp.Bids)
	}
	if len(resp.Asks) != 1 || resp.Asks[0].Price != 101 {
		t.Errorf("Asks = %+v, want [{101 5 1}]", resp.Asks)
	}
	if !resp.Timestamp.AsTime().Equal(fixedTime) {
		t.Errorf("Timestamp = %v, want %v", resp.Timestamp.AsTime(), fixedTime)
	}
}
