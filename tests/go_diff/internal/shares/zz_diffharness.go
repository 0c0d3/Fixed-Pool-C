//go:build diffharness

package shares

import (
	"encoding/hex"

	"github.com/spiralpool/stratum/pkg/protocol"
)

// HarnessResult is the reference share assembly for the differential harness.
type HarnessResult struct {
	Coinbase        string
	WitnessCoinbase string
	Merkle          string
	Header          string
	Block           string
}

// HarnessShare exposes the unexported merkle/header/block builders to the
// differential harness (build tag diffharness, never in production).
func HarnessShare(job *protocol.Job, share *protocol.Share) (HarnessResult, error) {
	var out HarnessResult

	merkle, err := computeMerkleRoot(job, share)
	if err != nil {
		return out, err
	}
	out.Merkle = hex.EncodeToString(merkle)

	header, err := buildBlockHeader(job, share)
	if err != nil {
		return out, err
	}
	out.Header = hex.EncodeToString(header)

	cb1, err := hex.DecodeString(job.CoinBase1)
	if err != nil {
		return out, err
	}
	en1, err := hex.DecodeString(share.ExtraNonce1)
	if err != nil {
		return out, err
	}
	en2, err := hex.DecodeString(share.ExtraNonce2)
	if err != nil {
		return out, err
	}
	cb2, err := hex.DecodeString(job.CoinBase2For(share.MinerAddress))
	if err != nil {
		return out, err
	}
	cb := make([]byte, 0, len(cb1)+len(en1)+len(en2)+len(cb2))
	cb = append(cb, cb1...)
	cb = append(cb, en1...)
	cb = append(cb, en2...)
	cb = append(cb, cb2...)
	out.Coinbase = hex.EncodeToString(cb)
	if coinbaseHasWitnessCommitment(cb) {
		cb = coinbaseWithWitnessNonce(cb)
	}
	out.WitnessCoinbase = hex.EncodeToString(cb)

	block, err := buildFullBlock(job, share, header)
	if err != nil {
		return out, err
	}
	out.Block = block
	return out, nil
}
