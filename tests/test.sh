#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
passed=0

ok() {
    printf 'PASS: %s\n' "$1"
    passed=$((passed + 1))
}

reject() {
    local label=$1 pattern=$2 file=$3
    if timeout 5 ./dag_scheduler "$file" >"$tmp/log" 2>&1; then
        echo "FAIL: $label accepted"
        exit 1
    fi
    grep -q "$pattern" "$tmp/log"
    if grep -q 'START' "$tmp/log"; then
        echo "FAIL: $label started a process"
        exit 1
    fi
    ok "$label"
}

./dag_scheduler examples/demo.json --check >"$tmp/log"
grep -q 'Graph OK: jobs=7 sources=3 sinks=1 semaphores=1' "$tmp/log"
! grep -q 'START' "$tmp/log"
ok 'check-only mode'

reject cycle 'directed cycle' examples/cycle.json
reject disconnected 'weak component' examples/disconnected.json

printf '%s\n' '{"max_parallel":2,"jobs":[{"id":"A","command":"true","depends_on":["X"]}]}' >"$tmp/bad.json"
reject 'unknown dependency' 'Unknown dependency' "$tmp/bad.json"
printf '%s\n' '{"max_parallel":2,"jobs":[{"id":"A","command":"true"},{"id":"A","command":"true"}]}' >"$tmp/bad.json"
reject 'duplicate job ID' 'Duplicate job' "$tmp/bad.json"
printf '%s\n' '{"max_parallel":2,"jobs":[{"id":"A","command":"true","depends_on":["A"]}]}' >"$tmp/bad.json"
reject 'self-loop' 'directed cycle' "$tmp/bad.json"
printf '%s\n' '{"max_parallel":2,"jobs":[{"id":"A","command":"true","semaphore":"missing"}]}' >"$tmp/bad.json"
reject 'unknown semaphore' 'Unknown semaphore' "$tmp/bad.json"
printf '%s\n' '{"max_parallel":2,"semaphores":{"disk":0},"jobs":[{"id":"A","command":"true"}]}' >"$tmp/bad.json"
reject 'zero semaphore capacity' 'positive integer' "$tmp/bad.json"
printf '%s\n' '{"max_parallel":0,"jobs":[{"id":"A","command":"true"}]}' >"$tmp/bad.json"
reject 'zero global limit' 'positive integer' "$tmp/bad.json"
printf '%s\n' '{"max_parallel":2,"jobs":[]}' >"$tmp/bad.json"
reject 'empty graph' 'jobs array is empty' "$tmp/bad.json"
printf '%s\n' '{"max_parallel":2,"jobs":[{"id":"A","command":"true"},{"id":"B","command":"true","depends_on":["A","A"]}]}' >"$tmp/bad.json"
reject 'duplicate edge' 'Duplicate dependency' "$tmp/bad.json"
printf '%s\n' '{"max_parallel":2,"jobs":[{"id":"A","command":"true"}],}' >"$tmp/bad.json"
reject 'invalid JSON' 'expected a string' "$tmp/bad.json"
printf '%s\n' '{"max_parallel":2,"jobs":[{"id":"A","command":"true","command":"true"}]}' >"$tmp/bad.json"
reject 'duplicate field' 'duplicate job field' "$tmp/bad.json"

cat >"$tmp/parallel.json" <<'JSON'
{
  "jobs": [
    {"id":"end","command":"true","depends_on":["A","B","C","D"]},
    {"id":"A","command":"sleep 0.2","semaphore":"disk"},
    {"id":"B","command":"sleep 0.2","semaphore":"disk"},
    {"id":"C","command":"sleep 0.2","semaphore":"disk"},
    {"id":"D","command":"sleep 0.2"}
  ],
  "semaphores":{"disk":2},
  "max_parallel":3
}
JSON
timeout 10 ./dag_scheduler "$tmp/parallel.json" >"$tmp/log"
grep -q 'SUCCESS jobs=5 peak=3' "$tmp/log"
# Parse actual scheduling events, checking both caps and predecessor order.
awk '
/\] START / {
    id=$5; active++;
    if (id ~ /^[ABC]$/) disk++;
    if (active>3 || disk>2 || (id=="end" && done!=4)) exit 1;
    if (disk>diskpeak) diskpeak=disk;
}
/\] DONE / {
    id=$5; active--;
    if (id ~ /^[ABC]$/) disk--;
    if (id!="end") done++;
}
END {if (done!=4 || active!=0 || disk!=0 || diskpeak!=2) exit 1}
' "$tmp/log"
ok 'global cap, semaphore cap, dependency ordering, nonblocking dispatch'

sed 's/"max_parallel":3/"max_parallel":1/' "$tmp/parallel.json" >"$tmp/serial.json"
timeout 10 ./dag_scheduler "$tmp/serial.json" >"$tmp/log"
grep -q 'SUCCESS jobs=5 peak=1' "$tmp/log"
ok 'serial limit'

sed 's/"disk":2/"disk":1/' "$tmp/parallel.json" >"$tmp/mutex.json"
timeout 10 ./dag_scheduler "$tmp/mutex.json" >"$tmp/log"
awk '/\] START / && $5 ~ /^[ABC]$/ {if (++n>1) exit 1}
     /\] DONE / && $5 ~ /^[ABC]$/ {--n}
     END {if (n!=0) exit 1}' "$tmp/log"
ok 'semaphore capacity 1'

timeout 10 ./dag_scheduler examples/pipeline.json >"$tmp/log"
[[ $(cat results/sum.txt) == 60 && $(cat results/count.txt) == 3 && $(cat results/max.txt) == 30 ]]
ok 'actual file pipeline'

set +e
timeout 5 ./dag_scheduler examples/failure.json >"$tmp/log" 2>&1
rc=$?
set -e
[[ $rc == 1 ]]
grep -q 'FAILED bad: exit code 7' "$tmp/log"
grep -q 'CANCELLED long' "$tmp/log"
grep -q 'CANCELLED independent' "$tmp/log"
grep -q 'SKIPPED finish' "$tmp/log"
! grep -q 'MUST_NOT_PRINT' "$tmp/log"
ok 'fail-fast and cancellation of unrelated running jobs'

cat >"$tmp/signal.json" <<'JSON'
{"max_parallel":1,"jobs":[{"id":"killed","command":"kill -TERM $$"}]}
JSON
set +e
timeout 5 ./dag_scheduler "$tmp/signal.json" >"$tmp/log" 2>&1
rc=$?
set -e
[[ $rc == 1 ]]
grep -q 'FAILED killed: signal 15' "$tmp/log"
ok 'signal termination is a job failure'

cat >"$tmp/group.json" <<JSON
{"max_parallel":2,"jobs":[
  {"id":"bad","command":"sleep 0.4; exit 3"},
  {"id":"worker","command":"sleep 30 & echo \$! > $tmp/descendant.pid; wait"},
  {"id":"end","command":"true","depends_on":["bad","worker"]}
]}
JSON
set +e
timeout 5 ./dag_scheduler "$tmp/group.json" >"$tmp/log" 2>&1
rc=$?
set -e
[[ $rc == 1 ]]
grep -q 'CANCELLED worker' "$tmp/log"
child=$(cat "$tmp/descendant.pid")
for i in {1..100}; do
    state=$(ps -o stat= -p "$child" || true)
    if [[ -z $state || $state == Z* ]]; then
        break
    fi
    sleep 0.02
done
[[ -z $state || $state == Z* ]]
ok 'descendant inside the job process group is terminated'

cat >"$tmp/interrupt.json" <<'JSON'
{"max_parallel":2,"jobs":[{"id":"long","command":"sleep 30"},{"id":"end","command":"echo MUST_NOT_PRINT","depends_on":["long"]}]}
JSON
./dag_scheduler "$tmp/interrupt.json" >"$tmp/log" 2>&1 &
pid=$!
for i in {1..100}; do
    if grep -q 'START.*long' "$tmp/log"; then
        break
    fi
    sleep 0.02
done
kill -TERM "$pid"
set +e
wait "$pid"
rc=$?
set -e
[[ $rc == 1 ]]
grep -q 'CANCELLED long' "$tmp/log"
grep -q 'SKIPPED end' "$tmp/log"
ok 'external SIGTERM'

printf '\n%d tests passed.\n' "$passed"
