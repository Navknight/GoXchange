package engine

type Order struct {
	TraderID  string
	ID        uint64
	Remaining int64
	Price     int64
	Quantity  int64
	Symbol    string
	Type      OrderType
	Tif       TimeInForce
	Side      OrderSide
	prev      *Order
	next      *Order
}

// to group similar orders together
type PriceLevel struct {
	Price      int64
	TotalQty   int64
	OrderCount int
	head       *Order
	tail       *Order
}

func (pl *PriceLevel) pushBack(o *Order) {
	if pl.OrderCount > 0 {
		pl.tail.next = o
		o.prev = pl.tail
		o.next = nil
		pl.tail = o
	} else {
		pl.tail = o
		pl.head = o
		o.prev = nil
		o.next = nil
	}

	pl.TotalQty += o.Remaining
	pl.OrderCount++
}

func (pl *PriceLevel) remove(o *Order) {
	// 1. o is head
	// 2. o is tail
	// 3. o is both
	// 4. o is neither

	if o.prev != nil {
		o.prev.next = o.next
	} else {
		pl.head = o.next
	}

	if o.next != nil {
		o.next.prev = o.prev
	} else {
		pl.tail = o.prev
	}

	pl.OrderCount--
	pl.TotalQty -= o.Remaining
}

type OrderSide int

const (
	SideUnspecified OrderSide = iota
	Buy
	Sell
)

type TimeInForce int

const (
	TIFUnspecified TimeInForce = iota
	GTC
	IOC
	FOK
)

type OrderType int

const (
	OrderTypeUnspecified OrderType = iota
	Market
	Limit
)
