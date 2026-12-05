/*-------------------------------------------------------------------------
 *
 * instrument.h
 *	  definitions for run-time statistics collection
 *
 *
 * Copyright (c) 2001-2026, PostgreSQL Global Development Group
 *
 * src/include/executor/instrument.h
 *
 *-------------------------------------------------------------------------
 */
#ifndef INSTRUMENT_H
#define INSTRUMENT_H

#include "portability/instr_time.h"


/*
 * BufferUsage and WalUsage counters keep being incremented infinitely,
 * i.e., must never be reset to zero, so that we can calculate how much
 * the counters are incremented in an arbitrary period.
 */
typedef struct BufferUsage
{
	int64		shared_blks_hit;	/* # of shared buffer hits */
	int64		shared_blks_read;	/* # of shared disk blocks read */
	int64		shared_blks_dirtied;	/* # of shared blocks dirtied */
	int64		shared_blks_written;	/* # of shared disk blocks written */
	int64		local_blks_hit; /* # of local buffer hits */
	int64		local_blks_read;	/* # of local disk blocks read */
	int64		local_blks_dirtied; /* # of local blocks dirtied */
	int64		local_blks_written; /* # of local disk blocks written */
	int64		temp_blks_read; /* # of temp blocks read */
	int64		temp_blks_written;	/* # of temp blocks written */
	instr_time	shared_blk_read_time;	/* time spent reading shared blocks */
	instr_time	shared_blk_write_time;	/* time spent writing shared blocks */
	instr_time	local_blk_read_time;	/* time spent reading local blocks */
	instr_time	local_blk_write_time;	/* time spent writing local blocks */
	instr_time	temp_blk_read_time; /* time spent reading temp blocks */
	instr_time	temp_blk_write_time;	/* time spent writing temp blocks */
} BufferUsage;

/*
 * WalUsage tracks only WAL activity like WAL records generation that
 * can be measured per query and is displayed by EXPLAIN command,
 * pg_stat_statements extension, etc. It does not track other WAL activity
 * like WAL writes that it's not worth measuring per query. That's tracked
 * by WAL global statistics counters in WalStats, instead.
 */
typedef struct WalUsage
{
	int64		wal_records;	/* # of WAL records produced */
	int64		wal_fpi;		/* # of WAL full page images produced */
	uint64		wal_bytes;		/* size of WAL records produced */
	uint64		wal_fpi_bytes;	/* size of WAL full page images produced */
	int64		wal_buffers_full;	/* # of times the WAL buffers became full */
} WalUsage;

/* Flag bits included in InstrAlloc's instrument_options bitmask */
typedef enum InstrumentOption
{
	INSTRUMENT_TIMER = 1 << 0,	/* needs timer (and row counts) */
	INSTRUMENT_BUFFERS = 1 << 1,	/* needs buffer usage */
	INSTRUMENT_ROWS = 1 << 2,	/* needs row count */
	INSTRUMENT_WAL = 1 << 3,	/* needs WAL usage */
	INSTRUMENT_IO = 1 << 4,		/* needs IO usage */
	INSTRUMENT_ALL = PG_INT32_MAX
} InstrumentOption;

/*
 * Instrumentation base class for capturing time and WAL/buffer usage
 *
 * There are two ways WAL/buffer usage is measured, see README.instrument:
 *
 * If used directly (InstrAlloc, or a zero initialized struct followed by
 * InstrInitOptions), by snapshot-based diffing of the global
 * pgBufferUsage/pgWalUsage counters: a snapshot is taken at InstrStart and
 * subtracted at InstrStop.  This is how statements and other sections of code
 * are measured.  It needs no special handling for transaction aborts.
 *
 * Entries with need_stack set, as used by the per-node instrumentation, are
 * instead pushed onto the instrumentation stack while they run, so that all
 * activity gets recorded directly in them (the diff flags are ignored).  Their
 * counters are for display only, and never part of any total.  Such entries
 * may only be pushed within an instrumentation run (see InstrRunStart), which
 * is what takes them off the stack again if an error abandons the code being
 * measured.
 */
typedef struct Instrumentation
{
	/* Parameters set at creation: */
	bool		need_timer;		/* true if we need timer data */
	bool		need_bufusage;	/* true if we need buffer usage data */
	bool		need_walusage;	/* true if we need WAL usage data */
	bool		need_stack;		/* true if WAL/buffer usage is tracked via
								 * instr_stack instead */
	/* Internal state keeping: */
	instr_time	starttime;		/* start time of last InstrStart */
	BufferUsage bufusage_start; /* snapshot at start, for snapshot-based
								 * diffing */
	WalUsage	walusage_start; /* ditto */
	/* Accumulated statistics: */
	instr_time	total;			/* total runtime */
	BufferUsage bufusage;		/* total buffer usage */
	WalUsage	walusage;		/* total WAL usage */
} Instrumentation;

/*
 * Query-related instrumentation tracking.
 *
 * A QueryInstrumentation is set up by the executor for a statement that is
 * instrumented per plan node.  It owns the instrumentation entries of the
 * statement, i.e. those of its plan nodes: they are its child entries.
 *
 * Child entries can be current on the instrumentation stack at the time an
 * error abandons the statement, and stay so until the abort of the
 * (sub)transaction resets the stack.  They therefore cannot live in the
 * per-query memory, which error cleanup may release earlier.  Instead, they
 * are kept in a memory context of their own, which is released along with the
 * QueryInstrumentation: by InstrQueryFree, or on abort by the resource owner
 * it is registered with.
 *
 * Usage:
 * - Allocate with InstrQueryAlloc, and release with InstrQueryFree
 * - Allocate child entries with InstrAllocNode
 * - Bracket the code that pushes them with InstrRunStart/InstrRunStop
 *
 * See README.instrument for details.
 */
struct ResourceOwnerData;
typedef struct QueryInstrumentation
{
	/* Original instrument_options flags used to create this instrumentation */
	int			instrument_options;

	/* Resource owner responsible for the entry until it is released */
	struct ResourceOwnerData *owner;

	/*
	 * Memory context for the child entries, created on first use (see
	 * InstrQueryGetContext).
	 */
	MemoryContext instr_cxt;
} QueryInstrumentation;

/*
 * Specialized instrumentation for per-node execution statistics
 *
 * With buffer/WAL usage requested, the entry goes on the instrumentation stack
 * while the node runs, which must happen within an instrumentation run (see
 * InstrRunStart).  It is a child entry of the statement's
 * QueryInstrumentation.  Solely intended for the executor and anyone reporting
 * about its activities (e.g. EXPLAIN ANALYZE).
 */
typedef struct NodeInstrumentation
{
	Instrumentation instr;
	/* Parameters set at node creation: */
	bool		async_mode;		/* true if node is in async mode */
	/* Info about current plan cycle: */
	bool		running;		/* true if we've completed first tuple */
	instr_time	counter;		/* accumulated runtime for this node */
	instr_time	firsttuple;		/* time for first tuple of this cycle */
	double		tuplecount;		/* # of tuples emitted so far this cycle */
	/* Accumulated statistics across all completed cycles: */
	instr_time	startup;		/* total startup time */
	double		ntuples;		/* total tuples produced */
	double		ntuples2;		/* secondary node-specific tuple counter */
	double		nloops;			/* # of run cycles for this node */
	double		nfiltered1;		/* # of tuples removed by scanqual or joinqual */
	double		nfiltered2;		/* # of tuples removed by "other" quals */
} NodeInstrumentation;

/*
 * Care must be taken with any pointers contained within this struct, as this
 * gets copied across processes during parallel query execution.
 */
typedef struct WorkerNodeInstrumentation
{
	int			num_workers;	/* # of structures that follow */
	pg_attribute_counted_by(num_workers) NodeInstrumentation instrument[FLEXIBLE_ARRAY_MEMBER];
} WorkerNodeInstrumentation;

typedef struct TriggerInstrumentation
{
	Instrumentation instr;
	int64		firings;		/* number of times the instrumented trigger
								 * was fired */
} TriggerInstrumentation;

/*
 * Dynamic array-based stack of the entries that record WAL/buffer usage as it
 * happens, i.e. plan nodes, see README.instrument.
 *
 * When the stack is empty, 'current' points to instr_sink.
 */
typedef struct InstrStackState
{
	int			stack_space;	/* allocated capacity of entries array */
	int			stack_size;		/* current number of entries */

	Instrumentation **entries;	/* dynamic array of pointers */
	Instrumentation *current;	/* top of stack, or &instr_sink when empty */
} InstrStackState;

/*
 * Running totals of the current backend's buffer/WAL usage, which are never
 * reset.  Statements and other sections of code are measured by diffing them.
 *
 * In a parallel leader these include the usage its workers reported back, so
 * that a statement's total covers what was done on its behalf.
 */
extern PGDLLIMPORT BufferUsage pgBufferUsage;
extern PGDLLIMPORT WalUsage pgWalUsage;

/*
 * The entry that is current while nothing wants to know what is going on,
 * i.e. when the stack is empty, or outside of the plan nodes of a running
 * query (see InstrRunStart).  Nobody reads it; it only saves checking whether
 * there is a current entry whenever a counter is updated.
 */
extern PGDLLIMPORT Instrumentation instr_sink;

/*
 * The instrumentation stack state. The 'current' field points to the
 * currently active stack entry, which is updated as activity happens,
 * alongside the global counters.
 */
extern PGDLLIMPORT InstrStackState instr_stack;

extern void InstrStackGrow(void);

/*
 * Pushes the stack so that all WAL/buffer usage updates go to the passed in
 * instrumentation entry (too).  Only allowed within an instrumentation run,
 * see InstrRunStart.
 */
static inline void
InstrPushStack(Instrumentation *instr)
{
	if (unlikely(instr_stack.stack_size == instr_stack.stack_space))
		InstrStackGrow();

	instr_stack.entries[instr_stack.stack_size++] = instr;
	instr_stack.current = instr;
}

/*
 * Pops the stack entry back to the previous one that was effective at
 * InstrPushStack.  This is never done after an error: ending the run, or the
 * abort of the (sub)transaction, takes care of the entries left behind.
 */
static inline void
InstrPopStack(Instrumentation *instr)
{
	Assert(instr_stack.stack_size > 0);
	Assert(instr_stack.entries[instr_stack.stack_size - 1] == instr);
	instr_stack.stack_size--;
	instr_stack.current = instr_stack.stack_size > 0
		? instr_stack.entries[instr_stack.stack_size - 1]
		: &instr_sink;
}

extern Instrumentation *InstrAlloc(int instrument_options);
extern void InstrInitOptions(Instrumentation *instr, int instrument_options);
extern void InstrStart(Instrumentation *instr);
extern void InstrStop(Instrumentation *instr);
extern void InstrAccumStack(Instrumentation *dst, Instrumentation *add);

extern QueryInstrumentation *InstrQueryAlloc(int instrument_options);
extern void InstrQueryFree(QueryInstrumentation *qinstr);

extern void InstrRunStart(QueryInstrumentation *qinstr);
extern void InstrRunStop(void);
extern void AtAbort_Instrumentation(void);
extern void AtSubAbort_Instrumentation(int nestLevel);

extern void InstrStartParallelQuery(void);
extern void InstrEndParallelQuery(BufferUsage *bufusage, WalUsage *walusage);
extern void InstrAccumParallelQuery(BufferUsage *bufusage, WalUsage *walusage,
									bool shown_per_node);

extern NodeInstrumentation *InstrAllocNode(QueryInstrumentation *qinstr,
										   int instrument_options,
										   bool async_mode);
extern void InstrInitNode(NodeInstrumentation *instr, int instrument_options,
						  bool async_mode);
extern void InstrStartNode(NodeInstrumentation *instr);
extern void InstrStopNode(NodeInstrumentation *instr, double nTuples);
extern void InstrUpdateTupleCount(NodeInstrumentation *instr, double nTuples);
extern void InstrEndLoop(NodeInstrumentation *instr);
extern void InstrAggNode(NodeInstrumentation *dst, NodeInstrumentation *add);

extern TriggerInstrumentation *InstrAllocTrigger(int n, int instrument_options);
extern void InstrStartTrigger(TriggerInstrumentation *tginstr);
extern void InstrStopTrigger(TriggerInstrumentation *tginstr, int64 firings);

extern void BufferUsageAccumDiff(BufferUsage *dst,
								 const BufferUsage *add, const BufferUsage *sub);
extern void BufferUsageAdd(BufferUsage *dst, const BufferUsage *add);
extern void WalUsageAdd(WalUsage *dst, const WalUsage *add);
extern void WalUsageAccumDiff(WalUsage *dst, const WalUsage *add,
							  const WalUsage *sub);

#define INSTR_BUFUSAGE_INCR(fld) do { \
		pgBufferUsage.fld++; \
		instr_stack.current->bufusage.fld++; \
	} while (0)
#define INSTR_BUFUSAGE_ADD(fld,val) do { \
		pgBufferUsage.fld += (val); \
		instr_stack.current->bufusage.fld += (val); \
	} while (0)
#define INSTR_BUFUSAGE_TIME_ADD(fld,val) do { \
		INSTR_TIME_ADD(pgBufferUsage.fld, val); \
		INSTR_TIME_ADD(instr_stack.current->bufusage.fld, val); \
	} while (0)
#define INSTR_BUFUSAGE_TIME_ACCUM_DIFF(fld,endval,startval) do { \
		INSTR_TIME_ACCUM_DIFF(pgBufferUsage.fld, endval, startval); \
		INSTR_TIME_ACCUM_DIFF(instr_stack.current->bufusage.fld, endval, startval); \
	} while (0)

#define INSTR_WALUSAGE_INCR(fld) do { \
		pgWalUsage.fld++; \
		instr_stack.current->walusage.fld++; \
	} while (0)
#define INSTR_WALUSAGE_ADD(fld,val) do { \
		pgWalUsage.fld += (val); \
		instr_stack.current->walusage.fld += (val); \
	} while (0)

#endif							/* INSTRUMENT_H */
