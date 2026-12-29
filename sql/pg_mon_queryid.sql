-- Queries are tracked with the default compute_query_id. test.sh runs this
-- test with and without pg_stat_statements loaded.
set pg_mon.log_new_query = false;
create extension pg_mon;
create table q (i int);
insert into q select generate_series(1, 10);

show compute_query_id;
select pg_mon_reset();
select count(*) from q;
select count(*) from q;
select queryid <> 0 as has_queryid, seq_scans, actual_rows,
       (select sum(f) from unnest(hist_time_freq) f) as runs
from pg_mon where 'q'::regclass = any(seq_scans);

-- Turning query ids off still disables tracking
set compute_query_id = 'off';
select pg_mon_reset();
select count(*) from q;
select count(*) from pg_mon;
reset compute_query_id;

--Cleanup
drop table q;
drop extension pg_mon;
