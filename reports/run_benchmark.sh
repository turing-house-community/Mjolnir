#!/usr/bin/env bash
#
# run_benchmark.sh — the before/after catch rate report for Mjolnir.
#
# This runs the same UAF_test_harness binary, unmodified, N times each
# against four different allocators, using LD_PRELOAD so the harness
# itself never has to be rebuilt or know which allocator is underneath
# it:
#
#   1. glibc          - the normal system allocator, no guard pages at
#                        all. Included only as a sanity check: it almost
#                        never crashes on this bug (freed memory is not
#                        unmapped), which is the whole reason a guard
#                        page tool is worth having in the first place.
#   2. original EF    - the unmodified upstream Electric Fence source
#                        (vendored under reports/original_efence_src),
#                        with its original, unsynchronized lock()/
#                        unlock(). This is the "before" measurement:
#                        the project's starting finding was that this
#                        misses the race essentially every time under
#                        real multithreading.
#   3. Mjolnir plain  - src/libefence.so, same source as upstream EF
#                        plus only the locking fix (no event log, no
#                        classifier, no structured report layer). This
#                        isolates how much of the improvement is the
#                        lock fix by itself.
#   4. Mjolnir ts     - src/libefence_ts.so, the locking fix plus the
#                        timestamp event log, bug classifier, and
#                        structured SIGSEGV report layer. This is the
#                        "after" measurement, and is the only mode that
#                        also produces a full report (allocating/
#                        freeing thread, event sequence numbers, Type 1
#                        vs Type 2 classification) for every run it
#                        catches, saved under reports/out/logs/.
#
# Usage:
#   ./reports/run_benchmark.sh [N]
#
#   N defaults to 20, matching the N=20 sweep used throughout the rest
#   of the project's benchmarking (ASan/TSan/Helgrind/Memcheck/EF).
#
# A note on EF_PROTECT_FREE and vm.max_map_count: every run below sets
# EF_PROTECT_FREE=1, which is required for Electric Fence (in any of
# its three forms here) to retire a freed page forever rather than
# reuse it — without it, a freed page can be silently reused for the
# next allocation, closing the exact window this whole project is
# about. The cost is that every single allocation made while
# EF_PROTECT_FREE=1 is in effect becomes a permanent, unrecoverable
# mapping for the rest of the process's life, and the kernel caps the
# number of mappings a process may hold (vm.max_map_count, usually
# 65530). UAF_test_harness.c's constants were deliberately sized to
# stay well under that ceiling across a full run; if you raise them,
# recheck against `cat /proc/sys/vm/max_map_count` or EF will start
# aborting with "Internal error in allocator" for an entirely unrelated
# reason (a failed mprotect(), not the bug being measured).
set -u

N="${1:-20}"
TIMEOUT_SECS="${TIMEOUT_SECS:-20}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OUT_DIR="$SCRIPT_DIR/out"
LOG_DIR="$OUT_DIR/logs"
HARNESS="$REPO_ROOT/bin/UAF_test_harness"

rm -rf "$OUT_DIR"
mkdir -p "$LOG_DIR"

if [ ! -x "$HARNESS" ]; then
	echo "error: $HARNESS not found. Build Mjolnir first (scons && scons timestamp=1)." >&2
	exit 1
fi

# ---------------------------------------------------------------------------
# Step 1: make sure both Mjolnir build modes exist.
# ---------------------------------------------------------------------------
echo "== building Mjolnir (both modes) =="
( cd "$REPO_ROOT" && scons >/dev/null ) || { echo "plain build failed" >&2; exit 1; }
( cd "$REPO_ROOT" && scons timestamp=1 >/dev/null ) || { echo "timestamp build failed" >&2; exit 1; }

# ---------------------------------------------------------------------------
# Step 2: build the original, unmodified Electric Fence from the vendored
# source, exactly as upstream wrote it, as the "before" baseline. This is
# compiled fresh here (not shipped as a prebuilt binary) so the before
# measurement is always built by the same compiler, on the same machine,
# as everything else being compared against it.
# ---------------------------------------------------------------------------
echo "== building original (unmodified) Electric Fence as the before baseline =="
ORIG_SRC="$SCRIPT_DIR/original_efence_src"
ORIG_BUILD="$OUT_DIR/original_efence_build"
mkdir -p "$ORIG_BUILD"
gcc -g -O0 -fPIC -I"$ORIG_SRC" -c "$ORIG_SRC/efence.c" -o "$ORIG_BUILD/efence.os" || exit 1
gcc -g -O0 -fPIC -I"$ORIG_SRC" -c "$ORIG_SRC/print.c"  -o "$ORIG_BUILD/print.os"  || exit 1
gcc -g -O0 -fPIC -I"$ORIG_SRC" -c "$ORIG_SRC/page.c"   -o "$ORIG_BUILD/page.os"   || exit 1
gcc -o "$ORIG_BUILD/libefence_original.so" -shared \
	"$ORIG_BUILD/efence.os" "$ORIG_BUILD/print.os" "$ORIG_BUILD/page.os" -lpthread || exit 1

# ---------------------------------------------------------------------------
# Step 3: run the sweep. One row per allocator under test; each row runs
# the harness N times and counts how many runs exited with a SIGSEGV
# (exit code 139), which is the only way any of these guard-page builds
# reports a caught bug (there is no separate "bug found" message to grep
# for in the baselines — the plain and original builds just crash).
# ---------------------------------------------------------------------------
run_sweep() {
	local label="$1"
	local preload="$2"
	local logprefix="$3"
	local caught=0
	local crashed_other=0

	for i in $(seq 1 "$N"); do
		local logfile="$LOG_DIR/${logprefix}_run_${i}.log"
		if [ -n "$preload" ]; then
			timeout "$TIMEOUT_SECS" env EF_PROTECT_FREE=1 EF_DISABLE_BANNER=1 \
				LD_PRELOAD="$preload" "$HARNESS" >"$logfile" 2>&1
		else
			timeout "$TIMEOUT_SECS" "$HARNESS" >"$logfile" 2>&1
		fi
		local code=$?
		if [ "$code" = "139" ]; then
			caught=$((caught + 1))
		elif [ "$code" != "0" ]; then
			crashed_other=$((crashed_other + 1))
		fi
	done

	echo "$label,$caught,$crashed_other,$N"
}

echo "== running N=$N sweep per allocator (this takes a while) =="
RESULTS_FILE="$OUT_DIR/results.csv"
echo "label,caught,other_exit,total" > "$RESULTS_FILE"

echo "-- glibc (no EF, sanity check only) --"
run_sweep "glibc (no guard pages)" "" "glibc" >> "$RESULTS_FILE"

echo "-- original unmodified Electric Fence (before) --"
run_sweep "Original EF (unsynchronized lock)" "$ORIG_BUILD/libefence_original.so" "original" >> "$RESULTS_FILE"

echo "-- Mjolnir v1 (locking fix + global counter log), for comparison --"
V1="$OUT_DIR/v1_build"; mkdir -p "$V1"
for f in efence print page; do
	gcc -g -O0 -fPIC -DMJOLNIR_TIMESTAMP -I"$SCRIPT_DIR/mjolnir_v1_src" -c "$SCRIPT_DIR/mjolnir_v1_src/$f.c" -o "$V1/$f.os" || exit 1
done
gcc -shared -o "$V1/libv1.so" "$V1"/*.os -lpthread || exit 1
run_sweep "Mjolnir v1 (global counter log)" "$V1/libv1.so" "mjolnir_v1" >> "$RESULTS_FILE"

echo "-- Mjolnir v2, locking fix + 128 byte slots, no report layer --"
run_sweep "Mjolnir v2 plain (locking fix + slots)" "$REPO_ROOT/src/libefence.so" "mjolnir_plain" >> "$RESULTS_FILE"

echo "-- Mjolnir, locking fix + event log + classifier + report layer (after) --"
run_sweep "Mjolnir v2 timestamp (slots + rdtsc ring log + PC report)" "$REPO_ROOT/src/libefence_ts.so" "mjolnir_ts" >> "$RESULTS_FILE"

cat "$RESULTS_FILE"

echo
echo "== raw per-run logs saved under $LOG_DIR =="
echo "== generating the readable report =="
python3 "$SCRIPT_DIR/make_report.py" "$RESULTS_FILE" "$LOG_DIR" "$OUT_DIR/REPORT.md"

echo
echo "Done. See:"
echo "  $OUT_DIR/REPORT.md       (human-readable before/after report)"
echo "  $RESULTS_FILE            (raw catch counts, csv)"
echo "  $LOG_DIR/                (every individual run's full output)"
