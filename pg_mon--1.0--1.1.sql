/* pg_mon--1.0--1.1.sql */

-- complain if script is sourced in psql, rather than via ALTER EXTENSION
\echo Use "ALTER EXTENSION pg_mon UPDATE TO '1.1'" to load this file. \quit

-- Statistics are now kept for each user and database, and counts are bigint
DROP VIEW pg_mon;
DROP FUNCTION pg_mon();

CREATE FUNCTION pg_mon(
    OUT userid oid,
    OUT dbid oid,
    OUT queryid int8,
    OUT total_time float8,
    OUT first_tuple_time float8,
    OUT expected_rows float8,
    OUT actual_rows float8,
    OUT is_parallel_query bool,
    OUT update_query bool,
    OUT seq_scans oid[],
    OUT index_scans oid[],
    OUT bitmap_scans oid[],
    OUT other_scans name,
    OUT nested_loop_join_count int,
    OUT hash_join_count int,
    OUT merge_join_count int,
    OUT hist_time_ubounds int8[],
    OUT hist_time_freq int8[],
    OUT hist_actual_rows_bucket_ubounds int8[],
    OUT hist_actual_rows_freq int8[],
    OUT hist_est_rows_bucket_ubounds int8[],
    OUT hist_est_rows_freq int8[]
)
RETURNS SETOF record
AS 'MODULE_PATHNAME', 'pg_mon_1_1'
LANGUAGE C STRICT VOLATILE;

CREATE VIEW pg_mon AS
  SELECT userid, dbid, queryid, total_time, first_tuple_time, expected_rows,
         actual_rows, is_parallel_query, update_query, seq_scans::regclass[],
         index_scans::regclass[], bitmap_scans::regclass[], other_scans,
         nested_loop_join_count, hash_join_count, merge_join_count,
         hist_time_ubounds, hist_time_freq, hist_actual_rows_bucket_ubounds,
         hist_actual_rows_freq, hist_est_rows_bucket_ubounds, hist_est_rows_freq
  FROM pg_mon();

COMMENT ON COLUMN pg_mon.userid IS 'OID of the user who ran the query';
COMMENT ON COLUMN pg_mon.dbid IS 'OID of the database in which the query ran';
COMMENT ON COLUMN pg_mon.queryid IS 'Query identifier, the same as in pg_stat_statements';
COMMENT ON COLUMN pg_mon.total_time IS 'Execution time of the latest run in milliseconds';
COMMENT ON COLUMN pg_mon.first_tuple_time IS 'Time until the first row of the latest run in milliseconds';
COMMENT ON COLUMN pg_mon.expected_rows IS 'Expected number of rows in the latest run';
COMMENT ON COLUMN pg_mon.actual_rows IS 'Actual number of rows in the latest run';
COMMENT ON COLUMN pg_mon.is_parallel_query IS 'True if query is using any parallel operator';
COMMENT ON COLUMN pg_mon.update_query IS 'True if this is update query';
COMMENT ON COLUMN pg_mon.seq_scans IS 'List of relations using seq scan in the query, null for other databases';
COMMENT ON COLUMN pg_mon.index_scans IS 'List of indexes used in the query, null for other databases';
COMMENT ON COLUMN pg_mon.bitmap_scans IS 'List of bitmap index scans used in the query, null for other databases';
COMMENT ON COLUMN pg_mon.other_scans IS 'Name of any other scan used in the query';
COMMENT ON COLUMN pg_mon.nested_loop_join_count IS 'Count of nested loop joins in the query';
COMMENT ON COLUMN pg_mon.hash_join_count IS 'Count of hash joins in the query';
COMMENT ON COLUMN pg_mon.merge_join_count IS 'Count of merge joins in the query';
COMMENT ON COLUMN pg_mon.hist_time_ubounds IS 'Upper bounds of the histogram buckets for query execution times';
COMMENT ON COLUMN pg_mon.hist_time_freq IS 'Frequency of the respective histogram buckets for query execution times';
COMMENT ON COLUMN pg_mon.hist_actual_rows_bucket_ubounds IS 'Upper bounds of the histogram buckets for the number of actual rows';
COMMENT ON COLUMN pg_mon.hist_actual_rows_freq IS 'Frequency of the respective histogram buckets for number of actual rows in query';
COMMENT ON COLUMN pg_mon.hist_est_rows_bucket_ubounds IS 'Upper bounds of the histogram buckets for the number of estimated rows';
COMMENT ON COLUMN pg_mon.hist_est_rows_freq IS 'Frequency of the respective histogram buckets for number of estimated rows in query';

-- The statistics cover the queries of all users, so do not show them to
-- everyone. pg_monitor is a member of pg_read_all_stats.
REVOKE ALL ON FUNCTION pg_mon() FROM PUBLIC;
REVOKE ALL ON pg_mon FROM PUBLIC;
GRANT EXECUTE ON FUNCTION pg_mon() TO pg_read_all_stats;
GRANT SELECT ON pg_mon TO pg_read_all_stats;

-- Resetting affects everyone too, and is not safe in parallel workers
REVOKE ALL ON FUNCTION pg_mon_reset() FROM PUBLIC;
ALTER FUNCTION pg_mon_reset() PARALLEL UNSAFE;
