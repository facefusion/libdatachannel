#!/usr/bin/env bash
#
# Builds the library and tests with coverage instrumentation, runs them and
# reports line and branch coverage of src/.
#
#   test/unit/tools/coverage.sh [build dir] [--integration] [-- unit test filters...]
#
# Needs gcovr (pip install gcovr). Set SANITIZE=address,undefined to also run
# the tests under the sanitizers. The HTML report lands in <build dir>/coverage/.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
BUILD="${1:-$ROOT/build-coverage}"
shift || true

INTEGRATION=0
FILTERS=()
while [ $# -gt 0 ]; do
	case "$1" in
		--integration) INTEGRATION=1 ;;
		--) shift; FILTERS=("$@"); break ;;
		*) FILTERS+=("$1") ;;
	esac
	shift
done

cmake -S "$ROOT" -B "$BUILD" -DCMAKE_BUILD_TYPE=Debug -DCODE_COVERAGE=ON -DNO_EXAMPLES=ON \
	-DSANITIZE="${SANITIZE:-}" > "$BUILD.configure.log"
TARGETS=(datachannel-unit-tests)
[ "$INTEGRATION" = 1 ] && TARGETS+=(datachannel-tests)
cmake --build "$BUILD" --target "${TARGETS[@]}" -j"$(nproc)" > "$BUILD.build.log"

find "$BUILD" -name '*.gcda' -delete
(cd "$BUILD" && ./unit-tests "${FILTERS[@]+"${FILTERS[@]}"}") || echo "unit tests failed"
if [ "$INTEGRATION" = 1 ]; then
	(cd "$BUILD" && ./tests) || echo "integration tests failed"
fi

mkdir -p "$BUILD/coverage"
gcovr --root "$ROOT" --object-directory "$BUILD" \
	--filter "$ROOT/src/" \
	--gcov-ignore-parse-errors=negative_hits.warn_once_per_file \
	--merge-mode-functions=separate \
	--exclude-unreachable-branches --exclude-throw-branches \
	--txt "$BUILD/coverage/summary.txt" \
	--html-details "$BUILD/coverage/index.html" \
	--json-summary "$BUILD/coverage/summary.json" \
	--print-summary
