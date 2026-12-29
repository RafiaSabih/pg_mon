# pg_mon

pg_mon is a PostgreSQL extension that shows how your queries behave over time,
not just how they behave on average.

For every distinct query it keeps, in shared memory:

- a **histogram of execution times**, so occasional slow runs are not hidden by an average
- **histograms of actual and estimated row counts**, so you can spot poor planner estimates
- **plan facts**: which tables were scanned sequentially, which indexes were used, how many joins of each type, and whether the plan was parallel

You read all of it from one view, `pg_mon`, with plain SQL.

## When it helps

| Question | Where to look |
|---|---|
| This query is usually fast. How often is it slow? | `hist_time_ubounds`, `hist_time_freq` |
| Which queries read a large table without an index? | `seq_scans` |
| Is this index used, and by which queries? | `index_scans`, `bitmap_scans` |
| Did a query switch from an index to a sequential scan? | `seq_scans` and `index_scans` both filled |
| Does the planner misjudge the number of rows? | `expected_rows`, `actual_rows` and their histograms |

### pg_mon and pg_stat_statements

They work well together. `pg_stat_statements` gives you the query text, call
counts and totals. pg_mon adds the distribution of run times and the plan facts.
Both use the same `queryid`, so you can join them. pg_mon does not store query
text itself. It also works without `pg_stat_statements`.

## Requirements

- PostgreSQL 15, 16, 17, 18 or 19
- Permission to change `shared_preload_libraries` and restart the server

## Installation

1. Build and install. You need the PostgreSQL server development files, for
   example `postgresql-server-dev-17` on Debian and Ubuntu.

   ```sh
   git clone https://github.com/RafiaSabih/pg_mon.git
   cd pg_mon
   make
   sudo make install
   ```

   If you have several PostgreSQL versions, choose one with `PG_CONFIG`, for both
   commands:

   ```sh
   make PG_CONFIG=/usr/lib/postgresql/17/bin/pg_config
   sudo make PG_CONFIG=/usr/lib/postgresql/17/bin/pg_config install
   ```

2. Load it in `postgresql.conf`. Most users will want `pg_stat_statements` too:

   ```
   shared_preload_libraries = 'pg_mon, pg_stat_statements'
   pg_mon.log_new_query = off
   ```

   Read [Logging and passwords](#logging-and-passwords) before you leave
   `pg_mon.log_new_query` on, which is the default.

3. Restart PostgreSQL. A reload is not enough.

4. Create the extensions in the database you want to query them from:

   ```sql
   CREATE EXTENSION pg_mon;
   CREATE EXTENSION pg_stat_statements;
   ```

Always do step 3 before step 4. pg_mon only works when it is preloaded.

pg_mon needs query identifiers. It asks PostgreSQL to compute them, so the
default `compute_query_id = auto` works. With `compute_query_id = off`, nothing is
recorded.

## Quick start

Run a query a few times, then look at the view. This example joins two tables,
`orders` (500,000 rows) and `customers` (10,000 rows):

```sql
SELECT c.country, sum(o.amount)
FROM orders o JOIN customers c ON c.id = o.customer_id
GROUP BY c.country;

\x on
SELECT * FROM pg_mon WHERE 'customers'::regclass = ANY (seq_scans);
```

```
queryid                         | -786065869952848468
total_time                      | 85.872355
first_tuple_time                | 85.861075
expected_rows                   | 4
actual_rows                     | 4
is_parallel_query               | f
update_query                    | f
seq_scans                       | {orders,customers}
index_scans                     |
bitmap_scans                    |
other_scans                     |
nested_loop_join_count          | 0
hash_join_count                 | 1
merge_join_count                | 0
hist_time_ubounds               | {1,5,10,15,20,25,30,40,50,60,70,80,90}
hist_time_freq                  | {0,0,0,0,0,0,0,0,0,0,0,0,2}
hist_actual_rows_bucket_ubounds | {1,5}
hist_actual_rows_freq           | {0,2}
hist_est_rows_bucket_ubounds    | {1,5}
hist_est_rows_freq              | {0,2}
```

The query ran twice, and both runs took between 80 and 90 ms. It read both tables
with sequential scans and combined them with one hash join.

### How to read a histogram

A histogram is a pair of arrays. The first holds the upper bound of each bucket
and the second holds the number of runs in that bucket. A bucket starts where the
previous one ends. Empty buckets after the last used one are left out.

```
hist_time_ubounds | {1,5,10}
hist_time_freq    | {7,2,1}
```

Here 7 runs took up to 1 ms, 2 took more than 1 and up to 5 ms, and 1 took more
than 5 and up to 10 ms.

## Examples

The examples join `pg_stat_statements` to show the query text. That view has one
row per user and database, so on a server with several of them you may want to
filter on `dbid` and `userid` as well.

### See each query with its plan facts

```sql
SELECT left(s.query, 60) AS query, s.calls,
       round(m.total_time::numeric, 2) AS last_ms,
       m.seq_scans, m.index_scans, m.bitmap_scans
FROM pg_mon m
JOIN pg_stat_statements s USING (queryid)
WHERE s.dbid = (SELECT oid FROM pg_database WHERE datname = current_database())
  AND coalesce(m.seq_scans, m.index_scans, m.bitmap_scans) IS NOT NULL
ORDER BY m.total_time DESC;
```

```
                            query                             | calls | last_ms |     seq_scans      | index_scans |     bitmap_scans
--------------------------------------------------------------+-------+---------+--------------------+-------------+-----------------------
 select c.country, sum(o.amount) from orders o join customers |     2 |   85.87 | {orders,customers} |             |
 select count(*) from orders where created > date $1 + $2     |    20 |   19.38 | {orders}           |             |
 select * from orders where customer_id=$1                    |    41 |    0.10 |                    |             | {orders_customer_idx}
```

### Find queries that scan a table sequentially

Useful when you look for missing indexes on a large table:

```sql
SELECT s.query, m.seq_scans, m.index_scans, m.bitmap_scans
FROM pg_mon m
JOIN pg_stat_statements s USING (queryid)
WHERE 'orders'::regclass = ANY (m.seq_scans);
```

To check whether an index is in use, search for the index name in `index_scans`
or `bitmap_scans` in the same way.

### Turn the time histogram into rows

This form is easy to chart or to feed into a monitoring system:

```sql
SELECT left(s.query, 45) AS query, h.upto_ms, h.runs
FROM pg_mon m
JOIN pg_stat_statements s USING (queryid)
CROSS JOIN LATERAL unnest(m.hist_time_ubounds, m.hist_time_freq) AS h(upto_ms, runs)
WHERE 'orders'::regclass = ANY (m.seq_scans)
  AND h.runs > 0
ORDER BY 1, 2;
```

```
                     query                     | upto_ms | runs
-----------------------------------------------+---------+------
 select c.country, sum(o.amount) from orders o |      90 |    2
 select count(*) from orders where created > d |      20 |    3
 select count(*) from orders where created > d |      25 |   17
```

### Count the runs that missed a latency target

Use one of the [bucket bounds](#histogram-buckets) as the target. Here it is 20 ms:

```sql
SELECT left(s.query, 45) AS query,
       sum(h.runs) AS runs,
       sum(h.runs) FILTER (WHERE h.upto_ms > 20) AS slower_than_20ms
FROM pg_mon m
JOIN pg_stat_statements s USING (queryid)
CROSS JOIN LATERAL unnest(m.hist_time_ubounds, m.hist_time_freq) AS h(upto_ms, runs)
GROUP BY m.queryid, s.query
HAVING sum(h.runs) FILTER (WHERE h.upto_ms > 20) > 0
ORDER BY slower_than_20ms DESC;
```

```
                     query                     | runs | slower_than_20ms
-----------------------------------------------+------+------------------
 select count(*) from orders where created > d |   20 |               17
 select c.country, sum(o.amount) from orders o |    2 |                2
```

### Find queries with poor row estimates

An estimate that is wrong by more than ten times often leads to a bad plan.
Running `ANALYZE` on the tables is a good first step.

```sql
SELECT left(s.query, 60) AS query, m.expected_rows, m.actual_rows
FROM pg_mon m
JOIN pg_stat_statements s USING (queryid)
WHERE greatest(m.expected_rows, 1) / greatest(m.actual_rows, 1) NOT BETWEEN 0.1 AND 10;
```

These are the rows returned by the whole query, not by each step of the plan.
`expected_rows` comes from the first recorded run and `actual_rows` from the
latest, so confirm a finding with `EXPLAIN (ANALYZE)`.

### Start again from zero

```sql
SELECT pg_mon_reset();
```

This clears pg_mon for the whole server, not only for the current database. It does
not clear `pg_stat_statements`.

## The pg_mon view

There is one row per query identifier. All times are in milliseconds.

| Column | Type | Meaning |
|---|---|---|
| `queryid` | `bigint` | Query identifier, the same as in `pg_stat_statements` |
| `total_time` | `float8` | Execution time of the latest run (not a sum over runs) |
| `first_tuple_time` | `float8` | Time until the first row of the latest run |
| `expected_rows` | `float8` | Rows the planner expected, from the first recorded run |
| `actual_rows` | `float8` | Rows processed by the latest run |
| `is_parallel_query` | `bool` | The plan used parallel workers |
| `update_query` | `bool` | The query changed data (`INSERT`, `UPDATE`, `DELETE`, `MERGE`) |
| `seq_scans` | `regclass[]` | Tables read with a sequential scan |
| `index_scans` | `regclass[]` | Indexes used by index scans and index-only scans |
| `bitmap_scans` | `regclass[]` | Indexes used by bitmap scans |
| `other_scans` | `name` | One other scan type in the plan, such as `T_FunctionScan` or `T_CteScan` |
| `nested_loop_join_count` | `int` | Nested loop joins in the plan |
| `hash_join_count` | `int` | Hash joins in the plan |
| `merge_join_count` | `int` | Merge joins in the plan |
| `hist_time_ubounds` | `int[]` | Upper bounds of the time buckets |
| `hist_time_freq` | `int[]` | Runs in each time bucket |
| `hist_actual_rows_bucket_ubounds` | `int[]` | Upper bounds of the actual row buckets |
| `hist_actual_rows_freq` | `int[]` | Runs in each actual row bucket |
| `hist_est_rows_bucket_ubounds` | `int[]` | Upper bounds of the estimated row buckets |
| `hist_est_rows_freq` | `int[]` | Runs in each estimated row bucket |

If the plan of a query changes between runs, new tables and indexes are added to
the lists (up to 30 in each), and each join count keeps the highest value seen.

### Histogram buckets

The upper bounds are fixed:

- Time in ms: 1, 5, 10, 15, 20, 25, 30, 40, 50, 60, 70, 80, 90, 100, 200, 300, 400,
  500, 600, 700, 1000, 2000, 3000, 5000, 7000, 10000, 20000, 30000, 50000, 60000
- Rows: 1, 5, 10, 50, 100, 200, 300, 400, 500, 1000, 2000, 3000, 4000, 5000, 10000,
  30000, 50000, 70000, 100000, 1000000

When a value is above the last bound, the last bound grows to that value.

## Configuration

| Setting | Default | Change needs | Meaning |
|---|---|---|---|
| `pg_mon.max_statements` | `5000` | Restart | Number of distinct queries to keep. The default uses about 8 MB of shared memory. |
| `pg_mon.log_new_query` | `on` | Superuser | Write query text to the server log. See below. |
| `pg_mon.plan_info_immediate` | `off` | Superuser | Record the plan facts when a query starts instead of when it ends, so long-running queries appear earlier. Adds some locking. |
| `pg_mon.plan_info_disable` | `off` | Superuser | Do not record scans, joins or estimated rows. Times and actual rows are still recorded. |

### Logging and passwords

While `pg_mon.log_new_query` is on, pg_mon writes to the server log:

- the text of each query when it is first recorded, including literal values
- the text of **every** utility command, such as `BEGIN`, `COMMIT`, `SET` and
  `CREATE ROLE`, each time it runs

`ALTER ROLE` commands are skipped, but `CREATE ROLE ... PASSWORD '...'` is not, so
a password can end up in the log in plain text. We recommend `off` for production
servers.

## Things to know

- **Statistics are kept in memory only.** They are lost at a restart. Copy the view
  into a table on a schedule if you need history.
- **When the table is full, everything is cleared.** When a new query arrives and
  `pg_mon.max_statements` is reached, pg_mon removes all entries and starts again.
  Raise the setting if your application has many distinct queries.
- **Statistics are shared by all databases.** Table and index names are looked up in
  the database you are connected to. Entries from another database show a number, or
  the wrong name if the same number exists in both. Compare entries only for the
  database you are connected to.
- **Any user can read the view.** Users can see the names of tables that others
  query. To limit this:

  ```sql
  REVOKE SELECT ON pg_mon FROM PUBLIC;
  REVOKE EXECUTE ON FUNCTION pg_mon() FROM PUBLIC;
  REVOKE EXECUTE ON FUNCTION pg_mon_reset() FROM PUBLIC;
  ```

- **Queries inside functions are not recorded.** Only the outer query is. Statements
  in `DO` blocks and procedures are recorded.

### Known limitations

- Scans and joins below some plan steps are not listed: partitioned tables with more
  than one partition in the plan, `UNION ALL`, subqueries that run as a separate plan
  step, CTEs, and bitmap scans that combine several indexes. Empty lists do not prove
  that no table was scanned.
- A plain `EXPLAIN` without `ANALYZE` counts as a run with zero time and zero rows.
- A run that returns more rows than the last row bucket can be counted twice.
- If two queries are open at the same time in one session, for example a query inside
  a loop over another query in a `DO` block, their plan facts can be mixed up. In heavy
  use this can fill pg_mon's memory and make queries fail with `out of shared memory`
  until the server is restarted.
- Do not combine pg_mon with `pg_stat_statements.track = all`. Closing a cursor that was
  opened inside a function can then crash the server.

## Development

Install pg_mon first, then run the regression tests. The script starts a temporary
server, so run it as a normal user, with `pg_ctl` and `initdb` in your `PATH`:

```sh
bash test.sh
```

Report problems and suggestions in the
[issue tracker](https://github.com/RafiaSabih/pg_mon/issues). Please include your
PostgreSQL version and your `shared_preload_libraries` setting.

## License

pg_mon is released under the [MIT License](LICENSE).
