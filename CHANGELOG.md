# Changelog

## 1.1 (not released yet)

The first release. Earlier code in the repository had version 1.0.

### Before you update from 1.0

- PostgreSQL 15 or later is needed.
- Restart the server after installing, then run `ALTER EXTENSION pg_mon UPDATE;` in
  each database that has the extension. This creates the `pg_mon` view again, so drop
  views that depend on it first.
- The view has new columns `userid` and `dbid`, and the histograms are `bigint[]`.
- Only superusers and members of `pg_read_all_stats` can read the view, and only
  superusers can call `pg_mon_reset()`. Grant privileges to other roles if needed.
- `pg_mon.log_new_query` is off by default.
- Statements inside `DO` blocks and procedures are no longer recorded.

### Added

- Support for PostgreSQL 18 and 19.
- Query identifiers are computed with the default `compute_query_id = auto`, also
  without `pg_stat_statements`.
- Statistics for each user and database.
- Unknown settings that start with `pg_mon.` are rejected.

### Changed

- When `pg_mon.max_statements` is reached, the least used queries are removed. All
  statistics were removed before.
- `expected_rows`, `is_parallel_query`, `update_query` and `other_scans` describe the
  latest run instead of the first one.

### Fixed

- Server crash in `pg_mon_reset()` when pg_mon was not preloaded.
- Server crash when a cursor opened in a function was closed, with
  `pg_stat_statements.track = all`.
- Queries that overlapped were stored with each other's plan. In the end all queries
  could fail with `out of shared memory`.
- Passwords in `CREATE ROLE` and other utility commands were written to the server log.
- Parallel workers were counted as extra runs. On PostgreSQL 18 they could corrupt
  shared memory.
- Tables, indexes and joins were missing for partitioned tables, `UNION ALL`,
  subqueries, CTEs, combined bitmap scans and TID range scans.
- A plain `EXPLAIN` was counted as a run.
- A run above the last histogram bound was counted twice.
- Tables of other databases were shown as numbers or with wrong names.
