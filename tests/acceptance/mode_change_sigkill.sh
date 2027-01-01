#!/bin/sh
# Acceptance check for a change of mode by `terndb serve --data <dir> --mode <mode>`: real
# servers killed with SIGKILL, in the other mode every time. Each round adds acknowledged rows
# and a transaction that is rolled back, kills the server, then starts one in the other mode
# and kills that at a time after its start that differs from round to round, so that some die
# before, in and after the change. The next start, in the mode the round was for, must serve
# every acknowledged row and no other. At the end the directory is taken to each mode once
# more with a SIGTERM between, and must hold the same rows.
#
# Usage: sh tests/acceptance/mode_change_sigkill.sh <terndb binary> [rounds]

set -eu

bin=${1:?usage: mode_change_sigkill.sh <terndb binary> [rounds]}
rounds=${2:-16}
case $bin in
    /*) ;;
    *) bin=$(pwd)/$bin ;;
esac
scratch=$(mktemp -d "${TMPDIR:-/tmp}/terndb-change.XXXXXX")
data=$scratch/data
sock=$scratch/s.sock
log=$scratch/serve.log
TERNDB_PASSWORD=acceptance
export TERNDB_PASSWORD
srv_pid=

cleanup() {
    if [ -n "$srv_pid" ]; then kill -9 "$srv_pid" 2>/dev/null || true; fi
    rm -rf "$scratch"
}
trap cleanup EXIT INT TERM

fail() {
    echo "step: $1: FAIL: $2"
    echo "mode_change_sigkill: FAIL"
    exit 1
}

native() {
    "$bin" -h "$sock" -c "$1"
}

launch() {
    "$bin" serve --data "$data" --mode "$1" --memory-limit 1048576 --socket "$sock" >"$log" 2>&1 &
    srv_pid=$!
}

start_server() {
    launch "$1"
    tries=0
    while ! native "SELECT 1;" >/dev/null 2>&1; do
        if ! kill -0 "$srv_pid" 2>/dev/null || [ $tries -ge 200 ]; then
            fail "$2" "no server: $(tr '\n' ' ' <"$log")"
        fi
        tries=$((tries + 1))
        sleep 0.1
    done
    grep -q ", $1 mode, " "$log" || fail "$2" "not in $1 mode: $(tr '\n' ' ' <"$log")"
}

kill_server() {
    kill -9 "$srv_pid" 2>/dev/null || true
    wait "$srv_pid" 2>/dev/null || true
    srv_pid=
}

# The rows must be ids 1 to $1, each with its own value and its big one.
check_rows() {
    got=$(native "SELECT 'n=' || CAST(count(*) AS TEXT), 's=' || CAST(sum(id) AS TEXT), 'b=' || CAST(sum(length(v)) AS TEXT) FROM t;" 2>&1) || fail "$2" "$got"
    sum=$(($1 * ($1 + 1) / 2))
    for want in "n=$1" "s=$sum" "b=$(($1 * 5000))"; do
        echo "$got" | grep -q -w "$want" || fail "$2" "no $want in: $(echo "$got" | tr '\n' ' ')"
    done
}

big=$(printf '%05000d' 0)
start_server memory "the first start"
native "CREATE TABLE t (id INT PRIMARY KEY, v TEXT); CREATE INDEX t_id ON t (id, v) WHERE id < 0;" >/dev/null || fail "the table" "not made"

rows=0
mode=memory
changes=0
round=1
while [ "$round" -le "$rounds" ]; do
    step="round $round"
    n=0
    while [ $n -lt 10 ]; do
        n=$((n + 1))
        rows=$((rows + 1))
        native "INSERT INTO t VALUES ($rows, '$big');" >/dev/null || fail "$step" "row $rows refused"
    done
    native "BEGIN; INSERT INTO t VALUES (100000, 'lost'); DELETE FROM t WHERE id = 1; ROLLBACK;" >/dev/null || fail "$step" "the rolled back transaction"
    kill_server

    if [ $mode = memory ]; then mode=disk; else mode=memory; fi
    launch $mode
    if [ $((round % 4)) -eq 0 ]; then
        # As soon as it says the mode is changed.
        tries=0
        while ! grep -q "changed from" "$log" && [ $tries -lt 200 ]; do
            tries=$((tries + 1))
            sleep 0.05
        done
    else
        # 0 to 0.75 s after the start, in 50 ms steps.
        sleep "$(printf '0.%02d' $(((round * 7 % 16) * 5)))"
    fi
    kill_server
    start_server $mode "$step"
    if grep -q "changed from" "$log"; then changes=$((changes + 1)); fi
    check_rows $rows "$step"
    echo "step: $step: $rows rows in $mode mode after two SIGKILLs: ok"
    round=$((round + 1))
done

for mode in disk memory disk; do
    kill -TERM "$srv_pid"
    if wait "$srv_pid"; then code=0; else code=$?; fi
    srv_pid=
    [ $code -eq 0 ] || fail "SIGTERM" "exit $code"
    start_server $mode "after SIGTERM, $mode"
    check_rows $rows "after SIGTERM, $mode"
    echo "step: $mode mode after a SIGTERM: ok"
done
kill_server

[ $changes -ge 1 ] || fail "the kills" "every one came after the change"
[ $changes -lt "$rounds" ] || fail "the kills" "every one came before the change"
echo "step: $changes of $rounds kills came before the change was made: ok"
echo "mode_change_sigkill: PASS"
