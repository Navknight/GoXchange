package main

import (
	"context"
	"encoding/json"
	"fmt"
	"strconv"
	"strings"

	"github.com/gorilla/websocket"
	pb "github.com/navknight/goxchange/proto/engine"
)

const (
	binanceReplayBuyTraderID  = "binance-replay-buy"
	binanceReplaySellTraderID = "binance-replay-sell"
)

// binanceDepthMessage is a partial-depth diff event. Each entry in Bids/Asks
// is a 2-element [price, quantity] pair, both as decimal strings.
type binanceDepthMessage struct {
	Symbol string      `json:"s"`
	Bids   [][2]string `json:"b"`
	Asks   [][2]string `json:"a"`
}

func parseBinanceDecimal(s string, scale int) int64 {
	parts := strings.Split(s, ".")

	parts[1] = parts[1] + strings.Repeat("0", scale-len(parts[1]))

	whole, _ := strconv.Atoi(strings.Join(parts, ""))

	return int64(whole)
}

type levelKey struct {
	side  pb.Side
	price int64
}

type restingLevel struct {
	id  uint64
	qty int64
}

// applyLevel mirrors one [price, quantity] depth entry. Binance sends the new
// total at that price, so the order we hold there is cancelled and replaced;
// a quantity of "0" means the level is gone.
func applyLevel(client pb.MatchingEngineServiceClient, symbol string, level [2]string, side pb.Side, traderID string, live map[levelKey]restingLevel) {
	price := parseBinanceDecimal(level[0], 8)
	quantity := parseBinanceDecimal(level[1], 8)
	key := levelKey{side, price}

	if cur, ok := live[key]; ok {
		if cur.qty == quantity {
			return
		}
		if _, err := client.CancelOrder(context.Background(), &pb.CancelOrderRequest{OrderId: cur.id, TraderId: traderID}); err != nil {
			fmt.Println("CancelOrder failed:", err)
		}
		delete(live, key)
	}
	if quantity == 0 {
		return
	}

	resp, err := client.SubmitOrder(context.Background(), &pb.SubmitOrderRequest{
		Price:    price,
		Quantity: quantity,
		Side:     side,
		Symbol:   symbol,
		Type:     pb.OrderType_ORDER_TYPE_LIMIT,
		Tif:      pb.TimeInForce_TIME_IN_FORCE_GTC,
		TraderId: traderID,
	})
	if err != nil {
		fmt.Println("SubmitOrder failed:", err)
		return
	}
	if resp.Resting {
		live[key] = restingLevel{resp.Id, quantity}
	}
}

func ReplayBinance(client pb.MatchingEngineServiceClient, symbol string) {
	connectionURL := "wss://stream.binance.com:9443/ws/" + symbol + "@depth@100ms"

	conn, _, err := websocket.DefaultDialer.Dial(connectionURL, nil)
	if err != nil {
		panic("Connection to the binance depth ws failed")
	}

	live := make(map[levelKey]restingLevel)
	for {
		_, p, err := conn.ReadMessage()
		if err != nil {
			panic("Cannot Read message from the WS stream")
		}

		var msg binanceDepthMessage

		err = json.Unmarshal(p, &msg)
		if err != nil {
			fmt.Println(err)
			continue
		}

		for _, bid := range msg.Bids {
			applyLevel(client, msg.Symbol, bid, pb.Side_SIDE_BUY, binanceReplayBuyTraderID, live)
		}
		for _, ask := range msg.Asks {
			applyLevel(client, msg.Symbol, ask, pb.Side_SIDE_SELL, binanceReplaySellTraderID, live)
		}
	}
}
