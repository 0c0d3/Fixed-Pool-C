#!/bin/sh
# Differential test: C production assembly vs the Go reference pool.
#
# usage: tests/diff_test.sh <build/diff_harness> <go-reference-module-dir> [count] [seed]
#
# The Go reference directory is a copy of Spiral-Pool-main/src/stratum with the
# diffharness build-tagged files from tests/go_diff/ overlaid (see
# tests/go_diff/README.md). No network access is needed: the Go toolchain and
# module cache are already present on this machine.
set -e
HARNESS=${1:?usage: diff_test.sh <diff_harness> <go_ref_dir> [count] [seed]}
GOREF=${2:?missing go reference dir}
COUNT=${3:-40}
SEED=${4:-1}
TMP=${TMPDIR:-/tmp}/spiral-diff-$$
mkdir -p "$TMP"
trap 'rm -rf "$TMP"' EXIT

"$HARNESS" "$TMP/cases.json" "$TMP/c_out.txt" "$COUNT" "$SEED"
(
    cd "$GOREF"
    GOPROXY=off go run -tags diffharness ./cmd/diffharness \
        < "$TMP/cases.json" > "$TMP/go_out.txt"
)
python3 "$(dirname "$0")/diff_compare.py" "$TMP/c_out.txt" "$TMP/go_out.txt"
