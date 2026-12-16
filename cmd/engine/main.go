package main

import (
	"net"
	"time"

	"github.com/navknight/goxchange/internal/engine"
	server "github.com/navknight/goxchange/internal/grpc"
	"github.com/navknight/goxchange/internal/publisher"
	pb "github.com/navknight/goxchange/proto/engine"
	"google.golang.org/grpc"
)

func main() {
	p := publisher.Publisher{}
	ob := engine.NewOrderBook("BTCUSDT")
	orderBook := server.NewServer(ob, &p)

	go publisher.RunSnapshotLoop(ob, &p, 10, 3*time.Second)

	grpcServer := grpc.NewServer()

	pb.RegisterMatchingEngineServiceServer(grpcServer, orderBook)

	listener, err := net.Listen("tcp", "127.0.0.1:50051")
	if err != nil {
		panic(err)
	}

	grpcServer.Serve(listener)
}
