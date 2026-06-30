package engine

type MatchingEngine interface {
	SubmitOrder(o *Order) ([]*Trade, error)
	CancelOrder(id uint64, traderID string) error
	ModifyOrder(id uint64, traderID string, newPrice, newQuantity int64) ([]*Trade, error)
	Snapshot(levels int64) BookSnapshot
}

var _ MatchingEngine = (*OrderBook)(nil)
