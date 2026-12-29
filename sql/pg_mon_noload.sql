-- Without shared_preload_libraries, pg_mon must fail with a clear error. test.sh
-- runs this test on a server that does not load pg_mon.
create extension pg_mon;
select count(*) from pg_mon;
select pg_mon_reset();
select 1 as still_connected;
drop extension pg_mon;
