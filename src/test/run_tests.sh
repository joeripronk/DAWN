#!/bin/sh
# Run the self checking test_storage scripts.
# Usage: run_tests.sh [path to test_storage] [log directory]
# Logs go to the log directory, a new temporary directory by default.
TEST_STORAGE=${1:-./test_storage}
LOGDIR=${2:-$(mktemp -d "${TMPDIR:-/tmp}/dawn-tests.XXXXXX")}
DIR=$(dirname "$0")
fail=0

mkdir -p "$LOGDIR" || exit 1

# Self-checking scripts report PASS lines.  Large scale/stress scenarios and
# non-checking fixture scripts are excluded; a new checking script is picked up
# automatically.
for script in "$DIR"/*.script; do
	s=$(basename "$script" .script)
	case "$s" in
		scale_*|probe_stress_*|kick_deep|load_*|old_*|*_auto|faketime|band_6ghz|probe_sort|mac_simple|simple_kick)
			continue
			;;
	esac
	log="$LOGDIR/$s.log"
	checks=0
	if "$TEST_STORAGE" -q --script "$script" > "$log" 2>&1; then
		checks=$(grep -c PASS "$log")
	fi
	if [ "$checks" -gt 0 ] && ! grep -qE "FAIL|ERROR: AddressSanitizer|runtime error:|LeakSanitizer" "$log"; then
		echo "PASS $s ($checks checks)"
	else
		echo "FAIL $s, see $log"
		grep -E "FAIL|ERROR: AddressSanitizer|runtime error:|LeakSanitizer" "$log" | head -10
		fail=1
	fi
done

echo "Logs in $LOGDIR"
exit $fail
