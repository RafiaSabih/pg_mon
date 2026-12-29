-- All parts of a plan are looked at, and each run is recorded correctly
set pg_mon.log_new_query = false;
set max_parallel_workers_per_gather = 0;
create extension pg_mon;
create table a (i int);
create table b (i int);
insert into a select generate_series(1, 1000);
insert into b select generate_series(1, 10);
create table big (j int, k int, t text);
insert into big select g % 1000, g % 977, repeat('x', 200) from generate_series(1, 20000) g;
create index big_j on big (j);
create index big_k on big (k);
create table part (i int) partition by range (i);
create table part_1 partition of part for values from (0) to (100);
create table part_2 partition of part for values from (100) to (200);
insert into part select generate_series(0, 199);
vacuum analyze a, b, big, part;

-- Partitions
select pg_mon_reset();
select count(*) from part;
select seq_scans from pg_mon where seq_scans is not null;

-- UNION ALL
select pg_mon_reset();
select count(*) from (select i from a union all select i from b) u;
select seq_scans from pg_mon where seq_scans is not null;

-- Subqueries and CTEs that are planned on their own
select pg_mon_reset();
select (select max(i) from b), count(*) from a;
select seq_scans from pg_mon where seq_scans is not null;
select pg_mon_reset();
with c as materialized (select i from b) select count(*) from c;
select seq_scans, other_scans from pg_mon where seq_scans is not null;
select pg_mon_reset();
select count(*) from (select row_number() over () as r from b) s where r < 5;
select seq_scans, other_scans from pg_mon where seq_scans is not null;

-- Bitmap scan that combines two indexes
set enable_seqscan = off;
select pg_mon_reset();
select count(t) from big where j = 5 or k = 7;
select bitmap_scans from pg_mon where bitmap_scans is not null;
reset enable_seqscan;

-- TID range scan
select pg_mon_reset();
select count(*) > 0 as found from big where ctid < '(3,0)';
select other_scans from pg_mon where other_scans <> '';

-- A plain EXPLAIN is not a run, but EXPLAIN ANALYZE is
select pg_mon_reset();
explain (costs off) select i from b;
select count(*) from pg_mon where 'b'::regclass = any(seq_scans);
\o /dev/null
explain analyze select i from b;
\o
select actual_rows, hist_actual_rows_freq from pg_mon where 'b'::regclass = any(seq_scans);

-- The estimate is from the latest run, and each estimate is counted
set plan_cache_mode = force_custom_plan;
prepare q(int) as select i from a where i <= $1;
select pg_mon_reset();
\o /dev/null
execute q(1);
execute q(1000);
\o
select expected_rows, actual_rows, hist_est_rows_freq, hist_actual_rows_freq
from pg_mon where 'a'::regclass = any(seq_scans);
deallocate q;
reset plan_cache_mode;

-- Above the last bucket, each run is counted once and the bound grows
select pg_mon_reset();
\o /dev/null
select i from generate_series(1, 1000001) i;
select i from generate_series(1, 1000003) i;
select i from generate_series(1, 1000002) i;
\o
select hist_actual_rows_bucket_ubounds[20] as last_bound, hist_actual_rows_freq
from pg_mon where actual_rows > 1000000;

-- Without plan information, no estimates are recorded
set pg_mon.plan_info_disable = on;
select pg_mon_reset();
select count(*) from b;
select expected_rows, actual_rows, seq_scans, hist_est_rows_freq, hist_actual_rows_freq
from pg_mon where actual_rows = 1 limit 1;
reset pg_mon.plan_info_disable;

-- Users are counted separately
create role monuser;
grant select on b to monuser;
select pg_mon_reset();
select count(*) from b;
set role monuser;
select count(*) from b;
select count(*) from b;
reset role;
select userid::regrole::text = 'monuser' as is_monuser, 
       dbid = (select oid from pg_database where datname = current_database()) as this_db,
       seq_scans, (select sum(f) from unnest(hist_time_freq) f) as runs
from pg_mon where 'b'::regclass = any(seq_scans) order by 1;

-- Queries of other databases are recorded, but without names. The other
-- database also checks the columns of version 1.0.
select current_database() as db \gset
create database regression_pg_mon_other;
\c regression_pg_mon_other
create extension pg_mon version '1.0';
create table elsewhere (i int);
insert into elsewhere values (1);
select pg_mon_reset();
select count(*) from elsewhere;
select seq_scans, actual_rows, pg_typeof(hist_time_freq) from pg_mon where seq_scans is not null and not update_query;
\c :"db"
select seq_scans, index_scans, bitmap_scans, pg_typeof(hist_time_freq), count(*) > 0 as recorded
from pg_mon where dbid = (select oid from pg_database where datname = 'regression_pg_mon_other')
group by 1, 2, 3, 4;
drop database regression_pg_mon_other;

-- When the table is full, the least used queries go first. test.sh sets
-- pg_mon.max_statements to 100.
show pg_mon.max_statements;
select pg_mon_reset();
\o /dev/null
\set ECHO none
select 'select count(*) from b' from generate_series(1, 20) \gexec
select 'select ' || string_agg('1', ',') from generate_series(1, 200) g, generate_series(1, g) h group by g order by g \gexec
\set ECHO all
\o
select count(*) between 50 and 100 as in_limit from pg_mon;
select (select sum(f) from unnest(hist_time_freq) f) as runs from pg_mon where 'b'::regclass = any(seq_scans);

--Cleanup
revoke all on b from monuser;
drop role monuser;
drop table a, b, big, part;
drop extension pg_mon;
