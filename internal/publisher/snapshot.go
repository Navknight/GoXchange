package publisher

import (
	"time"

	"github.com/navknight/goxchange/internal/engine"
)

func RunSnapshotLoop(eng engine.MatchingEngine, pub *Publisher, levels int64, interval time.Duration) {
	ticker := time.NewTicker(interval)
	defer ticker.Stop()

	for range ticker.C {
		snap := eng.Snapshot(levels)
		pub.Publish(L2Event{Snapshot: snap})
	}
}
