#!bin/bash

export PGPASSWORD=postgres
export PGDATA=test_cluster
export PGPORT=5440
export PGHOST=/tmp

function cleanup() {
    pg_ctl -w stop -mf
    rm -fr $PGDATA $pwfile
}

cleanup 2> /dev/null

set -e

readonly pwfile=$(tempfile)
echo -n $PGPASSWORD > $pwfile
initdb --pwfile=$pwfile --auth=scram-sha-256

trap cleanup QUIT TERM EXIT

pg_ctl start -w -o "--shared_preload_libraries=pg_mon,pg_stat_statements --pg_mon.max_statements=100 --unix_socket_directories=$PGHOST"

make USE_PGXS=1 installcheck || { cat regression.diffs; exit 1; }

# pg_mon must also work without pg_stat_statements
pg_ctl restart -w -o "--shared_preload_libraries=pg_mon --unix_socket_directories=$PGHOST"

make USE_PGXS=1 installcheck REGRESS=pg_mon_queryid || { cat regression.diffs; exit 1; }


# without preloading, it must report an error and not crash
pg_ctl restart -w -o "--unix_socket_directories=$PGHOST"

make USE_PGXS=1 installcheck REGRESS=pg_mon_noload || { cat regression.diffs; exit 1; }
