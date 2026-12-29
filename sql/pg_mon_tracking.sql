-- Queries that overlap, and queries that end at another nesting level
set pg_mon.log_new_query = false;
create extension pg_mon;
create extension pg_stat_statements;
create table o (i int);
create table n (i int);
insert into o select generate_series(1, 10);
insert into n select generate_series(1, 5);
analyze o;
analyze n;

-- A cursor stays open while another query runs. Each must keep its own tables,
-- and must be found again instead of being added on every run. Before PG18 the
-- query of a cursor has no query id, so only look for tables that are mixed up.
select pg_mon_reset();
begin;
declare c cursor for select i from o;
fetch 1 from c;
select count(*) from n;
close c;
declare c cursor for select i from o;
fetch 1 from c;
select count(*) from n;
close c;
commit;
select seq_scans, actual_rows, (select sum(f) from unnest(hist_time_freq) f) as runs
from pg_mon where 'n'::regclass = any(seq_scans);
select count(*) as mixed_up from pg_mon where cardinality(seq_scans) > 1;
select count(*) = count(distinct queryid) as unique_ids from pg_mon;
select pg_mon_reset();
select count(*) as other_entries from pg_mon where seq_scans is not null;

-- Statements in functions, procedures and DO blocks are not top-level
create procedure nested() language plpgsql as $$
begin
    perform count(*) from n;
end $$;
create function nested_func() returns void language plpgsql as $$
begin
    perform count(*) from n;
end $$;
select pg_mon_reset();
call nested();
select nested_func();
do $$ begin perform count(*) from n; end $$;
select count(*) as nested_entries from pg_mon where seq_scans is not null;
-- also after an error
do $$ begin raise exception 'failed'; end $$;
select count(*) from n;
select seq_scans from pg_mon where seq_scans is not null;

-- A cursor that is opened in a function and closed at commit. This crashed the
-- server when pg_stat_statements tracked nested queries.
create function open_cursor() returns refcursor language plpgsql as $$
declare
    c refcursor := 'cur';
begin
    open c for select i from o;
    return c;
end $$;
set pg_stat_statements.track = 'all';
begin;
select open_cursor();
fetch 2 from cur;
commit;
reset pg_stat_statements.track;

-- An error in an open query must not leave anything behind
begin;
declare c cursor for select 1 / (i - 2) from o;
fetch 1 from c;
fetch 1 from c;
rollback;
select count(*) from n;

-- Only the new query itself is logged, never utility commands
set pg_mon.log_new_query = true;
set client_min_messages = 'log';
create role monrole password 'donotlogme';
drop role monrole;
select i from n where i = 5\; create role monrole password 'donotlogme'\; drop role monrole;
select i from n where i = 5;
reset client_min_messages;
set pg_mon.log_new_query = false;

--Cleanup
drop procedure nested;
drop function nested_func;
drop function open_cursor;
drop table o;
drop table n;
drop extension pg_stat_statements;
drop extension pg_mon;
