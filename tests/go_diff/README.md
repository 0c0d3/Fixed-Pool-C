# Go-side differential harness

These files are overlaid onto a copy of the Go reference pool
(`Spiral-Pool-main/src/stratum`) to produce reference values for
`tests/diff_harness.c`. They are build-tagged `diffharness` and are never part
of a production Go build.

Layout (same relative paths as the Go module):

```
internal/jobs/zz_diffharness.go
internal/shares/zz_diffharness.go
cmd/diffharness/main.go
```

Setup used for this audit:

```sh
cp -a /tmp/spiral/Spiral-Pool-main/src/stratum /tmp/opencode/go-ref
cp -a tests/go_diff/. /tmp/opencode/go-ref/
cd /tmp/opencode/go-ref && go build -tags diffharness ./cmd/diffharness
```

Then, from the C repository:

```sh
make diff DIFF_GO_REF=/tmp/opencode/go-ref DIFF_COUNT=500
```

The harness needs no network access: the Go toolchain and module cache are
already installed on this machine. `main.go` reads the JSON cases emitted by
`tests/diff_harness.c` and prints one canonical line per case; the C harness
prints the same fields, and `tests/diff_compare.py` reports any field that
differs.
