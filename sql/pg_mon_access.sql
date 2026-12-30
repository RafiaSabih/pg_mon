-- Who may read and reset the statistics, also after an update from 1.0
create extension pg_mon version '1.0';
alter extension pg_mon update;
select extversion from pg_extension where extname = 'pg_mon';

create role monuser;
create role monreader in role pg_monitor;

set role monuser;
select count(*) >= 0 as ok from pg_mon;
select count(*) >= 0 as ok from pg_mon();
select pg_mon_reset();
reset role;

set role monreader;
select count(*) >= 0 as ok from pg_mon;
select pg_mon_reset();
reset role;

--Cleanup
drop extension pg_mon;
drop role monuser;
drop role monreader;
