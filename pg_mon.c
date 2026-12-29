/* -------------------------------------------------------------------------
 *
 * pg_mon.c
 *		Track execution times, row counts and plan facts of queries.
 *
 * Statistics are kept in a hash table in shared memory, with one entry for
 * each user, database and query id. The table is protected by mon_lock: hold
 * it shared to look up an entry, and exclusive to add or remove entries. To
 * read or change the counters of an entry, hold mon_lock shared and the
 * spinlock of the entry.
 *
 * Copyright (c) 2024 Rafia Sabih
 *
 * -------------------------------------------------------------------------
 */
#include "postgres.h"

#include <math.h>

#include "access/parallel.h"
#include "catalog/pg_type_d.h"
#include "executor/executor.h"
#include "executor/instrument.h"
#include "funcapi.h"
#include "miscadmin.h"
#include "nodes/plannodes.h"
#if PG_VERSION_NUM >= 160000
#include "nodes/queryjumble.h"
#else
#include "utils/queryjumble.h"
#endif
#include "parser/parsetree.h"
#include "storage/ipc.h"
#include "storage/lwlock.h"
#include "storage/shmem.h"
#include "storage/spin.h"
#include "tcop/utility.h"
#include "utils/array.h"
#include "utils/builtins.h"
#include "utils/guc.h"
#include "utils/hsearch.h"
#include "utils/memutils.h"
#include "utils/tuplestore.h"

#if PG_VERSION_NUM < 150000
#error "pg_mon needs PostgreSQL 15 or later"
#endif

PG_MODULE_MAGIC;

PG_FUNCTION_INFO_V1(pg_mon);
PG_FUNCTION_INFO_V1(pg_mon_1_1);
PG_FUNCTION_INFO_V1(pg_mon_reset);

/*
 * PG19 split the instrumentation of a whole query from that of a plan node,
 * renamed QueryDesc.totaltime, and keeps the times as instr_time instead of
 * seconds in a double.
 *
 * The query instrumentation is shared with other extensions, which expect it
 * to have everything, e.g. pg_stat_statements needs the buffer usage. For the
 * top plan node pg_mon only needs the time.
 */
#if PG_VERSION_NUM >= 190000
#define PGMON_QUERY_INSTR(queryDesc) ((queryDesc)->query_instr)
#define PGMON_ALLOC_QUERY_INSTR() InstrAlloc(INSTRUMENT_ALL)
#define PGMON_ALLOC_NODE_INSTR() InstrAllocNode(INSTRUMENT_TIMER, false)
#define PGMON_END_QUERY_INSTR(queryDesc) ((void) 0)
#define PGMON_TIME_TO_MS(t) INSTR_TIME_GET_MILLISEC(t)
#define PGMON_QUERY_ROWS(queryDesc) ((queryDesc)->estate->es_total_processed)
#else
#define PGMON_QUERY_INSTR(queryDesc) ((queryDesc)->totaltime)
#define PGMON_ALLOC_QUERY_INSTR() InstrAlloc(1, INSTRUMENT_ALL, false)
#define PGMON_ALLOC_NODE_INSTR() InstrAlloc(1, INSTRUMENT_TIMER, false)
#define PGMON_END_QUERY_INSTR(queryDesc) InstrEndLoop((queryDesc)->totaltime)
#define PGMON_TIME_TO_MS(t) ((t) * 1000)
#define PGMON_QUERY_ROWS(queryDesc) ((queryDesc)->totaltime->ntuples)
#endif

/* PG18 removed the execute_once argument of the ExecutorRun hook */
#if PG_VERSION_NUM >= 180000
#define PGMON_RUN_PARAMS QueryDesc *queryDesc, ScanDirection direction, \
                         uint64 count
#define PGMON_RUN_ARGS queryDesc, direction, count
#else
#define PGMON_RUN_PARAMS QueryDesc *queryDesc, ScanDirection direction, \
                         uint64 count, bool execute_once
#define PGMON_RUN_ARGS queryDesc, direction, count, execute_once
#endif

#define MON_COLS_V1_0 20
#define MON_COLS_V1_1 22
#define MON_COLS_MAX MON_COLS_V1_1

#define NUMBUCKETS 30
#define ROWNUMBUCKETS 20
#define MAX_TABLES 30

#define USAGE_INIT 1.0              /* usage of a new entry */
#define USAGE_DECREASE_FACTOR 0.99  /* applied to all at each eviction */
#define USAGE_EVICT_PERCENT 5       /* share of the entries to evict */
#define USAGE_EVICT_MIN 10          /* evict at least this many */

/* Upper bounds of the histogram buckets, in ms and in rows */
static const int64 time_bounds[NUMBUCKETS] = {
    1, 5, 10, 15, 20, 25, 30, 40, 50, 60, 70, 80, 90, 100, 200, 300, 400, 500,
    600, 700, 1000, 2000, 3000, 5000, 7000, 10000, 20000, 30000, 50000, 60000
};

static const int64 row_bounds[ROWNUMBUCKETS] = {
    1, 5, 10, 50, 100, 200, 300, 400, 500, 1000, 2000, 3000, 4000, 5000, 10000,
    30000, 50000, 70000, 100000, 1000000
};

/* The key of the hash table. It must not have padding, it is hashed as bytes. */
typedef struct mon_key
{
    Oid         userid;
    Oid         dbid;
    int64       queryid;
} mon_key;

/* What pg_mon keeps about the plan of a query. The lists end at InvalidOid. */
typedef struct plan_info
{
    double      expected_rows;
    bool        is_parallel;
    bool        modify_table;
    Oid         seq_scans[MAX_TABLES];
    Oid         index_scans[MAX_TABLES];
    Oid         bitmap_scans[MAX_TABLES];
    NameData    other_scan;
    int         nested_loop_joins;
    int         hash_joins;
    int         merge_joins;
} plan_info;

/* Entry of the hash table */
typedef struct mon_rec
{
    mon_key     key;            /* must be first */
    slock_t     mutex;          /* protects everything below */
    double      usage;          /* how much it is used, to choose victims */
    double      total_time;     /* of the latest run, like the next two */
    double      first_tuple_time;
    double      actual_rows;
    plan_info   plan;
    /* The upper bound of the last bucket can grow, all others are fixed */
    int64       last_time_bound;
    int64       last_actual_row_bound;
    int64       last_est_row_bound;
    int64       time_freq[NUMBUCKETS];
    int64       actual_row_freq[ROWNUMBUCKETS];
    int64       est_row_freq[ROWNUMBUCKETS];
} mon_rec;

/*
 * A query that is being executed and tracked by this backend.
 *
 * Several top-level queries can be open at the same time, for example when a
 * cursor is read while other queries run, so each of them needs its own
 * state. It is allocated in the query's memory context and leaves the list
 * when that context goes away, also after an error.
 */
typedef struct tracked_query
{
    QueryDesc  *queryDesc;
    mon_key     key;
    bool        has_plan;       /* is plan filled? */
    bool        plan_stored;    /* is it in the hash table already? */
    plan_info   plan;
    MemoryContextCallback callback;
    struct tracked_query *next;
} tracked_query;

/* GUC variables */
static int  pgmon_max_statements = 5000;
static bool pgmon_plan_info_immediate = false;
static bool pgmon_plan_info_disable = false;
static bool pgmon_log_new_query = false;

/* Shared memory */
static HTAB *mon_ht = NULL;
static LWLock *mon_lock = NULL;

/* Queries that this backend is tracking */
static tracked_query *tracked_queries = NULL;

/* Nesting depth of ExecutorRun, ExecutorFinish, DO and CALL */
static int  nesting_level = 0;

/* Saved hook values */
static shmem_request_hook_type prev_shmem_request_hook = NULL;
static shmem_startup_hook_type prev_shmem_startup_hook = NULL;
static ExecutorStart_hook_type prev_ExecutorStart = NULL;
static ExecutorRun_hook_type prev_ExecutorRun = NULL;
static ExecutorFinish_hook_type prev_ExecutorFinish = NULL;
static ExecutorEnd_hook_type prev_ExecutorEnd = NULL;
static ProcessUtility_hook_type prev_ProcessUtility = NULL;

void        _PG_init(void);

static void pgmon_shmem_request(void);
static void pgmon_shmem_startup(void);
static void pgmon_ExecutorStart(QueryDesc *queryDesc, int eflags);
static void pgmon_ExecutorRun(PGMON_RUN_PARAMS);
static void pgmon_ExecutorFinish(QueryDesc *queryDesc);
static void pgmon_ExecutorEnd(QueryDesc *queryDesc);
static void pgmon_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
                                 bool readOnlyTree,
                                 ProcessUtilityContext context,
                                 ParamListInfo params,
                                 QueryEnvironment *queryEnv,
                                 DestReceiver *dest, QueryCompletion *qc);

static tracked_query *start_tracking(QueryDesc *queryDesc);
static void stop_tracking(void *arg);
static tracked_query *find_tracked_query(QueryDesc *queryDesc);
static void store_query(tracked_query *query, bool finished);
static void store_plan(mon_rec *entry, const plan_info *plan);
static mon_rec *find_or_add_entry(const mon_key *key, bool *is_new);
static void evict_entries(void);
static void log_new_query(QueryDesc *queryDesc);
static void walk_plan(Plan *plan, List *rtable, plan_info *info);
static void walk_plan_list(List *plans, List *rtable, plan_info *info);
static void add_oid(Oid *list, Oid oid);
static void add_to_histogram(const int64 *bounds, int64 *freq, int nbuckets,
                             int64 *last_bound, double value);
static void check_loaded(void);
static void pg_mon_internal(FunctionCallInfo fcinfo, int ncols);

/*
 * Module load callback
 */
void
_PG_init(void)
{
    /* The hash table can only be created at server start */
    if (!process_shared_preload_libraries_in_progress)
        return;

    /*
     * Queries without a query id are not tracked, so ask the server to compute
     * one when compute_query_id is set to auto (the default).
     */
    EnableQueryId();

    DefineCustomIntVariable("pg_mon.max_statements",
                            "Sets the maximum number of statements tracked by pg_mon.",
                            NULL,
                            &pgmon_max_statements,
                            5000,
                            100,
                            INT_MAX / 2,
                            PGC_POSTMASTER,
                            0,
                            NULL,
                            NULL,
                            NULL);
    DefineCustomBoolVariable("pg_mon.plan_info_immediate",
                             "Populate the plan time information immediately after planning phase.",
                             NULL,
                             &pgmon_plan_info_immediate,
                             false,
                             PGC_SUSET,
                             0,
                             NULL,
                             NULL,
                             NULL);
    DefineCustomBoolVariable("pg_mon.plan_info_disable",
                             "Skip plan time information.",
                             NULL,
                             &pgmon_plan_info_disable,
                             false,
                             PGC_SUSET,
                             0,
                             NULL,
                             NULL,
                             NULL);
    DefineCustomBoolVariable("pg_mon.log_new_query",
                             "Log the text of a query when it is first recorded.",
                             NULL,
                             &pgmon_log_new_query,
                             false,
                             PGC_SUSET,
                             0,
                             NULL,
                             NULL,
                             NULL);

    /* Reject settings that do not exist, e.g. because of a typo */
    MarkGUCPrefixReserved("pg_mon");

    prev_shmem_request_hook = shmem_request_hook;
    shmem_request_hook = pgmon_shmem_request;
    prev_shmem_startup_hook = shmem_startup_hook;
    shmem_startup_hook = pgmon_shmem_startup;
    prev_ExecutorStart = ExecutorStart_hook;
    ExecutorStart_hook = pgmon_ExecutorStart;
    prev_ExecutorRun = ExecutorRun_hook;
    ExecutorRun_hook = pgmon_ExecutorRun;
    prev_ExecutorFinish = ExecutorFinish_hook;
    ExecutorFinish_hook = pgmon_ExecutorFinish;
    prev_ExecutorEnd = ExecutorEnd_hook;
    ExecutorEnd_hook = pgmon_ExecutorEnd;
    prev_ProcessUtility = ProcessUtility_hook;
    ProcessUtility_hook = pgmon_ProcessUtility;
}

/*
 * shmem_request hook: ask for the shared memory and the lock
 */
static void
pgmon_shmem_request(void)
{
    if (prev_shmem_request_hook)
        prev_shmem_request_hook();

    RequestAddinShmemSpace(hash_estimate_size(pgmon_max_statements,
                                              sizeof(mon_rec)));
    RequestNamedLWLockTranche("mon_lock", 1);
}

/*
 * shmem_startup hook: create or attach to the hash table
 */
static void
pgmon_shmem_startup(void)
{
    HASHCTL     info;

    if (prev_shmem_startup_hook)
        prev_shmem_startup_hook();

    memset(&info, 0, sizeof(info));
    info.keysize = sizeof(mon_key);
    info.entrysize = sizeof(mon_rec);

    LWLockAcquire(AddinShmemInitLock, LW_EXCLUSIVE);
#if PG_VERSION_NUM >= 190000
    mon_ht = ShmemInitHash("mon_hash", pgmon_max_statements,
                           &info, HASH_ELEM | HASH_BLOBS);
#else
    mon_ht = ShmemInitHash("mon_hash", pgmon_max_statements,
                           pgmon_max_statements,
                           &info, HASH_ELEM | HASH_BLOBS);
#endif
    mon_lock = &(GetNamedLWLockTranche("mon_lock"))->lock;
    LWLockRelease(AddinShmemInitLock);
}

/*
 * ExecutorStart hook: start to track the query if needed
 */
static void
pgmon_ExecutorStart(QueryDesc *queryDesc, int eflags)
{
    tracked_query *query;
    MemoryContext oldcxt;

    if (prev_ExecutorStart)
        prev_ExecutorStart(queryDesc, eflags);
    else
        standard_ExecutorStart(queryDesc, eflags);

    /*
     * Track only top-level queries that have a query id and really run, which
     * leaves out a plain EXPLAIN.
     *
     * Parallel workers run the executor hooks too, with the same query id as
     * the leader. They must not be tracked: each worker would be counted as
     * another run of the query, and allocating instrumentation in a worker
     * when the leader did not do the same makes the executor use shared memory
     * that the leader never reserved for it (e.g. in
     * ExecBitmapHeapInitializeWorker in PG18).
     */
    if (!mon_ht || nesting_level > 0 || IsParallelWorker() ||
        queryDesc->plannedstmt->queryId == 0 ||
        (eflags & EXEC_FLAG_EXPLAIN_ONLY) != 0)
        return;

    /*
     * Set up instrumentation if nobody else did. It must live as long as the
     * query.
     */
    oldcxt = MemoryContextSwitchTo(queryDesc->estate->es_query_cxt);
    if (PGMON_QUERY_INSTR(queryDesc) == NULL)
        PGMON_QUERY_INSTR(queryDesc) = PGMON_ALLOC_QUERY_INSTR();
    if (queryDesc->planstate->instrument == NULL)
        queryDesc->planstate->instrument = PGMON_ALLOC_NODE_INSTR();
    MemoryContextSwitchTo(oldcxt);

    query = start_tracking(queryDesc);

    if (!pgmon_plan_info_disable)
    {
        PlannedStmt *stmt = queryDesc->plannedstmt;

        query->plan.expected_rows = stmt->planTree->plan_rows;
        walk_plan(stmt->planTree, stmt->rtable, &query->plan);
        /* CTEs and subqueries that are planned on their own */
        walk_plan_list(stmt->subplans, stmt->rtable, &query->plan);
        query->has_plan = true;

        if (pgmon_plan_info_immediate)
            store_query(query, false);
    }
}

/*
 * ExecutorRun hook: all we need do is track nesting depth
 */
static void
pgmon_ExecutorRun(PGMON_RUN_PARAMS)
{
    nesting_level++;
    PG_TRY();
    {
        if (prev_ExecutorRun)
            prev_ExecutorRun(PGMON_RUN_ARGS);
        else
            standard_ExecutorRun(PGMON_RUN_ARGS);
    }
    PG_FINALLY();
    {
        nesting_level--;
    }
    PG_END_TRY();
}

/*
 * ExecutorFinish hook: all we need do is track nesting depth
 */
static void
pgmon_ExecutorFinish(QueryDesc *queryDesc)
{
    nesting_level++;
    PG_TRY();
    {
        if (prev_ExecutorFinish)
            prev_ExecutorFinish(queryDesc);
        else
            standard_ExecutorFinish(queryDesc);
    }
    PG_FINALLY();
    {
        nesting_level--;
    }
    PG_END_TRY();
}

/*
 * ExecutorEnd hook: store the results of a tracked query
 */
static void
pgmon_ExecutorEnd(QueryDesc *queryDesc)
{
    tracked_query *query = find_tracked_query(queryDesc);

    if (query)
    {
        /*
         * Make sure stats accumulation is done. (Note: it's okay if several
         * levels of hook all do this.)
         */
        PGMON_END_QUERY_INSTR(queryDesc);
        InstrEndLoop(queryDesc->planstate->instrument);

        store_query(query, true);
    }

    if (prev_ExecutorEnd)
        prev_ExecutorEnd(queryDesc);
    else
        standard_ExecutorEnd(queryDesc);
}

/*
 * ProcessUtility hook: statements inside DO and CALL are not top-level
 */
static void
pgmon_ProcessUtility(PlannedStmt *pstmt, const char *queryString,
                     bool readOnlyTree, ProcessUtilityContext context,
                     ParamListInfo params, QueryEnvironment *queryEnv,
                     DestReceiver *dest, QueryCompletion *qc)
{
    int         nesting = IsA(pstmt->utilityStmt, DoStmt) ||
        IsA(pstmt->utilityStmt, CallStmt) ? 1 : 0;

    nesting_level += nesting;
    PG_TRY();
    {
        if (prev_ProcessUtility)
            prev_ProcessUtility(pstmt, queryString, readOnlyTree, context,
                                params, queryEnv, dest, qc);
        else
            standard_ProcessUtility(pstmt, queryString, readOnlyTree, context,
                                    params, queryEnv, dest, qc);
    }
    PG_FINALLY();
    {
        nesting_level -= nesting;
    }
    PG_END_TRY();
}

/*
 * Remember that this query is tracked
 */
static tracked_query *
start_tracking(QueryDesc *queryDesc)
{
    MemoryContext cxt = queryDesc->estate->es_query_cxt;
    tracked_query *query = MemoryContextAllocZero(cxt, sizeof(tracked_query));

    query->queryDesc = queryDesc;
    query->key.userid = GetUserId();
    query->key.dbid = MyDatabaseId;
    query->key.queryid = (int64) queryDesc->plannedstmt->queryId;

    query->next = tracked_queries;
    tracked_queries = query;

    query->callback.func = stop_tracking;
    query->callback.arg = query;
    MemoryContextRegisterResetCallback(cxt, &query->callback);

    return query;
}

/*
 * Memory context callback: the query is over, normally or by an error
 */
static void
stop_tracking(void *arg)
{
    tracked_query **p;

    for (p = &tracked_queries; *p != NULL; p = &(*p)->next)
    {
        if (*p == (tracked_query *) arg)
        {
            *p = (*p)->next;
            break;
        }
    }
}

/*
 * Return the tracked query, or NULL if this query is not tracked.
 *
 * nesting_level can not tell this at the end of a query, because that can be at
 * another level than its start, e.g. for a cursor that is opened in a function
 * and closed at commit.
 */
static tracked_query *
find_tracked_query(QueryDesc *queryDesc)
{
    tracked_query *query;

    for (query = tracked_queries; query != NULL; query = query->next)
    {
        if (query->queryDesc == queryDesc)
            return query;
    }
    return NULL;
}

/*
 * Store what we know about the query in the hash table. Before the query has
 * finished, that is only the plan.
 */
static void
store_query(tracked_query *query, bool finished)
{
    QueryDesc  *queryDesc = query->queryDesc;
    mon_rec    *entry;
    bool        is_new;
    double      total_time = 0;
    double      first_tuple_time = 0;
    double      rows = 0;

    if (finished)
    {
        double      nloops = queryDesc->planstate->instrument->nloops;

        total_time = PGMON_TIME_TO_MS(PGMON_QUERY_INSTR(queryDesc)->total);
        rows = PGMON_QUERY_ROWS(queryDesc);
        /* A cursor that is rewound runs its plan more than once */
        if (nloops > 0)
            first_tuple_time =
                PGMON_TIME_TO_MS(queryDesc->planstate->instrument->startup) / nloops;
    }

    LWLockAcquire(mon_lock, LW_SHARED);
    entry = find_or_add_entry(&query->key, &is_new);

    if (entry)
    {
        SpinLockAcquire(&entry->mutex);

        /* The entry can be new again if it was removed while the query ran */
        if (query->has_plan && (!query->plan_stored || is_new))
            store_plan(entry, &query->plan);

        if (finished)
        {
            entry->usage += 1.0;
            entry->total_time = total_time;
            entry->first_tuple_time = first_tuple_time;
            entry->actual_rows = rows;
            add_to_histogram(time_bounds, entry->time_freq, NUMBUCKETS,
                             &entry->last_time_bound, total_time);
            add_to_histogram(row_bounds, entry->actual_row_freq, ROWNUMBUCKETS,
                             &entry->last_actual_row_bound, rows);
        }

        SpinLockRelease(&entry->mutex);
        query->plan_stored = query->has_plan;
    }

    LWLockRelease(mon_lock);

    if (is_new)
        log_new_query(queryDesc);
}

/*
 * Add the plan of a run to an entry. The caller must hold its spinlock.
 *
 * Scans that are not in the lists yet are added, so that they show if a query
 * changes its plan. The join counts are the highest ones seen. The rest is
 * from the latest run.
 */
static void
store_plan(mon_rec *entry, const plan_info *plan)
{
    plan_info  *stored = &entry->plan;
    int         i;

    stored->expected_rows = plan->expected_rows;
    stored->is_parallel = plan->is_parallel;
    stored->modify_table = plan->modify_table;
    stored->other_scan = plan->other_scan;

    for (i = 0; i < MAX_TABLES && OidIsValid(plan->seq_scans[i]); i++)
        add_oid(stored->seq_scans, plan->seq_scans[i]);
    for (i = 0; i < MAX_TABLES && OidIsValid(plan->index_scans[i]); i++)
        add_oid(stored->index_scans, plan->index_scans[i]);
    for (i = 0; i < MAX_TABLES && OidIsValid(plan->bitmap_scans[i]); i++)
        add_oid(stored->bitmap_scans, plan->bitmap_scans[i]);

    stored->nested_loop_joins = Max(stored->nested_loop_joins,
                                    plan->nested_loop_joins);
    stored->hash_joins = Max(stored->hash_joins, plan->hash_joins);
    stored->merge_joins = Max(stored->merge_joins, plan->merge_joins);

    add_to_histogram(row_bounds, entry->est_row_freq, ROWNUMBUCKETS,
                     &entry->last_est_row_bound, plan->expected_rows);
}

/*
 * Find the entry for the key, or add an empty one and set is_new. The caller
 * must hold mon_lock shared. It is exclusive on return if there was no entry.
 *
 * Returns NULL if there is no shared memory left for a new entry. The user's
 * query must not fail only because it can not be recorded.
 */
static mon_rec *
find_or_add_entry(const mon_key *key, bool *is_new)
{
    mon_rec    *entry;
    bool        found;

    *is_new = false;
    entry = (mon_rec *) hash_search(mon_ht, key, HASH_FIND, NULL);
    if (entry)
        return entry;

    LWLockRelease(mon_lock);
    LWLockAcquire(mon_lock, LW_EXCLUSIVE);

    /* Another backend may have added it while we did not have the lock */
    entry = (mon_rec *) hash_search(mon_ht, key, HASH_FIND, NULL);
    if (entry)
        return entry;

    if (hash_get_num_entries(mon_ht) >= pgmon_max_statements)
        evict_entries();

    entry = (mon_rec *) hash_search(mon_ht, key, HASH_ENTER_NULL, &found);
    if (entry)
    {
        /* The hash table has filled in the key only */
        memset((char *) entry + sizeof(mon_key), 0,
               sizeof(mon_rec) - sizeof(mon_key));
        SpinLockInit(&entry->mutex);
        entry->usage = USAGE_INIT;
        entry->last_time_bound = time_bounds[NUMBUCKETS - 1];
        entry->last_actual_row_bound = row_bounds[ROWNUMBUCKETS - 1];
        entry->last_est_row_bound = row_bounds[ROWNUMBUCKETS - 1];
        *is_new = true;
    }

    return entry;
}

/* qsort comparator: least used entries first */
static int
compare_usage(const void *a, const void *b)
{
    double      usage_a = (*(mon_rec *const *) a)->usage;
    double      usage_b = (*(mon_rec *const *) b)->usage;

    if (usage_a < usage_b)
        return -1;
    if (usage_a > usage_b)
        return 1;
    return 0;
}

/*
 * Remove the least used entries, the same way as pg_stat_statements does. All
 * usage counters shrink a bit each time, so that queries that were popular a
 * long time ago do not stay forever. The caller must hold mon_lock exclusive.
 */
static void
evict_entries(void)
{
    HASH_SEQ_STATUS status;
    mon_rec   **entries;
    mon_rec    *entry;
    long        num_entries = hash_get_num_entries(mon_ht);
    long        num_evict;
    long        i = 0;

    entries = palloc_extended(num_entries * sizeof(mon_rec *),
                              MCXT_ALLOC_HUGE | MCXT_ALLOC_NO_OOM);
    if (entries == NULL)
        return;

    hash_seq_init(&status, mon_ht);
    while ((entry = hash_seq_search(&status)) != NULL)
    {
        entries[i++] = entry;
        entry->usage *= USAGE_DECREASE_FACTOR;
    }

    qsort(entries, num_entries, sizeof(mon_rec *), compare_usage);

    num_evict = Max(USAGE_EVICT_MIN, num_entries * USAGE_EVICT_PERCENT / 100);
    num_evict = Min(num_evict, num_entries);
    for (i = 0; i < num_evict; i++)
        hash_search(mon_ht, &entries[i]->key, HASH_REMOVE, NULL);

    pfree(entries);
}

/*
 * Log the text of a query that was added to the hash table. Call this without
 * holding a lock.
 */
static void
log_new_query(QueryDesc *queryDesc)
{
    const char *text = queryDesc->sourceText;
    int         location = queryDesc->plannedstmt->stmt_location;
    int         len = queryDesc->plannedstmt->stmt_len;

    if (!pgmon_log_new_query || text == NULL)
        return;

    /*
     * The source text can hold other statements, even ones with a password, so
     * log only the part that belongs to this query. For the same reason leave
     * out the STATEMENT line, which has the whole text.
     */
    text = CleanQuerytext(text, &location, &len);

    ereport(LOG,
            (errmsg("new query registered from pg_mon"),
             errhint("%.*s", len, text),
             errhidestmt(true),
             errhidecontext(true)));
}

/* Remember a scan that has no column of its own. The first one wins. */
#define OTHER_SCAN(type) \
    do { \
        if (NameStr(info->other_scan)[0] == '\0') \
            namestrcpy(&info->other_scan, #type); \
    } while (0)

/*
 * Collect the scans and joins of a plan tree
 */
static void
walk_plan(Plan *plan, List *rtable, plan_info *info)
{
    if (plan == NULL)
        return;

    check_stack_depth();

    switch (nodeTag(plan))
    {
        case T_SeqScan:
            add_oid(info->seq_scans,
                    rt_fetch(((Scan *) plan)->scanrelid, rtable)->relid);
            break;
        case T_IndexScan:
            add_oid(info->index_scans, ((IndexScan *) plan)->indexid);
            break;
        case T_IndexOnlyScan:
            add_oid(info->index_scans, ((IndexOnlyScan *) plan)->indexid);
            break;
        case T_BitmapIndexScan:
            add_oid(info->bitmap_scans, ((BitmapIndexScan *) plan)->indexid);
            break;
        case T_BitmapAnd:
            walk_plan_list(((BitmapAnd *) plan)->bitmapplans, rtable, info);
            break;
        case T_BitmapOr:
            walk_plan_list(((BitmapOr *) plan)->bitmapplans, rtable, info);
            break;
        case T_Append:
            walk_plan_list(((Append *) plan)->appendplans, rtable, info);
            break;
        case T_MergeAppend:
            walk_plan_list(((MergeAppend *) plan)->mergeplans, rtable, info);
            break;
        case T_SubqueryScan:
            OTHER_SCAN(T_SubqueryScan);
            walk_plan(((SubqueryScan *) plan)->subplan, rtable, info);
            break;
        case T_CustomScan:
            OTHER_SCAN(T_CustomScan);
            walk_plan_list(((CustomScan *) plan)->custom_plans, rtable, info);
            break;
        case T_FunctionScan:
            OTHER_SCAN(T_FunctionScan);
            break;
        case T_SampleScan:
            OTHER_SCAN(T_SampleScan);
            break;
        case T_TidScan:
            OTHER_SCAN(T_TidScan);
            break;
        case T_TidRangeScan:
            OTHER_SCAN(T_TidRangeScan);
            break;
        case T_ValuesScan:
            OTHER_SCAN(T_ValuesScan);
            break;
        case T_TableFuncScan:
            OTHER_SCAN(T_TableFuncScan);
            break;
        case T_CteScan:
            OTHER_SCAN(T_CteScan);
            break;
        case T_NamedTuplestoreScan:
            OTHER_SCAN(T_NamedTuplestoreScan);
            break;
        case T_WorkTableScan:
            OTHER_SCAN(T_WorkTableScan);
            break;
        case T_ForeignScan:
            OTHER_SCAN(T_ForeignScan);
            break;
        case T_NestLoop:
            info->nested_loop_joins++;
            break;
        case T_MergeJoin:
            info->merge_joins++;
            break;
        case T_HashJoin:
            info->hash_joins++;
            break;
        case T_Gather:
        case T_GatherMerge:
            info->is_parallel = true;
            break;
        case T_ModifyTable:
            info->modify_table = true;
            break;
        default:
            break;
    }

    walk_plan(plan->lefttree, rtable, info);
    walk_plan(plan->righttree, rtable, info);
}

static void
walk_plan_list(List *plans, List *rtable, plan_info *info)
{
    ListCell   *lc;

    foreach(lc, plans)
        walk_plan((Plan *) lfirst(lc), rtable, info);
}

/*
 * Add an OID to a list of MAX_TABLES if it is not there yet. If the list is
 * full, the OID is ignored.
 */
static void
add_oid(Oid *list, Oid oid)
{
    int         i;

    for (i = 0; i < MAX_TABLES; i++)
    {
        if (list[i] == oid)
            return;
        if (!OidIsValid(list[i]))
        {
            list[i] = oid;
            return;
        }
    }
}

/*
 * Count a value in its bucket. A value above the last bound raises that bound.
 */
static void
add_to_histogram(const int64 *bounds, int64 *freq, int nbuckets,
                 int64 *last_bound, double value)
{
    int         i;

    for (i = 0; i < nbuckets - 1; i++)
    {
        if (value <= bounds[i])
            break;
    }
    freq[i]++;

    if (value > *last_bound)
    {
        /* Row estimates can be larger than any integer */
        value = ceil(value);
        *last_bound = value < (double) PG_INT64_MAX ? (int64) value : PG_INT64_MAX;
    }
}

/* Build an array of OIDs, or NULL if there are none and null_if_empty is set */
static Datum
oid_array(const Oid *list, bool null_if_empty, bool *isnull)
{
    Datum       datums[MAX_TABLES];
    int         n;

    for (n = 0; n < MAX_TABLES && OidIsValid(list[n]); n++)
        datums[n] = ObjectIdGetDatum(list[n]);

    *isnull = (n == 0 && null_if_empty);
    if (*isnull)
        return (Datum) 0;

    return PointerGetDatum(construct_array(datums, n, OIDOID, sizeof(Oid),
                                           true, TYPALIGN_INT));
}

/*
 * Build an array of numbers. Version 1.0 of the extension has int[] columns, so
 * numbers that are too large for it are cut off at the maximum.
 */
static Datum
int_array(const int64 *values, int n, bool as_int8)
{
    Datum       datums[NUMBUCKETS];
    int         i;

    Assert(n <= NUMBUCKETS);

    if (as_int8)
    {
        for (i = 0; i < n; i++)
            datums[i] = Int64GetDatum(values[i]);
        return PointerGetDatum(construct_array(datums, n, INT8OID, sizeof(int64),
                                               FLOAT8PASSBYVAL, TYPALIGN_DOUBLE));
    }

    for (i = 0; i < n; i++)
        datums[i] = Int32GetDatum((int32) Min(values[i], PG_INT32_MAX));
    return PointerGetDatum(construct_array(datums, n, INT4OID, sizeof(int32),
                                           true, TYPALIGN_INT));
}

/*
 * Build the two arrays of a histogram: the upper bounds, and the counts. Empty
 * buckets at the end are left out.
 */
static void
histogram_arrays(const int64 *bounds, const int64 *freq, int nbuckets,
                 int64 last_bound, bool as_int8, Datum *result)
{
    int64       shown_bounds[NUMBUCKETS];
    int         n = nbuckets;

    memcpy(shown_bounds, bounds, nbuckets * sizeof(int64));
    shown_bounds[nbuckets - 1] = last_bound;

    while (n > 1 && freq[n - 1] == 0)
        n--;

    result[0] = int_array(shown_bounds, n, as_int8);
    result[1] = int_array(freq, n, as_int8);
}

/*
 * Report an error if pg_mon was not loaded at server start
 */
static void
check_loaded(void)
{
    if (!mon_ht)
        ereport(ERROR,
                (errcode(ERRCODE_OBJECT_NOT_IN_PREREQUISITE_STATE),
                 errmsg("pg_mon must be loaded via shared_preload_libraries")));
}

/*
 * Return all entries. There is one function for each version of the extension
 * that changed the columns, so that the new library works with the old SQL
 * definitions until ALTER EXTENSION ... UPDATE is run.
 */
Datum
pg_mon(PG_FUNCTION_ARGS)
{
    pg_mon_internal(fcinfo, MON_COLS_V1_0);
    return (Datum) 0;
}

Datum
pg_mon_1_1(PG_FUNCTION_ARGS)
{
    pg_mon_internal(fcinfo, MON_COLS_V1_1);
    return (Datum) 0;
}

static void
pg_mon_internal(FunctionCallInfo fcinfo, int ncols)
{
    ReturnSetInfo *rsinfo = (ReturnSetInfo *) fcinfo->resultinfo;
    bool        v1_1 = (ncols >= MON_COLS_V1_1);
    HASH_SEQ_STATUS status;
    mon_rec    *entry;

    check_loaded();

    InitMaterializedSRF(fcinfo, 0);

    if (rsinfo->setDesc->natts != ncols)
        elog(ERROR, "incorrect number of output arguments");

    LWLockAcquire(mon_lock, LW_SHARED);

    hash_seq_init(&status, mon_ht);
    while ((entry = hash_seq_search(&status)) != NULL)
    {
        Datum       values[MON_COLS_MAX] = {0};
        bool        nulls[MON_COLS_MAX] = {0};
        mon_rec     rec;
        plan_info  *plan = &rec.plan;
        int         i = 0;

        /* Take a consistent copy, and do not do any more with the spinlock */
        SpinLockAcquire(&entry->mutex);
        rec = *entry;
        SpinLockRelease(&entry->mutex);

        if (v1_1)
        {
            values[i++] = ObjectIdGetDatum(rec.key.userid);
            values[i++] = ObjectIdGetDatum(rec.key.dbid);
        }
        values[i++] = Int64GetDatum(rec.key.queryid);
        values[i++] = Float8GetDatum(rec.total_time);
        values[i++] = Float8GetDatum(rec.first_tuple_time);
        values[i++] = Float8GetDatum(plan->expected_rows);
        values[i++] = Float8GetDatum(rec.actual_rows);
        values[i++] = BoolGetDatum(plan->is_parallel);
        values[i++] = BoolGetDatum(plan->modify_table);
        if (v1_1 && rec.key.dbid != MyDatabaseId)
        {
            /* OIDs of tables and indexes mean nothing in other databases */
            nulls[i++] = true;
            nulls[i++] = true;
            nulls[i++] = true;
        }
        else
        {
            bool        null_if_empty = !plan->modify_table;

            values[i] = oid_array(plan->seq_scans, null_if_empty, &nulls[i]);
            i++;
            values[i] = oid_array(plan->index_scans, null_if_empty, &nulls[i]);
            i++;
            values[i] = oid_array(plan->bitmap_scans, null_if_empty, &nulls[i]);
            i++;
        }
        values[i++] = NameGetDatum(&plan->other_scan);
        values[i++] = Int32GetDatum(plan->nested_loop_joins);
        values[i++] = Int32GetDatum(plan->hash_joins);
        values[i++] = Int32GetDatum(plan->merge_joins);
        histogram_arrays(time_bounds, rec.time_freq, NUMBUCKETS,
                         rec.last_time_bound, v1_1, &values[i]);
        i += 2;
        histogram_arrays(row_bounds, rec.actual_row_freq, ROWNUMBUCKETS,
                         rec.last_actual_row_bound, v1_1, &values[i]);
        i += 2;
        histogram_arrays(row_bounds, rec.est_row_freq, ROWNUMBUCKETS,
                         rec.last_est_row_bound, v1_1, &values[i]);
        i += 2;

        Assert(i == ncols);
        tuplestore_putvalues(rsinfo->setResult, rsinfo->setDesc, values, nulls);
    }

    LWLockRelease(mon_lock);
}

/*
 * Remove all entries
 */
Datum
pg_mon_reset(PG_FUNCTION_ARGS)
{
    HASH_SEQ_STATUS status;
    mon_rec    *entry;

    check_loaded();

    LWLockAcquire(mon_lock, LW_EXCLUSIVE);

    hash_seq_init(&status, mon_ht);
    while ((entry = hash_seq_search(&status)) != NULL)
        hash_search(mon_ht, &entry->key, HASH_REMOVE, NULL);

    LWLockRelease(mon_lock);

    PG_RETURN_VOID();
}
