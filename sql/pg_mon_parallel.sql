-- Queries that use parallel workers
set pg_mon.log_new_query = false;
create extension pg_mon;

create table p (x int, y int, z text);
insert into p select g % 1000, g, repeat('z', 100) from generate_series(1, 50000) g;
create index p_x on p(x);
analyze p;

set parallel_setup_cost = 0;
set parallel_tuple_cost = 0;
set min_parallel_table_scan_size = 0;
set max_parallel_workers_per_gather = 2;

-- One run must be counted once, however many workers take part
set enable_indexscan = 'off';
set enable_indexonlyscan = 'off';
set enable_bitmapscan = 'off';
explain (costs off) select sum(y) from p;
select pg_mon_reset();
select sum(y) from p;
select sum(y) from p;
select sum(y) from p;
select is_parallel_query, seq_scans, actual_rows,
       (select sum(f) from unnest(hist_time_freq) f) as runs
from pg_mon where 'p'::regclass = any(seq_scans);

-- Parallel bitmap heap scan directly below Gather. On PG18 this corrupted
-- shared memory when the workers were tracked.
set enable_seqscan = 'off';
set enable_bitmapscan = 'on';
set work_mem = '64kB';
explain (costs off) select z from p where x < 300;
select pg_mon_reset();
\o /dev/null
select z from p where x < 300;
select z from p where x < 300;
select z from p where x < 300;
\o
select is_parallel_query, bitmap_scans, actual_rows,
       (select sum(f) from unnest(hist_time_freq) f) as runs
from pg_mon where 'p_x'::regclass = any(bitmap_scans);

--Cleanup
drop table p;
drop extension pg_mon;
