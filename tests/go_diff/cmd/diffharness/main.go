// Command diffharness computes the Go reference values for the C differential
// harness. It reads the JSON case array produced by tests/diff_harness.c on
// stdin and writes one canonical line per case on stdout.
//
// Run inside the Go reference module with the diffharness build tag:
//
//	go run -tags diffharness ./cmd/diffharness < cases.json > go_out.txt
package main

import (
	"bufio"
	"encoding/binary"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"strconv"
	"strings"

	"github.com/spiralpool/stratum/internal/daemon"
	"github.com/spiralpool/stratum/internal/jobs"
	"github.com/spiralpool/stratum/internal/shares"
	"github.com/spiralpool/stratum/pkg/protocol"
)

type txIn struct {
	TxID string `json:"txid"`
	Data string `json:"data"`
}

type minerFundIn struct {
	Addresses    []string `json:"addresses"`
	MinimumValue int64    `json:"minimumvalue"`
}

type stakingIn struct {
	PayoutScript struct {
		Hex string `json:"hex"`
	} `json:"payoutscript"`
	MinimumValue int64 `json:"minimumvalue"`
}

type coinbaseTxnIn struct {
	MinerFund      *minerFundIn `json:"minerfund"`
	StakingRewards *stakingIn   `json:"stakingrewards"`
}

type templateIn struct {
	Version                  uint32         `json:"version"`
	PreviousBlockHash        string         `json:"previousblockhash"`
	Transactions             []txIn         `json:"transactions"`
	CoinbaseValue            int64          `json:"coinbasevalue"`
	CurTime                  int64          `json:"curtime"`
	Bits                     string         `json:"bits"`
	Height                   uint64         `json:"height"`
	DefaultWitnessCommitment string         `json:"default_witness_commitment"`
	DefaultOracleCommitment  string         `json:"default_oracle_commitment"`
	CoinbaseTxn              *coinbaseTxnIn `json:"coinbasetxn"`
}

type caseIn struct {
	Symbol          string     `json:"symbol"`
	CoinbaseText    string     `json:"coinbase_text"`
	OutputScriptHex string     `json:"output_script_hex"`
	Template        templateIn `json:"template"`
	En1             string     `json:"en1"`
	En2             string     `json:"en2"`
	ShareNTime      string     `json:"share_ntime"`
	Nonce           string     `json:"nonce"`
	VersionBits     uint32     `json:"version_bits"`
	VersionMask     uint32     `json:"version_mask"`
}

func mustDecodeHex(s string) []byte {
	b, err := hex.DecodeString(s)
	if err != nil {
		panic(err)
	}
	return b
}

func mustU32Hex(s string) uint32 {
	v, err := strconv.ParseUint(s, 16, 32)
	if err != nil {
		panic(err)
	}
	return uint32(v)
}

func main() {
	var cases []caseIn
	dec := json.NewDecoder(os.Stdin)
	if err := dec.Decode(&cases); err != nil {
		fmt.Fprintf(os.Stderr, "diffharness: decode: %v\n", err)
		os.Exit(2)
	}
	w := bufio.NewWriter(os.Stdout)
	defer w.Flush()
	for i, c := range cases {
		t := &daemon.BlockTemplate{
			Version:                  c.Template.Version,
			PreviousBlockHash:        c.Template.PreviousBlockHash,
			CoinbaseValue:            c.Template.CoinbaseValue,
			CurTime:                  c.Template.CurTime,
			Bits:                     c.Template.Bits,
			Height:                   c.Template.Height,
			DefaultWitnessCommitment: c.Template.DefaultWitnessCommitment,
			DefaultOracleCommitment:  c.Template.DefaultOracleCommitment,
		}
		for _, tx := range c.Template.Transactions {
			t.Transactions = append(t.Transactions, daemon.TxData{TxID: tx.TxID, Data: tx.Data})
		}
		if c.Template.CoinbaseTxn != nil {
			t.CoinbaseTxn = &daemon.XECCoinbaseTxn{}
			if c.Template.CoinbaseTxn.MinerFund != nil {
				t.CoinbaseTxn.MinerFund = &daemon.XECMinerFund{
					Addresses:    c.Template.CoinbaseTxn.MinerFund.Addresses,
					MinimumValue: c.Template.CoinbaseTxn.MinerFund.MinimumValue,
				}
			}
			if c.Template.CoinbaseTxn.StakingRewards != nil {
				t.CoinbaseTxn.StakingRewards = &daemon.XECStakingRewards{
					PayoutScript: daemon.XECStakingScript{Hex: c.Template.CoinbaseTxn.StakingRewards.PayoutScript.Hex},
					MinimumValue: c.Template.CoinbaseTxn.StakingRewards.MinimumValue,
				}
			}
		}

		cb1, cb2, branches, prev := jobs.HarnessCoinbase(c.Symbol, c.CoinbaseText,
			mustDecodeHex(c.OutputScriptHex), t)

		// Known intentional layout difference: the C pool ends the coinbase1
		// scriptSig with a push opcode for the extranonces (0x0c = 4+8 bytes)
		// while the Go reference appends the extranonces without a push. Both
		// are consensus-valid; align the Go side to the C wire format so the
		// rest of the pipeline (merkle, header, block) is compared on identical
		// inputs. The scriptSig length byte sits at 4+1+32+4 = 41.
		{
			raw := mustDecodeHex(cb1)
			if len(raw) > 41 {
				raw[41]++
				raw = append(raw, 0x0c)
				cb1 = hex.EncodeToString(raw)
			}
		}

		job := &protocol.Job{
			ID:                    fmt.Sprintf("diff%d", i),
			PrevBlockHash:         prev,
			CoinBase1:             cb1,
			CoinBase2:             cb2,
			MerkleBranches:        branches,
			Version:               fmt.Sprintf("%08x", c.Template.Version),
			NBits:                 fmt.Sprintf("%08x", mustU32Hex(c.Template.Bits)),
			NTime:                 fmt.Sprintf("%08x", uint32(c.Template.CurTime)),
			Height:                c.Template.Height,
			VersionRollingAllowed: true,
			VersionRollingMask:    c.VersionMask,
		}
		for _, tx := range c.Template.Transactions {
			job.TransactionData = append(job.TransactionData, tx.Data)
		}
		share := &protocol.Share{
			JobID:       job.ID,
			ExtraNonce1: c.En1,
			ExtraNonce2: c.En2,
			NTime:       c.ShareNTime,
			Nonce:       c.Nonce,
			VersionBits: c.VersionBits,
		}
		res, err := shares.HarnessShare(job, share)
		if err != nil {
			fmt.Fprintf(w, "case=%d error=%q\n", i, err.Error())
			continue
		}
		fmt.Fprintf(w,
			"case=%d cb1=%s cb2=%s branches=%s prevhash=%s base_version=%s final_version=%08x nbits=%s ntime=%s height=%d coinbase=%s witness_coinbase=%s merkle=%s header=%s block=%s\n",
			i, cb1, cb2, strings.Join(branches, ","), prev,
			job.Version, binary.LittleEndian.Uint32(mustDecodeHex(res.Header)[0:4]),
			job.NBits, job.NTime, job.Height,
			res.Coinbase, res.WitnessCoinbase, res.Merkle, res.Header, res.Block)
	}
}
