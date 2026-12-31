#!/bin/bash
#
# Run the regression tests on temporary servers with different settings.
# pg_mon must be installed, and pg_ctl, initdb and pg_config in the PATH.

export PGPASSWORD=postgres
export PGDATA=test_cluster
export PGPORT=5440
export PGHOST=/tmp

readonly log=test_server.log

function cleanup() {
    pg_ctl -w stop -mf
    rm -fr $PGDATA $pwfile
}

# (re)start the server with these options, and run these tests
function run_tests() {
    pg_ctl restart -w -l $log -o "--unix_socket_directories=$PGHOST $1"
    make USE_PGXS=1 installcheck "${@:2}" || { cat regression.diffs; exit 1; }
}

cleanup 2> /dev/null
rm -f $log

set -e

readonly pwfile=$(mktemp)
echo -n $PGPASSWORD > $pwfile
initdb --pwfile=$pwfile --auth=scram-sha-256

trap cleanup QUIT TERM EXIT

run_tests "--shared_preload_libraries=pg_mon,pg_stat_statements --pg_mon.max_statements=100"

# pg_mon must also work without pg_stat_statements
run_tests "--shared_preload_libraries=pg_mon" REGRESS=pg_mon_queryid

# without preloading, it must report an error and not crash
run_tests "" REGRESS=pg_mon_noload

# a crash of a parallel worker or another process may not fail a test
if grep -E 'PANIC|TRAP|was terminated by signal' $log; then
    exit 1
fi
