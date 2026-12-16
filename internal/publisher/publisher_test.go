package publisher

import "testing"

func TestUnsubscribeStopsDelivery(t *testing.T) {
	var p Publisher
	a, b := p.Subscribe(), p.Subscribe()
	p.Unsubscribe(a)

	p.Publish(TradeEvent{})
	if len(p.subscribers) != 1 {
		t.Fatalf("subscribers = %d, want 1", len(p.subscribers))
	}
	select {
	case <-b:
	default:
		t.Error("remaining subscriber got nothing")
	}
	select {
	case <-a:
		t.Error("unsubscribed channel still received an event")
	default:
	}
}
