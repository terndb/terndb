#!/bin/sh
# Acceptance check for `terndb serve --data <dir>`: a real server killed with SIGKILL
# after an acknowledged commit serves the row on restart; a transaction open at the kill
# is gone after restart; a second server on a directory in use is refused; a server
# stopped with SIGTERM closes cleanly, writing a snapshot generation, and serves its rows
# from it on restart. In disk mode the clean close takes a final checkpoint instead,
# writing no generation, and the restart redoes nothing. A last server is killed while sixteen
# clients commit at once: each commit a client was told of is there after the restart.
#
# Usage: sh tests/acceptance/serve_data_sigkill.sh <terndb binary> [scratch dir] [disk|memory]
# The scratch dir (default, or when empty: a fresh one under $TMPDIR) is removed at exit.
# The mode (default memory) is given at the first start only: the others find it.
# Needs psql on PATH (for the transaction left open at the first kill, and the sixteen clients).

set -eu

bin=${1:?usage: serve_data_sigkill.sh <terndb binary> [scratch dir] [disk|memory]}
mode=${3:-memory}
case $bin in
    /*) ;;
    *) bin=$(pwd)/$bin ;;
esac
scratch=${2:-$(mktemp -d "${TMPDIR:-/tmp}/terndb-acc.XXXXXX")}
mkdir -p "$scratch"
data=$scratch/data
sock=$scratch/s
mkdir -p "$sock"
pg_port=$((50000 + $$ % 10000))
TERNDB_PASSWORD=acceptance
export TERNDB_PASSWORD

srv_pid=
second_pid=
open_pid=

cleanup() {
    for p in $srv_pid $second_pid $open_pid; do
        kill -9 "$p" 2>/dev/null || true
    done
    rm -rf "$scratch"
}
trap cleanup EXIT INT TERM

failures=0
report() {
    echo "step: $1: $2"
    if [ "$2" != ok ]; then
        failures=$((failures + 1))
    fi
}

native() {
    "$bin" -h "$sock/terndb.sock" -c "$1"
}

start_server() {
    log=$scratch/serve-$1.log
    n=$1
    if [ "$n" = 1 ]; then set -- --mode "$mode"; else set --; fi
    "$bin" serve --data "$data" "$@" --socket "$sock/terndb.sock" --pg-port "$pg_port" \
        --pg-socket-dir "$sock" --pg-trust-local >"$log" 2>&1 &
    srv_pid=$!
    tries=0
    while [ $tries -lt 100 ]; do
        if ! kill -0 "$srv_pid" 2>/dev/null; then
            echo "server exited early:"
            cat "$log"
            return 1
        fi
        if native "SELECT 1;" >/dev/null 2>&1; then
            return 0
        fi
        tries=$((tries + 1))
        sleep 0.1
    done
    echo "server not ready after 10 s:"
    cat "$log"
    return 1
}

kill_server() {
    kill -9 "$srv_pid"
    wait "$srv_pid" 2>/dev/null || true
    srv_pid=
}

if start_server 1; then report "1 start serve --data on a new dir" ok
else report "1 start serve --data on a new dir" FAIL; exit 1; fi

out=$(native "CREATE TABLE t (id INT PRIMARY KEY, v TEXT); INSERT INTO t VALUES (1, 'kept');" 2>&1) && ok=yes || ok=no
if [ $ok = yes ]; then report "2 CREATE TABLE + INSERT acknowledged ($(echo "$out" | tr '\n' ' '))" ok
else report "2 CREATE TABLE + INSERT acknowledged: $out" FAIL; exit 1; fi

"$bin" serve --data "$data" --socket "$sock/second.sock" >"$scratch/second.log" 2>&1 &
second_pid=$!
tries=0
while kill -0 "$second_pid" 2>/dev/null && [ $tries -lt 50 ]; do
    tries=$((tries + 1))
    sleep 0.1
done
if kill -0 "$second_pid" 2>/dev/null; then
    report "3 second server on the same dir refused (still running after 5 s)" FAIL
    kill -9 "$second_pid"
    wait "$second_pid" 2>/dev/null || true
else
    if wait "$second_pid"; then code=0; else code=$?; fi
    if [ $code -ne 0 ]; then
        report "3 second server on the same dir refused (exit $code: $(head -n 1 "$scratch/second.log"))" ok
    else
        report "3 second server on the same dir refused (exit 0)" FAIL
    fi
fi
second_pid=

open_out=$scratch/open.out
{
    echo "BEGIN;"
    echo "INSERT INTO t VALUES (2, 'lost');"
    echo "SELECT 'inserted-2';"
    tries=0
    while kill -0 "$srv_pid" 2>/dev/null && [ $tries -lt 300 ]; do
        tries=$((tries + 1))
        sleep 0.1
    done
} | psql -X -h "$sock" -p "$pg_port" -U terndb -d terndb -v ON_ERROR_STOP=1 >"$open_out" 2>&1 &
open_pid=$!
tries=0
while ! grep -q inserted-2 "$open_out" 2>/dev/null && [ $tries -lt 100 ]; do
    tries=$((tries + 1))
    sleep 0.1
done
if grep -q inserted-2 "$open_out"; then report "4 BEGIN + INSERT left open (psql)" ok
else report "4 BEGIN + INSERT left open (psql): $(tr '\n' ' ' <"$open_out")" FAIL; fi

dead=$srv_pid
kill_server
report "5 kill -9 server pid $dead with a transaction open" ok
kill -9 "$open_pid" 2>/dev/null || true
wait "$open_pid" 2>/dev/null || true
open_pid=

if start_server 2; then report "6 restart serve --data on the same dir" ok
else report "6 restart serve --data on the same dir" FAIL; exit 1; fi

got=$(native "SELECT id, v FROM t ORDER BY id;" 2>&1) || true
if echo "$got" | grep -q kept; then report "7 committed row 1 served after SIGKILL" ok
else report "7 committed row 1 served after SIGKILL: $(echo "$got" | tr '\n' ' ')" FAIL; fi
if echo "$got" | grep -q lost; then report "8 uncommitted row 2 gone after SIGKILL: $(echo "$got" | tr '\n' ' ')" FAIL
elif echo "$got" | grep -q kept; then report "8 uncommitted row 2 gone after SIGKILL" ok
else report "8 uncommitted row 2 gone after SIGKILL (no result to check)" FAIL; fi

out=$(native "INSERT INTO t VALUES (3, 'snapshotted');" 2>&1) && ok=yes || ok=no
if [ $ok = yes ]; then report "9 INSERT row 3 acknowledged" ok
else report "9 INSERT row 3 acknowledged: $out" FAIL; fi

stopped=$srv_pid
kill -TERM "$srv_pid"
if wait "$srv_pid"; then code=0; else code=$?; fi
srv_pid=
if [ $code -eq 0 ] && grep -q "shut down" "$scratch/serve-2.log"; then
    report "10 SIGTERM server pid $stopped: clean close (exit 0)" ok
else report "10 SIGTERM server pid $stopped: clean close (exit $code: $(tail -n 2 "$scratch/serve-2.log" | tr '\n' ' '))" FAIL; fi

if grep -q ", $mode mode, " "$scratch/serve-2.log"; then report "10a the restart without --mode found $mode mode" ok
else report "10a the restart without --mode found $mode mode: $(tr '\n' ' ' <"$scratch/serve-2.log")" FAIL; fi

files=$(ls "$data" | tr '\n' ' ')
if [ "$mode" = disk ]; then
    if ls "$data" | grep -q '^data\.[1-9]'; then report "11 clean close on disk wrote no snapshot generation ($files)" FAIL
    else report "11 clean close on disk wrote no snapshot generation ($files)" ok; fi
elif ls "$data" | grep -q '^data\.[1-9]'; then report "11 clean close wrote a snapshot generation ($files)" ok
else report "11 clean close wrote a snapshot generation ($files)" FAIL; fi

if start_server 3; then report "12 restart serve --data after the clean close" ok
else report "12 restart serve --data after the clean close" FAIL; exit 1; fi

if grep -q ", after a clean shutdown, .* 0 redone, 0 rolled back" "$scratch/serve-3.log"; then report "12a the restart redid nothing" ok
else report "12a the restart redid nothing: $(tr '\n' ' ' <"$scratch/serve-3.log")" FAIL; fi

got=$(native "SELECT id, v FROM t ORDER BY id;" 2>&1) || true
if echo "$got" | grep -q kept && echo "$got" | grep -q snapshotted && ! echo "$got" | grep -q lost; then
    report "13 rows 1 and 3 served after the clean close, row 2 still gone" ok
else report "13 rows 1 and 3 served after the clean close: $(echo "$got" | tr '\n' ' ')" FAIL; fi

# Sixteen clients commit one row after another until the server is killed under them. Client c writes
# rows c * 100000 + 1, + 2, and so on, and psql prints one "INSERT 0 1" for each it was told committed.
native "CREATE TABLE many (id INT PRIMARY KEY);" >/dev/null
c=1
while [ $c -le 16 ]; do
    awk -v c=$c 'BEGIN { for (i = 1; i <= 20000; i++) printf "INSERT INTO many VALUES (%d);\n", c * 100000 + i }' >"$scratch/many-$c.sql"
    c=$((c + 1))
done
many_pids=
c=1
while [ $c -le 16 ]; do
    psql -X -h "$sock" -p "$pg_port" -U terndb -d terndb -v ON_ERROR_STOP=1 -f "$scratch/many-$c.sql" >"$scratch/many-$c.out" 2>&1 &
    many_pids="$many_pids $!"
    c=$((c + 1))
done
# Killed once every client has been told of a few commits.
tries=0
ready=0
while [ $ready -lt 16 ] && [ $tries -lt 300 ]; do
    sleep 0.1
    tries=$((tries + 1))
    ready=0
    c=1
    while [ $c -le 16 ]; do
        if [ "$(grep -c '^INSERT 0 1$' "$scratch/many-$c.out")" -ge 5 ]; then ready=$((ready + 1)); fi
        c=$((c + 1))
    done
done
kill_server
for p in $many_pids; do wait "$p" 2>/dev/null || true; done
if [ $ready -eq 16 ]; then report "14 kill -9 under 16 committing clients" ok
else report "14 kill -9 under 16 committing clients (only $ready had commits)" FAIL; fi

if start_server 4; then report "15 restart serve --data after it" ok
else report "15 restart serve --data after it" FAIL; exit 1; fi

psql -X -A -t -h "$sock" -p "$pg_port" -U terndb -d terndb -c "SELECT id FROM many ORDER BY id" >"$scratch/many.ids" 2>&1
told=0
lost=0
c=1
while [ $c -le 16 ]; do
    acked=$(grep -c '^INSERT 0 1$' "$scratch/many-$c.out") || true
    told=$((told + acked))
    # The client's rows told committed are its first ones; at most the next may be there untold.
    missing=$(awk -v c=$c -v n="$acked" '{ has[$1] = 1 } END { m = 0; for (i = 1; i <= n; i++) if (!((c * 100000 + i) in has)) m++; for (i = n + 2; i <= 20000; i++) if ((c * 100000 + i) in has) m++; print m }' "$scratch/many.ids")
    lost=$((lost + missing))
    c=$((c + 1))
done
if [ $lost -eq 0 ] && [ $told -ge 80 ]; then report "16 each of the $told commits told is there, and at most one more a client" ok
else report "16 each of the $told commits told is there, and at most one more a client ($lost wrong)" FAIL; fi

kill_server

if [ $failures -eq 0 ]; then
    echo "serve_data_sigkill: PASS"
    exit 0
fi
echo "serve_data_sigkill: FAIL ($failures)"
exit 1
