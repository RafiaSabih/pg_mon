/* pg_mon--1.0--1.1.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION pg_mon UPDATE TO '1.1'" to load this file. \quit

-- The statistics cover the queries of all users, so do not show them to
-- everyone. pg_monitor is a member of pg_read_all_stats.
REVOKE ALL ON FUNCTION pg_mon() FROM PUBLIC;
REVOKE ALL ON pg_mon FROM PUBLIC;
GRANT EXECUTE ON FUNCTION pg_mon() TO pg_read_all_stats;
GRANT SELECT ON pg_mon TO pg_read_all_stats;

-- Resetting affects everyone too, and is not safe in parallel workers
REVOKE ALL ON FUNCTION pg_mon_reset() FROM PUBLIC;
ALTER FUNCTION pg_mon_reset() PARALLEL UNSAFE;
