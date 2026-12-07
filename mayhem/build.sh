#!/usr/bin/env bash
#
# mayhem/build.sh — build this repo's fuzz harness(es). EDIT per repo.
#
# Runs inside the commit image (mayhem/Dockerfile) as `mayhem` in /mayhem. The base image
# (ghcr.io/savantenvs/base) already exports the build contract — use these, don't redefine:
#   CC, CXX             stock clang / clang++
#   LIB_FUZZING_ENGINE  -fsanitize=fuzzer   (link into each harness that has a LLVMFuzzer entry)
#   SANITIZER_FLAGS     -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer
#                       (ASan + UBSan, both set to HALT — so Mayhem catches memory AND UB defects)
#   DEBUG_FLAGS         -g -gdwarf-3   (DWARF debug info — always on for fuzz/standalone builds,
#                       independent of the sanitizer off-switch; DWARF version must be < 4)
#   RUST_DEBUG_FLAGS    -C debuginfo=2 -C force-frame-pointers=yes -C llvm-args=-gdwarf-3
#                       (thread through RUSTFLAGS on every cargo-fuzz build)
#   GO_DEBUG_FLAGS      -gcflags=all=-N -l
#                       (thread through go build / go-fuzz-build so the linked ELF keeps symbols)
#   SRC                 /mayhem (the repo source)
#
# Contract: build EVERYTHING here — one runnable binary per fuzz harness, AND the project's test
# suite (so mayhem/test.sh only has to RUN it, never compile). Keep it ADDITIVE (build upstream as
# upstream documents; don't edit upstream files). IMPORTANT: build the PROJECT ITSELF with
# $SANITIZER_FLAGS and $DEBUG_FLAGS (not just the harness) so the fuzzed code is instrumented
# AND carries DWARF < 4 symbols — otherwise ASan/UBSan only see the harness, not the library
# you're trying to find bugs in, and backtraces won't resolve project source lines. Build the TEST
# suite with the project's NORMAL flags (a clean, independent build) so test.sh stays an honest
# functional oracle and won't false-fail on benign UB. Leave the test binary/runner where test.sh
# expects it.
set -euo pipefail

# clang rejects SOURCE_DATE_EPOCH='' (empty) — it must be unset or a valid integer.
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH

# Build knobs come from the ENVIRONMENT (overridable), with sane defaults — no if-statements,
# just parameter-expansion fallbacks. Default sanitizers are the base's ASan+UBSan (halting); override
# per build via the Dockerfile's `--build-arg SANITIZER_FLAGS="..."`.
# NB: SANITIZER_FLAGS uses `=` (no colon) on purpose — `=` only fills when the var is UNSET, so an
# explicit EMPTY value (`--build-arg SANITIZER_FLAGS=`) is honored and builds with NO sanitizers
# (useful when you want the program's natural crash / full backtrace, not an ASan report). The other
# knobs use `:=` (default on empty too). MAYHEM_JOBS sets build parallelism (falls back to nproc).
: "${SANITIZER_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer}"
# DEBUG_FLAGS carries DWARF debug info INDEPENDENTLY of the sanitizer off-switch (so an empty
# SANITIZER_FLAGS still yields DWARF symbols). DWARF MUST be < 4 (Mayhem triage can't read >=4); clang-19's
# plain `-g` emits DWARF-5, so `-gdwarf-3` is explicit. Apply $DEBUG_FLAGS to the fuzz/harness/standalone
# builds (NOT the test/oracle build). Rust/Go carry the same intent via their language flags below.
: "${DEBUG_FLAGS:=-g -gdwarf-3}"
: "${RUST_DEBUG_FLAGS:=-C debuginfo=2 -C force-frame-pointers=yes -C llvm-args=-gdwarf-3}"
: "${GO_DEBUG_FLAGS:=-gcflags=all=-N -l}"
: "${CC:=clang}" ; : "${CXX:=clang++}" ; : "${LIB_FUZZING_ENGINE:=-fsanitize=fuzzer}"
: "${MAYHEM_JOBS:=$(nproc)}"
# COVERAGE_FLAGS: empty by default → no effect on the normal oracle build. Set it via the Dockerfile's
# `--build-arg COVERAGE_FLAGS="-fprofile-instr-generate -fcoverage-mapping"` to instrument the TEST
# build for source-coverage measurement (how much of the project the test suite actually exercises —
# a quality signal for the oracle; complements the anti-reward-hack sabotage check). APPEND it to the
# test build's compile+link flags in step 3 (NOT the fuzz build); after `test.sh` runs, merge with
# `llvm-profdata` and report with `llvm-cov`. Empty value is honored (`=`, not `:=`).
: "${COVERAGE_FLAGS=}"
export SANITIZER_FLAGS DEBUG_FLAGS RUST_DEBUG_FLAGS GO_DEBUG_FLAGS CC CXX LIB_FUZZING_ENGINE MAYHEM_JOBS COVERAGE_FLAGS

cd "$SRC"

# rest_rpc is header-only (include/rest_rpc), with asio and ylt struct_pack vendored under
# thirdparty/. The project code is compiled INTO each harness TU, so the harness compile line is
# the project build: it carries $SANITIZER_FLAGS + $DEBUG_FLAGS.
INC=(-I"$SRC/include" -I"$SRC/thirdparty" -I"$SRC/thirdparty/asio")
CXXSTD=(-std=c++20 -pthread)
OBJ="$SRC/build/mayhem"
mkdir -p "$OBJ"

# LeakSanitizer off at build time (docs: leaks are not the bug class fuzzed here).
$CXX $SANITIZER_FLAGS $DEBUG_FLAGS -c "$SRC/mayhem/lsan_off.cc" -o "$OBJ/lsan_off.o"
# The standalone run-once driver, as C so its LLVMFuzzerTestOneInput reference keeps C linkage.
$CC $SANITIZER_FLAGS $DEBUG_FLAGS -c "$STANDALONE_FUZZ_MAIN" -o "$OBJ/standalone_main.o"

# rest_rpc logs every connection event to stdout/stderr unless the REST_LOG_* macros are
# predefined (include/rest_rpc/logger.hpp); route them to its own null logger so per-input
# output does not slow the fuzzer. No asserts are disabled (NDEBUG stays unset).
QUIET=(-DREST_LOG_ERROR=rest_rpc::NULL_LOGGER -DREST_LOG_WARNING=rest_rpc::NULL_LOGGER
       -DREST_LOG_INFO=rest_rpc::NULL_LOGGER -DREST_LOG_DEBUG=rest_rpc::NULL_LOGGER
       -DREST_LOG_TRACE=rest_rpc::NULL_LOGGER)

for h in fuzz_server_request fuzz_client_response; do
  # Fuzzer object: SanCov-instrumented (-fsanitize=fuzzer-no-link), since the whole project is
  # compiled into this TU.
  $CXX "${CXXSTD[@]}" $SANITIZER_FLAGS $DEBUG_FLAGS -fsanitize=fuzzer-no-link -O1 "${INC[@]}" \
      "${QUIET[@]}" -c "$SRC/mayhem/harnesses/$h.cpp" -o "$OBJ/$h.o"
  $CXX "${CXXSTD[@]}" $SANITIZER_FLAGS $DEBUG_FLAGS $LIB_FUZZING_ENGINE \
      "$OBJ/$h.o" "$OBJ/lsan_off.o" -o "$SRC/$h"
  # Standalone reproducer: same source, no coverage instrumentation, no libFuzzer runtime.
  $CXX "${CXXSTD[@]}" $SANITIZER_FLAGS $DEBUG_FLAGS -O1 "${INC[@]}" \
      "${QUIET[@]}" -c "$SRC/mayhem/harnesses/$h.cpp" -o "$OBJ/$h-standalone.o"
  $CXX "${CXXSTD[@]}" $SANITIZER_FLAGS $DEBUG_FLAGS \
      "$OBJ/$h-standalone.o" "$OBJ/standalone_main.o" "$OBJ/lsan_off.o" -o "$SRC/$h-standalone"
done

# Upstream's own doctest suite (tests/test_rest_rpc.cpp), built as upstream's CMake builds it,
# with the project's NORMAL flags (no sanitizers), for mayhem/test.sh to run.
cmake -S "$SRC" -B "$SRC/build/tests" -DCMAKE_BUILD_TYPE=Release \
      -DBUILD_EXAMPLES=OFF -DBUILD_UNIT_TESTS=ON \
      -DCMAKE_CXX_FLAGS="$COVERAGE_FLAGS" -DCMAKE_EXE_LINKER_FLAGS="$COVERAGE_FLAGS"
cmake --build "$SRC/build/tests" -j"$MAYHEM_JOBS" --target test_rest_rpc
