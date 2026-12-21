#!/usr/bin/env bash
# Builds gw_tests once per deliberate bug (GW_BUG=1, 2, 3; see risk.hpp and
# session.hpp) and reports which tests fail. Every bug must be caught.
#   1  per-symbol position limit off by one (rejects exactly at the limit)
#   2  kill switch blocks new orders but leaves resting orders in the book
#   3  token bucket refills without moving its clock (over-admits)
# Run from cpp/: tools/gw_bugs.sh
set -u
status=0
for bug in 1 2 3; do
  dir=build-bug$bug
  cmake -B "$dir" -S . -DGW_BUG=$bug -DCMAKE_BUILD_TYPE=Release >/dev/null
  cmake --build "$dir" -j4 --target gw_tests >/dev/null || { echo "bug $bug: build failed"; exit 1; }
  out=$(GW_PROPERTY_STEPS=200000 "./$dir/gw_tests" --gtest_brief=1 2>&1)
  failed=$(grep -E '^\[  FAILED  \] [A-Za-z]+\.[A-Za-z]+' <<<"$out" | sed -E 's/^\[  FAILED  \] ([^ ]+).*/\1/' | sort -u)
  if [ -z "$failed" ]; then
    echo "bug $bug: NOT CAUGHT"
    status=1
  else
    echo "bug $bug: caught by $(wc -l <<<"$failed") test(s):"
    sed 's/^/  /' <<<"$failed"
  fi
done
exit $status
