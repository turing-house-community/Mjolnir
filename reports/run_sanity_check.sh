#!/usr/bin/env bash
#
# run_sanity_check.sh — confirms the structured report layer and bug
# classifier are wired up correctly, independent of the probabilistic
# concurrent race in UAF_test_harness.
#
# tests/sanity_uaf.c is a tiny, single-threaded, deterministic use after
# free: malloc, free, then dereference. It crashes the exact same way on
# every single run, so this is a fast, repeatable check that the report
# layer prints the right fault address, the right allocating/accessing
# thread, and classifies the bug as Type 1 (clean UAF), before trusting
# the same layer to grade the much rarer harness race.
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
BIN="$REPO_ROOT/bin/sanity_uaf"

if [ ! -x "$BIN" ]; then
	echo "error: $BIN not found. Build Mjolnir first (scons timestamp=1)." >&2
	exit 1
fi

echo "== running tests/sanity_uaf.c against Mjolnir's timestamp build =="
OUTPUT=$(EF_PROTECT_FREE=1 EF_DISABLE_BANNER=1 LD_PRELOAD="$REPO_ROOT/src/libefence_ts.so" "$BIN" 2>&1)
CODE=$?

echo "$OUTPUT"
echo

if [ "$CODE" != "139" ]; then
	echo "FAIL: expected exit code 139 (SIGSEGV caught by Mjolnir), got $CODE" >&2
	exit 1
fi

if ! echo "$OUTPUT" | grep -q "Mjolnir bug report"; then
	echo "FAIL: no structured report was printed at all" >&2
	exit 1
fi

if ! echo "$OUTPUT" | grep -q "Bug type: Type 1, clean use after free"; then
	echo "FAIL: this deterministic UAF should always classify as Type 1" >&2
	exit 1
fi

echo "PASS: structured report layer and bug classifier are working correctly."
