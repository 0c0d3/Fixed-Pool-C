//go:build diffharness

package jobs

import (
	"encoding/hex"

	"github.com/spiralpool/stratum/internal/coin"
	"github.com/spiralpool/stratum/internal/daemon"
	"go.uber.org/zap"
)

// HarnessCoinFor maps a ticker to the coin implementation used by the pool.
func HarnessCoinFor(symbol string) coin.Coin {
	switch symbol {
	case "DGB":
		return coin.NewDigiByteCoin()
	case "BCH":
		return coin.NewBitcoinCashCoin()
	case "XEC":
		return coin.NewECashCoin()
	default:
		return coin.NewBitcoinCoin()
	}
}

// HarnessCoinbase exposes the unexported coinbase/merkle/prevhash builders to
// the differential harness (build tag diffharness, never in production).
func HarnessCoinbase(symbol, coinbaseText string, outputScript []byte, template *daemon.BlockTemplate) (cb1, cb2 string, branches []string, prevhash string) {
	m := &Manager{
		coinImpl:     HarnessCoinFor(symbol),
		coinbaseText: coinbaseText,
		outputScript: outputScript,
		logger:       zap.NewNop().Sugar(),
	}
	c1, c2 := m.buildCoinbase(template)
	branches = m.buildMerkleBranches(template)
	prevhash = m.formatPrevHash(template.PreviousBlockHash)
	return hex.EncodeToString(c1), hex.EncodeToString(c2), branches, prevhash
}
