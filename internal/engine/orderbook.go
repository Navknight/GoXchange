package engine

import (
	"errors"
	"math"
	"sort"
	"time"
)

type OrderBook struct {
	symbol  string
	bids    map[int64]*PriceLevel //price -> levelbuy side
	asks    map[int64]*PriceLevel //price ->level sell side
	orders  map[uint64]*Order     //order id -> order, O(1) cancel/modify
	bestBid int64
	bestAsk int64
	nextID  uint64 //assigning orderIDs

	submitOrderChan chan submitOrderRequest
	modifyOrderChan chan modifyOrderRequest
	cancelOrderChan chan cancelOrderRequest

	//snapshots
	snapshotChan chan snapshotRequest
}

type snapshotRequest struct {
	levels int64
	reply  chan BookSnapshot
}

type PriceLevelSnapshot struct {
	Price         int64
	TotalQuantity int64
	OrderCount    int64
}

type BookSnapshot struct {
	Bids      []*PriceLevelSnapshot
	Asks      []*PriceLevelSnapshot
	Timestamp time.Time
}

type cancelOrderRequest struct {
	id       uint64
	traderID string
	reply    chan error
}

type modifyOrderResult struct {
	trades []*Trade
	err    error
}

type modifyOrderRequest struct {
	id          uint64
	traderID    string
	newPrice    int64
	newQuantity int64
	reply       chan modifyOrderResult
}

type submitOrderResult struct {
	trades []*Trade
	err    error
}

type submitOrderRequest struct {
	order *Order
	reply chan submitOrderResult
}

var (
	ErrInvalidSide           = errors.New("invalid order side")
	ErrSelfTrade             = errors.New("self trade")
	ErrInvalidOrder          = errors.New("invalid order")
	ErrInsuffecientLiquidity = errors.New("insufficient liquidity")
	ErrOrderNotFound         = errors.New("order not found")
	ErrNotAuthorized         = errors.New("not authorized")
)

func NewOrderBook(symbol string) *OrderBook {
	ob := &OrderBook{
		symbol:          symbol,
		bids:            make(map[int64]*PriceLevel),
		asks:            make(map[int64]*PriceLevel),
		orders:          make(map[uint64]*Order),
		bestBid:         math.MinInt64,
		bestAsk:         math.MaxInt64,
		submitOrderChan: make(chan submitOrderRequest),
		cancelOrderChan: make(chan cancelOrderRequest),
		modifyOrderChan: make(chan modifyOrderRequest),
		snapshotChan:    make(chan snapshotRequest),
	}

	go ob.Run()

	return ob
}

func (ob *OrderBook) Run() {
	for {
		select {
		case req := <-ob.submitOrderChan:
			ob.handleSubmitOrder(req)
		case req := <-ob.cancelOrderChan:
			ob.handleCancelOrder(req)
		case req := <-ob.modifyOrderChan:
			ob.handleModifyOrder(req)
		case req := <-ob.snapshotChan:
			ob.handleSnapshot(req)
		}
	}
}

// levels returns the price-level map for the given side: bids for Buy, asks for Sell.
func (ob *OrderBook) levels(side OrderSide) map[int64]*PriceLevel {
	if side == Sell {
		return ob.asks
	}
	return ob.bids
}

func (ob *OrderBook) restOrder(o *Order) error {
	switch o.Side {
	case Buy:
		ob.bestBid = max(ob.bestBid, o.Price)
	case Sell:
		ob.bestAsk = min(ob.bestAsk, o.Price)
	default:
		return ErrInvalidSide
	}
	plm := ob.levels(o.Side)
	pl := plm[o.Price]
	if pl == nil {
		pl = &PriceLevel{Price: o.Price}
		plm[o.Price] = pl
	}
	pl.pushBack(o)
	ob.orders[o.ID] = o

	return nil
}

func (ob *OrderBook) recomputeBest(side OrderSide) {
	plm := ob.levels(side)
	newBest := int64(math.MinInt64)
	if side == Sell {
		newBest = math.MaxInt64
	}

	for price := range plm {
		switch side {
		case Sell:
			newBest = min(newBest, price)
		case Buy:
			newBest = max(newBest, price)
		}
	}

	switch side {
	case Sell:
		ob.bestAsk = newBest
	case Buy:
		ob.bestBid = newBest
	}
}

func (ob *OrderBook) match(incoming *Order) ([]*Trade, error) {
	trades := make([]*Trade, 0)

	for incoming.Remaining > 0 {
		var pl *PriceLevel

		switch incoming.Side {
		case Sell:
			if incoming.Price <= ob.bestBid {
				pl = ob.bids[ob.bestBid]
			}
		case Buy:
			if incoming.Price >= ob.bestAsk {
				pl = ob.asks[ob.bestAsk]
			}
		}

		if pl == nil {
			return trades, nil
		}
		resting := pl.head

		if resting.TraderID != "" && incoming.TraderID != "" && resting.TraderID == incoming.TraderID {
			return trades, ErrSelfTrade
		}

		fillQuantity := min(incoming.Remaining, resting.Remaining)

		buyerID, sellerID := incoming.ID, resting.ID
		if incoming.Side == Sell {
			sellerID, buyerID = incoming.ID, resting.ID
		}

		t := &Trade{
			Price:       resting.Price,
			Quantity:    fillQuantity,
			BuyOrderID:  buyerID,
			SellOrderID: sellerID,
			Timestamp:   time.Now(),
		}

		trades = append(trades, t)

		resting.Remaining -= fillQuantity
		incoming.Remaining -= fillQuantity
		pl.TotalQty -= fillQuantity

		if resting.Remaining == 0 {
			pl.remove(resting)
			delete(ob.orders, resting.ID)
			if pl.OrderCount == 0 {
				switch incoming.Side {
				case Sell:
					delete(ob.bids, pl.Price)
					ob.recomputeBest(Buy)
				case Buy:
					delete(ob.asks, pl.Price)
					ob.recomputeBest(Sell)
				}
			}
		}
	}
	return trades, nil
}

func (ob *OrderBook) validateOrder(o *Order) bool {
	if o.Quantity <= 0 || o.Side == SideUnspecified || o.TraderID == "" || o.Type == OrderTypeUnspecified || (o.Type == Limit && o.Price <= 0) {
		return false
	}

	return true
}

// availableQty returns how much a limit order can fill on the opposite side,
// walking best price first and stopping at the trader's own resting order,
// where matching would stop with a self trade.
func (ob *OrderBook) availableQty(side OrderSide, limitPrice int64, traderID string) int64 {
	opposite := Buy
	if side == Buy {
		opposite = Sell
	}
	plm := ob.levels(opposite)

	var prices []int64
	for price := range plm {
		if (side == Buy && price <= limitPrice) || (side == Sell && price >= limitPrice) {
			prices = append(prices, price)
		}
	}
	sort.Slice(prices, func(i, j int) bool {
		if side == Buy {
			return prices[i] < prices[j]
		}
		return prices[i] > prices[j]
	})

	qty := int64(0)
	for _, price := range prices {
		for o := plm[price].head; o != nil; o = o.next {
			if o.TraderID == traderID {
				return qty
			}
			qty += o.Remaining
		}
	}

	return qty
}

func (ob *OrderBook) Snapshot(levels int64) BookSnapshot {
	reply := make(chan BookSnapshot)
	ob.snapshotChan <- snapshotRequest{
		levels: levels,
		reply:  reply,
	}

	return <-reply
}

func (ob *OrderBook) handleSnapshot(req snapshotRequest) {
	levels := req.levels
	timestamp := time.Now()

	var bidsArray, asksArray []*PriceLevelSnapshot

	for _, pl := range ob.bids {
		bidsArray = append(bidsArray, &PriceLevelSnapshot{
			Price:         pl.Price,
			TotalQuantity: pl.TotalQty,
			OrderCount:    int64(pl.OrderCount),
		})
	}

	for _, pl := range ob.asks {
		asksArray = append(asksArray, &PriceLevelSnapshot{
			Price:         pl.Price,
			TotalQuantity: pl.TotalQty,
			OrderCount:    int64(pl.OrderCount),
		})
	}

	sort.Slice(bidsArray, func(i, j int) bool {
		return bidsArray[i].Price > bidsArray[j].Price
	})
	sort.Slice(asksArray, func(i, j int) bool {
		return asksArray[i].Price < asksArray[j].Price
	})

	levels = min(req.levels, int64(len(bidsArray)))
	bidsArray = bidsArray[:levels]
	levels = min(req.levels, int64(len(asksArray)))
	asksArray = asksArray[:levels]

	req.reply <- BookSnapshot{
		Bids:      bidsArray,
		Asks:      asksArray,
		Timestamp: timestamp,
	}
}

// SubmitOrder submits an order to the order book and matches it against the orders already in the book based on the type of the order that is recieved
// For Limit orders, TIF is checked to determine if the order should be rested on the book or discarded even if the whole requested quatity isnt available
//
// GTC: Good till cancel - common order type which rests on the book
//
// FOK: Fill or Kill - order is discarded if the whole order cannot be fullfilled as soon as it comes in
//
// IOC: Immediete or cancel - order is filled as much as it can be and then discarded, it never rests on the order book.
//
// For market orders, TIF is ignored and the order is filled as much as it can be and then discarded.
func (ob *OrderBook) SubmitOrder(o *Order) ([]*Trade, error) {
	reply := make(chan submitOrderResult, 1)
	ob.submitOrderChan <- submitOrderRequest{
		order: o,
		reply: reply,
	}

	result := <-reply
	return result.trades, result.err
}

func (ob *OrderBook) handleSubmitOrder(req submitOrderRequest) {
	var trades []*Trade
	var err error

	if valid := ob.validateOrder(req.order); !valid {
		req.reply <- submitOrderResult{trades: trades, err: ErrInvalidOrder}
		return
	}

	ob.nextID++
	req.order.ID = ob.nextID

	req.order.Remaining = req.order.Quantity
	remaining := req.order.Remaining

	if remaining >= 0 {
		if req.order.Type == Limit {
			switch req.order.Tif {
			case GTC:
				trades, err = ob.match(req.order)
				if err != nil {
					req.reply <- submitOrderResult{trades: trades, err: err}
					return
				}
				remaining = req.order.Remaining
			case FOK:
				if ob.availableQty(req.order.Side, req.order.Price, req.order.TraderID) >= remaining {
					trades, err = ob.match(req.order)
					if err != nil {
						req.reply <- submitOrderResult{trades: trades, err: err}
						return
					}
					remaining = 0
				} else {
					req.reply <- submitOrderResult{trades: trades, err: ErrInsuffecientLiquidity}
					return
				}
			default:
				trades, err = ob.match(req.order)
				if err != nil {
					req.reply <- submitOrderResult{trades: trades, err: err}
					return
				}
				remaining = 0
			}
		} else {
			price := int64(math.MaxInt64)
			if req.order.Side == Sell {
				price = math.MinInt64
			}

			originalPrice := req.order.Price
			req.order.Price = price

			trades, err = ob.match(req.order)

			req.order.Price = originalPrice

			if err != nil {
				req.reply <- submitOrderResult{trades: trades, err: err}
				return
			}

			remaining = 0
		}
	}

	if remaining > 0 {
		err := ob.restOrder(req.order)
		if err != nil {
			req.reply <- submitOrderResult{trades: trades, err: err}
			return
		}
	}

	req.reply <- submitOrderResult{trades: trades, err: nil}
}

// CancelOrder allows the customer to cancel their order
// It takes the order id as input and removes the order from the order book
func (ob *OrderBook) CancelOrder(id uint64, traderID string) error {
	reply := make(chan error, 1)
	ob.cancelOrderChan <- cancelOrderRequest{
		traderID: traderID,
		id:       id,
		reply:    reply,
	}

	return <-reply
}

func (ob *OrderBook) removalHelper(o *Order) {
	plm := ob.levels(o.Side)
	pl := plm[o.Price]

	pl.remove(o)
	delete(ob.orders, o.ID)

	if pl.OrderCount == 0 {
		delete(plm, o.Price)
		best := ob.bestBid
		if o.Side == Sell {
			best = ob.bestAsk
		}
		if o.Price == best {
			ob.recomputeBest(o.Side)
		}
	}
}

func (ob *OrderBook) handleCancelOrder(req cancelOrderRequest) {
	order := ob.orders[req.id]
	if order == nil {
		req.reply <- ErrOrderNotFound
		return
	}
	if order.TraderID != req.traderID {
		req.reply <- ErrNotAuthorized
		return
	}

	ob.removalHelper(order)

	req.reply <- nil
}

// ModifyOrder changes the price and/or quantity of a resting order.
// Increasing quantity or changing price loses the order's place in the
// price-time priority queue (cancel + reinsert). Decreasing quantity alone,
// with price unchanged, preserves priority and is updated in place.
// newPrice/newQuantity of 0 mean "leave this field unchanged".
func (ob *OrderBook) ModifyOrder(id uint64, traderID string, newPrice, newQuantity int64) ([]*Trade, error) {
	reply := make(chan modifyOrderResult, 1)
	ob.modifyOrderChan <- modifyOrderRequest{
		traderID:    traderID,
		id:          id,
		newPrice:    newPrice,
		newQuantity: newQuantity,
		reply:       reply,
	}

	result := <-reply
	return result.trades, result.err
}

func (ob *OrderBook) handleModifyOrder(req modifyOrderRequest) {
	o := ob.orders[req.id]
	if o == nil {
		req.reply <- modifyOrderResult{trades: nil, err: ErrOrderNotFound}
		return
	}
	if o.TraderID != req.traderID {
		req.reply <- modifyOrderResult{trades: nil, err: ErrNotAuthorized}
		return
	}

	needsResubmit := (req.newPrice > 0 && req.newPrice != o.Price) || (req.newQuantity > 0 && req.newQuantity > o.Quantity)

	plm := ob.levels(o.Side)

	if !needsResubmit {
		// No price change, quantity unchanged or decreasing: keep priority,
		// update in place.
		if req.newQuantity <= 0 {
			req.reply <- modifyOrderResult{trades: nil, err: nil}
			return
		}

		newRemaining := req.newQuantity - (o.Quantity - o.Remaining)
		if newRemaining < 0 {
			req.reply <- modifyOrderResult{trades: nil, err: ErrInvalidOrder}
			return
		}
		if newRemaining == 0 {
			ob.removalHelper(o)
			req.reply <- modifyOrderResult{trades: nil, err: nil}
			return
		}

		pl := plm[o.Price]
		pl.TotalQty -= o.Remaining - newRemaining
		o.Remaining = newRemaining
		o.Quantity = req.newQuantity

		req.reply <- modifyOrderResult{trades: nil, err: nil}
		return
	}

	// Price changing and/or quantity increasing: loses priority, so pull it
	// out of its current spot first, then run it back through match/rest
	// exactly like a freshly submitted order.
	newRemaining := o.Remaining
	if req.newQuantity > 0 {
		newRemaining = req.newQuantity - (o.Quantity - o.Remaining)
		if newRemaining < 0 {
			req.reply <- modifyOrderResult{trades: nil, err: ErrInvalidOrder}
			return
		}
	}

	ob.removalHelper(o)
	if newRemaining == 0 {
		req.reply <- modifyOrderResult{trades: nil, err: nil}
		return
	}

	newO := &Order{}
	*newO = *o
	newO.Remaining = newRemaining
	if req.newQuantity > 0 {
		newO.Quantity = req.newQuantity
	}
	if req.newPrice > 0 {
		newO.Price = req.newPrice
	}

	trades, err := ob.match(newO)
	if err != nil {
		// Self trade: put the original order back, less anything that
		// already filled, so a failed modify never loses the order.
		filled := newRemaining - newO.Remaining
		if left := o.Remaining - filled; left > 0 {
			restored := *o
			restored.Remaining = left
			if rerr := ob.restOrder(&restored); rerr != nil {
				err = rerr
			}
		}
		req.reply <- modifyOrderResult{trades: trades, err: err}
		return
	}
	if newO.Remaining > 0 {
		if err := ob.restOrder(newO); err != nil {
			req.reply <- modifyOrderResult{trades: nil, err: err}
			return
		}
	}

	req.reply <- modifyOrderResult{trades: trades, err: nil}
}
