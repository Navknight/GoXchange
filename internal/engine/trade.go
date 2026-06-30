package engine

import "time"

type Trade struct {
	Price       int64
	Quantity    int64
	BuyOrderID  uint64
	SellOrderID uint64
	Timestamp   time.Time
}
