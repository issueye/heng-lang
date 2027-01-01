CC ?= cc
CFLAGS ?= -O2
WARN := -Wall -Wextra -Werror
STD := -std=c11
CPPFLAGS += -D_POSIX_C_SOURCE=200809L -D_DARWIN_C_SOURCE -Iseed/src -Iseed/runtime
ifeq ($(SAN),1)
SANFLAGS := -fsanitize=address,undefined -fno-omit-frame-pointer -g
else
SANFLAGS :=
endif
ALLFLAGS := $(STD) $(CFLAGS) $(WARN) $(SANFLAGS)

SRC := $(wildcard seed/src/*.c)
OBJ := $(patsubst seed/src/%.c,build/obj/%.o,$(SRC))
TEST_SRC := $(wildcard seed/tests/test_*.c)
TEST_BIN := $(patsubst seed/tests/%.c,build/tests/%,$(TEST_SRC))
LIB_OBJ := $(filter-out build/obj/main.o,$(OBJ))

all: build/heng build/fast-rt/x86_64/heng_rt.o build/fast-rt/x86_64/heng_fast_rt.o

# M3-b fast-backend runtime objects: precompiled, function sections,
# local-exec TLS; statically linked into fast executables by the SSA
# linker (seed/src/ssa_link.c). Not linked into the compiler itself.
FAST_RT_FLAGS := -O2 -fPIC -ffunction-sections -fdata-sections \
	-ftls-model=local-exec -fno-asynchronous-unwind-tables \
	-fno-unwind-tables
build/fast-rt/x86_64/%.o: seed/runtime/%.c seed/runtime/heng_rt.h seed/runtime/heng_fast_rt.h
	@mkdir -p build/fast-rt/x86_64
	$(CC) $(STD) $(FAST_RT_FLAGS) -Wall -Wextra -Werror $(CPPFLAGS) -c $< -o $@

# aarch64 runtime objects via clang cross-compile (cross-link verify
# only; no qemu on this machine, see docs/FAST-BACKEND.md). No aarch64
# sysroot here: -ffreestanding + minimal glibc-aarch64 ABI stub
# headers in seed/runtime/arm64-libc/.
CLANG_RESOURCE := $(shell clang -print-resource-dir 2>/dev/null)/include
fast-rt-aarch64: build/fast-rt/aarch64/heng_rt.o build/fast-rt/aarch64/heng_fast_rt.o
build/fast-rt/aarch64/%.o: seed/runtime/%.c seed/runtime/heng_rt.h seed/runtime/heng_fast_rt.h
	@mkdir -p build/fast-rt/aarch64
	clang --target=aarch64-linux-gnu -ffreestanding -nostdinc \
		-Iseed/runtime/arm64-libc -I$(CLANG_RESOURCE) \
		$(STD) $(FAST_RT_FLAGS) -Wall -Wextra -Werror $(CPPFLAGS) -c $< -o $@
.PHONY: fast-rt-aarch64

build/heng: $(OBJ)
	@mkdir -p build
	$(CC) $(ALLFLAGS) $(OBJ) -o $@

HDR := $(wildcard seed/src/*.h seed/runtime/*.h)
build/obj/%.o: seed/src/%.c $(HDR)
	@mkdir -p build/obj
	$(CC) $(ALLFLAGS) $(CPPFLAGS) -c $< -o $@

build/tests/%: seed/tests/%.c $(LIB_OBJ) seed/runtime/heng_rt.c $(HDR)
	@mkdir -p build/tests
	$(CC) $(ALLFLAGS) $(CPPFLAGS) $< $(LIB_OBJ) seed/runtime/heng_rt.c -lm -pthread -o $@

test: build/heng $(TEST_BIN)
	@for t in $(TEST_BIN); do echo "== $$t"; ./$$t || exit 1; done
	@echo "all unit tests passed"
	python3 tools/e2e.py

conformance: build/heng
	python3 tools/conformance.py

# M3-b dual-backend gate: C vs fast backend, stdout/exit identical
dual-run: build/heng build/fast-rt/x86_64/heng_rt.o build/fast-rt/x86_64/heng_fast_rt.o
	python3 tools/dual_run.py

# Windows runtime branch syntax/type check: stub Win32 decls on
# non-Windows targets, real headers on Windows targets (script
# probes the compiler; see docs/WINDOWS.md for unverified scope)
win-check:
	python3 tools/win_syntax_check.py

# SPEC §13.2 speed calibration (docs/BENCH.md); --quick via BENCH_ARGS
bench: build/heng
	python3 tools/bench.py $(BENCH_ARGS)

clean:
	rm -rf build

.PHONY: all test conformance dual-run bench clean win-check

# M2-a stage1 frontend (Heng sources in stage1/src, built by stage0)
stage1: build/heng
	python3 tools/stage1.py build

stage1-compare: stage1
	python3 tools/stage1.py compare

# M3-a fixpoint: heng1 self-compiles to hengc2, hengc2 to hengc3;
# generated C and binaries must be byte-identical, then conformance
# runs under hengc2 (docs/FIXPOINT.md). Slow: two cc runs over
# the full generated C.
fixpoint: stage1
	python3 tools/fixpoint.py

.PHONY: stage1 stage1-compare fixpoint
