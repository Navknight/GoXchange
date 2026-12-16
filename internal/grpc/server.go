package grpc

import (
	"context"
	"errors"

	"github.com/navknight/goxchange/internal/engine"
	"github.com/navknight/goxchange/internal/publisher"
	pb "github.com/navknight/goxchange/proto/engine"
	"google.golang.org/grpc"
	"google.golang.org/protobuf/types/known/timestamppb"
)

type EventPublisher interface {
	Publish(e publisher.Event)
	Subscribe() <-chan publisher.Event
	Unsubscribe(ch <-chan publisher.Event)
}

type Server struct {
	matchingEngine engine.MatchingEngine
	pb.UnimplementedMatchingEngineServiceServer

	publisher EventPublisher
}

func NewServer(matchingEngine engine.MatchingEngine, publisher EventPublisher) *Server {
	return &Server{
		matchingEngine: matchingEngine,
		publisher:      publisher,
	}
}

func toEngineSide(s pb.Side) engine.OrderSide {
	switch s {
	case pb.Side_SIDE_BUY:
		return engine.Buy
	case pb.Side_SIDE_SELL:
		return engine.Sell
	default:
		return engine.SideUnspecified
	}
}

func toEngineOrderType(s pb.OrderType) engine.OrderType {
	switch s {
	case pb.OrderType_ORDER_TYPE_LIMIT:
		return engine.Limit
	case pb.OrderType_ORDER_TYPE_MARKET:
		return engine.Market
	default:
		return engine.OrderTypeUnspecified
	}
}

func toEngineTif(s pb.TimeInForce) engine.TimeInForce {
	switch s {
	case pb.TimeInForce_TIME_IN_FORCE_GTC:
		return engine.GTC
	case pb.TimeInForce_TIME_IN_FORCE_IOC:
		return engine.IOC
	case pb.TimeInForce_TIME_IN_FORCE_FOK:
		return engine.FOK
	default:
		return engine.TIFUnspecified
	}
}

func toProtoTrade(e *engine.Trade) *pb.Trade {
	return &pb.Trade{
		Price:         e.Price,
		Quantity:      e.Quantity,
		BuyerOrderId:  e.BuyOrderID,
		SellerOrderId: e.SellOrderID,
		Timestamp:     timestamppb.New(e.Timestamp),
	}
}

func toProtoRejectReason(e error) *pb.RejectReason {
	switch {
	case errors.Is(e, engine.ErrInsuffecientLiquidity):
		return pb.RejectReason_REJECT_REASON_INSUFFECIENT_LIQUIDITY.Enum()
	case errors.Is(e, engine.ErrSelfTrade):
		return pb.RejectReason_REJECT_REASON_SELF_TRADE_PREVENTION.Enum()
	default:
		return pb.RejectReason_REJECT_REASON_UNSPECIFIED.Enum()
	}
}

func toProtoPriceLevelSnapshot(s *engine.PriceLevelSnapshot) *pb.PriceLevelSnapshot {
	return &pb.PriceLevelSnapshot{
		TotalQuantity: s.TotalQuantity,
		OrderCount:    s.OrderCount,
		Price:         s.Price,
	}
}

func toProtoSnapshotResponse(snap engine.BookSnapshot) *pb.SnapshotResponse {
	bids := make([]*pb.PriceLevelSnapshot, len(snap.Bids))
	for i, bid := range snap.Bids {
		bids[i] = toProtoPriceLevelSnapshot(bid)
	}

	asks := make([]*pb.PriceLevelSnapshot, len(snap.Asks))
	for i, ask := range snap.Asks {
		asks[i] = toProtoPriceLevelSnapshot(ask)
	}

	return &pb.SnapshotResponse{
		Bids:      bids,
		Asks:      asks,
		Timestamp: timestamppb.New(snap.Timestamp),
	}
}

func (s *Server) SubmitOrder(ctx context.Context, req *pb.SubmitOrderRequest) (*pb.SubmitOrderResponse, error) {
	order := &engine.Order{
		Price:    req.Price,
		Quantity: req.Quantity,
		Side:     toEngineSide(req.Side),
		Tif:      toEngineTif(req.Tif),
		Symbol:   req.Symbol,
		TraderID: req.TraderId,
		Type:     toEngineOrderType(req.Type),
	}

	trades, err := s.matchingEngine.SubmitOrder(order)

	protoTrades := make([]*pb.Trade, len(trades))
	for i, trade := range trades {
		s.publisher.Publish(publisher.TradeEvent{Trade: *trade})
		protoTrades[i] = toProtoTrade(trade)
	}

	if err != nil {
		switch err {
		case engine.ErrInsuffecientLiquidity, engine.ErrInvalidOrder, engine.ErrSelfTrade:
			return &pb.SubmitOrderResponse{
				Reason:  toProtoRejectReason(err),
				Trades:  protoTrades,
				State:   pb.OrderState_ORDER_STATE_REJECTED,
				Resting: false,
			}, nil
		}
	}

	var orderState pb.OrderState
	var resting bool
	switch order.Type {
	case engine.Limit:
		if order.Tif == engine.GTC && order.Remaining > 0 {
			orderState = pb.OrderState_ORDER_STATE_RESTING
			resting = true
		} else if order.Tif == engine.GTC && order.Remaining == 0 {
			orderState = pb.OrderState_ORDER_STATE_FILLED
			resting = false
		} else if order.Tif == engine.FOK && order.Remaining > 0 {
			orderState = pb.OrderState_ORDER_STATE_REJECTED
		} else if order.Tif == engine.IOC && order.Remaining > 0 {
			orderState = pb.OrderState_ORDER_STATE_PARTIAL
		} else if order.Tif == engine.IOC && order.Remaining == 0 {
			orderState = pb.OrderState_ORDER_STATE_FILLED
		}
	case engine.Market:
		if order.Remaining > 0 {
			orderState = pb.OrderState_ORDER_STATE_PARTIAL
			resting = false
		} else {
			orderState = pb.OrderState_ORDER_STATE_FILLED
			resting = false
		}
	}

	return &pb.SubmitOrderResponse{
		Trades:  protoTrades,
		Id:      order.ID,
		State:   orderState,
		Resting: resting,
	}, nil
}

func (s *Server) CancelOrder(ctx context.Context, req *pb.CancelOrderRequest) (*pb.CancelOrderResponse, error) {
	orderID, traderID := req.OrderId, req.TraderId

	err := s.matchingEngine.CancelOrder(orderID, traderID)

	if err != nil {
		return &pb.CancelOrderResponse{
			Success: false,
			Reason:  err.Error(),
		}, nil
	}

	return &pb.CancelOrderResponse{
		Success: true,
	}, nil
}

func (s *Server) ModifyOrder(ctx context.Context, req *pb.ModifyOrderRequest) (*pb.ModifyOrderResponse, error) {
	orderID, traderID, newPrice, newQUantity := req.OrderId, req.TraderId, req.NewPrice, req.NewQuantity

	trades, err := s.matchingEngine.ModifyOrder(orderID, traderID, newPrice, newQUantity)

	for _, trade := range trades {
		s.publisher.Publish(publisher.TradeEvent{Trade: *trade})
	}

	if err != nil {
		return &pb.ModifyOrderResponse{
			Success: false,
			Reason:  err.Error(),
		}, nil
	}

	return &pb.ModifyOrderResponse{
		Success: true,
	}, nil
}

func (s *Server) Snapshot(ctx context.Context, req *pb.SnapshotRequest) (*pb.SnapshotResponse, error) {
	snap := s.matchingEngine.Snapshot(req.Levels)
	return toProtoSnapshotResponse(snap), nil
}

func (s *Server) StreamEvent(req *pb.StreamEventRequest, stream grpc.ServerStreamingServer[pb.StreamEventResponse]) error {
	sub := s.publisher.Subscribe()
	defer s.publisher.Unsubscribe(sub)

	for {
		select {
		case <-stream.Context().Done():
			return stream.Context().Err()
		case event := <-sub:
			var resp *pb.StreamEventResponse
			switch e := event.(type) {
			case publisher.TradeEvent:
				resp = &pb.StreamEventResponse{
					Payload: &pb.StreamEventResponse_Trade{Trade: toProtoTrade(&e.Trade)},
				}
			case publisher.L2Event:
				resp = &pb.StreamEventResponse{
					Payload: &pb.StreamEventResponse_Snapshot{Snapshot: toProtoSnapshotResponse(e.Snapshot)},
				}
			default:
				// L1Event and anything else: not published yet, nothing to forward.
				continue
			}

			if err := stream.Send(resp); err != nil {
				return err
			}
		}
	}
}
