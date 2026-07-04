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

// submitLevelOrder converts a single [price, quantity] depth level into a
// synthetic SubmitOrder call. A quantity of "0" means Binance removed that
// price level entirely; there's nothing meaningful to submit for it.
func submitLevelOrder(client pb.MatchingEngineServiceClient, symbol string, level [2]string, side pb.Side, traderID string) {
	quantity := parseBinanceDecimal(level[1], 8)
	if quantity == 0 {
		return
	}
	price := parseBinanceDecimal(level[0], 8)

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

	fmt.Println(resp)
}

func ReplayBinance(client pb.MatchingEngineServiceClient, symbol string) {
	connectionURL := "wss://stream.binance.com:9443/ws/" + symbol + "@depth@100ms"

	conn, _, err := websocket.DefaultDialer.Dial(connectionURL, nil)
	if err != nil {
		panic("Connection to the binance depth ws failed")
	}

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
			submitLevelOrder(client, msg.Symbol, bid, pb.Side_SIDE_BUY, binanceReplayBuyTraderID)
		}
		for _, ask := range msg.Asks {
			submitLevelOrder(client, msg.Symbol, ask, pb.Side_SIDE_SELL, binanceReplaySellTraderID)
		}
	}
}
