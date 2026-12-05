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
#include "utils/memutils.h"
#include "utils/resowner.h"

BufferUsage pgBufferUsage;
static BufferUsage save_pgBufferUsage;
WalUsage	pgWalUsage;
static WalUsage save_pgWalUsage;
Instrumentation instr_top;
InstrStackState instr_stack = {
	.stack_space = 0,
	.stack_size = 0,
	.entries = NULL,
	.current = &instr_top,
	.current_query = NULL,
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
Instrumentation *
InstrAlloc(int instrument_options)
{
	Instrumentation *instr = palloc0_object(Instrumentation);

	InstrInitOptions(instr, instrument_options);
	return instr;
}

void
InstrInitOptions(Instrumentation *instr, int instrument_options)
{
	instr->need_bufusage = (instrument_options & INSTRUMENT_BUFFERS) != 0;
	instr->need_walusage = (instrument_options & INSTRUMENT_WAL) != 0;
	instr->need_timer = (instrument_options & INSTRUMENT_TIMER) != 0;
}

static inline bool
InstrNeedStack(int instrument_options)
{
	return (instrument_options & (INSTRUMENT_BUFFERS | INSTRUMENT_WAL)) != 0;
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

/*
 * Common part of InstrStart and InstrStartNode: start the timer, and enter
 * the entry onto the instrumentation stack.
 *
 * The snapshot-based diffing (see struct comment in instrument.h) lives only
 * in InstrStart and InstrStop: node instrumentation never measures that way,
 * so keeping the checks out of here keeps them out of InstrStartNode and
 * InstrStopNode.  (The specialized ExecProcNode wrappers below don't use
 * either.)
 */
static inline void
InstrStartCommon(Instrumentation *instr)
{
	if (instr->need_timer)
		InstrStartTimer(instr);

	if (instr->need_stack)
		InstrPushStack(instr);
}

inline void
InstrStart(Instrumentation *instr)
{
	InstrStartCommon(instr);

	if (!instr->need_stack)
	{
		/* save buffer usage totals at start, if needed */
		if (instr->need_bufusage)
			instr->bufusage_start = pgBufferUsage;

		if (instr->need_walusage)
			instr->walusage_start = pgWalUsage;
	}
}

/*
 * Helper for InstrStop() and InstrStopNode(), to avoid code duplication
 * despite slightly different needs about how time is accumulated, and about
 * whether to take the entry off the stack ('pop').  Like InstrStartCommon,
 * this omits the snapshot-based diffing.
 */
static inline void
InstrStopCommon(Instrumentation *instr, instr_time *accum_time, bool pop)
{
	/* update the time only if the timer was requested */
	if (instr->need_timer)
		InstrStopTimer(instr, accum_time);

	if (pop)
		InstrPopStack(instr);
}

void
InstrStop(Instrumentation *instr)
{
	/*
	 * Entries other than query entries are always stopped while on top of the
	 * stack, by the code that started them, and nobody looks at them again
	 * once an error abandoned them.  So we don't keep track of whether they
	 * are on the stack; for query entries, see InstrQueryStopInternal.
	 */
	InstrStopCommon(instr, &instr->total, instr->need_stack);

	if (!instr->need_stack)
	{
		/* Add delta of buffer usage since InstrStart to the totals */
		if (instr->need_bufusage)
			BufferUsageAccumDiff(&instr->bufusage,
								 &pgBufferUsage, &instr->bufusage_start);

		if (instr->need_walusage)
			WalUsageAccumDiff(&instr->walusage,
							  &pgWalUsage, &instr->walusage_start);
	}
}

static void InstrQueryFinish(QueryInstrumentation *qinstr, bool allow_stopped);
static void InstrQueryStopInternal(QueryInstrumentation *qinstr);
static void InstrQueryRelease(QueryInstrumentation *qinstr);
static MemoryContext InstrQueryGetContext(QueryInstrumentation *qinstr);
static void InstrQueryRememberChild(QueryInstrumentation *parent,
									Instrumentation *child);

/*
 * Pop the entries above stack position 'idx', innermost first.  These belong
 * to code that has been (or is being) abandoned due to an error.  Query
 * entries among them are marked as no longer being on the stack, as they are
 * still going to be finalized; other entries are simply popped.  See "Abort
 * Safety" in README.instrument.
 */
static void
InstrUnwindStack(int idx)
{
	while (instr_stack.stack_size > idx + 1)
	{
		int			top = instr_stack.stack_size - 1;
		QueryInstrumentation *qinstr = instr_stack.current_query;

		if (qinstr != NULL && qinstr->stack_pos == top)
		{
			qinstr->on_stack = false;
			instr_stack.current_query = qinstr->parent_query;
		}

		instr_stack.stack_size--;
		instr_stack.current = instr_stack.entries[top - 1];
	}
}

/*
 * Workhorse for finalizing a query entry, normally and in the abort cleanup:
 * pops the entry off the stack, along with whatever is still above it, and
 * stops it.  Accumulating it to its parent is left to the caller.
 *
 * If 'allow_stopped' is set, the entry may already have been stopped, as a
 * query entry is between two fetches from a cursor.
 */
static void
InstrStopFinalizeInternal(QueryInstrumentation *qinstr, bool allow_stopped)
{
	Instrumentation *instr = &qinstr->instr;

	if (qinstr->on_stack)
	{
		int			idx = -1;

		for (int i = instr_stack.stack_size - 1; i >= 0; i--)
		{
			if (instr_stack.entries[i] == instr)
			{
				idx = i;
				break;
			}
		}

		if (idx < 0)
			elog(ERROR, "instrumentation entry not found on stack");

		InstrUnwindStack(idx);
	}

	if (!(allow_stopped && instr->need_timer &&
		  INSTR_TIME_IS_ZERO(instr->starttime)))
		InstrQueryStopInternal(qinstr);
}

/* Query instrumentation handling */

/*
 * Add the counters of 'src' to those of 'dst' and to 'passed', and, if given,
 * to 'src_passed'; then zero them in 'src' if 'zero' is set.
 */
static void
InstrUsagePassOn(Instrumentation *src, Instrumentation *dst,
				 InstrUsage *passed, InstrUsage *src_passed, bool zero)
{
	BufferUsageAdd(&dst->bufusage, &src->bufusage);
	WalUsageAdd(&dst->walusage, &src->walusage);
	BufferUsageAdd(&passed->bufusage, &src->bufusage);
	WalUsageAdd(&passed->walusage, &src->walusage);
	if (src_passed != NULL)
	{
		BufferUsageAdd(&src_passed->bufusage, &src->bufusage);
		WalUsageAdd(&src_passed->walusage, &src->walusage);
	}
	if (zero)
	{
		memset(&src->bufusage, 0, sizeof(BufferUsage));
		memset(&src->walusage, 0, sizeof(WalUsage));
	}
}

/*
 * Pass on what a query entry did since it last passed anything on: its own
 * counters and those of all its children.  It goes to the entry that is now
 * current, and is added to what the entry passed on before.  If the entry
 * passes on usage after each run, the counters are zeroed afterwards, see
 * QueryInstrumentation.passed.
 *
 * Called when the entry is finalized, including in the abort cleanup, with
 * 'final' set, and for an entry that passes on its usage after each run,
 * also each time it is stopped.  The entry must have been popped off the
 * stack.
 */
static void
InstrQueryPassOnRun(QueryInstrumentation *qinstr, bool final)
{
	Instrumentation *cur = instr_stack.current;
	Instrumentation **children = qinstr->children;
	int			nchildren = qinstr->nchildren;
	InstrUsage *child_passed;

	Assert(!qinstr->on_stack);

	/*
	 * When the entry is stopped, set up what's needed to keep track of the
	 * children's counters across runs, before passing anything on, so that an
	 * error here can't make us lose or double count anything.  At
	 * finalization, without this, the children's counters stay as they are,
	 * as their totals.
	 */
	if (!final && qinstr->child_passed == NULL && nchildren > 0)
		qinstr->child_passed = MemoryContextAllocZero(InstrQueryGetContext(qinstr),
													  qinstr->children_space * sizeof(InstrUsage));
	child_passed = qinstr->child_passed;

	/* The entry's own counters */
	InstrUsagePassOn(&qinstr->instr, cur, &qinstr->passed, NULL, true);

	/*
	 * When the entry is stopped, the children that ran; at finalization, all
	 * children, as they may also have done something while not marked as
	 * touched (see InstrStartNodeShutdown).
	 */
	for (int i = 0; i < nchildren; i++)
	{
		if (!final && !children[i]->touched)
			continue;
		children[i]->touched = false;

		if (child_passed != NULL)
			InstrUsagePassOn(children[i], cur, &qinstr->passed,
							 &child_passed[i], true);
		else
			InstrUsagePassOn(children[i], cur, &qinstr->passed, NULL, false);
	}
}

/*
 * Pass on what a query entry that is being finalized has not passed on yet,
 * see InstrQueryPassOnRun.  Afterwards, the entry's counters hold the
 * statement's total, including what its children did; the child entries hold
 * their own totals.
 *
 * This is only ever done once for an entry, however often it is finalized.
 * The entry must have been popped off the stack.  See "Statement Totals" in
 * README.instrument.
 */
static void
InstrQueryPassOnUsage(QueryInstrumentation *qinstr)
{
	if (!qinstr->instr.need_stack)
		return;

	Assert(!qinstr->on_stack);

	if (qinstr->finalized)
		return;

	/*
	 * An entry that passes on its usage only once has not passed on anything
	 * so far, so its counters and those of its children are their totals
	 * already.  Add up the statement's total in place and pass that on, which
	 * saves the bookkeeping InstrQueryPassOnRun needs for the other case.
	 */
	if (!qinstr->pass_on_each_run)
	{
		for (int i = 0; i < qinstr->nchildren; i++)
		{
			const Instrumentation *child = qinstr->children[i];

			BufferUsageAdd(&qinstr->instr.bufusage, &child->bufusage);
			WalUsageAdd(&qinstr->instr.walusage, &child->walusage);
		}

		InstrAccumStack(instr_stack.current, &qinstr->instr);
		qinstr->finalized = true;
		return;
	}

	/* Pass on what wasn't passed on when the entry was last stopped */
	InstrQueryPassOnRun(qinstr, true);

	/* From now on, the counters hold the totals again */
	qinstr->instr.bufusage = qinstr->passed.bufusage;
	qinstr->instr.walusage = qinstr->passed.walusage;
	if (qinstr->child_passed != NULL)
	{
		for (int i = 0; i < qinstr->nchildren; i++)
		{
			qinstr->children[i]->bufusage = qinstr->child_passed[i].bufusage;
			qinstr->children[i]->walusage = qinstr->child_passed[i].walusage;
		}
	}
	qinstr->finalized = true;
}

/*
 * Use ResourceOwner mechanism to correctly reset instr_stack on abort.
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

static inline void
ResourceOwnerRememberInstrumentation(ResourceOwner owner, QueryInstrumentation *qinstr)
{
	ResourceOwnerRemember(owner, PointerGetDatum(qinstr), &instrumentation_resowner_desc);
}

static inline void
ResourceOwnerForgetInstrumentation(ResourceOwner owner, QueryInstrumentation *qinstr)
{
	ResourceOwnerForget(owner, PointerGetDatum(qinstr), &instrumentation_resowner_desc);
}

static void
ResOwnerReleaseInstrumentation(Datum res)
{
	QueryInstrumentation *qinstr = (QueryInstrumentation *) DatumGetPointer(res);

	/*
	 * Ensure the stack is reset as expected, and pass on the entry's total.
	 * The entry stays registered until it is released, so it may well not be
	 * running at this point, or have been finalized already.
	 */
	InstrQueryFinish(qinstr, true);

	InstrQueryRelease(qinstr);
}

/*
 * Free a query entry that a resource owner was responsible for, along with
 * all child allocations.
 */
static void
InstrQueryRelease(QueryInstrumentation *qinstr)
{
	MemoryContext instr_cxt = qinstr->instr_cxt;

	pfree(qinstr);

	if (instr_cxt != NULL)
		MemoryContextDelete(instr_cxt);
}

/*
 * Allocate a query entry, to be released with InstrQueryFree.
 *
 * 'instrument_options' is what its child entries are going to track, which
 * determines whether the entry goes on the instrumentation stack, and
 * 'total_options' is what is wanted for the statement as a whole (see
 * InstrTotalUsage).  Both can ask for timing.
 *
 * The entry is handed to the current ResourceOwner right away, which releases
 * it on abort.  See "Memory" in README.instrument.
 */
QueryInstrumentation *
InstrQueryAlloc(int instrument_options, int total_options)
{
	QueryInstrumentation *instr;

	Assert(CurrentResourceOwner != NULL);

	/* Make sure we can't fail between allocating and registering the entry */
	ResourceOwnerEnlarge(CurrentResourceOwner);

	instr = MemoryContextAllocZero(TopMemoryContext, sizeof(QueryInstrumentation));
	instr->instrument_options = instrument_options;

	/*
	 * The buffer/WAL flags of a query entry stand for the statement's totals,
	 * which are measured by diffing for now, see InstrQueryStart.
	 */
	InstrInitOptions(&instr->instr, total_options);
	instr->instr.need_timer |= (instrument_options & INSTRUMENT_TIMER) != 0;
	instr->instr.need_stack = InstrNeedStack(instrument_options);

	instr->owner = CurrentResourceOwner;
	ResourceOwnerRememberInstrumentation(instr->owner, instr);

	return instr;
}

/*
 * Release a query entry from InstrQueryAlloc, along with all child
 * allocations, once nobody needs to read them anymore.
 */
void
InstrQueryFree(QueryInstrumentation *qinstr)
{
	/* Make sure nothing is lost if the caller did not finalize the entry */
	InstrQueryFinish(qinstr, true);

	ResourceOwnerForgetInstrumentation(qinstr->owner, qinstr);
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
	 * The entry is registered with a resource owner already, so the context
	 * can go below TopMemoryContext right away.
	 */
	if (qinstr->instr_cxt == NULL)
		qinstr->instr_cxt = AllocSetContextCreate(TopMemoryContext,
												  "Instrumentation",
												  ALLOCSET_SMALL_SIZES);

	return qinstr->instr_cxt;
}

void
InstrQueryStart(QueryInstrumentation *qinstr)
{
	/* The children have been added to the totals, so it cannot run again */
	Assert(!qinstr->finalized);

	InstrStartCommon(&qinstr->instr);

	/*
	 * For now, the statement's totals are measured by taking snapshots of the
	 * global counters, like a plain Instrumentation does, also for an entry
	 * that is on the stack.
	 */
	if (qinstr->instr.need_bufusage)
		qinstr->instr.bufusage_start = pgBufferUsage;
	if (qinstr->instr.need_walusage)
		qinstr->instr.walusage_start = pgWalUsage;
	qinstr->diff_started = true;

	/*
	 * If the entry went on the stack, it is now the innermost query entry
	 * there; remember the previous one and where we are on the stack (see
	 * InstrUnwindStack).
	 */
	if (qinstr->instr.need_stack)
	{
		qinstr->on_stack = true;
		qinstr->parent_query = instr_stack.current_query;
		qinstr->stack_pos = instr_stack.stack_size - 1;
		instr_stack.current_query = qinstr;
	}
}

/*
 * Stop a query entry, and take it off the stack, unless unwinding the stack
 * already did, or it does not go there in the first place.
 */
static void
InstrQueryStopInternal(QueryInstrumentation *qinstr)
{
	InstrStopCommon(&qinstr->instr, &qinstr->instr.total, qinstr->on_stack);

	if (qinstr->on_stack)
	{
		Assert(instr_stack.current_query == qinstr);
		qinstr->on_stack = false;
		instr_stack.current_query = qinstr->parent_query;
	}

	/* Add what happened since InstrQueryStart to the statement's totals */
	if (qinstr->diff_started)
	{
		if (qinstr->instr.need_bufusage)
			BufferUsageAccumDiff(&qinstr->total_bufusage,
								 &pgBufferUsage, &qinstr->instr.bufusage_start);
		if (qinstr->instr.need_walusage)
			WalUsageAccumDiff(&qinstr->total_walusage,
							  &pgWalUsage, &qinstr->instr.walusage_start);
		qinstr->diff_started = false;
	}
}

void
InstrQueryStop(QueryInstrumentation *qinstr)
{
	InstrQueryStopInternal(qinstr);

	/* If requested, pass on what this run (e.g. a FETCH from a cursor) did */
	if (qinstr->pass_on_each_run && qinstr->instr.need_stack)
		InstrQueryPassOnRun(qinstr, false);
}

/*
 * Have a query entry pass on its usage each time it is stopped, rather than
 * only when it is finalized.  This is for statements that are run piecemeal
 * by other statements, such as cursors, so that what each run did is
 * attributed to the statement that caused it.  For other statements, passing
 * on usage once at the end has the same result, as the same entry is current
 * when the entry is stopped and when it is finalized, and is cheaper.
 */
void
InstrQueryPassOnEachRun(QueryInstrumentation *qinstr)
{
	/* children registered before this would not be tracked */
	Assert(qinstr->nchildren == 0);
	qinstr->pass_on_each_run = true;
}

void
InstrQueryStopFinalize(QueryInstrumentation *qinstr)
{
	InstrQueryFinish(qinstr, false);
}

/*
 * Finalize a query entry: pop it off the stack along with whatever is still
 * above it, if it is running, and pass on its total, unless that was done.
 * See InstrStopFinalizeInternal for 'allow_stopped'.
 */
static void
InstrQueryFinish(QueryInstrumentation *qinstr, bool allow_stopped)
{
	InstrStopFinalizeInternal(qinstr, allow_stopped);

	InstrQueryPassOnUsage(qinstr);
}

/*
 * Total buffer/WAL usage of a statement, as requested when its entry was
 * allocated.  This is only complete once the statement's entry has been
 * finalized.
 */
void
InstrTotalUsage(const QueryInstrumentation *qinstr, BufferUsage *bufusage,
				WalUsage *walusage)
{
	if (bufusage)
		*bufusage = qinstr->total_bufusage;
	if (walusage)
		*walusage = qinstr->total_walusage;
}

/*
 * Register a child entry with its query entry, whose total will include it.
 * The child must be allocated in the query entry's memory context (see
 * InstrQueryGetContext), and describe this process' activity.
 */
static void
InstrQueryRememberChild(QueryInstrumentation *parent, Instrumentation *child)
{
	if (!child->need_stack)
		return;

	if (parent->nchildren >= parent->children_space)
	{
		if (parent->children == NULL)
		{
			parent->children_space = 16;
			parent->children = MemoryContextAlloc(InstrQueryGetContext(parent),
												  parent->children_space * sizeof(Instrumentation *));
		}
		else
		{
			parent->children_space *= 2;
			parent->children = repalloc(parent->children,
										parent->children_space * sizeof(Instrumentation *));
			if (parent->child_passed != NULL)
				parent->child_passed = repalloc0(parent->child_passed,
												 parent->children_space / 2 * sizeof(InstrUsage),
												 parent->children_space * sizeof(InstrUsage));
		}
	}

	/* Only children of such entries need to tell which of them ran */
	child->track_touched = parent->pass_on_each_run;

	parent->children[parent->nchildren++] = child;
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
 * Accumulate work done by parallel workers in the leader's stats, for a
 * statement that has no query entry of its own (see InstrQueryAddWorkerUsage
 * otherwise).
 *
 * The usage goes to the global counters, and to whatever entry is current on
 * the stack, e.g. the plan node of an enclosing statement that ran this one
 * through a function, like the statement's own activity.
 */
void
InstrAccumParallelQuery(BufferUsage *bufusage, WalUsage *walusage)
{
	BufferUsageAdd(&pgBufferUsage, bufusage);
	WalUsageAdd(&pgWalUsage, walusage);

	BufferUsageAdd(&instr_stack.current->bufusage, bufusage);
	WalUsageAdd(&instr_stack.current->walusage, walusage);
}

/*
 * Accumulate work done by the parallel workers of a statement into its query
 * entry.
 *
 * The totals each worker reports cover everything it did, including its plan
 * nodes, whose per-node statistics the leader retrieves for EXPLAIN only (see
 * ExecParallelRetrieveInstrumentation).  The usage goes to the global
 * counters, and to the query entry's own counters rather than the current
 * stack entry: while the workers are shut down, that is typically the Gather
 * node, whose numbers EXPLAIN would then show the workers' plan node activity
 * in twice, once through these totals and once through the per-node
 * statistics of the nodes below it.
 *
 * An entry that does not track buffer/WAL usage is not on the stack, and
 * nothing passes on its counters, so the usage goes to the current entry
 * instead, as for a statement without an entry of its own.
 */
void
InstrQueryAddWorkerUsage(QueryInstrumentation *qinstr,
						 const BufferUsage *bufusage, const WalUsage *walusage)
{
	Instrumentation *target = qinstr->instr.need_stack
		? &qinstr->instr
		: instr_stack.current;

	BufferUsageAdd(&pgBufferUsage, bufusage);
	WalUsageAdd(&pgWalUsage, walusage);

	BufferUsageAdd(&target->bufusage, bufusage);
	WalUsageAdd(&target->walusage, walusage);
}

/* Node instrumentation handling */

/* Allocate new node instrumentation structure */
NodeInstrumentation *
InstrAllocNode(QueryInstrumentation *qinstr, int instrument_options,
			   bool async_mode)
{
	MemoryContext instr_cxt = InstrQueryGetContext(qinstr);
	NodeInstrumentation *instr = MemoryContextAlloc(instr_cxt, sizeof(NodeInstrumentation));

	InstrInitNode(instr, instrument_options, async_mode);

	InstrQueryRememberChild(qinstr, &instr->instr);

	return instr;
}

/* Initialize a pre-allocated instrumentation structure. */
void
InstrInitNode(NodeInstrumentation *instr, int instrument_options, bool async_mode)
{
	memset(instr, 0, sizeof(NodeInstrumentation));
	InstrInitOptions(&instr->instr, instrument_options);
	instr->instr.need_stack = InstrNeedStack(instrument_options);
	instr->async_mode = async_mode;
}

/* Push without setting the touched flag */
static inline void
InstrPushStackNoMark(Instrumentation *instr)
{
	if (unlikely(instr_stack.stack_size == instr_stack.stack_space))
		InstrStackGrow();
	instr_stack.entries[instr_stack.stack_size++] = instr;
	instr_stack.current = instr;
}

/*
 * Like InstrStartNode, for ExecShutdownNode, but without marking the node as
 * having run since its usage was last passed on.  Otherwise, passing on usage
 * after every fetch from a non-scrollable cursor, which shuts the plan down
 * after every fetch, would process every node that has run so far.  Whatever
 * little the node does while being shut down is passed on later, at the
 * latest when the statement is finalized, which processes all children.
 */
void
InstrStartNodeShutdown(NodeInstrumentation *instr)
{
	Instrumentation *base = &instr->instr;

	if (base->need_timer)
		InstrStartTimer(base);

	if (base->need_stack)
		InstrPushStackNoMark(base);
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
	 *
	 * See InstrStop about popping the stack: not having to keep track of
	 * whether the node is on the stack saves doing that for every tuple.
	 */
	InstrStopCommon(&instr->instr, &instr->counter, instr->instr.need_stack);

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
	Assert(instr_stack.stack_size > 1 ? instr_stack.entries[instr_stack.stack_size - 2] == prev : &instr_top == prev);
	instr_stack.stack_size--;
	instr_stack.current = prev;
}

static pg_always_inline TupleTableSlot *
ExecProcNodeInstr(PlanState *node, bool need_timer, bool need_stack, bool mark)
{
	NodeInstrumentation *instr = node->instrument;
	Instrumentation *prev = instr_stack.current;
	TupleTableSlot *result;

	if (need_stack)
	{
		InstrPushStackNoMark(&instr->instr);
		if (mark)
			instr->instr.touched = true;
	}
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
	return ExecProcNodeInstr(node, true, true, false);
}

static TupleTableSlot *
ExecProcNodeInstrRowsStackOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, false, true, false);
}

static TupleTableSlot *
ExecProcNodeInstrRowsTimerOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, true, false, false);
}

static TupleTableSlot *
ExecProcNodeInstrRowsOnly(PlanState *node)
{
	return ExecProcNodeInstr(node, false, false, false);
}

/* Variants for nodes of queries that pass on usage after each run */
static TupleTableSlot *
ExecProcNodeInstrFullMark(PlanState *node)
{
	return ExecProcNodeInstr(node, true, true, true);
}

static TupleTableSlot *
ExecProcNodeInstrRowsStackOnlyMark(PlanState *node)
{
	return ExecProcNodeInstr(node, false, true, true);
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
	bool		mark = instr->instr.track_touched;

	if (need_timer && need_stack)
		return mark ? ExecProcNodeInstrFullMark : ExecProcNodeInstrFull;
	else if (need_stack)
		return mark ? ExecProcNodeInstrRowsStackOnlyMark : ExecProcNodeInstrRowsStackOnly;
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
 * Only the time spent in a trigger and the number of times it fired are
 * tracked per trigger.  A trigger has no stack entry of its own, so its
 * buffer/WAL usage is recorded in whichever entry is current while it runs:
 * the plan node that fired it for BEFORE and INSTEAD OF triggers, and the
 * query entry for AFTER triggers, which run once the plan has completed.
 */
TriggerInstrumentation *
InstrAllocTrigger(int n, int instrument_options)
{
	TriggerInstrumentation *tginstr = palloc0_array(TriggerInstrumentation, n);
	int			i;

	/*
	 * Only request timing: the buffer/WAL usage of a trigger is recorded in
	 * whichever entry is current while it runs.
	 */
	for (i = 0; i < n; i++)
		InstrInitOptions(&tginstr[i].instr,
						 instrument_options & INSTRUMENT_TIMER);

	return tginstr;
}

void
InstrStartTrigger(TriggerInstrumentation *tginstr)
{
	Assert(!tginstr->instr.need_stack);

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

/*
 * dst += add
 *
 * Always inlined within this file, where it's used for computing statement
 * totals; dst and add never overlap, which lets the compiler vectorize it.
 */
pg_always_inline void
BufferUsageAdd(BufferUsage *pg_restrict dst, const BufferUsage *pg_restrict add)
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

/* helper functions for WAL usage accumulation; see BufferUsageAdd */
pg_always_inline void
WalUsageAdd(WalUsage *pg_restrict dst, const WalUsage *pg_restrict add)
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
