package main

import (
	"context"
	"fmt"
	"os"
	"strings"
	"time"

	tea "github.com/charmbracelet/bubbletea"
	"github.com/charmbracelet/lipgloss"
	"github.com/guptarohit/asciigraph"
	pb "github.com/navknight/goxchange/proto/engine"
	"google.golang.org/grpc"
	"google.golang.org/grpc/credentials/insecure"
)

const (
	snapshotLevels     = 10
	pollInterval       = 1 * time.Second
	priceHistoryPoints = 60
	priceScale         = 1e8 // matches parseBinanceDecimal's scale=8 in cmd/replay
)

type snapshotMsg struct {
	snap *pb.SnapshotResponse
}

type errMsg struct {
	err error
}

type tickMsg time.Time

const tableRowFormat = "%-5s %12s %14s %8s"

var spreadRowStyle = lipgloss.NewStyle().Bold(true).Foreground(lipgloss.Color("212"))

type model struct {
	client       pb.MatchingEngineServiceClient
	tableRows    []string
	priceHistory []float64
	lastErr      error
}

func fetchSnapshotCmd(client pb.MatchingEngineServiceClient) tea.Cmd {
	return func() tea.Msg {
		resp, err := client.Snapshot(context.Background(), &pb.SnapshotRequest{Levels: snapshotLevels})
		if err != nil {
			return errMsg{err}
		}
		return snapshotMsg{resp}
	}
}

func tickCmd() tea.Cmd {
	return tea.Tick(pollInterval, func(t time.Time) tea.Msg {
		return tickMsg(t)
	})
}

func (m model) Init() tea.Cmd {
	return tea.Batch(fetchSnapshotCmd(m.client), tickCmd())
}

func (m model) Update(msg tea.Msg) (tea.Model, tea.Cmd) {
	switch msg := msg.(type) {
	case tea.KeyMsg:
		switch msg.String() {
		case "q", "ctrl+c":
			return m, tea.Quit
		}

	case tickMsg:
		return m, tea.Batch(fetchSnapshotCmd(m.client), tickCmd())

	case errMsg:
		m.lastErr = msg.err
		return m, nil

	case snapshotMsg:
		m.lastErr = nil

		rows := make([]string, 0, len(msg.snap.Bids)+len(msg.snap.Asks))
		// Asks come back sorted best-first (ascending); reverse to worst-first
		// so the best ask lands next to the bid block, matching the usual
		// order-book convention of tightest prices in the middle.
		for i := len(msg.snap.Asks) - 1; i >= 0; i-- {
			ask := msg.snap.Asks[i]
			line := fmt.Sprintf(tableRowFormat,
				"ASK",
				fmt.Sprintf("%.2f", float64(ask.Price)/priceScale),
				fmt.Sprintf("%.8f", float64(ask.TotalQuantity)/priceScale),
				fmt.Sprintf("%d", ask.OrderCount),
			)
			if i == 0 {
				// Best ask: last row of the ask block, right next to the spread.
				line = spreadRowStyle.Render(line)
			}
			rows = append(rows, line)
		}
		for i, bid := range msg.snap.Bids {
			line := fmt.Sprintf(tableRowFormat,
				"BID",
				fmt.Sprintf("%.2f", float64(bid.Price)/priceScale),
				fmt.Sprintf("%.8f", float64(bid.TotalQuantity)/priceScale),
				fmt.Sprintf("%d", bid.OrderCount),
			)
			if i == 0 {
				// Best bid: first row of the bid block, right next to the spread.
				line = spreadRowStyle.Render(line)
			}
			rows = append(rows, line)
		}
		m.tableRows = rows

		if len(msg.snap.Bids) > 0 && len(msg.snap.Asks) > 0 {
			mid := (float64(msg.snap.Bids[0].Price) + float64(msg.snap.Asks[0].Price)) / 2 / priceScale
			m.priceHistory = append(m.priceHistory, mid)
			if len(m.priceHistory) > priceHistoryPoints {
				m.priceHistory = m.priceHistory[len(m.priceHistory)-priceHistoryPoints:]
			}
		}

		return m, nil
	}

	return m, nil
}

var tableHeaderStyle = lipgloss.NewStyle().Bold(true).Underline(true)

func (m model) View() string {
	header := tableHeaderStyle.Render(fmt.Sprintf(tableRowFormat, "Side", "Price", "Quantity", "Orders"))
	table := header + "\n" + strings.Join(m.tableRows, "\n")

	graph := "waiting for enough data to plot a graph..."
	if len(m.priceHistory) >= 2 {
		graph = asciigraph.Plot(m.priceHistory, asciigraph.Height(10), asciigraph.Caption("mid price"))
	}

	errLine := ""
	if m.lastErr != nil {
		errLine = "\nerror: " + m.lastErr.Error()
	}

	return "GoXchange Monitor (q to quit)\n\n" + table + "\n\n" + graph + errLine + "\n"
}

func newModel(client pb.MatchingEngineServiceClient) model {
	return model{
		client: client,
	}
}

func main() {
	conn, err := grpc.NewClient("localhost:50051", grpc.WithTransportCredentials(insecure.NewCredentials()))
	if err != nil {
		fmt.Println("New Client Failed:", err)
		os.Exit(1)
	}
	defer conn.Close()

	client := pb.NewMatchingEngineServiceClient(conn)

	if _, err := tea.NewProgram(newModel(client)).Run(); err != nil {
		fmt.Println("Error running monitor:", err)
		os.Exit(1)
	}
}
