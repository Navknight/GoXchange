// Command capture records a Binance spot depth snapshot plus live depth diffs
// and trades to a text file for offline replay.
//
// Format, one event per line (price and quantity scaled by 1e8):
//
//	S B|A price qty   snapshot level
//	L B|A price qty   depth update: absolute quantity at price, 0 removes it
//	T B|A price qty   trade; the side is the taker side
package main

import (
	"bufio"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"strings"
	"time"

	"github.com/gorilla/websocket"
	"github.com/navknight/goxchange/internal/decimal"
)

type depthEvent struct {
	First uint64      `json:"U"`
	Last  uint64      `json:"u"`
	Bids  [][2]string `json:"b"`
	Asks  [][2]string `json:"a"`
}

type tradeEvent struct {
	Price      string `json:"p"`
	Qty        string `json:"q"`
	BuyerMaker bool   `json:"m"`
}

type envelope struct {
	Stream string          `json:"stream"`
	Data   json.RawMessage `json:"data"`
}

type snapshot struct {
	LastUpdateID uint64      `json:"lastUpdateId"`
	Bids         [][2]string `json:"bids"`
	Asks         [][2]string `json:"asks"`
}

func scaled(s string) int64 {
	v, err := decimal.Scaled(s, 8)
	if err != nil {
		log.Panic(err)
	}
	return v
}

func levels(w io.Writer, kind string, side string, ls [][2]string) {
	for _, l := range ls {
		fmt.Fprintf(w, "%s %s %d %d\n", kind, side, scaled(l[0]), scaled(l[1]))
	}
}

func main() {
	if err := run(); err != nil {
		log.Fatal(err)
	}
}

func run() error {
	symbol := flag.String("symbol", "btcusdt", "spot symbol")
	dur := flag.Duration("dur", 5*time.Minute, "capture length")
	out := flag.String("out", "depth.txt", "output file")
	flag.Parse()

	url := fmt.Sprintf("wss://stream.binance.com:9443/stream?streams=%[1]s@depth@100ms/%[1]s@trade", *symbol)
	conn, _, err := websocket.DefaultDialer.Dial(url, nil)
	if err != nil {
		return err
	}
	defer conn.Close()

	resp, err := (&http.Client{Timeout: 15 * time.Second}).Get("https://api.binance.com/api/v3/depth?limit=1000&symbol=" + strings.ToUpper(*symbol))
	if err != nil {
		return err
	}
	var snap snapshot
	err = json.NewDecoder(resp.Body).Decode(&snap)
	resp.Body.Close()
	if err != nil {
		return err
	}

	f, err := os.Create(*out)
	if err != nil {
		return err
	}
	defer f.Close()
	w := bufio.NewWriter(f)
	defer w.Flush() // keep what was recorded even if the stream drops
	levels(w, "S", "B", snap.Bids)
	levels(w, "S", "A", snap.Asks)

	deadline := time.Now().Add(*dur)
	var depthMsgs, trades int
	for time.Now().Before(deadline) {
		_, p, err := conn.ReadMessage()
		if err != nil {
			return fmt.Errorf("stream ended early: %w", err)
		}
		var env envelope
		if json.Unmarshal(p, &env) != nil {
			continue
		}
		if strings.HasSuffix(env.Stream, "@trade") {
			var t tradeEvent
			if json.Unmarshal(env.Data, &t) != nil {
				continue
			}
			side := "B"
			if t.BuyerMaker {
				side = "A"
			}
			fmt.Fprintf(w, "T %s %d %d\n", side, scaled(t.Price), scaled(t.Qty))
			trades++
			continue
		}
		var d depthEvent
		if json.Unmarshal(env.Data, &d) != nil || d.Last <= snap.LastUpdateID {
			continue
		}
		levels(w, "L", "B", d.Bids)
		levels(w, "L", "A", d.Asks)
		depthMsgs++
	}
	log.Printf("wrote %s: %d depth messages, %d trades", *out, depthMsgs, trades)
	return nil
}
