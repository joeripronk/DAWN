#!/bin/sh
# Run the self-checking test_storage scripts.
# Usage: run_tests.sh [path to test_storage] [log directory] [--all]
#   --all  also run the non-checking fixture / scale / stress scripts
# Logs go to the log directory, a new temporary directory by default.
set -u

TEST_STORAGE=./test_storage
LOGDIR=
ALL=0
pos=0
for arg in "$@"; do
    case "$arg" in
        --all) ALL=1 ;;
        *)
            # Positional: first is the binary, second is the log directory.
            pos=$((pos + 1))
            case "$pos" in
                1) TEST_STORAGE=$arg ;;
                2) LOGDIR=$arg ;;
            esac
            ;;
    esac
done
[ -n "$LOGDIR" ] || LOGDIR=$(mktemp -d "${TMPDIR:-/tmp}/dawn-tests.XXXXXX")

DIR=$(dirname "$0")
fail=0
ran=0
checks_total=0

if [ ! -x "$TEST_STORAGE" ]; then
    echo "test_storage not found or not executable: $TEST_STORAGE" >&2
    echo "build it first, e.g. cmake --build build-sdk --target test_storage" >&2
    exit 1
fi

mkdir -p "$LOGDIR" || exit 1

# Self-checking scripts report PASS lines.  Large scale/stress scenarios and
# non-checking fixture scripts are excluded unless --all is given; a new
# checking script is picked up automatically.
for script in "$DIR"/*.script; do
	s=$(basename "$script" .script)
	if [ "$ALL" -eq 0 ]; then
	    case "$s" in
	        scale_*|probe_stress_*|kick_deep|load_*|old_*|*_auto|faketime|band_6ghz|probe_sort|mac_simple|simple_kick)
	            continue
	            ;;
	    esac
	fi
	log="$LOGDIR/$s.log"
	checks=0
	if "$TEST_STORAGE" -q --script "$script" > "$log" 2>&1; then
		checks=$(grep -c PASS "$log")
	else
		checks=0
	fi
	ran=$((ran + 1))
	checks_total=$((checks_total + checks))
	if [ "$checks" -gt 0 ] && ! grep -qE "FAIL|ERROR: AddressSanitizer|runtime error:|LeakSanitizer" "$log"; then
		echo "PASS $s ($checks checks)"
	else
		echo "FAIL $s, see $log"
		grep -E "FAIL|ERROR: AddressSanitizer|runtime error:|LeakSanitizer" "$log" | head -10
		fail=1
	fi
done

echo "Ran $ran scripts, $checks_total checks; logs in $LOGDIR"
exit $fail
