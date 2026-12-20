#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir -p results
out=results/benchmark.csv
printf 'max_parallel,semaphore_capacity,trial,elapsed_seconds,peak\n' >"$out"
for pair in '1 4' '2 4' '4 4' '4 2' '4 1'; do
    read -r limit capacity <<<"$pair"
    cat >"$tmp/bench.json" <<JSON
{
  "max_parallel": $limit,
  "semaphores": {"disk": $capacity},
  "jobs": [
    {"id":"prepare","command":"sleep 0.1"},
    {"id":"A","command":"sleep 0.4","depends_on":["prepare"],"semaphore":"disk"},
    {"id":"B","command":"sleep 0.4","depends_on":["prepare"],"semaphore":"disk"},
    {"id":"C","command":"sleep 0.4","depends_on":["prepare"],"semaphore":"disk"},
    {"id":"D","command":"sleep 0.4","depends_on":["prepare"],"semaphore":"disk"},
    {"id":"finish","command":"sleep 0.1","depends_on":["A","B","C","D"]}
  ]
}
JSON
    for trial in 1 2 3; do
        timeout 10 ./dag_scheduler "$tmp/bench.json" >"$tmp/log"
        read -r elapsed peak < <(awk '/^SUCCESS/ {
            split($3,p,"="); split($4,t,"="); print t[2], p[2]
        }' "$tmp/log")
        printf '%s,%s,%s,%s,%s\n' "$limit" "$capacity" "$trial" "$elapsed" "$peak" | tee -a "$out"
    done
done
printf 'Saved %s\n' "$out"
