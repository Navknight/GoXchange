package main

import (
	"context"
	"flag"

	pb "github.com/navknight/goxchange/proto/engine"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials/insecure"
)

func main() {
	source := flag.String("source", "binance", "specify the source of the data for the replay bot")
	symbol := flag.String("symbol", "btcusdt", "specify the binance symbol to track")
	flag.Parse()

	conn, err := grpc.NewClient("localhost:50051", grpc.WithTransportCredentials(insecure.NewCredentials()))
	if err != nil {
		panic("New Client Failed")
	}

	defer conn.Close()

	client := pb.NewMatchingEngineServiceClient(conn)

	switch *source {
	case "synthetic":
		_, err = client.SubmitOrder(context.Background(), &pb.SubmitOrderRequest{
			Price:    100,
			Quantity: 100,
			Side:     pb.Side_SIDE_BUY,
			Type:     pb.OrderType_ORDER_TYPE_LIMIT,
			Tif:      pb.TimeInForce_TIME_IN_FORCE_GTC,
			TraderId: "replay-bot",
		})
		if err != nil {
			panic("Submit Order Failed")
		}
	case "binance":
		ReplayBinance(client, *symbol)
	default:
		panic("unrecognised source")
	}

}
