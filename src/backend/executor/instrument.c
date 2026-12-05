/*-------------------------------------------------------------------------
 *
 * instrument.c
 *	 functions for instrumentation of plan execution
 *
 *
 * Copyright (c) 2001-2026, PostgreSQL Global Development Group
 *
 * IDENTIFICATION
 *	  src/backend/executor/instrument.c
 *
 *-------------------------------------------------------------------------
 */
#include "postgres.h"

#include <unistd.h>

#include "executor/executor.h"
#include "executor/instrument.h"
#include "executor/tuptable.h"
#include "nodes/execnodes.h"
#include "portability/instr_time.h"
#include "utils/guc_hooks.h"
#include "utils/injection_point.h"
#include "access/xact.h"
#include "utils/memutils.h"
#include "utils/resowner.h"

BufferUsage pgBufferUsage;
static BufferUsage save_pgBufferUsage;
WalUsage	pgWalUsage;
static WalUsage save_pgWalUsage;
BufferUsage pgWorkerBufferUsage;
WalUsage	pgWorkerWalUsage;

/*
 * Number of times usage was imported from parallel workers.  This lets a
 * process that never did skip everything related to the worker counters.
 */
static uint64 worker_imports = 0;
Instrumentation instr_sink;

/*
 * An instrumentation run: a stretch of execution during which entries are
 * pushed onto the instrumentation stack, see InstrRunStart.
 */
typedef struct InstrRun
{
	int			stack_size;		/* size of the stack when the run started */
	int			nest_level;		/* transaction nesting level it started at */
	InstrUsage	usage_start;	/* global counters when the run started */
	InstrUsage	worker_start;	/* ditto, of what was imported from workers */
	QueryInstrumentation *owner;	/* whose entries the run pushes */
} InstrRun;

static InstrRun *instr_runs = NULL;
static int	instr_runs_space = 0;
static int	instr_nruns = 0;

InstrStackState instr_stack = {
	.stack_space = 0,
	.stack_size = 0,
	.entries = NULL,
	.current = &instr_sink,
};

void
InstrStackGrow(void)
{
	int			space = instr_stack.stack_space;

	Assert(instr_stack.stack_size >= instr_stack.stack_space);

	/*
	 * Growing the stack is the only part of pushing an entry that can fail,
	 * so this allows testing that an entry is cleaned up correctly when it
	 * could not be pushed.
	 */
	INJECTION_POINT("instrumentation-stack-grow", NULL);

	if (instr_stack.entries == NULL)
	{
		space = 10;				/* Allocate sufficient initial space for
								 * typical activity */
		instr_stack.entries = MemoryContextAlloc(TopMemoryContext,
												 sizeof(Instrumentation *) * space);
	}
	else
	{
		space *= 2;
		instr_stack.entries = repalloc_array(instr_stack.entries, Instrumentation *, space);
	}

	/* Update stack space after allocation succeeded to protect against OOMs */
	instr_stack.stack_space = space;
}

/* General purpose instrumentation handling */
static inline bool
InstrNeedStack(int instrument_options)
{
	return (instrument_options & (INSTRUMENT_BUFFERS | INSTRUMENT_WAL)) != 0;
}

void
InstrInitOptions(Instrumentation *instr, int instrument_options)
{
	instr->need_stack = InstrNeedStack(instrument_options);
	instr->need_timer = (instrument_options & INSTRUMENT_TIMER) != 0;
}

static inline void
InstrStartTimer(Instrumentation *instr)
{
	if (!INSTR_TIME_IS_ZERO(instr->starttime))
		elog(ERROR, "InstrStart called twice in a row");

	INSTR_TIME_SET_CURRENT_FAST(instr->starttime);
}

static inline void
InstrStopTimer(Instrumentation *instr, instr_time *accum_time)
{
	instr_time	endtime;

	if (INSTR_TIME_IS_ZERO(instr->starttime))
		elog(ERROR, "InstrStop called without start");

	INSTR_TIME_SET_CURRENT_FAST(endtime);
	INSTR_TIME_ACCUM_DIFF(*accum_time, endtime, instr->starttime);

	INSTR_TIME_SET_ZERO(instr->starttime);
}

/* Start the timer, and enter the entry onto the instrumentation stack */
static inline void
InstrStartCommon(Instrumentation *instr)
{
	if (instr->need_timer)
		InstrStartTimer(instr);

	if (instr->need_stack)
		InstrPushStack(instr);
}

void
InstrStart(Instrumentation *instr)
{
	InstrStartCommon(instr);
}

/*
 * Helper for InstrStop() and InstrStopNode(), to avoid code duplication
 * despite slightly different needs about how time is accumulated.
 */
static inline void
InstrStopCommon(Instrumentation *instr, instr_time *accum_time)
{
	/* update the time only if the timer was requested */
	if (instr->need_timer)
		InstrStopTimer(instr, accum_time);

	if (instr->need_stack)
		InstrPopStack(instr);
}

void
InstrStop(Instrumentation *instr)
{
	InstrStopCommon(instr, &instr->total);
}

/*
 * Query instrumentation handling
 *
 * See QueryInstrumentation, and "Statement Totals" in README.instrument.
 */

/*
 * Initialize a query entry in caller-provided memory.  Such an entry cannot
 * have child entries, see InstrQueryAlloc for that.
 */
void
InstrQueryInit(QueryInstrumentation *qinstr, int instrument_options)
{
	memset(qinstr, 0, sizeof(QueryInstrumentation));
	qinstr->instrument_options = instrument_options;
	qinstr->instr.need_timer = (instrument_options & INSTRUMENT_TIMER) != 0;
	qinstr->need_bufusage = (instrument_options & INSTRUMENT_BUFFERS) != 0;
	qinstr->need_walusage = (instrument_options & INSTRUMENT_WAL) != 0;
}

void
InstrQueryStart(QueryInstrumentation *qinstr)
{
	if (qinstr->instr.need_timer)
		InstrStartTimer(&qinstr->instr);

	/* save the global counters at start, if needed */
	if (qinstr->need_bufusage)
		qinstr->usage_start.bufusage = pgBufferUsage;
	if (qinstr->need_walusage)
		qinstr->usage_start.walusage = pgWalUsage;

	/*
	 * Likewise for what was imported from parallel workers.  As long as the
	 * process never imported anything, those counters are all zero, like
	 * worker_start.
	 */
	qinstr->worker_imports_start = worker_imports;
	if (worker_imports != 0)
	{
		if (qinstr->need_bufusage)
			qinstr->worker_start.bufusage = pgWorkerBufferUsage;
		if (qinstr->need_walusage)
			qinstr->worker_start.walusage = pgWorkerWalUsage;
	}
}

void
InstrQueryStop(QueryInstrumentation *qinstr)
{
	if (qinstr->instr.need_timer)
		InstrStopTimer(&qinstr->instr, &qinstr->instr.total);

	/* Add what the global counters advanced by since InstrQueryStart */
	if (qinstr->need_bufusage)
		BufferUsageAccumDiff(&qinstr->instr.bufusage,
							 &pgBufferUsage, &qinstr->usage_start.bufusage);
	if (qinstr->need_walusage)
		WalUsageAccumDiff(&qinstr->instr.walusage,
						  &pgWalUsage, &qinstr->usage_start.walusage);

	/* Common case: no parallel workers were involved */
	if (worker_imports == qinstr->worker_imports_start)
		return;

	if (qinstr->need_bufusage)
		BufferUsageAccumDiff(&qinstr->worker_usage.bufusage,
							 &pgWorkerBufferUsage,
							 &qinstr->worker_start.bufusage);
	if (qinstr->need_walusage)
		WalUsageAccumDiff(&qinstr->worker_usage.walusage,
						  &pgWorkerWalUsage,
						  &qinstr->worker_start.walusage);
	qinstr->has_worker_usage = true;
}

/*
 * Total buffer/WAL usage of a statement so far, as of the last
 * InstrQueryStop, including what parallel workers did on its behalf.
 */
void
InstrTotalUsage(const QueryInstrumentation *qinstr, BufferUsage *bufusage,
				WalUsage *walusage)
{
	if (bufusage)
	{
		*bufusage = qinstr->instr.bufusage;
		if (qinstr->has_worker_usage)
			BufferUsageAdd(bufusage, &qinstr->worker_usage.bufusage);
	}
	if (walusage)
	{
		*walusage = qinstr->instr.walusage;
		if (qinstr->has_worker_usage)
			WalUsageAdd(walusage, &qinstr->worker_usage.walusage);
	}
}

/*
 * Instrumentation runs
 *
 * Entries on the instrumentation stack, i.e. plan nodes, hold what happened
 * while they were current, and nothing ever adds them up.  So when a query
 * with such entries is run by a plan node of another query, e.g. through a
 * function, the calling node would miss whatever the nodes of the inner
 * query recorded.  A run takes care of that: it remembers the global counters
 * when it starts, and when it ends, adds what they advanced by to the entry
 * that was current before, i.e. everything that happened during the run,
 * whichever entry recorded it.  While the run is in progress but none of its
 * entries is current, activity goes to instr_sink, so that it is not counted
 * for the calling node twice.
 *
 * The executor brackets each call into a query that has such entries with a
 * run.  Since the calling node is given what each call did, this also does
 * the right thing for a cursor, which is run piecemeal by different callers.
 *
 * If an error abandons a run, the abort of the (sub)transaction ends it in
 * the same way (see AtSubAbort_Instrumentation), which also takes whatever
 * was left on the stack off it.  Hence nothing may be pushed outside of a
 * run.  The records are kept in TopMemoryContext, so that this does not
 * depend on what memory the error cleanup has released by then.
 */

/*
 * End the run at position 'idx', along with any runs started within it that
 * were abandoned: reset the stack to where it was when the run started, and
 * add what happened since to the entry that is current again.
 */
static void
InstrRunEnd(int idx)
{
	InstrRun   *run = &instr_runs[idx];
	Instrumentation *prev;

	Assert(idx >= 0 && idx < instr_nruns);
	Assert(run->stack_size <= instr_stack.stack_size);

	instr_stack.stack_size = run->stack_size;
	prev = run->stack_size > 0
		? instr_stack.entries[run->stack_size - 1]
		: &instr_sink;
	instr_stack.current = prev;
	instr_nruns = idx;

	/* Nobody is interested in what the sink would get */
	if (prev != &instr_sink)
	{
		BufferUsageAccumDiff(&prev->bufusage,
							 &pgBufferUsage, &run->usage_start.bufusage);
		WalUsageAccumDiff(&prev->walusage,
						  &pgWalUsage, &run->usage_start.walusage);

		/*
		 * The entry is for display only, so unlike the process' own counters
		 * it also gets what parallel workers did during the run.
		 */
		BufferUsageAccumDiff(&prev->bufusage,
							 &pgWorkerBufferUsage, &run->worker_start.bufusage);
		WalUsageAccumDiff(&prev->walusage,
						  &pgWorkerWalUsage, &run->worker_start.walusage);
	}
}

/*
 * Start an instrumentation run for the child entries of 'qinstr'.
 */
void
InstrRunStart(QueryInstrumentation *qinstr)
{
	InstrRun   *run;

	/* Make room first, so that we cannot fail half way through */
	if (instr_nruns == instr_runs_space)
	{
		if (instr_runs == NULL)
		{
			instr_runs = MemoryContextAlloc(TopMemoryContext,
											8 * sizeof(InstrRun));
			instr_runs_space = 8;
		}
		else
		{
			instr_runs = repalloc_array(instr_runs, InstrRun,
										instr_runs_space * 2);
			instr_runs_space *= 2;
		}
	}
	if (instr_stack.stack_size == instr_stack.stack_space)
		InstrStackGrow();

	run = &instr_runs[instr_nruns++];
	run->stack_size = instr_stack.stack_size;
	run->nest_level = GetCurrentTransactionNestLevel();
	run->owner = qinstr;
	run->usage_start.bufusage = pgBufferUsage;
	run->usage_start.walusage = pgWalUsage;
	run->worker_start.bufusage = pgWorkerBufferUsage;
	run->worker_start.walusage = pgWorkerWalUsage;

	InstrPushStack(&instr_sink);
}

void
InstrRunStop(void)
{
	Assert(instr_nruns > 0);
	Assert(instr_stack.stack_size == instr_runs[instr_nruns - 1].stack_size + 1);
	Assert(instr_stack.current == &instr_sink);

	InstrRunEnd(instr_nruns - 1);
}

/*
 * End the runs that the abort of the subtransaction at the given nesting
 * level abandons, i.e. those that were started within it.  The entry that was
 * current when the outermost of them started belongs to code that goes on
 * running, and is given what the abandoned runs did.
 *
 * This has to happen before the abort releases the memory of the queries that
 * failed, as the current entry is still one of theirs.
 */
void
AtSubAbort_Instrumentation(int nestLevel)
{
	int			idx = instr_nruns;

	while (idx > 0 && instr_runs[idx - 1].nest_level >= nestLevel)
		idx--;

	if (idx < instr_nruns)
		InstrRunEnd(idx);
}

/*
 * End the runs of a query entry that is about to be released, if any are
 * still open.  That does not normally happen: a run is stopped by the code
 * that started it, or ended by the abort of the (sub)transaction, before the
 * entry is released.  But the entries on the stack above such a run are the
 * child entries we are about to free, so make sure of it, rather than rely on
 * all error cleanup code getting the order right.
 */
static void
InstrRunEndOwned(QueryInstrumentation *qinstr)
{
	for (int i = 0; i < instr_nruns; i++)
	{
		if (instr_runs[i].owner == qinstr)
		{
			InstrRunEnd(i);
			break;
		}
	}
}

/* Likewise for the abort of the top-level transaction: nothing survives */
void
AtAbort_Instrumentation(void)
{
	if (instr_nruns > 0)
		InstrRunEnd(0);

	Assert(instr_stack.stack_size == 0);
	instr_stack.stack_size = 0;
	instr_stack.current = &instr_sink;
}

/* note current values during parallel executor startup */
void
InstrStartParallelQuery(void)
{
	save_pgBufferUsage = pgBufferUsage;
	save_pgWalUsage = pgWalUsage;
}

/*
 * Report usage after parallel executor shutdown.  The totals include what the
 * worker's plan nodes did, since the global counters are kept updated
 * alongside the instrumentation stack.
 */
void
InstrEndParallelQuery(BufferUsage *bufusage, WalUsage *walusage)
{
	memset(bufusage, 0, sizeof(BufferUsage));
	BufferUsageAccumDiff(bufusage, &pgBufferUsage, &save_pgBufferUsage);
	memset(walusage, 0, sizeof(WalUsage));
	WalUsageAccumDiff(walusage, &pgWalUsage, &save_pgWalUsage);
}

/*
 * Import what a parallel worker did, in its leader.
 *
 * Each worker reports its own activity to the cumulative statistics system,
 * so this must never reach the counters of the leader's own activity.  The
 * usage goes to the separate counters of what was imported from workers,
 * which the totals of the statements being run include (see
 * InstrTotalUsage).
 *
 * It is also added to the current stack entry, e.g. the plan node of an
 * enclosing statement that ran this one through a function, like the
 * statement's own activity; stack entries are for display only.  That is
 * unless 'shown_per_node' is set, for the workers of a query with per-node
 * buffer/WAL usage: the leader shows what they did with the plan nodes they
 * ran, from the per-node statistics it retrieves, while the current entry is
 * typically the Gather node, which EXPLAIN would then show that activity in
 * twice.  The entry that ran that query gets the usage when the
 * instrumentation run ends, like everything else the query did.
 */
void
InstrAccumParallelQuery(BufferUsage *bufusage, WalUsage *walusage,
						bool shown_per_node)
{
	BufferUsageAdd(&pgWorkerBufferUsage, bufusage);
	WalUsageAdd(&pgWorkerWalUsage, walusage);
	worker_imports++;

	if (!shown_per_node)
	{
		BufferUsageAdd(&instr_stack.current->bufusage, bufusage);
		WalUsageAdd(&instr_stack.current->walusage, walusage);
	}
}

/* Node instrumentation handling */

/*
 * Query entries that can have child entries
 *
 * See QueryInstrumentation, and "Memory" in README.instrument.
 */
static void ResOwnerReleaseInstrumentation(Datum res);
static const ResourceOwnerDesc instrumentation_resowner_desc =
{
	.name = "instrumentation",
	.release_phase = RESOURCE_RELEASE_AFTER_LOCKS,
	.release_priority = RELEASE_PRIO_INSTRUMENTATION,
	.ReleaseResource = ResOwnerReleaseInstrumentation,
	.DebugPrint = NULL,			/* default message is fine */
};

/* Free a query entry along with all child allocations */
static void
InstrQueryRelease(QueryInstrumentation *qinstr)
{
	MemoryContext instr_cxt = qinstr->instr_cxt;

	/* Nothing on the stack may point into what we are about to free */
	InstrRunEndOwned(qinstr);

	pfree(qinstr);

	if (instr_cxt != NULL)
		MemoryContextDelete(instr_cxt);
}

static void
ResOwnerReleaseInstrumentation(Datum res)
{
	InstrQueryRelease((QueryInstrumentation *) DatumGetPointer(res));
}

/*
 * Allocate a query entry that can have child entries, to be released with
 * InstrQueryFree.
 *
 * The entry is handed to the current ResourceOwner right away, which releases
 * it on abort.  See "Memory" in README.instrument.
 */
QueryInstrumentation *
InstrQueryAlloc(int instrument_options)
{
	QueryInstrumentation *qinstr;

	Assert(CurrentResourceOwner != NULL);

	/* Make sure we can't fail between allocating and registering the entry */
	ResourceOwnerEnlarge(CurrentResourceOwner);

	qinstr = MemoryContextAlloc(TopMemoryContext,
								sizeof(QueryInstrumentation));
	InstrQueryInit(qinstr, instrument_options);

	qinstr->owner = CurrentResourceOwner;
	ResourceOwnerRemember(qinstr->owner, PointerGetDatum(qinstr),
						  &instrumentation_resowner_desc);

	return qinstr;
}

/*
 * Release a query entry from InstrQueryAlloc, along with all child
 * allocations, once nobody needs to read them anymore.
 */
void
InstrQueryFree(QueryInstrumentation *qinstr)
{
	Assert(qinstr->owner != NULL);

	ResourceOwnerForget(qinstr->owner, PointerGetDatum(qinstr),
						&instrumentation_resowner_desc);
	InstrQueryRelease(qinstr);
}

/*
 * The memory context that the child entries of a query entry must be
 * allocated in, which is created on first use.
 */
static MemoryContext
InstrQueryGetContext(QueryInstrumentation *qinstr)
{
	/*
	 * Entries in caller-provided memory, which no resource owner is
	 * responsible for, cannot have children.
	 */
	if (qinstr->owner == NULL)
		elog(ERROR, "query instrumentation entry cannot have child entries");

	/*
	 * The entry is registered with a resource owner already, so the context
	 * can go below TopMemoryContext right away.
	 */
	if (qinstr->instr_cxt == NULL)
		qinstr->instr_cxt = AllocSetContextCreate(TopMemoryContext,
												  "Instrumentation",
												  ALLOCSET_SMALL_SIZES);

	return qinstr->instr_cxt;
}

/*
 * Allocate a child entry of a query entry, for measuring the buffer/WAL usage
 * of a part of a plan node separately from the rest of it, e.g. the table
 * accesses of an index scan.  The caller pushes it around the activity to
 * measure (InstrPushStack/InstrPopStack), which must be while the plan node
 * runs, and thereby within an instrumentation run (see InstrRunStart).
 */
Instrumentation *
InstrAllocChild(QueryInstrumentation *qinstr, int instrument_options)
{
	Instrumentation *instr;

	Assert(InstrNeedStack(instrument_options));

	instr = MemoryContextAllocZero(InstrQueryGetContext(qinstr),
								   sizeof(Instrumentation));
	InstrInitOptions(instr, instrument_options);

	return instr;
}

/* Allocate new node instrumentation structure, as a child entry of 'qinstr' */
NodeInstrumentation *
InstrAllocNode(QueryInstrumentation *qinstr, int instrument_options,
			   bool async_mode)
{
	NodeInstrumentation *instr = MemoryContextAlloc(InstrQueryGetContext(qinstr),
													sizeof(NodeInstrumentation));

	InstrInitNode(instr, instrument_options, async_mode);

	return instr;
}

/* Initialize a pre-allocated instrumentation structure. */
void
InstrInitNode(NodeInstrumentation *instr, int instrument_options, bool async_mode)
{
	memset(instr, 0, sizeof(NodeInstrumentation));
	InstrInitOptions(&instr->instr, instrument_options);
	instr->async_mode = async_mode;
}

/* Entry to a plan node. If you modify this, check InstrNodeSetupExecProcNode. */
void
InstrStartNode(NodeInstrumentation *instr)
{
	InstrStartCommon(&instr->instr);
}

/*
 * Count the tuples returned by a plan node call, and remember the time it
 * took to get to the first tuple of this cycle (which InstrEndLoop turns into
 * the node's startup time).  Must be called after the node's timer has been
 * stopped for this call.
 *
 * Shared by InstrStopNode and the specialized ExecProcNode wrappers below,
 * so that both account in exactly the same way.
 */
static inline void
InstrCountNodeTuples(NodeInstrumentation *instr, double nTuples)
{
	double		save_tuplecount = instr->tuplecount;

	/* count the returned tuples */
	instr->tuplecount += nTuples;

	/* Is this the first tuple of this cycle? */
	if (!instr->running)
	{
		instr->running = true;
		instr->firsttuple = instr->counter;
	}
	else
	{
		/*
		 * In async mode, if the plan node hadn't emitted any tuples before,
		 * this might be the first tuple
		 */
		if (instr->async_mode && save_tuplecount < 1.0)
			instr->firsttuple = instr->counter;
	}
}

/* Exit from a plan node */
void
InstrStopNode(NodeInstrumentation *instr, double nTuples)
{
	/*
	 * Note that in contrast to InstrStop() the time is accumulated into
	 * NodeInstrumentation->counter, with total only getting updated in
	 * InstrEndLoop.  We need the separate counter variable because we need to
	 * calculate start-up time for the first tuple in each cycle, and then
	 * accumulate it together.
	 */
	InstrStopCommon(&instr->instr, &instr->counter);

	InstrCountNodeTuples(instr, nTuples);
}

/*
 * ExecProcNode wrappers that perform instrumentation calls.  By keeping
 * them in separate functions, we avoid overhead in the normal case where
 * no instrumentation is wanted.
 *
 * These functions are equivalent to running ExecProcNodeReal wrapped in
 * InstrStartNode and InstrStopNode, but avoid the conditionals in the hot path
 * by checking the instrumentation options when the ExecProcNode pointer gets
 * first set, and then using a special-purpose function for each. This results
 * in a more optimized set of compiled instructions.
 *
 * This is implemented in instrument.c as all the functions it calls directly
 * are here, allowing them to be inlined even when not using LTO.
 */

/* Simplified pop: restore saved state instead of re-deriving from array */
static inline void
InstrPopStackTo(Instrumentation *prev)
{
	Assert(instr_stack.stack_size > 0);
	Assert(instr_stack.stack_size > 1 ? instr_stack.entries[instr_stack.stack_size - 2] == prev : &instr_sink == prev);
	instr_stack.stack_size--;
	instr_stack.current = prev;
}

static pg_always_inline TupleTableSlot *
ExecProcNodeInstr(PlanState *node, bool need_timer, bool need_stack)
{
	NodeInstrumentation *instr = node->instrument;
	Instrumentation *prev = instr_stack.current;
	TupleTableSlot *result;

	if (need_stack)
		InstrPushStack(&instr->instr);
	if (need_timer)
		InstrStartTimer(&instr->instr);

	result = node->ExecProcNodeReal(node);

	if (need_timer)
		InstrStopTimer(&instr->instr, &instr->counter);
	if (need_stack)
		InstrPopStackTo(prev);

	InstrCountNodeTuples(instr, TupIsNull(result) ? 0.0 : 1.0);

	return result;
}

static TupleTableSlot *
ExecProcNodeInstrFull(PlanState *node)
{
	return ExecProcNodeInstr(node, true, true);
}

static TupleTableSlot *
ExecProcNodeInstrRowsStackOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, false, true);
}

static TupleTableSlot *
ExecProcNodeInstrRowsTimerOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, true, false);
}

static TupleTableSlot *
ExecProcNodeInstrRowsOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, false, false);
}

/*
 * Returns an ExecProcNode wrapper that performs instrumentation calls,
 * tailored to the instrumentation options enabled for the node.
 */
ExecProcNodeMtd
InstrNodeSetupExecProcNode(NodeInstrumentation *instr)
{
	bool		need_timer = instr->instr.need_timer;
	bool		need_stack = instr->instr.need_stack;

	if (need_timer && need_stack)
		return ExecProcNodeInstrFull;
	else if (need_stack)
		return ExecProcNodeInstrRowsStackOnly;
	else if (need_timer)
		return ExecProcNodeInstrRowsTimerOnly;
	else
		return ExecProcNodeInstrRowsOnly;
}

/* Update tuple count */
void
InstrUpdateTupleCount(NodeInstrumentation *instr, double nTuples)
{
	/* count the returned tuples */
	instr->tuplecount += nTuples;
}

/* Finish a run cycle for a plan node */
void
InstrEndLoop(NodeInstrumentation *instr)
{
	/* Skip if nothing has happened, or already shut down */
	if (!instr->running)
		return;

	if (!INSTR_TIME_IS_ZERO(instr->instr.starttime))
		elog(ERROR, "InstrEndLoop called on running node");

	/* Accumulate per-cycle statistics into totals */
	INSTR_TIME_ADD(instr->startup, instr->firsttuple);
	INSTR_TIME_ADD(instr->instr.total, instr->counter);
	instr->ntuples += instr->tuplecount;
	instr->nloops += 1;

	/* Reset for next cycle (if any) */
	instr->running = false;
	INSTR_TIME_SET_ZERO(instr->instr.starttime);
	INSTR_TIME_SET_ZERO(instr->counter);
	INSTR_TIME_SET_ZERO(instr->firsttuple);
	instr->tuplecount = 0;
}

/*
 * Aggregate node instrumentation, e.g. a parallel worker's stats into its
 * shared memory slot, or for display purposes.  Must be called after
 * InstrEndLoop.
 */
void
InstrAggNode(NodeInstrumentation *dst, NodeInstrumentation *add)
{
	Assert(!add->running);

	INSTR_TIME_ADD(dst->startup, add->startup);
	INSTR_TIME_ADD(dst->instr.total, add->instr.total);
	dst->ntuples += add->ntuples;
	dst->ntuples2 += add->ntuples2;
	dst->nloops += add->nloops;
	dst->nfiltered1 += add->nfiltered1;
	dst->nfiltered2 += add->nfiltered2;

	InstrAccumStack(&dst->instr, &add->instr);
}

/*
 * Trigger instrumentation handling
 *
 * Besides the time spent in a trigger and the number of times it fired, its
 * buffer/WAL usage is tracked when requested.  For that, the trigger's entry
 * goes on the instrumentation stack while the trigger runs, like that of a
 * plan node, and is a child entry of the query's entry like it.  Its counters are thus not included in the plan node that fired
 * the trigger.
 *
 * Triggers of an instrumented query fire while the executor runs it, i.e.
 * within an instrumentation run (see InstrRunStart).
 */
TriggerInstrumentation *
InstrAllocTrigger(QueryInstrumentation *qinstr, int n, int instrument_options)
{
	TriggerInstrumentation *tginstr;
	int			i;

	tginstr = MemoryContextAllocZero(InstrQueryGetContext(qinstr),
									 n * sizeof(TriggerInstrumentation));

	for (i = 0; i < n; i++)
		InstrInitOptions(&tginstr[i].instr, instrument_options);

	return tginstr;
}

void
InstrStartTrigger(TriggerInstrumentation *tginstr)
{
	InstrStart(&tginstr->instr);
}

void
InstrStopTrigger(TriggerInstrumentation *tginstr, int64 firings)
{
	InstrStop(&tginstr->instr);
	tginstr->firings += firings;
}

void
InstrAccumStack(Instrumentation *dst, Instrumentation *add)
{
	Assert(dst != NULL);
	Assert(add != NULL);

	if (!add->need_stack)
		return;

	BufferUsageAdd(&dst->bufusage, &add->bufusage);
	WalUsageAdd(&dst->walusage, &add->walusage);
}

/* dst += add */
void
BufferUsageAdd(BufferUsage *dst, const BufferUsage *add)
{
	dst->shared_blks_hit += add->shared_blks_hit;
	dst->shared_blks_read += add->shared_blks_read;
	dst->shared_blks_dirtied += add->shared_blks_dirtied;
	dst->shared_blks_written += add->shared_blks_written;
	dst->local_blks_hit += add->local_blks_hit;
	dst->local_blks_read += add->local_blks_read;
	dst->local_blks_dirtied += add->local_blks_dirtied;
	dst->local_blks_written += add->local_blks_written;
	dst->temp_blks_read += add->temp_blks_read;
	dst->temp_blks_written += add->temp_blks_written;
	INSTR_TIME_ADD(dst->shared_blk_read_time, add->shared_blk_read_time);
	INSTR_TIME_ADD(dst->shared_blk_write_time, add->shared_blk_write_time);
	INSTR_TIME_ADD(dst->local_blk_read_time, add->local_blk_read_time);
	INSTR_TIME_ADD(dst->local_blk_write_time, add->local_blk_write_time);
	INSTR_TIME_ADD(dst->temp_blk_read_time, add->temp_blk_read_time);
	INSTR_TIME_ADD(dst->temp_blk_write_time, add->temp_blk_write_time);
}

/* dst += add - sub */
inline void
BufferUsageAccumDiff(BufferUsage *dst,
					 const BufferUsage *add,
					 const BufferUsage *sub)
{
	dst->shared_blks_hit += add->shared_blks_hit - sub->shared_blks_hit;
	dst->shared_blks_read += add->shared_blks_read - sub->shared_blks_read;
	dst->shared_blks_dirtied += add->shared_blks_dirtied - sub->shared_blks_dirtied;
	dst->shared_blks_written += add->shared_blks_written - sub->shared_blks_written;
	dst->local_blks_hit += add->local_blks_hit - sub->local_blks_hit;
	dst->local_blks_read += add->local_blks_read - sub->local_blks_read;
	dst->local_blks_dirtied += add->local_blks_dirtied - sub->local_blks_dirtied;
	dst->local_blks_written += add->local_blks_written - sub->local_blks_written;
	dst->temp_blks_read += add->temp_blks_read - sub->temp_blks_read;
	dst->temp_blks_written += add->temp_blks_written - sub->temp_blks_written;
	INSTR_TIME_ACCUM_DIFF(dst->shared_blk_read_time,
						  add->shared_blk_read_time, sub->shared_blk_read_time);
	INSTR_TIME_ACCUM_DIFF(dst->shared_blk_write_time,
						  add->shared_blk_write_time, sub->shared_blk_write_time);
	INSTR_TIME_ACCUM_DIFF(dst->local_blk_read_time,
						  add->local_blk_read_time, sub->local_blk_read_time);
	INSTR_TIME_ACCUM_DIFF(dst->local_blk_write_time,
						  add->local_blk_write_time, sub->local_blk_write_time);
	INSTR_TIME_ACCUM_DIFF(dst->temp_blk_read_time,
						  add->temp_blk_read_time, sub->temp_blk_read_time);
	INSTR_TIME_ACCUM_DIFF(dst->temp_blk_write_time,
						  add->temp_blk_write_time, sub->temp_blk_write_time);
}

/* helper functions for WAL usage accumulation */
void
WalUsageAdd(WalUsage *dst, const WalUsage *add)
{
	dst->wal_bytes += add->wal_bytes;
	dst->wal_records += add->wal_records;
	dst->wal_fpi += add->wal_fpi;
	dst->wal_fpi_bytes += add->wal_fpi_bytes;
	dst->wal_buffers_full += add->wal_buffers_full;
}

inline void
WalUsageAccumDiff(WalUsage *dst, const WalUsage *add, const WalUsage *sub)
{
	dst->wal_bytes += add->wal_bytes - sub->wal_bytes;
	dst->wal_records += add->wal_records - sub->wal_records;
	dst->wal_fpi += add->wal_fpi - sub->wal_fpi;
	dst->wal_fpi_bytes += add->wal_fpi_bytes - sub->wal_fpi_bytes;
	dst->wal_buffers_full += add->wal_buffers_full - sub->wal_buffers_full;
}

/* GUC hooks for timing_clock_source */

bool
check_timing_clock_source(int *newval, void **extra, GucSource source)
{
	/*
	 * Do nothing if timing is not initialized. This is only expected on child
	 * processes in EXEC_BACKEND builds, as GUC hooks can be called during
	 * InitializeGUCOptions() before InitProcessGlobals() has had a chance to
	 * run pg_initialize_timing(). Instead, TSC will be initialized via
	 * restore_backend_variables.
	 */
#ifdef EXEC_BACKEND
	if (!timing_initialized)
		return true;
#else
	Assert(timing_initialized);
#endif

#if PG_INSTR_TSC_CLOCK
	pg_initialize_timing_tsc();

	if (*newval == TIMING_CLOCK_SOURCE_TSC && timing_tsc_frequency_khz <= 0)
	{
		GUC_check_errdetail("TSC is not supported as timing clock source");
		return false;
	}
#endif

	return true;
}

void
assign_timing_clock_source(int newval, void *extra)
{
#ifdef EXEC_BACKEND
	if (!timing_initialized)
		return;
#else
	Assert(timing_initialized);
#endif

	/*
	 * Ignore the return code since the check hook already verified TSC is
	 * usable if it's explicitly requested.
	 */
	pg_set_timing_clock_source(newval);
}

const char *
show_timing_clock_source(void)
{
	switch (timing_clock_source)
	{
		case TIMING_CLOCK_SOURCE_AUTO:
#if PG_INSTR_TSC_CLOCK
			if (pg_current_timing_clock_source() == TIMING_CLOCK_SOURCE_TSC)
				return "auto (tsc)";
#endif
			return "auto (system)";
		case TIMING_CLOCK_SOURCE_SYSTEM:
			return "system";
#if PG_INSTR_TSC_CLOCK
		case TIMING_CLOCK_SOURCE_TSC:
			return "tsc";
#endif
	}

	/* unreachable */
	return "?";
}
