-- pg_mon and pg_stat_statements use the same query id
set pg_mon.log_new_query = false;
create extension pg_mon;
create extension pg_stat_statements;
create table s (i int);
insert into s select generate_series(1, 10);

show compute_query_id;
select pg_mon_reset();
select pg_stat_statements_reset() IS NOT NULL AS t;
select count(*) from s;
select count(*) from s;
select p.query, p.calls,
       (select sum(f) from unnest(m.hist_time_freq) f) as pg_mon_runs
from pg_mon m join pg_stat_statements p using (queryid)
where 's'::regclass = any(m.seq_scans);

-- Resetting one does not clear the other
select pg_mon_reset();
select count(*) from pg_stat_statements where query = 'select count(*) from s';
select count(*) from s;
select pg_stat_statements_reset() IS NOT NULL AS t;
select count(*) from pg_mon where 's'::regclass = any(seq_scans);

--Cleanup
drop table s;
drop extension pg_stat_statements;
drop extension pg_mon;
