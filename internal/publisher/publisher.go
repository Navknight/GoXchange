package publisher

import (
	"sync"

	"github.com/navknight/goxchange/internal/engine"
)

type Event interface {
	isEvent()
}

type TradeEvent struct {
	Trade engine.Trade
}

func (TradeEvent) isEvent() {}

type L1Event struct {
	BestBid, BestAsk engine.PriceLevelSnapshot
}

func (L1Event) isEvent() {}

type L2Event struct {
	Snapshot engine.BookSnapshot
}

func (L2Event) isEvent() {}

type Publisher struct {
	subscribers []chan Event
	mu          sync.RWMutex
}

func (p *Publisher) Subscribe() <-chan Event {
	ch := make(chan Event, 128)
	p.mu.Lock()
	p.subscribers = append(p.subscribers, ch)
	p.mu.Unlock()
	return ch
}

func (p *Publisher) Unsubscribe(ch <-chan Event) {
	p.mu.Lock()
	defer p.mu.Unlock()
	for i, sub := range p.subscribers {
		if sub == ch {
			p.subscribers = append(p.subscribers[:i], p.subscribers[i+1:]...)
			return
		}
	}
}

func (p *Publisher) Publish(e Event) {
	p.mu.RLock()
	for _, sub := range p.subscribers {
		select {
		case sub <- e:
		default:
		}
	}
	p.mu.RUnlock()
}
