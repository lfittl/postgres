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

static void InstrPassOnUsage(Instrumentation *instr);

BaseInstrumentation instr_top;
InstrStackState instr_stack = {
	.stack_space = 0,
	.stack_size = 0,
	.entries = NULL,
	.current = &instr_top,
	.current_instr = NULL,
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
												 sizeof(BaseInstrumentation *) * space);
	}
	else
	{
		space *= 2;
		instr_stack.entries = repalloc_array(instr_stack.entries, BaseInstrumentation *, space);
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
InstrInitBase(BaseInstrumentation *instr, int instrument_options)
{
	instr->need_stack = InstrNeedStack(instrument_options);
	instr->need_timer = (instrument_options & INSTRUMENT_TIMER) != 0;
}

static inline void
InstrStartTimer(BaseInstrumentation *instr)
{
	if (!INSTR_TIME_IS_ZERO(instr->starttime))
		elog(ERROR, "InstrStartBase called twice in a row");

	INSTR_TIME_SET_CURRENT_FAST(instr->starttime);
}

static inline void
InstrStopTimer(BaseInstrumentation *instr, instr_time *accum_time)
{
	instr_time	endtime;

	if (INSTR_TIME_IS_ZERO(instr->starttime))
		elog(ERROR, "InstrStopBase called without start");

	INSTR_TIME_SET_CURRENT_FAST(endtime);
	INSTR_TIME_ACCUM_DIFF(*accum_time, endtime, instr->starttime);

	INSTR_TIME_SET_ZERO(instr->starttime);
}

/*
 * Helper for InstrStopBase() and InstrStopNode(), to avoid code duplication
 * despite slightly different needs about how time is accumulated.
 */
static inline void
InstrStopCommon(BaseInstrumentation *instr, instr_time *accum_time)
{
	/* update the time only if the timer was requested */
	if (instr->need_timer)
		InstrStopTimer(instr, accum_time);

	/* pop the stack, unless unwinding the stack already did */
	if (instr->on_stack)
		InstrPopStack(instr);
}

void
InstrStartBase(BaseInstrumentation *instr)
{
	if (instr->need_timer)
		InstrStartTimer(instr);

	if (instr->need_stack)
		InstrPushStack(instr);
}

void
InstrStopBase(BaseInstrumentation *instr)
{
	InstrStopCommon(instr, &instr->total);
}

static void InstrFinish(Instrumentation *instr, bool allow_stopped);
static void InstrRelease(Instrumentation *instr);
static void InstrPassOnWorkerUsage(Instrumentation *instr);
static MemoryContext InstrGetContext(Instrumentation *instr);
static void InstrRememberChild(Instrumentation *parent,
							   BaseInstrumentation *child);

/*
 * Pop the entries above stack position 'idx', innermost first.  These belong
 * to code that has been (or is being) abandoned due to an error.  Running
 * Instrumentations among them pass on their totals right here, while the entry
 * each of them accumulates to is still right below it; other entries are
 * simply popped.  See "Abort Safety" in README.instrument.
 */
static void
InstrUnwindStack(int idx)
{
	while (instr_stack.stack_size > idx + 1)
	{
		int			top = instr_stack.stack_size - 1;
		Instrumentation *instr = instr_stack.current_instr;

		if (instr != NULL && instr->stack_pos == top)
			InstrFinish(instr, false);
		else
		{
			instr_stack.entries[top]->on_stack = false;
			instr_stack.stack_size--;
			instr_stack.current = instr_stack.entries[top - 1];
		}
	}
}

/*
 * Workhorse for finalizing an entry, normally and in the abort cleanup: pops
 * the entry off the stack, along with whatever is still above it, and stops
 * it.  Accumulating it to its parent is left to the caller.
 *
 * If 'allow_stopped' is set, the entry may already have been stopped, as an
 * Instrumentation is between two fetches from a cursor.
 */
static void
InstrStopFinalizeBase(BaseInstrumentation *instr, bool allow_stopped)
{
	if (instr->on_stack)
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
		InstrStopBase(instr);
}

/*
 * Finalize whatever is still on the stack into instr_top, at process exit.
 * This is for entries a FATAL error left behind, see "Abort Safety" in
 * README.instrument.
 */
void
InstrStackFinalizeAll(void)
{
	/*
	 * Finalizing an Instrumentation pops whatever is above it, which can only
	 * be child entries, whose counters are part of its total.
	 */
	while (instr_stack.current_instr != NULL)
		InstrFinish(instr_stack.current_instr, true);

	/* Nothing else is expected to be left, but make sure of it */
	instr_stack.stack_size = 0;
	instr_stack.current = &instr_top;
}

/* Query instrumentation handling */

/*
 * Compute the total of an Instrumentation that is being finalized, by adding
 * the counters of its child entries to its own, and pass it on to the entry
 * that is now current.  The child entries themselves are left alone.
 *
 * What parallel workers did on the statement's behalf is passed on
 * separately, see InstrPassOnWorkerUsage.
 *
 * This is only ever done once for an entry, however often it is finalized.
 * The entry must have been popped off the stack.  See "Statement Totals" in
 * README.instrument.
 */
static void
InstrPassOnUsage(Instrumentation *instr)
{
	Assert(!instr->instr.on_stack);

	if (instr->finalized)
		return;

	for (int i = 0; i < instr->nchildren; i++)
	{
		const BaseInstrumentation *child = instr->children[i];

		BufferUsageAdd(&instr->instr.bufusage, &child->bufusage);
		WalUsageAdd(&instr->instr.walusage, &child->walusage);
	}

	InstrAccumStack(instr_stack.current, &instr->instr);
	InstrPassOnWorkerUsage(instr);
	instr->finalized = true;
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
ResourceOwnerRememberInstrumentation(ResourceOwner owner, Instrumentation *instr)
{
	ResourceOwnerRemember(owner, PointerGetDatum(instr), &instrumentation_resowner_desc);
}

static inline void
ResourceOwnerForgetInstrumentation(ResourceOwner owner, Instrumentation *instr)
{
	ResourceOwnerForget(owner, PointerGetDatum(instr), &instrumentation_resowner_desc);
}

static void
ResOwnerReleaseInstrumentation(Datum res)
{
	Instrumentation *instr = (Instrumentation *) DatumGetPointer(res);

	/*
	 * Ensure the stack is reset as expected, and pass on the entry's total.
	 * The entry stays registered until it is released, so it may well not be
	 * running at this point, or have been finalized already, e.g. because an
	 * outer entry popped it off the stack (see InstrUnwindStack).
	 */
	InstrFinish(instr, true);

	InstrRelease(instr);
}

/*
 * Free an Instrumentation that a resource owner was responsible for, along
 * with all child allocations.
 */
static void
InstrRelease(Instrumentation *instr)
{
	MemoryContext instr_cxt = instr->instr_cxt;

	/* Unless the entry is part of its context, it is freed on its own */
	if (!instr->in_context)
		pfree(instr);

	if (instr_cxt != NULL)
		MemoryContextDelete(instr_cxt);
}

/*
 * Allocate an Instrumentation, to be released with InstrFree.
 *
 * The entry is handed to the current ResourceOwner right away, which releases
 * it on abort.  See "Memory" in README.instrument.
 */
Instrumentation *
InstrAlloc(int instrument_options)
{
	Instrumentation *instr;

	Assert(CurrentResourceOwner != NULL);

	/* Make sure we can't fail between allocating and registering the entry */
	ResourceOwnerEnlarge(CurrentResourceOwner);

	instr = MemoryContextAlloc(TopMemoryContext, sizeof(Instrumentation));
	InstrInit(instr, instrument_options);

	instr->owner = CurrentResourceOwner;
	ResourceOwnerRememberInstrumentation(instr->owner, instr);

	return instr;
}

/*
 * Initialize an Instrumentation in caller-provided memory, for measuring a
 * utility statement, which may end the transaction while running and with it
 * any resource owner, or a short unit of work such as planning.
 *
 * Such an entry is never handed to a resource owner and cannot have child
 * entries.  The caller must ensure InstrStopFinalize runs even on error,
 * e.g. from a PG_FINALLY block.
 */
void
InstrInit(Instrumentation *instr, int instrument_options)
{
	memset(instr, 0, sizeof(Instrumentation));
	instr->instrument_options = instrument_options;

	InstrInitBase(&instr->instr, instrument_options);

	/*
	 * Instrumentations always go on the stack, regardless of the options, so
	 * that the statement that is running can always be found (see
	 * InstrCurrent).
	 */
	instr->instr.need_stack = true;
}

/*
 * Release an Instrumentation from InstrAlloc, along with all child
 * allocations, once nobody needs to read them anymore.
 */
void
InstrFree(Instrumentation *instr)
{
	Assert(!instr->in_context && instr->owner != NULL);

	/* Make sure nothing is lost if the caller did not finalize the entry */
	InstrFinish(instr, true);

	ResourceOwnerForgetInstrumentation(instr->owner, instr);
	InstrRelease(instr);
}

/*
 * Allocate an Instrumentation in a memory context of its own, which goes away
 * with the current memory context, so that the caller does not have to release
 * it. See "Memory" in README.instrument.
 */
Instrumentation *
InstrAllocInContext(int instrument_options)
{
	Instrumentation *instr;
	MemoryContext instr_cxt;

	instr_cxt = AllocSetContextCreate(CurrentMemoryContext,
									  "Instrumentation",
									  ALLOCSET_SMALL_SIZES);

	instr = MemoryContextAlloc(instr_cxt, sizeof(Instrumentation));
	InstrInit(instr, instrument_options);
	instr->instr_cxt = instr_cxt;
	instr->in_context = true;

	return instr;
}

/*
 * The memory context that the child entries of an Instrumentation must be
 * allocated in, which is created on first use.
 */
static MemoryContext
InstrGetContext(Instrumentation *instr)
{
	if (instr->instr_cxt == NULL)
	{
		/*
		 * Entries in caller-provided memory, which no resource owner is
		 * responsible for, cannot have children.
		 */
		if (instr->owner == NULL)
			elog(ERROR, "query instrumentation entry cannot have child entries");

		/*
		 * The entry is registered with a resource owner already, so the
		 * context can go below TopMemoryContext right away.
		 */
		instr->instr_cxt = AllocSetContextCreate(TopMemoryContext,
												 "Instrumentation",
												 ALLOCSET_SMALL_SIZES);
	}

	return instr->instr_cxt;
}

void
InstrStart(Instrumentation *instr)
{
	/*
	 * An entry from InstrAllocInContext is handed to the current
	 * ResourceOwner on its first start, which stays responsible for it until
	 * InstrStopFinalize (or abort).
	 */
	if (!instr->started)
	{
		if (instr->in_context)
		{
			Assert(CurrentResourceOwner != NULL);
			Assert(instr->owner == NULL);

			/*
			 * Enlarge first, as that is the only step that can fail; once the
			 * context is under TopMemoryContext we must be sure to register
			 * it.
			 */
			ResourceOwnerEnlarge(CurrentResourceOwner);
			MemoryContextSetParent(instr->instr_cxt, TopMemoryContext);

			instr->owner = CurrentResourceOwner;
			ResourceOwnerRememberInstrumentation(instr->owner, instr);
		}
		instr->started = true;
	}

	/* The children have been added to the totals, so it cannot run again */
	Assert(!instr->finalized);

	InstrStartBase(&instr->instr);

	/*
	 * Become the innermost running Instrumentation, remembering the previous
	 * one and where we are on the stack (see InstrUnwindStack).
	 */
	Assert(instr->instr.on_stack);
	instr->parent_instr = instr_stack.current_instr;
	instr->stack_pos = instr_stack.stack_size - 1;
	instr_stack.current_instr = instr;
}

void
InstrStop(Instrumentation *instr)
{
	Assert(instr_stack.current_instr == instr);

	/* Nothing is passed on here, see InstrPassOnUsage */
	InstrStopBase(&instr->instr);
	instr_stack.current_instr = instr->parent_instr;
}

void
InstrStopFinalize(Instrumentation *instr)
{
	InstrFinish(instr, false);

	/* Only an entry in a context of its own is released here */
	if (!instr->in_context)
		return;

	Assert(instr->owner != NULL);
	ResourceOwnerForgetInstrumentation(instr->owner, instr);
	instr->owner = NULL;

	/* From now on, the entry goes away with the current memory context */
	MemoryContextSetParent(instr->instr_cxt, CurrentMemoryContext);
}

/*
 * Finalize an Instrumentation: pop it off the stack along with whatever is
 * still above it, if it is running, and pass on its total, unless that was
 * done. See InstrStopFinalizeBase for 'allow_stopped'.
 */
static void
InstrFinish(Instrumentation *instr, bool allow_stopped)
{
	bool		running = instr->instr.on_stack;

	InstrStopFinalizeBase(&instr->instr, allow_stopped);

	/* Whatever ran within this entry has been popped, see InstrUnwindStack */
	if (running)
	{
		Assert(instr_stack.current_instr == instr);
		instr_stack.current_instr = instr->parent_instr;
	}

	InstrPassOnUsage(instr);
}

/*
 * Total buffer/WAL usage of a statement, including what was imported from
 * parallel workers.  This is only complete once the statement's entry has
 * been finalized.
 */
void
InstrTotalUsage(const Instrumentation *instr, BufferUsage *bufusage,
				WalUsage *walusage)
{
	if (bufusage)
	{
		*bufusage = instr->instr.bufusage;
		if (instr->has_worker_usage)
			BufferUsageAdd(bufusage, &instr->worker_usage.bufusage);
	}
	if (walusage)
	{
		*walusage = instr->instr.walusage;
		if (instr->has_worker_usage)
			WalUsageAdd(walusage, &instr->worker_usage.walusage);
	}
}

/*
 * The innermost running Instrumentation, i.e. the entry of the innermost
 * enclosing statement for which instrumentation was requested, or NULL if
 * there is none.
 */
Instrumentation *
InstrCurrent(void)
{
	return instr_stack.current_instr;
}

/*
 * Register a child entry with its Instrumentation, whose total will include
 * it. The child must be allocated in the Instrumentation's memory context (see
 * InstrGetContext), and describe this process' activity.
 */
static void
InstrRememberChild(Instrumentation *parent, BaseInstrumentation *child)
{
	if (!child->need_stack)
		return;

	if (parent->nchildren >= parent->children_space)
	{
		if (parent->children == NULL)
		{
			parent->children_space = 16;
			parent->children = MemoryContextAlloc(InstrGetContext(parent),
												  parent->children_space * sizeof(BaseInstrumentation *));
		}
		else
		{
			parent->children_space *= 2;
			parent->children = repalloc(parent->children,
										parent->children_space * sizeof(BaseInstrumentation *));
		}
	}

	parent->children[parent->nchildren++] = child;
}

/*
 * Allocate a child entry of an Instrumentation, for measuring a part of the
 * statement separately from its plan nodes, e.g. the serialization done by
 * EXPLAIN (SERIALIZE).  The caller pushes it onto the stack around the
 * activity to measure.
 */
BaseInstrumentation *
InstrAllocChild(Instrumentation *parent, int instrument_options)
{
	BaseInstrumentation *instr;

	instr = MemoryContextAllocZero(InstrGetContext(parent),
								   sizeof(BaseInstrumentation));
	InstrInitBase(instr, instrument_options);
	InstrRememberChild(parent, instr);

	return instr;
}

/* start instrumentation during parallel worker startup */
Instrumentation *
InstrStartParallelQuery(void)
{
	Instrumentation *instr = InstrAlloc(INSTRUMENT_BUFFERS | INSTRUMENT_WAL);

	InstrStart(instr);
	return instr;
}

/*
 * Report what a parallel worker did, to be handed to the leader.  The totals
 * include what the worker's plan nodes did.
 *
 * This releases the entry, so the caller must not use it afterwards.
 */
void
InstrEndParallelQuery(Instrumentation *instr, BufferUsage *bufusage, WalUsage *walusage)
{
	InstrStopFinalize(instr);
	memcpy(bufusage, &instr->instr.bufusage, sizeof(BufferUsage));
	memcpy(walusage, &instr->instr.walusage, sizeof(WalUsage));
	InstrFree(instr);
}

/*
 * Add what parallel workers did to the worker part of an Instrumentation,
 * which is kept apart from the entry's own counters, see "Parallel Query" in
 * README.instrument.
 */
static void
InstrAddToWorkerPart(Instrumentation *instr,
					 const BufferUsage *bufusage,
					 const WalUsage *walusage)
{
	BufferUsageAdd(&instr->worker_usage.bufusage, bufusage);
	WalUsageAdd(&instr->worker_usage.walusage, walusage);
	instr->has_worker_usage = true;
}

/*
 * Add what the workers of a nested statement did to the display-only worker
 * part of the entry that ran the statement, if it keeps one (see
 * BaseInstrumentation.nested_worker_usage), allocating it on first
 * use.  'owner' is the Instrumentation the entry is a child of.
 */
static void
InstrAddNestedWorkerUsage(BaseInstrumentation *entry, Instrumentation *owner,
						  const BufferUsage *bufusage,
						  const WalUsage *walusage)
{
	if (!entry->nested_workers)
		return;

	if (entry->nested_worker_usage == NULL)
	{
		Assert(owner != NULL);
		entry->nested_worker_usage =
			MemoryContextAllocZero(InstrGetContext(owner),
								   sizeof(InstrUsage));
	}

	BufferUsageAdd(&entry->nested_worker_usage->bufusage, bufusage);
	WalUsageAdd(&entry->nested_worker_usage->walusage, walusage);
}

/*
 * Pass the worker part of an Instrumentation that is being finalized on to the
 * statement it is nested in, i.e. the innermost running Instrumentation, and
 * to the display-only worker part of the entry that ran it.  Without an
 * enclosing statement, nobody is interested in the usage.
 *
 * The entry must have been popped off the stack, and must no longer be the
 * innermost running Instrumentation.
 */
static void
InstrPassOnWorkerUsage(Instrumentation *instr)
{
	Instrumentation *parent = instr_stack.current_instr;

	/* Common case: no parallel workers were involved */
	if (!instr->has_worker_usage || parent == NULL)
		return;

	Assert(parent != instr);

	InstrAddToWorkerPart(parent, &instr->worker_usage.bufusage,
						 &instr->worker_usage.walusage);
	InstrAddNestedWorkerUsage(instr_stack.current, parent,
							  &instr->worker_usage.bufusage,
							  &instr->worker_usage.walusage);
}

/*
 * Import what parallel workers did on behalf of a statement that has no
 * Instrumentation of its own, or of a parallel index build or vacuum.
 *
 * The usage goes to the innermost running Instrumentation (InstrCurrent),
 * and to the display-only worker part of the current entry, i.e. what ran the
 * nested statement.  Without a running Instrumentation, nobody is interested.
 */
void
InstrAccumParallelQuery(BufferUsage *bufusage, WalUsage *walusage)
{
	Instrumentation *instr = InstrCurrent();

	if (instr == NULL)
		return;

	/* The current entry, if it keeps a worker part, belongs to instr */
	InstrAddNestedWorkerUsage(instr_stack.current, instr, bufusage, walusage);

	InstrAddToWorkerPart(instr, bufusage, walusage);
}

/*
 * Import what the parallel workers of a statement did into its
 * Instrumentation.
 *
 * Nothing is attributed to a plan node of the statement itself: the leader
 * shows what the workers did on each node from the per-worker copies it
 * retrieves (see ExecParallelRetrieveInstrumentation).
 */
void
InstrAddWorkerUsage(Instrumentation *instr,
					const BufferUsage *bufusage, const WalUsage *walusage)
{
	if (instr == NULL)
		return;

	InstrAddToWorkerPart(instr, bufusage, walusage);
}


/* Node instrumentation handling */

/* Allocate new node instrumentation structure */
NodeInstrumentation *
InstrAllocNode(Instrumentation *parent, int instrument_options,
			   bool async_mode)
{
	MemoryContext instr_cxt = InstrGetContext(parent);
	NodeInstrumentation *instr = MemoryContextAlloc(instr_cxt, sizeof(NodeInstrumentation));

	InstrInitNode(instr, instrument_options, async_mode);

	/* see BaseInstrumentation.nested_worker_usage */
	instr->instr.nested_workers = instr->instr.need_stack;

	InstrRememberChild(parent, &instr->instr);

	return instr;
}

/* Initialize a pre-allocated instrumentation structure. */
void
InstrInitNode(NodeInstrumentation *instr, int instrument_options, bool async_mode)
{
	memset(instr, 0, sizeof(NodeInstrumentation));
	InstrInitBase(&instr->instr, instrument_options);
	instr->async_mode = async_mode;
}

/* Entry to a plan node. If you modify this, check InstrNodeSetupExecProcNode. */
void
InstrStartNode(NodeInstrumentation *instr)
{
	InstrStartBase(&instr->instr);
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
	 * Note that in contrast to InstrStopBase() the time is accumulated into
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
InstrPopStackTo(BaseInstrumentation *prev)
{
	Assert(instr_stack.stack_size > 0);
	Assert(instr_stack.stack_size > 1 ? instr_stack.entries[instr_stack.stack_size - 2] == prev : &instr_top == prev);
	instr_stack.entries[instr_stack.stack_size - 1]->on_stack = false;
	instr_stack.stack_size--;
	instr_stack.current = prev;
}

static pg_always_inline TupleTableSlot *
ExecProcNodeInstr(PlanState *node, bool need_timer, bool need_stack)
{
	NodeInstrumentation *instr = node->instrument;
	BaseInstrumentation *prev = instr_stack.current;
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
 * is a child of the Instrumentation like a plan node, and goes on the stack
 * while the trigger runs.  Its counters are not included in the plan node that
 * fired the trigger.
 */
TriggerInstrumentation *
InstrAllocTrigger(Instrumentation *parent, int n, int instrument_options)
{
	TriggerInstrumentation *tginstr;
	MemoryContext instr_cxt;
	int			i;

	Assert(parent != NULL);
	instr_cxt = InstrGetContext(parent);
	tginstr = MemoryContextAllocZero(instr_cxt,
									 n * sizeof(TriggerInstrumentation));

	for (i = 0; i < n; i++)
	{
		InstrInitBase(&tginstr[i].instr, instrument_options);

		/* see BaseInstrumentation.nested_worker_usage */
		tginstr[i].instr.nested_workers = tginstr[i].instr.need_stack;

		InstrRememberChild(parent, &tginstr[i].instr);
	}

	return tginstr;
}

void
InstrStartTrigger(TriggerInstrumentation *tginstr)
{
	InstrStartBase(&tginstr->instr);
}

void
InstrStopTrigger(TriggerInstrumentation *tginstr, int64 firings)
{
	InstrStopBase(&tginstr->instr);
	tginstr->firings += firings;
}

void
InstrAccumStack(BaseInstrumentation *dst, BaseInstrumentation *add)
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
