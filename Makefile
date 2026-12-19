CC      ?= gcc
OPT     ?= -O2 -flto=auto
WARN    := -Wall -Wextra -Werror
STD     := -std=c11 -D_GNU_SOURCE
INC     := -Isrc -I/usr/include/postgresql
SECP_CFLAGS := $(shell pkg-config --cflags libsecp256k1 2>/dev/null)
SECP_LIBS   := $(shell pkg-config --libs libsecp256k1 2>/dev/null)
ifeq ($(SECP_LIBS),)
ifneq ($(wildcard /usr/include/secp256k1.h),)
SECP_LIBS := -lsecp256k1
endif
endif
INC     += $(SECP_CFLAGS)
DEFS    :=
ifneq ($(SECP_LIBS),)
DEFS    += -DHAVE_SECP256K1
endif
HARDEN  := -fPIE -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3
LDFLAGS ?=
LDFLAGS += -pie -Wl,-z,relro,-z,now
LIBS    := -lssl -lcrypto -lyaml -ljson-c -lpq -lmicrohttpd -lzmq -lsodium $(SECP_LIBS) -lpthread -lm
BUILD   := build
SANBUILD:= build/san
TSANBUILD := build/tsan
SANFLAGS:= -fsanitize=address,undefined -fno-omit-frame-pointer -g -O1
TSANFLAGS:= -fsanitize=thread -fno-omit-frame-pointer -g -O1

SRCS      := $(wildcard src/*.c)
CORE_SRCS := $(filter-out src/main.c,$(SRCS))
OBJS      := $(patsubst src/%.c,$(BUILD)/%.o,$(SRCS))
CORE_OBJS := $(patsubst src/%.c,$(BUILD)/%.o,$(CORE_SRCS))
SAN_OBJS  := $(patsubst src/%.c,$(SANBUILD)/%.o,$(SRCS))
SAN_CORE_OBJS := $(filter-out $(SANBUILD)/main.o,$(SAN_OBJS))
TSAN_OBJS := $(patsubst src/%.c,$(TSANBUILD)/%.o,$(SRCS))
TSAN_CORE_OBJS := $(filter-out $(TSANBUILD)/main.o,$(TSAN_OBJS))

.PHONY: all test test-asan tsan fuzz bench bench-extra diff diff-asan clean timing-check

all: $(BUILD)/spiral-pool

$(BUILD)/spiral-pool: $(OBJS)
	$(CC) $(OPT) $(HARDEN) $(LDFLAGS) -o $@ $^ $(LIBS)

$(BUILD)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) -MMD -MP -c $< -o $@

$(SANBUILD)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(WARN) $(SANFLAGS) $(DEFS) $(INC) -MMD -MP -c $< -o $@

$(TSANBUILD)/%.o: src/%.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(WARN) $(TSANFLAGS) $(DEFS) $(INC) -MMD -MP -c $< -o $@

$(BUILD)/spiral-pool-asan: $(SAN_OBJS)
	$(CC) $(SANFLAGS) -o $@ $^ $(LIBS)

$(BUILD)/spiral-pool-tsan: $(TSAN_OBJS)
	$(CC) $(TSANFLAGS) -o $@ $^ $(LIBS)

$(BUILD)/unit_tests: tests/unit.c $(CORE_OBJS)
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

$(BUILD)/db_test: tests/db_test.c $(CORE_OBJS)
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

$(BUILD)/prop_test: tests/prop_test.c $(CORE_OBJS)
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

$(BUILD)/prop_test-asan: tests/prop_test.c $(SAN_CORE_OBJS)
	$(CC) $(STD) $(WARN) $(SANFLAGS) $(DEFS) $(INC) -o $@ $^ $(LIBS)

$(BUILD)/dbq_test: tests/dbq_test.c $(BUILD)/dbq.o
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ -lpthread

$(SANBUILD)/dbq_test: tests/dbq_test.c $(SANBUILD)/dbq.o
	$(CC) $(STD) $(WARN) $(SANFLAGS) $(DEFS) $(INC) -o $@ $^ -lpthread

$(TSANBUILD)/dbq_test: tests/dbq_test.c $(TSANBUILD)/dbq.o
	$(CC) $(STD) $(WARN) $(TSANFLAGS) $(DEFS) $(INC) -o $@ $^ -lpthread

$(TSANBUILD)/db_test: tests/db_test.c $(TSAN_CORE_OBJS)
	$(CC) $(STD) $(WARN) $(TSANFLAGS) $(DEFS) $(INC) -o $@ $^ $(LIBS)

$(BUILD)/db_test-asan: tests/db_test.c $(SAN_CORE_OBJS)
	$(CC) $(STD) $(WARN) $(SANFLAGS) $(DEFS) $(INC) -o $@ $^ $(LIBS)

$(BUILD)/bench: tests/bench.c $(CORE_OBJS)
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

# Real Stratum V1 load generator (mines valid shares, measures rate/latency).
$(BUILD)/loadgen: tests/loadgen.c $(CORE_OBJS)
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

# Differential harness against the Go reference pool (see tests/diff_test.sh).
# job.c is recompiled with -DSP_TEST_BUILD to expose build_gbt_job; the normal
# build never defines it.
$(BUILD)/diff/job.o: src/job.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) -DSP_TEST_BUILD $(INC) -MMD -MP -c $< -o $@

$(BUILD)/diff_harness: tests/diff_harness.c $(filter-out $(BUILD)/job.o,$(CORE_OBJS)) $(BUILD)/diff/job.o
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

# Pool fee regression: drives build_gbt_job with fee_address/fee_percent.
$(BUILD)/fee_test: tests/fee_test.c $(filter-out $(BUILD)/job.o,$(CORE_OBJS)) $(BUILD)/diff/job.o
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

DIFF_GO_REF ?= /tmp/opencode/go-ref
diff: $(BUILD)/diff_harness
	sh tests/diff_test.sh $(BUILD)/diff_harness $(DIFF_GO_REF) $(DIFF_COUNT) $(DIFF_SEED)

$(SANBUILD)/diff/job.o: src/job.c
	@mkdir -p $(dir $@)
	$(CC) $(STD) $(WARN) $(SANFLAGS) $(DEFS) -DSP_TEST_BUILD $(INC) -MMD -MP -c $< -o $@

$(BUILD)/diff_harness_asan: tests/diff_harness.c $(filter-out $(SANBUILD)/job.o,$(SAN_CORE_OBJS)) $(SANBUILD)/diff/job.o
	$(CC) $(STD) $(WARN) $(SANFLAGS) $(DEFS) $(INC) -o $@ $^ $(LIBS)

$(BUILD)/fee_test-asan: tests/fee_test.c $(filter-out $(SANBUILD)/job.o,$(SAN_CORE_OBJS)) $(SANBUILD)/diff/job.o
	$(CC) $(STD) $(WARN) $(SANFLAGS) $(DEFS) $(INC) -o $@ $^ $(LIBS)

diff-asan: $(BUILD)/diff_harness_asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
		sh tests/diff_test.sh $(BUILD)/diff_harness_asan $(DIFF_GO_REF) $(DIFF_COUNT) $(DIFF_SEED)


$(BUILD)/sv2_client: tests/sv2_client.c $(BUILD)/crypto.o $(BUILD)/sv2_encoding.o $(BUILD)/sv2_noise.o
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

$(BUILD)/sv2_pubkey: tests/sv2_pubkey.c $(BUILD)/crypto.o $(BUILD)/sv2_noise.o
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

# Minimal hashblock publisher for the TSan stress test (tests/zmq_pub.c).
$(BUILD)/zmq_pub: tests/zmq_pub.c
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $< -lzmq

# Includes sv2_session.c to reach its static channel helpers, so it must not
# link sv2_session.o as well.
$(BUILD)/sv2_channel_test: tests/sv2_channel_test.c $(filter-out $(BUILD)/sv2_session.o,$(CORE_OBJS))
	$(CC) $(STD) $(WARN) -Wno-unused-function $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

$(BUILD)/sv2_timeout_test: tests/sv2_timeout_test.c $(CORE_OBJS)
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

# The SP_TIMING probes are compile-time gated and no normal build defines
# them; compile the instrumented variants here so they cannot rot.
timing-check:
	@mkdir -p $(BUILD)/timing
	$(CC) $(STD) $(WARN) $(OPT) $(DEFS) -DSP_TIMING $(INC) -c src/timing.c -o $(BUILD)/timing/timing.o
	$(CC) $(STD) $(WARN) $(OPT) $(DEFS) -DSP_TIMING $(INC) -c src/stratum.c -o $(BUILD)/timing/stratum.o

test: $(BUILD)/spiral-pool $(BUILD)/unit_tests $(BUILD)/prop_test $(BUILD)/dbq_test $(BUILD)/db_test $(BUILD)/sv2_client $(BUILD)/sv2_pubkey $(BUILD)/sv2_channel_test $(BUILD)/sv2_timeout_test $(BUILD)/fee_test $(BUILD)/zmq_pub timing-check
	./$(BUILD)/unit_tests
	./$(BUILD)/fee_test
	./$(BUILD)/prop_test
	./$(BUILD)/sv2_channel_test
	./$(BUILD)/sv2_timeout_test
	./$(BUILD)/dbq_test
	python3 tests/client_test.py ./$(BUILD)/spiral-pool
	python3 tests/rpc_mock_test.py ./$(BUILD)/spiral-pool
	python3 tests/multiport_test.py ./$(BUILD)/spiral-pool
	python3 tests/tls_test.py ./$(BUILD)/spiral-pool
	python3 tests/tls_pending_test.py ./$(BUILD)/spiral-pool
	python3 tests/api_test.py ./$(BUILD)/spiral-pool
	python3 tests/api_contract_test.py ./$(BUILD)/spiral-pool
	python3 tests/api_slow_node_test.py ./$(BUILD)/spiral-pool
	python3 tests/rpc_error_test.py ./$(BUILD)/spiral-pool
	python3 tests/real_node_local_test.py ./$(BUILD)/spiral-pool
	python3 tests/sv2_test.py ./$(BUILD)/spiral-pool ./$(BUILD)/sv2_client
	python3 tests/sv2_latency_test.py ./$(BUILD)/spiral-pool ./$(BUILD)/sv2_client ./$(BUILD)/zmq_pub
	python3 tests/sv2_interop_local_test.py ./$(BUILD)/spiral-pool ./$(BUILD)/sv2_client ./$(BUILD)/sv2_pubkey
	python3 tests/dgb_parallel_local_test.py ./$(BUILD)/spiral-pool ./$(BUILD)/sv2_client ./$(BUILD)/sv2_pubkey
	python3 tests/final_prod_local_test.py
	sh tests/db_test.sh ./$(BUILD)/db_test
	python3 tests/unit_file_test.py
	python3 tests/dashboard_explorer_test.py
	python3 tests/notify_test.py ./$(BUILD)/spiral-pool
	python3 tests/failover_test.py ./$(BUILD)/spiral-pool
	sh tests/deploy_zmq_test.sh ./$(BUILD)/spiral-pool
	sh tests/deploy_fee_test.sh ./$(BUILD)/spiral-pool
	sh tests/production_test.sh ./$(BUILD)/spiral-pool

test-asan: $(BUILD)/spiral-pool-asan $(BUILD)/prop_test-asan $(BUILD)/db_test-asan $(SANBUILD)/dbq_test $(BUILD)/sv2_client $(BUILD)/fee_test-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		./$(BUILD)/fee_test-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		./$(BUILD)/prop_test-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		./$(SANBUILD)/dbq_test
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/client_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/rpc_mock_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/multiport_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/tls_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/tls_pending_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/api_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/api_contract_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/api_slow_node_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/rpc_error_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/real_node_local_test.py ./$(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/sv2_test.py ./$(BUILD)/spiral-pool-asan ./$(BUILD)/sv2_client
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/sv2_interop_local_test.py ./$(BUILD)/spiral-pool-asan ./$(BUILD)/sv2_client ./$(BUILD)/sv2_pubkey
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		python3 tests/dgb_parallel_local_test.py ./$(BUILD)/spiral-pool-asan ./$(BUILD)/sv2_client ./$(BUILD)/sv2_pubkey
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
		sh tests/db_test.sh ./$(BUILD)/db_test-asan

TSAN_RUN := $(if $(shell command -v setarch 2>/dev/null),setarch $(shell uname -m) -R,)

tsan: $(BUILD)/spiral-pool-tsan $(TSANBUILD)/dbq_test $(TSANBUILD)/db_test $(BUILD)/sv2_client $(BUILD)/zmq_pub
	TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1" $(TSAN_RUN) \
		./$(TSANBUILD)/dbq_test
	TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1" \
		DBTEST_WRAP="$(TSAN_RUN)" sh tests/db_test.sh ./$(TSANBUILD)/db_test
	TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1" $(TSAN_RUN) \
		python3 tests/tsan_stress.py ./$(BUILD)/spiral-pool-tsan ./$(BUILD)/zmq_pub
	TSAN_OPTIONS="halt_on_error=0 second_deadlock_stack=1" $(TSAN_RUN) \
		python3 tests/sv2_test.py ./$(BUILD)/spiral-pool-tsan ./$(BUILD)/sv2_client

fuzz: $(BUILD)/spiral-pool-asan
	ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
		./$(BUILD)/spiral-pool-asan --fuzz 100000 --seed 1

bench: $(BUILD)/bench
	./$(BUILD)/bench

# Per-primitive latency breakdown (share target math, SHA256d, cached vs
# uncached validation). See docs/TIMING-AUDIT.md.
$(BUILD)/bench_extra: tests/bench_extra.c $(CORE_OBJS)
	$(CC) $(STD) $(WARN) $(OPT) $(HARDEN) $(DEFS) $(INC) $(LDFLAGS) -o $@ $^ $(LIBS)

bench-extra: $(BUILD)/bench_extra
	./$(BUILD)/bench_extra

# 60 s soak at the share rate equivalent to 1 EH/s at difficulty 65536.
# Override with: make load LOAD_ARGS="--conns 144 --rate 7100 --duration 120"
LOAD_ARGS ?= --conns 72 --rate 3550 --duration 60 --tag soak
load: $(BUILD)/spiral-pool $(BUILD)/loadgen
	python3 tests/load_test.py --server ./$(BUILD)/spiral-pool \
		--loadgen ./$(BUILD)/loadgen --outdir evidence/ehs $(LOAD_ARGS)

clean:
	rm -rf $(BUILD)

-include $(OBJS:.o=.d) $(SAN_OBJS:.o=.d) $(TSAN_OBJS:.o=.d) \
	$(BUILD)/diff/job.d $(SANBUILD)/diff/job.d
