#!/bin/sh
# Acceptance check for `terndb serve --mode disk|memory`: what the command line refuses and
# how it exits, the mode a directory is made in, the mode a restart without the option finds,
# the change of a directory to the other mode and back, and the refusals of the settings only
# memory mode takes, each of which leaves the directory as it was.
#
# Usage: sh tests/acceptance/serve_mode.sh <terndb binary>

set -eu

bin=${1:?usage: serve_mode.sh <terndb binary>}
case $bin in
    /*) ;;
    *) bin=$(pwd)/$bin ;;
esac
scratch=$(mktemp -d "${TMPDIR:-/tmp}/terndb-mode.XXXXXX")
sock=$scratch/s.sock
TERNDB_PASSWORD=acceptance
export TERNDB_PASSWORD
srv_pid=

cleanup() {
    if [ -n "$srv_pid" ]; then
        kill -9 "$srv_pid" 2>/dev/null || true
    fi
    rm -rf "$scratch"
}
trap cleanup EXIT INT TERM

failures=0
ok() {
    echo "step: $1: ok"
}
bad() {
    echo "step: $1: FAIL: $2"
    failures=$((failures + 1))
}

# Runs `serve` with the arguments after $3, which must be refused: exit $2, and $3 in the output.
# A server that starts after all is killed after 5 s.
refused() {
    step=$1
    want=$2
    text=$3
    shift 3
    "$bin" serve --socket "$sock" "$@" >"$scratch/out" 2>&1 &
    srv_pid=$!
    tries=0
    while kill -0 "$srv_pid" 2>/dev/null && [ $tries -lt 50 ]; do
        tries=$((tries + 1))
        sleep 0.1
    done
    if kill -0 "$srv_pid" 2>/dev/null; then
        kill -9 "$srv_pid"
        wait "$srv_pid" 2>/dev/null || true
        srv_pid=
        bad "$step" "still running after 5 s"
        return
    fi
    if wait "$srv_pid"; then code=0; else code=$?; fi
    srv_pid=
    if [ "$code" -eq "$want" ] && grep -q -e "$text" "$scratch/out"; then
        ok "$step ($(head -n 1 "$scratch/out"))"
    else
        bad "$step" "exit $code: $(tr '\n' ' ' <"$scratch/out")"
    fi
}

# Serves with the arguments after $2, waits for the startup line, which must be written while the
# server runs and hold $2, and stops with SIGTERM, which must exit 0.
served() {
    step=$1
    text=$2
    shift 2
    # The output of the step before has a startup line too: read before this server's shell has emptied
    # the file, it would have the SIGTERM sent to that shell, which loses it.
    rm -f "$scratch/out"
    "$bin" serve --socket "$sock" "$@" >"$scratch/out" 2>&1 &
    srv_pid=$!
    tries=0
    while kill -0 "$srv_pid" 2>/dev/null && [ $tries -lt 100 ] && ! grep -q "database directory" "$scratch/out" 2>/dev/null; do
        tries=$((tries + 1))
        sleep 0.1
    done
    kill -TERM "$srv_pid" 2>/dev/null || true
    if wait "$srv_pid"; then code=0; else code=$?; fi
    srv_pid=
    if [ $tries -ge 100 ]; then
        bad "$step" "no startup line after 10 s"
    elif [ "$code" -eq 0 ] && grep -q "$text" "$scratch/out"; then
        ok "$step ($(grep "database directory" "$scratch/out"))"
    else
        bad "$step" "exit $code: $(tr '\n' ' ' <"$scratch/out")"
    fi
}

disk=$scratch/disk
memory=$scratch/memory
none=$scratch/none

refused "a word that is no mode" 2 "takes disk or memory: ram" --data "$none" --mode ram
refused "an empty mode" 2 "takes disk or memory" --data "$none" --mode=
refused "a mode in capitals" 2 "takes disk or memory: DISK" --data "$none" --mode DISK
refused "no value" 2 "--mode requires a value" --data "$none" --mode
refused "the option twice" 2 "more than once" --data "$none" --mode disk --mode memory
refused "the same mode twice" 2 "more than once" --data "$none" --mode disk --mode disk
refused "disk without --data" 2 "--mode needs --data" --mode disk
refused "memory without --data" 2 "--mode needs --data" --mode memory
refused "a durability for a new directory on disk" 1 "C1002" --data "$none" --mode disk --durability snapshot
refused "log named for a new directory on disk" 1 "C1002" --data "$none" --mode disk --durability log
refused "a snapshot interval for a new directory on disk" 1 "C1002" --data "$none" --mode disk --snapshot-interval 5
refused "a durability for a new directory without the option" 1 "C1002.*--mode memory" --data "$none" --durability snapshot
refused "log named for a new directory without the option" 1 "C1002.*--mode memory" --data "$none" --durability log
refused "a snapshot interval for a new directory without the option" 1 "C1002.*--mode memory" --data "$none" --snapshot-interval 5
refused "a memory limit without --data" 2 "--memory-limit needs --data" --memory-limit 1048576
refused "a memory limit that is no number" 2 "--memory-limit takes a whole number of octets" --data "$none" --memory-limit 1MiB
refused "a memory limit below zero" 2 "--memory-limit takes a whole number of octets" --data "$none" --memory-limit=-1
if [ -e "$none" ]; then bad "a refused start makes no directory" "$none is there"; else ok "a refused start makes no directory"; fi

if "$bin" serve --help >"$scratch/help" 2>&1 && grep -q -e "--mode <disk|memory>" "$scratch/help" && tr -s ' \n' '  ' <"$scratch/help" | grep -q "at most --memory-limit of them in memory at once"; then
    ok "the help names the option and what disk mode keeps in memory"
else
    bad "the help names the option and what disk mode keeps in memory" "$(tr '\n' ' ' <"$scratch/help")"
fi

if tr -s ' \n' '  ' <"$scratch/help" | grep -q "the mode an existing directory has, disk for a new one"; then
    ok "the help names the mode of a new directory"
else
    bad "the help names the mode of a new directory" "$(tr '\n' ' ' <"$scratch/help")"
fi

served "a new directory on disk" "disk mode, created" --data "$disk" --mode disk
served "found on disk without the option" "disk mode, after a clean shutdown" --data "$disk"
served "on disk with the option" "disk mode, after a clean shutdown" --data "$disk" --mode disk
served "on disk with a memory limit" "disk mode, after a clean shutdown" --data "$disk" --memory-limit 1048576
served "a new directory without the option" "disk mode, created" --data "$scratch/default"
served "the default found without the option" "disk mode, after a clean shutdown" --data "$scratch/default"
served "a new directory in memory mode" "memory mode, created" --data "$memory" --mode memory --durability log --snapshot-interval 60000
served "found in memory mode without the option" "memory mode, after a clean shutdown" --data "$memory"
served "in memory mode with its settings and without the option" "memory mode, after a clean shutdown" --data "$memory" --durability log --snapshot-interval 60000
served "in memory mode with the option" "memory mode, after a clean shutdown" --data "$memory" --mode memory

before=$(cksum <"$disk/CONTROL")
refused "a durability for a directory found on disk" 1 "C1002" --data "$disk" --durability snapshot
refused "a snapshot interval for a directory found on disk" 1 "C1002" --data "$disk" --snapshot-interval 0
if [ "$before" = "$(cksum <"$disk/CONTROL")" ]; then ok "the refusals wrote nothing"; else bad "the refusals wrote nothing" "CONTROL changed"; fi
before=$(cksum <"$memory/CONTROL")
refused "a durability with the change to disk" 1 "C1002" --data "$memory" --mode disk --durability log
if [ "$before" = "$(cksum <"$memory/CONTROL")" ]; then ok "the refusal wrote nothing"; else bad "the refusal wrote nothing" "CONTROL changed"; fi

served "a directory on disk changed to memory mode" "memory mode, changed from disk mode, after a clean shutdown" --data "$disk" --mode memory --durability snapshot
served "found in memory mode after the change" "memory mode, after a clean shutdown" --data "$disk"
served "a directory in memory mode changed to disk" "disk mode, changed from memory mode, after a clean shutdown" --data "$memory" --mode disk --memory-limit 1048576
served "found on disk after the change" "disk mode, after a clean shutdown" --data "$memory"
served "changed back to memory mode" "memory mode, changed from disk mode, after a clean shutdown" --data "$memory" --mode memory

if [ $failures -eq 0 ]; then
    echo "serve_mode: PASS"
    exit 0
fi
echo "serve_mode: FAIL ($failures)"
exit 1
