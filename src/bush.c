/*
 * bush.c -- Contains all of the components of Algorithm B, including bush
 * creation, updating, and flow shifting.
 *
 * See comments on bush.h for descriptions of the data structures used for
 * bushes.
 */
#include "bush.h"
#include <sys/resource.h> /* IVES FORK: <GAP TIMING> -- getrusage */

/* Include this declarations hear to avoid nested header includes */
#if PARALLELISM
#include "parallel_bush.h"
#endif

/***********************************************************************
 * IVES FORK, cycle diagnostics (built for F1, promoted as a permanent test
 * hook in F2 -- IVES-FORK.md sections 10-11)
 *
 * genericTopologicalOrder dies with "contains a cycle" but reports only a
 * placement count, which cannot distinguish a genuine directed cycle in the
 * bush from corrupted merge bookkeeping, and says nothing about which link
 * closed the cycle.  This block adds two things and changes no behaviour:
 *
 *  1. A per-thread record of the links marked NEW_LINK by the current
 *     updateBushB call.  reconstructMerges clears those markers to 0 before
 *     the topological order runs (parallel_bush.c:183,191), so at the crash
 *     site "was this link added this iteration?" is otherwise unanswerable.
 *  2. A dump at the failure site: the unplaced set, and an actual cycle
 *     walked out of it.
 *
 * The walk is guaranteed to terminate in a cycle.  A node's initial indegree
 * is exactly its number of in-bush incoming arcs (1 via pred for non-merges,
 * numApproaches for merges), and it is decremented once per in-bush incoming
 * arc whose tail got placed.  So an unplaced node has residual indegree > 0,
 * i.e. at least one in-bush incoming arc from an unplaced tail; following
 * those backwards inside a finite set must repeat a node.
 ***********************************************************************/

#include <pthread.h>

__thread int *diagNewArc = NULL;
__thread int *diagNewArcBranch = NULL;
__thread int diagNewArcCap = 0;
__thread int diagNumNewArcs = 0;

static int diagReported = 0;
static pthread_mutex_t diagLock = PTHREAD_MUTEX_INITIALIZER;

void diagResetNewArcs(void) {
    diagNumNewArcs = 0;
}

void diagRecordNewArc(int ij, int branch) {
    if (diagNumNewArcs >= diagNewArcCap) {
        int newCap = (diagNewArcCap == 0) ? 4096 : diagNewArcCap * 2;
        int *a = realloc(diagNewArc, newCap * sizeof(int));
        int *b = realloc(diagNewArcBranch, newCap * sizeof(int));
        if (a == NULL || b == NULL)
            fatalError("F1 diagnostic: out of memory recording new arcs");
        diagNewArc = a;
        diagNewArcBranch = b;
        diagNewArcCap = newCap;
    }
    diagNewArc[diagNumNewArcs] = ij;
    diagNewArcBranch[diagNumNewArcs] = branch;
    diagNumNewArcs++;
}

/* 0 = not added this call, 1 = strict shortcut criterion,
   2 = shortest-path-tree re-add (exact float equality branch),
   3 = loose criterion (inactive unless <LOOSE CRITERION> is set) */
int diagNewArcBranchOf(int ij) {
    int k;
    for (k = 0; k < diagNumNewArcs; k++)
        if (diagNewArc[k] == ij) return diagNewArcBranch[k];
    return 0;
}

/*
 * diagInjectTwoCycle -- self-test only (<SELFTEST INJECT CYCLE> in the
 * parameters file).
 * Finds an in-bush arc (i,j) whose reverse (j,i) exists in the network and is
 * not already in the bush, and marks the reverse NEW_LINK.  Both endpoints
 * must be through nodes, so the criterion the real code applies to new links
 * is respected and reconstructMerges builds a merge at i rather than erroring.
 * Result: a genuine directed two-cycle in the bush, so the topological order
 * fails and the dump path runs on real data structures.
 */
void diagInjectTwoCycle(int origin, network_type *network,
                        bushes_type *bushes) {
    static int injected = 0;
    int ij, ji, originNode = origin2node(network, origin);
    arcListElt *curArc;

    if (__sync_bool_compare_and_swap(&injected, 0, 1) == 0) return;

    for (ij = 0; ij < network->numArcs; ij++) {
        int i = network->arcs[ij].tail, j = network->arcs[ij].head;
        if (i == originNode || j == originNode) continue;
        if (i < network->firstThroughNode || j < network->firstThroughNode)
            continue;
        if (isInBush(origin, ij, network, bushes) == FALSE) continue;
        for (curArc = network->nodes[i].reverseStar.head; curArc != NULL;
             curArc = curArc->next) {
            ji = ptr2arc(network, curArc->arc);
            if (network->arcs[ji].tail != j) continue;
            if (isInBush(origin, ji, network, bushes) == TRUE) continue;
#if PARALLELISM
            /* IVES FORK: the calling worker's scratch row (IVES-FORK.md 16) */
            double *flow = thpool_worker_id >= 0 ?
                           bushes->flow_par[thpool_worker_id] : bushes->flow;
            if (flow[ji] > 0) continue;
            flow[ji] = NEW_LINK;
#else
            if (bushes->flow[ji] > 0) continue;
            bushes->flow[ji] = NEW_LINK;
#endif
            diagRecordNewArc(ji, 99); /* 99 marks the injected arc */
            displayMessage(LOW_NOTIFICATIONS,
                           "F1 SELFTEST: injected two-cycle in bush %d via arc "
                           "%d (%d -> %d), reversing arc %d (%d -> %d)\n",
                           origin + 1, ji, j + 1, i + 1, ij, i + 1, j + 1);
            return;
        }
    }
    injected = 0; /* found nothing this call; let a later call try */
    displayMessage(LOW_NOTIFICATIONS,
                   "F1 SELFTEST: no injectable two-cycle in bush %d\n",
                   origin + 1);
}

/* IVES FORK: on a pool thread these read that worker's scratch row
 * (IVES-FORK.md 16); on the main thread -- the serial-init fallback in a
 * parallel build -- the serial scratch vectors, which are what that path
 * writes.  (3808cb3 read a [origin] row the serial path never wrote.) */
static double diagSPcost(int origin, int i, bushes_type *bushes) {
#if PARALLELISM
    (void) origin;
    return thpool_worker_id >= 0 ? bushes->SPcost_par[thpool_worker_id][i]
                                 : bushes->SPcost[i];
#else
    (void) origin;
    return bushes->SPcost[i];
#endif
}

static double diagLPcost(int origin, int i, bushes_type *bushes) {
#if PARALLELISM
    (void) origin;
    return thpool_worker_id >= 0 ? bushes->LPcost_par[thpool_worker_id][i]
                                 : bushes->LPcost[i];
#else
    (void) origin;
    return bushes->LPcost[i];
#endif
}

static double diagFlow(int origin, int ij, bushes_type *bushes) {
#if PARALLELISM
    (void) origin;
    return thpool_worker_id >= 0 ? bushes->flow_par[thpool_worker_id][ij]
                                 : bushes->flow[ij];
#else
    (void) origin;
    return bushes->flow[ij];
#endif
}

static void diagPrintArc(FILE *f, int origin, int ij, network_type *network,
                         bushes_type *bushes, bool *placed) {
    arc_type *a = &network->arcs[ij];
    fprintf(f, "    arc %7d  %6d -> %6d  new=%d  flow=%.6g  preload=%.6g  "
               "cost=%.6g  fft=%.6g  cap=%.6g  "
               "SP(t)=%.6g SP(h)=%.6g  LP(t)=%.6g LP(h)=%.6g  "
               "tailPlaced=%d headPlaced=%d tailMerge=%d headMerge=%d\n",
            ij, a->tail + 1, a->head + 1, diagNewArcBranchOf(ij),
            diagFlow(origin, ij, bushes), a->preload, a->cost,
            a->freeFlowTime, a->capacity,
            diagSPcost(origin, a->tail, bushes),
            diagSPcost(origin, a->head, bushes),
            diagLPcost(origin, a->tail, bushes),
            diagLPcost(origin, a->head, bushes),
            placed[a->tail], placed[a->head],
            isMergeNode(origin, a->tail, bushes),
            isMergeNode(origin, a->head, bushes));
}

/*
 * diagReportCycle -- called from genericTopologicalOrder when placement stalls.
 * Writes a full account to f1_cycle_dump.txt in the working directory (a file
 * rather than stdout so the dump survives whatever the run's verbosity is, and
 * so it cannot be interleaved with other threads' notifications).  Only the
 * first failing origin reports; the process is about to die anyway.
 */
void diagReportCycle(int origin, network_type *network, bushes_type *bushes,
                     bool *placed, int *indegree, int numPlaced) {
    int i, hi, k, len, start, cur, cycleStart, listed;
    int numUnplaced = network->numNodes - numPlaced;
    int numUnplacedMerge = 0, numUnplacedZone = 0;
    int cycleNew = 0, cyclePreloaded = 0, cycleZeroFlow = 0;
    arcListElt *curArc;
    FILE *f;

    if (__sync_bool_compare_and_swap(&diagReported, 0, 1) == 0) return;
    pthread_mutex_lock(&diagLock);

    f = fopen("f1_cycle_dump.txt", "w");
    if (f == NULL) f = stdout;

    fprintf(f, "==== F1 CYCLE DUMP ====\n");
    fprintf(f, "origin (1-based): %d   origin node (1-based): %d\n",
            origin + 1, origin2node(network, origin) + 1);
    fprintf(f, "placed: %d of %d nodes; unplaced: %d\n",
            numPlaced, network->numNodes, numUnplaced);
    fprintf(f, "numArcs: %d  numZones: %d  firstThroughNode (1-based): %d\n",
            network->numArcs, network->numZones, network->firstThroughNode + 1);
    fprintf(f, "links marked NEW_LINK by this updateBushB call: %d\n",
            diagNumNewArcs);

    for (i = 0; i < network->numNodes; i++) {
        if (placed[i] == TRUE) continue;
        if (isMergeNode(origin, i, bushes) == TRUE) numUnplacedMerge++;
        if (i < network->firstThroughNode) numUnplacedZone++;
    }
    fprintf(f, "unplaced that are merge nodes: %d;  unplaced that are zones "
               "(below firstThroughNode): %d\n\n", numUnplacedMerge,
            numUnplacedZone);

    /* ---- the unplaced set, with its in-bush incoming arcs ---- */
    fprintf(f, "---- UNPLACED NODES (first 120) ----\n");
    listed = 0;
    for (i = 0; i < network->numNodes && listed < 120; i++) {
        if (placed[i] == TRUE) continue;
        listed++;
        fprintf(f, "node %d (1-based)  merge=%d  residualIndegree=%d  "
                   "SP=%.6g LP=%.6g\n",
                i + 1, isMergeNode(origin, i, bushes), indegree[i],
                diagSPcost(origin, i, bushes), diagLPcost(origin, i, bushes));
        for (curArc = network->nodes[i].reverseStar.head; curArc != NULL;
             curArc = curArc->next) {
            hi = ptr2arc(network, curArc->arc);
            if (isInBush(origin, hi, network, bushes) == TRUE)
                diagPrintArc(f, origin, hi, network, bushes, placed);
        }
    }
    if (numUnplaced > listed)
        fprintf(f, "... %d further unplaced nodes not listed\n",
                numUnplaced - listed);

    /* ---- walk out an actual cycle ---- */
    fprintf(f, "\n---- CYCLE WALK ----\n");
    declareVector(int, onPath, network->numNodes);
    declareVector(int, path, network->numNodes + 1);
    declareVector(int, pathArc, network->numNodes + 1);
    for (i = 0; i < network->numNodes; i++) onPath[i] = -1;

    start = -1;
    for (i = 0; i < network->numNodes; i++)
        if (placed[i] == FALSE) { start = i; break; }

    cur = start;
    len = 0;
    cycleStart = -1;
    while (cur >= 0 && onPath[cur] == -1) {
        int chosen = -1;
        onPath[cur] = len;
        path[len] = cur;
        for (curArc = network->nodes[cur].reverseStar.head; curArc != NULL;
             curArc = curArc->next) {
            hi = ptr2arc(network, curArc->arc);
            if (isInBush(origin, hi, network, bushes) == TRUE
                && placed[network->arcs[hi].tail] == FALSE) {
                chosen = hi;
                break;
            }
        }
        if (chosen == -1) {
            fprintf(f, "WALK STALLED at node %d (1-based %d): no in-bush "
                       "incoming arc from an unplaced tail, yet the node was "
                       "never placed.  That means the indegree bookkeeping "
                       "disagrees with isInBush -- corrupted merge state, not "
                       "a cycle.\n", cur, cur + 1);
            break;
        }
        pathArc[len] = chosen;
        len++;
        cur = network->arcs[chosen].tail;
    }
    if (cur >= 0 && onPath[cur] != -1) cycleStart = onPath[cur];

    if (cycleStart >= 0) {
        fprintf(f, "cycle found: %d nodes, reached after walking %d nodes back "
                   "from unplaced node %d (1-based)\n",
                len - cycleStart, cycleStart, start + 1);
        fprintf(f, "cycle node sequence (1-based, in bush/forward direction):\n"
                   "  ");
        for (k = len - 1; k >= cycleStart; k--)
            fprintf(f, "%d%s", path[k] + 1, (k > cycleStart) ? " -> " : "");
        fprintf(f, " -> %d\n", path[len - 1] + 1);
        fprintf(f, "cycle arcs (forward direction):\n");
        for (k = len - 1; k >= cycleStart; k--) {
            diagPrintArc(f, origin, pathArc[k], network, bushes, placed);
            if (diagNewArcBranchOf(pathArc[k]) != 0) cycleNew++;
            if (network->arcs[pathArc[k]].preload > 0) cyclePreloaded++;
            if (diagFlow(origin, pathArc[k], bushes) == 0) cycleZeroFlow++;
        }
        fprintf(f, "\nVERDICT INPUTS\n");
        fprintf(f, "  cycle length              : %d arcs\n", len - cycleStart);
        fprintf(f, "  added this updateBushB    : %d\n", cycleNew);
        fprintf(f, "  carrying nonzero preload  : %d\n", cyclePreloaded);
        fprintf(f, "  carrying zero bush flow   : %d\n", cycleZeroFlow);
    }

    fprintf(f, "\n---- LINKS ADDED THIS updateBushB CALL (first 200) ----\n");
    for (k = 0; k < diagNumNewArcs && k < 200; k++)
        diagPrintArc(f, origin, diagNewArc[k], network, bushes, placed);

    fflush(f);
    if (f != stdout) fclose(f);
    deleteVector(onPath);
    deleteVector(path);
    deleteVector(pathArc);
    pthread_mutex_unlock(&diagLock);
}

/*
 * AlgorithmB -- master function controlling overall flow of the algorithm.
 * Arguments are pointers to a network, and to a struct of algorithm
 * parameters. 
 */
/*
 * IVES FORK: dumpInitState -- a test hook for the initialisation speed-ups
 * (IVES-FORK.md 20-21).  With TAPB_INIT_DUMP=<file> set, the state
 * initializeAlgorithmB leaves behind is written raw, in native byte order,
 * so two builds' initialisations can be compared with cmp: per arc its flow,
 * classFlow[], cost and der; the serial scratch flow[] and nodeFlow[]; then
 * per active origin of the current batch its pred[] and bushOrder[] rows,
 * its merge count and, per merge, numApproaches, SPlink, LPlink, approach[]
 * and approachFlow[].  A flows file prints six decimals; this is every bit.
 * Unset or empty (the default), it does nothing.
 */
static void dumpInitState(network_type *network, bushes_type *bushes) {
    const char *path = getenv("TAPB_INIT_DUMP");
    int ij, origin, m;
    FILE *f;
    if (path == NULL || path[0] == '\0') return; /* unset or empty: off */
    f = fopen(path, "wb");
    if (f == NULL) fatalError("TAPB_INIT_DUMP: cannot open %s", path);
    for (ij = 0; ij < network->numArcs; ij++) {
        arc_type *a = &network->arcs[ij];
        fwrite(&a->flow, sizeof(double), 1, f);
        fwrite(a->classFlow, sizeof(double), network->numClasses, f);
        fwrite(&a->cost, sizeof(double), 1, f);
        fwrite(&a->der, sizeof(double), 1, f);
    }
    fwrite(bushes->flow, sizeof(double), network->numArcs, f);
    fwrite(bushes->nodeFlow, sizeof(double), network->numNodes, f);
    for (origin = 0; origin < network->batchSize; origin++) {
        if (network->isActive[origin] == FALSE) continue;
        fwrite(bushes->pred[origin], sizeof(int), network->numNodes, f);
        fwrite(bushes->bushOrder[origin], sizeof(int), network->numNodes, f);
        fwrite(&bushes->numMerges[origin], sizeof(int), 1, f);
        for (m = 0; m < bushes->numMerges[origin]; m++) {
            merge_type *merge = bushes->merges[origin][m];
            fwrite(&merge->numApproaches, sizeof(int), 1, f);
            fwrite(&merge->SPlink, sizeof(int), 1, f);
            fwrite(&merge->LPlink, sizeof(int), 1, f);
            fwrite(merge->approach, sizeof(int), merge->numApproaches, f);
            fwrite(merge->approachFlow, sizeof(double), merge->numApproaches,
                   f);
        }
    }
    if (ferror(f) || fclose(f) != 0)
        fatalError("TAPB_INIT_DUMP: error writing %s", path);
    displayMessage(LOW_NOTIFICATIONS, "Init state dumped to %s\n", path);
}

void AlgorithmB(network_type *network, algorithmBParameters_type *parameters) {
#if PARALLELISM
    pthread_mutex_init(&shift_lock, NULL);
    thpool = thpool_init(parameters->numThreads);
#endif
    /* Strong connectivity check */
    makeStronglyConnectedNetwork(network);

    /* Allocate memory for bushes */
    int batch, iteration = 0, lastClass = IS_MISSING;
    int shiftsBefore; /* IVES FORK: AEC deadlock guard */
    displayMessage(FULL_NOTIFICATIONS, "Creating initial bushes\n");
    bushes_type *bushes = createBushes(network);
    struct timespec tick, tock;
    char beckmannString[STRING_SIZE];
    if (parameters->calculateBins == TRUE) {
        parameters->includedBin = newVector(parameters->numBins, int);
        parameters->excludedBin = newVector(parameters->numBins, int);
    }
    /* IVES FORK: per-class convergence report accumulators */
    parameters->classTSTT = newVector(network->numClasses, double);
    parameters->classSPTT = newVector(network->numClasses, double);
    int c;

    double elapsedTime = 0, gap = INFINITY, batchGap = INFINITY;
    double entropy = 0, batchEntropy;

    /* Initialize */
    clock_t stopTime = clock(); /* used for timing */
    /* IVES FORK: clock() is processor time summed over threads, so once
     * initialization is pooled it *rises* while the run gets faster -- it is
     * the wrong instrument for judging the parallel init, and reads as a
     * regression.  Report wall clock first (the number anyone timing a run
     * means) and keep CPU time beside it; their ratio is achieved parallelism. */
    struct timespec initTick, initTock;
    clock_gettime(CLOCK_MONOTONIC_RAW, &initTick);
    initializeAlgorithmB(network, &bushes, parameters);
    clock_gettime(CLOCK_MONOTONIC_RAW, &initTock);
    displayMessage(LOW_NOTIFICATIONS,
        "Initialization done in %.3f s (%.3f s CPU).\n",
        (double)(initTock.tv_sec - initTick.tv_sec)
            + (initTock.tv_nsec - initTick.tv_nsec) / 1e9,
        ((double)(clock() - stopTime)) / CLOCKS_PER_SEC);
    dumpInitState(network, bushes); /* IVES FORK: TAPB_INIT_DUMP */
    if(parameters->calculateBeckmann == TRUE)
        displayMessage(DEBUG, "Initial Beckmann: %f\n", BeckmannFunction(network));

    
    /* Iterate */
    parameters->innerIterations = 1;
    while (elapsedTime < parameters->maxTime
             && iteration < parameters->maxIterations
             && (iteration == 0 || gap > parameters->convergenceGap)) {
        iteration++;
        gap = 0; /* Will accumulate total gap across batches for averaging */
        entropy = 0;
        for (c = 0; c < network->numClasses; c++) {
            parameters->classTSTT[c] = 0; /* IVES FORK: per-class report */
            parameters->classSPTT[c] = 0;
        }
        clock_gettime(CLOCK_MONOTONIC_RAW, &tick);
        /* Iterate over batches of origins */
        for (batch = 0; batch < network->numBatches; batch++) {
            /* Do main work for this batch */
            loadBatch(batch, network, &bushes, parameters);
            shiftsBefore = parameters->numFlowShifts;
            updateBatchBushes(network, bushes, &lastClass, parameters);
            updateBatchFlows(network, bushes, &lastClass, parameters);
            /* IVES FORK: AEC deadlock guard (IVES-FORK.md 19).  thresholdAEC
             * is set to 0.25 x the last iteration's gap (end of this loop),
             * but rescanAndCheck compares it with each bush's excess over its
             * *bush-internal* shortest path, which is never larger than its
             * share of the network gap and can be far smaller.  After a bad
             * first iteration (DC: gap ~3,000) the threshold exceeds every
             * bush's, no bush shifts any flow, the gap does not move, and the
             * threshold stays put: a permanent no-op.  If a batch shifted
             * nothing at a positive threshold, drop the threshold to 0 for
             * the rest of this iteration and redo the flow updates.  A batch
             * that shifts anything is untouched, so normal runs are
             * bit-identical. */
            if (parameters->numFlowShifts == shiftsBefore
                    && parameters->thresholdAEC > 0) {
                displayMessage(LOW_NOTIFICATIONS, "AEC guard: iteration %d "
                               "batch %d shifted no flow at threshold AEC "
                               "%g; redoing its flow updates at 0\n",
                               iteration, batch, parameters->thresholdAEC);
                parameters->thresholdAEC = 0;
                for (int j = 0; j < network->batchSize; j++) {
                    if (outOfOrigins(network, j) == TRUE) break;
                    bushes->updateBush[j] = TRUE;
                }
                updateBatchFlows(network, bushes, &lastClass, parameters);
            }
            /* IVES FORK: with a single batch nothing reads the stored bushes
             * back within the run (loadBatch skips the read), so a
             * <STORE BUSHES> run only needs the final state -- written once
             * after the loop.  In-loop storing at numBatches == 1 rewrote the
             * full bush file every iteration inside the timed region (1.35 GB
             * x 40 iterations = ~54 GB on a DC solve) for nothing.  Multi-
             * batch runs still store here: each batch's state must persist
             * while the others occupy memory. */
            if (network->numBatches > 1) {
                storeBatch(batch, network, bushes, parameters);
            }
            /* Check gap and report progress. */
            clock_gettime(CLOCK_MONOTONIC_RAW, &tock);
            elapsedTime += (double)((1e9 * (tock.tv_sec - tick.tv_sec)
                                    + tock.tv_nsec - tick.tv_nsec)) * 1.0/1e9;
            stopTime = clock(); /* Exclude gap calculations from run time */
            displayMessage(DEBUG, "Calculating batch gap...\n");
            /* IVES FORK: <GAP TIMING>.  Total wall time for the gap
             * calculation plus page-fault/RSS deltas, to separate genuine
             * per-origin algorithmic cost (H1) from memory pressure (H2) --
             * see cx-cold-solve-cost's brief.  getrusage(RUSAGE_SELF, ...)
             * sums all threads in the process on Linux, so this also covers
             * bushSPTT's pooled workers. */
            struct timespec gapTick, gapTock;
            struct rusage ruBefore, ruAfter;
            unsigned long long bfCalls, bfSeeds, bfPops, bfArcs, bfRelax;
            if (parameters->gapTiming) {
                clock_gettime(CLOCK_MONOTONIC_RAW, &gapTick);
                getrusage(RUSAGE_SELF, &ruBefore);
                bfCountersReset();
            }
            batchGap = bushRelativeGap(network, bushes, parameters);
            /* IVES FORK: the gap evaluation switches class costs itself
             * (bushSPTT, and TSTT via classGeneralizedCost) and leaves the
             * network on the last class's costs, but never told lastClass.
             * When the last origin updateBatchFlows touched belonged to an
             * earlier class -- e.g. the last class's bushes had all converged
             * -- the next iteration's first class reused the last class's
             * tolls.  Forget the class so the next dispatch re-applies it.
             * Re-applying the class already in place is an exact no-op
             * (cost += fixedCost - fixedCost), so single-class runs are
             * bit-identical (IVES-FORK.md 14). */
            lastClass = IS_MISSING;
            if (parameters->gapTiming) {
                clock_gettime(CLOCK_MONOTONIC_RAW, &gapTock);
                getrusage(RUSAGE_SELF, &ruAfter);
                displayMessage(LOW_NOTIFICATIONS,
                    "GAP TIMING iter %d: total %.3f s (SPTT %.3f s, "
                    "TSTT %.3f s), minflt %ld majflt %ld this iter, "
                    "maxrss %ld KB\n",
                    iteration,
                    (double)(gapTock.tv_sec - gapTick.tv_sec)
                        + (gapTock.tv_nsec - gapTick.tv_nsec) / 1e9,
                    parameters->gapSPTTTime, parameters->gapTSTTTime,
                    ruAfter.ru_minflt - ruBefore.ru_minflt,
                    ruAfter.ru_majflt - ruBefore.ru_majflt,
                    ruAfter.ru_maxrss);
                /* IVES FORK: <GAP TIMING>.  The work behind that wall time.
                 * scan/bf are CPU-seconds summed over threads; the counters
                 * are exact totals for the phase.  arcScans per call, divided
                 * by the network's arc count, is how many times the SPTT pass
                 * sweeps the network per origin -- the quantity that separates
                 * "more relaxations" from "the same relaxations, slower". */
                bfCountersRead(&bfCalls, &bfSeeds, &bfPops, &bfArcs, &bfRelax);
                displayMessage(LOW_NOTIFICATIONS,
                    "GAP WORK iter %d: scan %.3f s, bf %.3f s (CPU, summed "
                    "over threads); bf calls %llu, seeds %llu, pops %llu, "
                    "arcScans %llu, relaxations %llu; sweeps/origin %.2f, "
                    "ns/arcScan %.2f\n",
                    iteration,
                    parameters->gapScanTime, parameters->gapBFTime,
                    bfCalls, bfSeeds, bfPops, bfArcs, bfRelax,
                    bfCalls == 0 ? 0.0
                        : (double) bfArcs / bfCalls / network->numArcs,
                    bfArcs == 0 ? 0.0
                        : parameters->gapBFTime * 1e9 / (double) bfArcs);
            }
            displayMessage(DEBUG, "Calculated batch gap...\n");
            gap += batchGap;
            if (parameters->calculateEntropy == TRUE) {
                batchEntropy = bushEntropy(network, bushes, parameters);
                entropy += batchEntropy;
            }
            if (parameters->includeGapTime == FALSE) stopTime = clock(); 
            if (parameters->calculateBeckmann == TRUE) {
                sprintf(beckmannString, "obj %.15g, ",
                        BeckmannFunction(network));
            } else {
                beckmannString[0] = '\0';
            }

            if (network->numBatches > 1) {
                displayMessage(LOW_NOTIFICATIONS, "*Batch %ld: batchgap %.15f,"
                       " %stime %.3f s.\n", batch, batchGap,
                           beckmannString, elapsedTime);  
            }
                    
        }
        /* Report information from the entire iteration (all batches) */
        gap /= network->numBatches;
        displayMessage(LOW_NOTIFICATIONS, "Iteration %d:%s gap %.15f, "
                       "%stime %.3f, %d shifts\n",
                        iteration, 
                        network->numBatches > 1 ? " est." : "",
                        gap,
                        beckmannString,
                        elapsedTime,
                        parameters->numFlowShifts);
        parameters->innerIterations = 20; /* Tuneable parameter */
        parameters->thresholdAEC = 0.25 * gap; /* Tuneable parameter */

    } 
    if (parameters->calculateEntropy == TRUE) {
        displayMessage(FULL_NOTIFICATIONS, "Final entropy: %.15f\n", entropy);
    }
    /* IVES FORK: per-class convergence report (IVES-FORK.md 15a).  The
     * aggregate gap above pools every class, so a small class can sit far from
     * equilibrium while the run "converges".  One line per class, from the
     * final iteration's gap evaluation (the state the flows file reports):
     *     CLASS_GAP <class, 1-based> <TSTT> <SPTT> <(TSTT - SPTT) / SPTT>
     * TSTT and SPTT are generalized cost (time + toll and distance factors) in
     * that class's own prices.  With several batches the per-batch costs are
     * the batch-mode estimate, and the tag reads CLASS_GAP_EST. */
    for (c = 0; c < network->numClasses; c++) {
        displayMessage(LOW_NOTIFICATIONS, "%s %d %.15g %.15g %.10e\n",
                       network->numBatches > 1 ? "CLASS_GAP_EST" : "CLASS_GAP",
                       c + 1, parameters->classTSTT[c],
                       parameters->classSPTT[c],
                       parameters->classSPTT[c] == 0 ? 0.0 :
                       (parameters->classTSTT[c] - parameters->classSPTT[c])
                           / parameters->classSPTT[c]);
    }
    /* IVES FORK: the single-batch <STORE BUSHES> write deferred from the
     * loop above -- final state only, which is all the warm-start cache
     * consumes. */
    if (network->numBatches == 1 && parameters->storeBushes == TRUE) {
        storeBatch(0, network, bushes, parameters);
    }

    /* IVES FORK: printBush takes the scratch it prints (IVES-FORK.md 16).
     * Here, after the loop, the flows are recomputed serially; the labels are
     * passed only in the serial build, whose scratch they are (and there, as
     * upstream, whatever the last scan left).  Guarded, since the recompute
     * is O(origins x arcs). */
    if (verbosity >= DEBUG) {
        for (int i = 0; i < network->numZones; i++) {
            if (network->isActive[i] == FALSE) continue; /* IVES FORK 18 */
            calculateBushFlows(i, network, bushes);
#if PARALLELISM
            printBush(DEBUG, i, network, bushes, bushes->flow,
                      bushes->nodeFlow, NULL, NULL);
#else
            printBush(DEBUG, i, network, bushes, bushes->flow,
                      bushes->nodeFlow, bushes->SPcost, bushes->LPcost);
#endif
        }
    }
    if (strlen(parameters->pathFlowsFile) > 0) {
        writePathFlows(network, bushes, parameters);
    }
    if (strlen(parameters->originVehLengthFile) > 0) {
        writeOriginVehLength(network, bushes, parameters);
    }
    /* Clean up */
    deleteBushes(network, bushes);
    deleteVector(parameters->includedBin);
    deleteVector(parameters->excludedBin);
    deleteVector(parameters->classTSTT);
    deleteVector(parameters->classSPTT);
    parameters->classTSTT = NULL;
    parameters->classSPTT = NULL;
#if PARALLELISM
    thpool_destroy(thpool);
#endif
}

/*
 * initializeAlgorithmBParameters -- sets default values for algorithm
 * parameter choices.
 */
algorithmBParameters_type initializeAlgorithmBParameters() {
    algorithmBParameters_type parameters;

    parameters.gapFunction = RELATIVE_GAP_1;
    parameters.convergenceGap = 0;
    parameters.maxTime = INFINITY;
    parameters.maxIterations = INT_MAX;
    parameters.calculateBeckmann = TRUE;

    parameters.innerIterations = 20;
    parameters.shiftReps = 1;
    parameters.rescanAfterShift = FALSE;

    parameters.thresholdGap = 0;
    parameters.thresholdAEC = 0;
    parameters.minCostDifference = 0;
    parameters.minLinkFlowShift = 0;

    parameters.minLinkFlow = 1e-14;
    parameters.minReducedCost = 1e-8;
    parameters.minDerivative = 1e-6;
    parameters.newtonStep = 1;
    parameters.numNewtonShifts = 1;

    parameters.numFlowShifts = 0;

    parameters.demandMultiplier = 1;

    parameters.storeMatrices = FALSE;
    parameters.storeBushes = FALSE;
    parameters.reuseFirstBush = FALSE;

    snprintf(parameters.batchStem, sizeof(parameters.batchStem), "batch");
    snprintf(parameters.matrixStem, sizeof(parameters.matrixStem), "matrix");
    snprintf(parameters.flowsFile, sizeof(parameters.flowsFile), "flows.txt");

    parameters.warmStart = FALSE;

    parameters.SPQueueDiscipline = DEQUE;
    
    parameters.includeGapTime = TRUE;
    parameters.gapTiming = FALSE; /* IVES FORK: <GAP TIMING> */
    parameters.gapSPTTTime = 0;
    parameters.gapTSTTTime = 0;
    parameters.gapScanTime = 0;
    parameters.gapBFTime = 0;

    /* IVES FORK: full LP labels, not upstream's LONGEST_USED_OR_SP.  The
     * add/preserve guards in updateBushB compare LPcost across nodes, which
     * is only sound when every bush arc constrains LPcost; the mixed-scale
     * labels of LONGEST_USED_OR_SP let the SP-tree re-add branch preserve an
     * LP-backwards arc and the strict criterion then closes a cycle (crashed
     * DC; IVES-FORK.md section 10).  Measured cost of the full scan: 0-2
     * extra iterations on the TNTP test networks.  Old behaviour reachable
     * via <UPDATE BUSH SCAN> without a rebuild. */
    parameters.updateBushScanType = LONGEST_BUSH_PATH;
    /* IVES FORK: the loose criterion is decoupled from the scan type.
     * Upstream gates it on updateBushScanType == LONGEST_BUSH_PATH, but that
     * combination hard-stalls SiouxFalls (gap flat at 2.1e-3, 40+ iterations,
     * identical shift count) -- so switching the scan type above must not
     * silently activate it.  <LOOSE CRITERION> turns it on. */
    parameters.useLooseCriterion = FALSE;
    parameters.selftestInjectCycle = FALSE; /* IVES FORK: <SELFTEST INJECT CYCLE> */
    /* IVES FORK: reduced-cost bins are diagnostic-only (they feed nothing but
     * DEBUG display in bushSPTT), but computing them is O(origins x arcs) and
     * their upstream TRUE default routes bushSPTT down the serial per-origin
     * loop, defeating the pooled fast path below.  Default OFF here; turn back
     * on with <CALCULATE BINS> in the parameters file. */
    parameters.calculateBins = FALSE;
    parameters.serialBushInit = FALSE; /* IVES FORK */
    parameters.numBins = 70;
    parameters.smallestBin = -60;
    parameters.includedBin = NULL;
    parameters.excludedBin = NULL;

    parameters.createInitialBush = &initialBushShortestPath;
    parameters.topologicalOrder = &genericTopologicalOrder;
    parameters.linkShiftB = &exactCostUpdate;

    parameters.pathFlowsFile[0] = '\0'; /* By default don't report this */    
    parameters.originVehLengthFile[0] = '\0'; /* IVES FORK: off by default */
    parameters.originVehLengthDests = 0; /* IVES FORK: 0 = all zones */
    parameters.classTSTT = NULL; /* IVES FORK: allocated by AlgorithmB */
    parameters.classSPTT = NULL;

    return parameters;
}

static void initializeMissingBushes(network_type *network, bushes_type *bushes,
                                    algorithmBParameters_type *parameters,
                                    const bool *loaded); /* IVES FORK 18 */

#if PARALLELISM
/*
 * IVES FORK: pooled initial flow loading (IVES-FORK.md 20).
 *
 * initializeAlgorithmB's loading loop rectifies each active origin's bush
 * into the serial scratch and adds that row into every arc's flow and
 * classFlow, origin by origin -- serial, and on a Washington DC warm start
 * 94 % of initialisation (41.8 of 44.6 s; 4,869 origins x 348k arcs).
 *
 * Here origins go in blocks of B (the pool's thread count), in ascending
 * order.  Phase 1 rectifies the block's origins in parallel, each into its
 * own slot row; rectifying one origin touches only that row and that
 * origin's merges, so the order they finish in does not matter.  Phase 2
 * splits the arcs into B contiguous chunks and adds the slot rows into each
 * arc in ascending origin order.  Every arc therefore receives exactly the
 * additions the serial loop makes -- each active origin's value, zeros
 * included, in ascending origin order, to the same flow and classFlow[c]
 * accumulators -- so the result is the same bits by construction, at any
 * thread count.  Only the association across arcs changes, and nothing is
 * summed across arcs.
 *
 * At the end the serial scratch holds the last active origin's rows, as the
 * serial loop leaves it.  Slot rows cost B x (arcs + nodes) doubles while
 * the loop runs (DC at 16 threads: 64 MB), freed after.
 */
struct loadArgs {
    network_type *network;
    bushes_type *bushes;
    int origin;          /* phase 1 */
    double *flow;
    double *nodeFlow;
    int lo, hi, numSlots; /* phase 2: arcs [lo, hi) */
    const int *slotClass;
    double **rows;
};

static void rectifyLoadPool(void *pVoid) {
    struct loadArgs *a = (struct loadArgs *) pVoid;
    rectifyBushFlowsInto(a->origin, a->network, a->bushes, a->flow,
                         a->nodeFlow);
}

static void accumulateLoadPool(void *pVoid) {
    struct loadArgs *a = (struct loadArgs *) pVoid;
    arc_type *arcs = a->network->arcs;
    int ij, s;
    double f;
    for (ij = a->lo; ij < a->hi; ij++) {
        for (s = 0; s < a->numSlots; s++) { /* ascending origin order */
            f = a->rows[s][ij];
            arcs[ij].flow += f;
            arcs[ij].classFlow[a->slotClass[s]] += f;
        }
    }
}

static void pooledLoadFlows(network_type *network, bushes_type *bushes) {
    int B = thpool_num_threads(thpool);
    int numArcs = network->numArcs, origin = 0, numSlots, s, t;
    int last = IS_MISSING, numLoaded = 0;
    double **rows = newMatrix(B, numArcs, double);
    double **nodeRows = newMatrix(B, network->numNodes, double);
    declareVector(int, slotClass, B);
    declareVector(struct loadArgs, rectArgs, B);
    declareVector(struct loadArgs, accArgs, B);

    while (origin < network->batchSize) {
        numSlots = 0;
        while (numSlots < B && origin < network->batchSize) {
            /* an inactive origin has no bush (IVES-FORK.md 18) */
            if (network->isActive[origin] == TRUE) {
                rectArgs[numSlots].network = network;
                rectArgs[numSlots].bushes = bushes;
                rectArgs[numSlots].origin = origin;
                rectArgs[numSlots].flow = rows[numSlots];
                rectArgs[numSlots].nodeFlow = nodeRows[numSlots];
                slotClass[numSlots] = origin2class(network, origin);
                numSlots++;
            }
            origin++;
        }
        if (numSlots == 0) break;
        for (s = 0; s < numSlots; s++) {
            thpool_add_work(thpool, rectifyLoadPool, (void *) &rectArgs[s]);
        }
        thpool_wait(thpool);
        for (t = 0; t < B; t++) {
            accArgs[t].network = network;
            accArgs[t].numSlots = numSlots;
            accArgs[t].slotClass = slotClass;
            accArgs[t].rows = rows;
            accArgs[t].lo = (int) ((long) numArcs * t / B);
            accArgs[t].hi = (int) ((long) numArcs * (t + 1) / B);
            thpool_add_work(thpool, accumulateLoadPool, (void *) &accArgs[t]);
        }
        thpool_wait(thpool);
        last = numSlots - 1;
        numLoaded += numSlots;
    }
    if (last != IS_MISSING) {
        memcpy(bushes->flow, rows[last], numArcs * sizeof(double));
        memcpy(bushes->nodeFlow, nodeRows[last],
               network->numNodes * sizeof(double));
    }
    deleteMatrix(rows, B);
    deleteMatrix(nodeRows, B);
    deleteVector(slotClass);
    deleteVector(rectArgs);
    deleteVector(accArgs);
    /* prove-it-fired line, like "Parallel bush init engaged" */
    displayMessage(LOW_NOTIFICATIONS,
                   "Pooled flow loading engaged (%d origins, %d per block)\n",
                   numLoaded, B);
}

/* TAPB_SERIAL_LOAD (any value) forces the stock loading loop, so the two can
 * be compared with one variable changed; <SERIAL BUSH INIT> forces it too. */
static bool pooledLoadingEnabled(algorithmBParameters_type *parameters) {
    return parameters->serialBushInit == FALSE
           && getenv("TAPB_SERIAL_LOAD") == NULL;
}
#endif

void initializeAlgorithmB(network_type *network, bushes_type **bushes,
                          algorithmBParameters_type *parameters) {

    int batch, c, ij, origin;
    char batchFileName[2*STRING_SIZE];    
    displayMessage(FULL_NOTIFICATIONS, "Initializing Algorithm B\n");
    /* 1. Initialize flows to zero and costs to free-flow */
    for (ij = 0; ij < network->numArcs; ij++) {
        network->arcs[ij].flow = 0;
        network->arcs[ij].cost = network->arcs[ij].freeFlowTime;
        for (c = 0; c < network->numClasses; c++) {
            network->arcs[ij].classFlow[c] = 0;
        }
    }
    displayMessage(FULL_NOTIFICATIONS, "Initialized flows\n");
    /* 2. Now create bushes, either reading from a file (if warmStart parameter
          is TRUE); or creating entirely from scratch (default); or by
          creating one set of bushes from scratch and reusing for other classes
          (can only use if reuseFirstBush parameter is TRUE *and* batch size
          is the same as the number of origins.  The following code handles
          all of these cases*/
    if (network->numBatches != network->numClasses &&
            parameters->reuseFirstBush == TRUE) {
        fatalError("Cannot reuse bushes unless batches match classes.");
    }
              
    for (batch = 0; batch < network->numBatches; batch++) {
        /* Set up new batch */
        network->curBatch = batch;
        snprintf(batchFileName, 2*STRING_SIZE, "%s%d.bin", parameters->batchStem,
                network->curBatch);

        if (network->numBatches > 1 || parameters->storeMatrices == TRUE) {
                displayMessage(FULL_NOTIFICATIONS, "Reading matrix %d\n",
                                                   network->curBatch);
            readBinaryMatrix(network, parameters);
        }
        displayMessage(FULL_NOTIFICATIONS, "Read matrix %d\n",
                                            network->curBatch);

        /* Form bush structure: either read from file or recreate */
        if (parameters->warmStart == TRUE) { /* Read file and rectify */
            displayMessage(FULL_NOTIFICATIONS, "Reading batch %d\n", batch);
            /* IVES FORK: the bush file may hold every origin or a subset,
             * and the set of origins with demand may have changed since it
             * was written (IVES-FORK.md 18).  Active origins it lacks are
             * built cold here, each under its own class's costs, before the
             * loading loop below; with the empty set unchanged nothing is
             * built and no class switch is made that 81d8e14 did not make. */
            declareVector(bool, loaded, network->batchSize);
            int numMissing = readBushes(network, bushes, batchFileName,
                                        loaded);
            /* IVES FORK: prove-it-fired marker, like the preload and pooled-
             * init lines.  A warm start that silently fell back to a cold
             * build is invisible in the results (same equilibrium) and shows
             * up only as lost minutes, so callers grep for this line. */
            displayMessage(LOW_NOTIFICATIONS,
                           "Warm start: bushes loaded from %s\n",
                           batchFileName);
            if (numMissing > 0) {
                initializeMissingBushes(network, *bushes, parameters, loaded);
            }
            deleteVector(loaded);
        } else { /* No warm start, have to re-initialize */
            /* Do we have to create a bush from scratch, or can we reuse
             * the first? */
            displayMessage(FULL_NOTIFICATIONS, "Creating batch %d\n", batch);
            if (batch == 0 || parameters->reuseFirstBush == FALSE) {
                initializeBushesB(network, *bushes, parameters);
            }
            displayMessage(FULL_NOTIFICATIONS, "Created batch %d\n", batch);
        }
        /* Now load demand onto these bushes to calculate flows.  Need to do
         * this (regardless of fresh initialization) for two reasons:
         *  1. In case demand changes (warm starting)
         *  2. To get the initial arc flows correct
         */
#if PARALLELISM
        /* IVES FORK: pooled, same bits (IVES-FORK.md 20) */
        if (pooledLoadingEnabled(parameters) == TRUE) {
            pooledLoadFlows(network, *bushes);
        } else
#endif
        for (origin = 0; origin < network->batchSize; origin++) {
            /* IVES FORK: an inactive origin has no bush; its flow was
             * += 0.0 on every arc (IVES-FORK.md 18).  Active origins load
             * in ascending order, as before. */
            if (network->isActive[origin] == FALSE) continue;
            rectifyBushFlows(origin, network, *bushes);
            c = origin2class(network, origin);
            for (ij = 0; ij < network->numArcs; ij++) {
                network->arcs[ij].flow += (*bushes)->flow[ij];
                network->arcs[ij].classFlow[c] += (*bushes)->flow[ij];
            }
        }
        /* IVES FORK: the cost update used to sit inside the origin loop above,
         * so every arc's performance function was evaluated once per origin --
         * numOrigins x numArcs pow() calls (3.5e8 on a Washington DC network)
         * of which only the last pass survives.  calculateCost is a pure
         * function of the arc's own flow and parameters, and nothing in
         * rectifyBushFlows reads arc costs, so evaluating it once after the
         * loop leaves exactly the same values behind.  (Same reason the
         * derivative pass below is already outside the batch loop.) */
        for (ij = 0; ij < network->numArcs; ij++) {
            network->arcs[ij].cost =
                network->arcs[ij].calculateCost(&network->arcs[ij]);
        }
        snprintf(batchFileName, 2*STRING_SIZE, "%s%d.bin",
                 parameters->batchStem, batch);
        /* IVES FORK: single-batch <STORE BUSHES> writes once, after the
         * convergence loop (see AlgorithmB) -- the init-time write here was
         * the same waste as the in-loop one, superseded before anything could
         * read it.  Multi-batch still writes: batches must be on disk to be
         * reloaded during the first iteration. */
        if (network->numBatches > 1) {
            writeBushes(network, *bushes, batchFileName);
        }
    }
    for (ij = 0; ij < network->numArcs; ij++) {
        network->arcs[ij].der =
            network->arcs[ij].calculateDer(&network->arcs[ij]);
    }    
}

void loadBatch(int batch, network_type *network, bushes_type **bushes,
               algorithmBParameters_type *parameters) {
    char batchFileName[2*STRING_SIZE];
    
    network->curBatch = batch;
    snprintf(batchFileName, 2*STRING_SIZE, "%s%d.bin", parameters->batchStem,
            batch);
    if (network->numBatches > 1) {
        /* Even if storeBushes == TRUE, if there is only one batch
         * there is no point in reading it again */
        readBushes(network, bushes, batchFileName, NULL);
    }
    if (network->numBatches > 1 || parameters->storeMatrices == TRUE) {
        readBinaryMatrix(network, parameters);
    }               
}               

void storeBatch(int batch, network_type *network, bushes_type *bushes,
                algorithmBParameters_type *parameters) {
    char batchFileName[2*STRING_SIZE];
    
    snprintf(batchFileName, 2*STRING_SIZE, "%s%d.bin", parameters->batchStem,
            batch);                
    if (network->numBatches > 1 || parameters->storeBushes == TRUE) {
        writeBushes(network, bushes, batchFileName);
    }
}

void updateBatchBushes(network_type *network, bushes_type *bushes,
                       int *lastClass, algorithmBParameters_type *parameters) {
#if PARALLELISM
    int c; 
    struct thread_args args[network->batchSize];
    for (int j = 0; j < network->batchSize; ++j) {
        args[j].id = j;
        args[j].network = network;
        args[j].parameters = parameters;
        args[j].bushes = bushes;
        args[j].update_flows_ret = FALSE;
    }

    for (int j = 0; j < network->batchSize; ++j) {
        if (outOfOrigins(network, j) == TRUE) break;
        bushes->updateBush[j] = TRUE;
        c = origin2class(network, j);
        if (c != *lastClass) {
            /* IVES FORK: drain the pool before switching class costs.  The
             * pool is asynchronous to this dispatcher, so without the wait the
             * previous class's queued origins run against the next class's
             * tolls -- at any thread count, 1 included (IVES-FORK.md 14). */
            thpool_wait(thpool);
            changeFixedCosts(network, c);
        }
        *lastClass = c;
        /* IVES FORK: an inactive origin keeps the class switch its empty
         * bush's dispatch made in 81d8e14, and nothing else (IVES-FORK.md
         * 18).  Likewise in every dispatcher below. */
        if (network->isActive[j] == FALSE) continue;
        thpool_add_work(thpool, (void (*)(void *)) updateBushPool,
                        (void*)&args[j]);
    }
    thpool_wait(thpool);

    for (int j = 0; j < network->batchSize; ++j) {
        if (outOfOrigins(network, j) == TRUE) break;
        bushes->updateBush[j] = TRUE;
        c = origin2class(network, j);
        if (c != *lastClass) {
            thpool_wait(thpool); /* IVES FORK: drain first, as above */
            changeFixedCosts(network, c);
        }
        *lastClass = c;
        if (network->isActive[j] == FALSE) continue; /* IVES FORK 18 */
        thpool_add_work(thpool, (void (*)(void *)) updateFlowsPool, 
                        (void*)&args[j]);
    }
    thpool_wait(thpool);
#else
    int origin, c;
    for (origin = 0; origin < network->batchSize; origin++) {
        if (outOfOrigins(network, origin) == TRUE) break;
        bushes->updateBush[origin] = TRUE;
        c = origin2class(network, origin);
        if (c != *lastClass) {
            changeFixedCosts(network, c);
        }
        *lastClass = c;
        if (network->isActive[origin] == FALSE) continue; /* IVES FORK 18 */
        updateBushB(origin, network, bushes, parameters);
        updateFlowsB(origin, network, bushes, parameters);
    }
#endif
}

void updateBatchFlows(network_type *network, bushes_type *bushes,
                      int *lastClass, algorithmBParameters_type *parameters) {
    int i, c;                       
    bool doneAny;
    for (i = 0; i < parameters->innerIterations; i++) {
        doneAny = FALSE;
#if PARALLELISM
        struct thread_args args[network->batchSize];
        for (int j = 0; j < network->batchSize; ++j) {
            args[j].id = j;
            args[j].network = network;
            args[j].parameters = parameters;
            args[j].bushes = bushes;
            args[j].update_flows_ret = FALSE;
        }
   
        for (int j = 0; j < network->batchSize; ++j) {
            if (outOfOrigins(network, j) == TRUE) break;
            if (bushes->updateBush[j] == FALSE) continue;
            c = origin2class(network, j);
            if (c != *lastClass) {
                thpool_wait(thpool); /* IVES FORK: drain first */
                changeFixedCosts(network, c);
            }
            /* IVES FORK: upstream never advanced lastClass in this branch, so
             * every origin whose class differed from the entry class re-ran
             * the O(arcs) changeFixedCosts (IVES-FORK.md 14). */
            *lastClass = c;
            /* IVES FORK: an inactive origin is the task 81d8e14's empty bush
             * was: its switch above, no work, and a TRUE return -- an empty
             * bush's convergence test is 0/0, so it never retires and keeps
             * every inner pass running (IVES-FORK.md 18).  Its updateBush
             * stays TRUE, as the empty bush's did. */
            if (network->isActive[j] == FALSE) {
                doneAny = TRUE;
                continue;
            }
            thpool_add_work(thpool, (void (*)(void *)) updateFlowsPool,
                            (void*)&args[j]);
        }
        thpool_wait(thpool);

        for (int j = 0; j < network->batchSize; ++j) {
            doneAny |= args[j].update_flows_ret;
        }
#else
        int origin;
        for (origin = 0; origin < network->batchSize; origin++) {
            if (outOfOrigins(network, origin) == TRUE) break;
            if (bushes->updateBush[origin] == FALSE) continue;
            c = origin2class(network, origin);
            if (c != *lastClass) {
                changeFixedCosts(network, c);
            }
            *lastClass = c;
            if (network->isActive[origin] == FALSE) { /* IVES FORK 18 */
                doneAny = TRUE;
                continue;
            }
            doneAny |= updateFlowsB(origin,network,bushes,parameters);
        }
#endif
        if (doneAny == FALSE) break;
    }
}

/*
 * initialBushShortestPath -- Creates initial bushes based on the shortest path
 * tree at free-flow times.  Arguments are the origin for the bush, pointers to
 * the network and bush data structures (see comments on network.h and bush.h),
 * and the parameters struct.
 */
void initialBushShortestPath(int origin, network_type *network,
                             bushes_type *bushes,
                             algorithmBParameters_type *parameters) {
    /* Find shortest path and set bush preds */
    int ij, originNode = origin2node(network, origin);
    arcIndexBellmanFord(originNode, bushes->SPcost, bushes->pred[origin],
                        network, parameters->SPQueueDiscipline);
    for (ij = 0; ij < network->numNodes; ij++) {
        if (ij != originNode && bushes->pred[origin][ij] == IS_MISSING) {
            if (verbosity >= DEBUG) {
                for (ij = 0; ij < network->numNodes; ij++) {
                    displayMessage(DEBUG, "%d %d %f\n", ij + 1,
                                    bushes->pred[origin][ij],
                                    bushes->SPcost[ij]);
                }
                for (ij = 0; ij < network->numArcs; ij++) {
                    displayMessage(DEBUG, "(%d,%d) %f %f\n", 
                                   network->arcs[ij].tail+1,
                                   network->arcs[ij].head+1,
                                   network->arcs[ij].flow,
                                   network->arcs[ij].cost);
                }
            }
            fatalError("Cannot find initial connected bush.");
        }
    }

    /* Set bush topological order */
    bushes->numMerges[origin] = 0;
    parameters->topologicalOrder(origin, network, bushes, parameters);
}

/*
 * initialBushBFS -- Create initial bushes based on the breadth-first search
 * tree.  Likely to be much worse than shortest paths (see
 * initialBushShortestPath), but allows initialization in time linear in
 * network size.
 *
 * Not yet implemented.
 */
void initialBushBFS(int origin, network_type *network, bushes_type *bushes,
                    algorithmBParameters_type *parameters) {
    fatalError("initialBushBFS is not yet implemented, call something else.");

    /* Suppress warnings */
   displayMessage(FULL_DEBUG, "%d%p%p%p", origin, network, bushes, parameters);
}

/*
 * genericTopologicalOrder -- Find a topological order using the standard
 * algorithm (finding and marking nodes with no marked predecessors).
 * Arguments are the origin corresponding to the bush, and the network, bush,
 * and parameters data structures.
 */
void genericTopologicalOrder(int origin, network_type *network,
                             bushes_type *bushes,
                             algorithmBParameters_type *parameters) {
    arcListElt *curArc;
    int i, j, m,  next, highestMerge = 0;
    declareVector(int, indegree, network->numNodes);
    declareVector(bool, placed, network->numNodes); /* IVES F1 DIAGNOSTIC */
    for (i = 0; i < network->numNodes; i++) {
        indegree[i] = 1; /* By default non-origin nodes are assumed to have 1
                            incoming link; merges and origin handled below */
        bushes->bushOrder[origin][i] = NO_PATH_EXISTS;
        placed[i] = FALSE; /* IVES F1 DIAGNOSTIC */
    }
    for (i = 0; i < network->numNodes; i++) {
        if (isMergeNode(origin, i, bushes) == TRUE) {
            m = pred2merge(bushes->pred[origin][i]);
            indegree[i] = bushes->merges[origin][m]->numApproaches;
        }
    }
    indegree[origin2node(network, origin)] = 0;

    queue_type LIST = createQueue(network->numNodes, network->numNodes);
    next = 0;
    for (i = 0; i < network->numNodes; i++)
        if (indegree[i] == 0)
            enQueue(&LIST, i);
    while (LIST.curelts > 0) {
        i = deQueue(&LIST);
        bushes->bushOrder[origin][next] = i;
        placed[i] = TRUE; /* IVES F1 DIAGNOSTIC */
        if (isMergeNode(origin, i, bushes) == TRUE) highestMerge = next;
        next++;
        for (curArc = network->nodes[i].forwardStar.head; curArc != NULL;
                curArc = curArc->next) {
            if (isInBush(origin, ptr2arc(network, curArc->arc), network,
                         bushes) == TRUE) {
                j = curArc->arc->head;
                indegree[j]--;
                if (indegree[j] == 0) enQueue(&LIST, j);
            }
        }
    }
    if (next < network->numNodes) {
        displayMessage(LOW_NOTIFICATIONS, "origin: %d, next: %d, network->numNodes: %d\n",
                           origin+1, next, network->numNodes);
        /* IVES F1 DIAGNOSTIC: dump the unplaced set and the actual cycle to
           f1_cycle_dump.txt before dying. */
        diagReportCycle(origin, network, bushes, placed, indegree, next);
        fatalError("#%d: Graph given to bushTopologicalOrder contains a cycle.", origin+1);
    }
    bushes->lastMerge[origin] = highestMerge;

//    displayMessage(FULL_NOTIFICATIONS, "Deleting topo order q\n");
    deleteQueue(&LIST);
    deleteVector(indegree);
    deleteVector(placed); /* IVES F1 DIAGNOSTIC */
//    displayMessage(FULL_NOTIFICATIONS, "Deleted topo order q\n");

    /* Suppress warnings -- parameters is not used in this implementation */
    if (0) displayMessage(FULL_DEBUG, "%p", parameters);
}

/*
 * mergeFirstTopologicalOrder -- a specialized topological order algorithm
 * which aims to place merge nodes lower in the ordering.  This results in a
 * lower lastMerge value for the bush, potentially speeding up later
 * computations.
 *
 * Not yet implemented.
 */
void mergeFirstTopologicalOrder(int origin, network_type *network,
                                bushes_type *bushes,
                                algorithmBParameters_type *parameters) {
    fatalError("mergeFirstTopologicalOrder is not yet implemented.");
    /* Suppress warnings */
    displayMessage(FULL_DEBUG,"%d%p%p%p", origin, network, bushes, parameters);
}


/*
 * The next three functions provide an interface for how merge nodes are
 * identified.  Non-merge nodes have a non-negative pred value in the bushes
 * struct, indicating the ID of the predecessor arc in the bush.  Merge nodes
 * have a negative pred value, relating to the index in the array of merge
 * nodes in the bush struct.  Merges 0, 1, 2, ... are indexed by -1, -2, -3 as
 * predecessors (otherwise 0 is ambiguous).
 */

/* 
 * isMergeNode -- determine whether node i is a merge node in the bush
 * corresponding to origin.
 */
bool isMergeNode(int origin, int i, bushes_type *bushes) {
    return (bushes->pred[origin][i] < 0 &&
            i != origin2node(bushes->network, origin)) ? TRUE : FALSE;
}

/*
 * pred2merge -- For a merge node, convert the pred value to the corresponding
 * index in the merge array.
 */
int pred2merge(int ij) {
    return -(ij + 1);
}

/*
 * merge2pred -- Inverts pred2merge; converts an index in the merge array to
 * the corresponding pred value.
 */
int merge2pred(int m) {
    return -(m + 1);
}

/*
 * isInBush -- determines whether a given link (ij) is in a particular bush
 * (the one corresponding to origin).  With the current bush data structures,
 * this requires examining the predecessor of link (i,j)'s head.
 */
bool isInBush(int origin, int ij, network_type *network, bushes_type *bushes) {
    int backarc, j = network->arcs[ij].head, m;
    merge_type *merge;
    if (isMergeNode(origin, j, bushes) == FALSE) {
        return (bushes->pred[origin][j] == ij) ? TRUE : FALSE;
    } else {
        m = pred2merge(bushes->pred[origin][j]);
        merge = bushes->merges[origin][m];
        for (backarc = 0; backarc < merge->numApproaches; backarc ++) {
            if (merge->approach[backarc] == ij) return TRUE;
        }
    }
    return FALSE;
}

/***********************
 * CUSTOM GAP ROUTINES *
 ***********************/

#ifdef PARALLELISM
/* IVES FORK: <GAP TIMING> queue-discipline switch for the pooled SPTT's
 * Bellman-Ford.  Session 4 measured DC sweeping its whole 198,584-arc network
 * 737 times per origin per iteration against Charleston's 1.62, at an
 * identical cost per arc scan -- so the blowup is work volume, and the
 * suspect is Pape's deque (DEQUE), whose front-requeue rule has a known
 * exponential worst case.  Plain Bellman-Ford-Moore (FIFO) is O(nm).  This
 * lets one binary run both arms; the default is DEQUE, so with the
 * environment variable unset nothing changes. */
static queueDiscipline sptQueue = DEQUE;
static const char *sptQueueName = "DEQUE";

static void readSPTQueueDiscipline(void) {
    static bool alreadyRead = FALSE;
    const char *env;
    if (alreadyRead == TRUE) return;  /* called serially from bushSPTT */
    alreadyRead = TRUE;
    env = getenv("TAPB_SPTT_QUEUE");
    if (env == NULL) return;
    if (strcmp(env, "FIFO") == 0) { sptQueue = FIFO; sptQueueName = "FIFO"; }
    else if (strcmp(env, "LIFO") == 0) { sptQueue = LIFO; sptQueueName="LIFO"; }
    else if (strcmp(env, "DEQUE") == 0) { sptQueue = DEQUE; }
    else fatalError("TAPB_SPTT_QUEUE must be FIFO, LIFO, or DEQUE, not '%s'",
                    env);
}

/* IVES FORK: pooled per-origin SPTT.  The stock bushSPTT loop is a
 * serial scan + Bellman-Ford per origin; at 1,814 origins x 85k nodes it was
 * measured at ~35 min per gap evaluation while the iteration's actual work
 * took 14-52 s.  Each origin's work is independent (scanBushes_par +
 * BellmanFord_NoLabel write only that origin's SPcost_par row; the queue is
 * function-local; the row is now the worker's, IVES-FORK.md 16), so
 * dispatch it through the existing pool exactly like
 * updateBatchBushes does.  Bins-off fast path only; anything else falls
 * through to the stock serial loop.  Multi-class runs take it too: origins are
 * class-ordered, and the dispatcher drains the pool before each
 * changeFixedCosts, so every origin is scanned under its own class's costs
 * (IVES-FORK.md 15). */
typedef struct {
    int origin;
    network_type *network;
    bushes_type *bushes;
    algorithmBParameters_type *parameters;
    double sptt;
    double tScan;  /* IVES FORK: <GAP TIMING>, per-origin seconds */
    double tBF;    /* IVES FORK: <GAP TIMING>, per-origin seconds */
} spttArgs_type;

static void bushSPTTPool(void *pVoid) {
    spttArgs_type *a = (spttArgs_type *) pVoid;
    int r = a->origin, j;
    network_type *network = a->network;
    bushes_type *bushes = a->bushes;
    const int t = thpool_worker_id; /* IVES FORK: scratch row, IVES-FORK.md 16 */
    checkScratchRow(bushes);
    /* IVES FORK: <GAP TIMING>.  The two halves of a per-origin SPTT are
     * charged separately.  scanBushes_par is O(nodes + bush arcs) and should
     * be a fixed cost; BellmanFord_NoLabel is label-correcting and its cost
     * depends on how far the bush tree is from the true shortest paths.  Only
     * the second can grow superlinearly, so timing them together (as the
     * bushRelativeGap-level timer does) cannot tell which one is the 400 s.
     * Two clock_gettime pairs per origin per iteration -- negligible against
     * a phase measured in seconds. */
    struct timespec s0, s1, b1;
    bool timing = a->parameters->gapTiming;
    if (timing) clock_gettime(CLOCK_MONOTONIC_RAW, &s0);
    scanBushes_par(r, network, bushes, a->parameters, NO_LONGEST_PATH);
    if (timing) clock_gettime(CLOCK_MONOTONIC_RAW, &s1);
    BellmanFord_NoLabel(origin2node(network, r), bushes->SPcost_par[t],
                        network, sptQueue, bushes->SPcost_par[t],
                        bushes->bushOrder[r]);
    if (timing) {
        clock_gettime(CLOCK_MONOTONIC_RAW, &b1);
        a->tScan = (double)(s1.tv_sec - s0.tv_sec)
                 + (s1.tv_nsec - s0.tv_nsec) / 1e9;
        a->tBF = (double)(b1.tv_sec - s1.tv_sec)
               + (b1.tv_nsec - s1.tv_nsec) / 1e9;
    }
    a->sptt = 0;
    for (j = 0; j < network->numZones; j++) {
        a->sptt += network->demand[r][j] * bushes->SPcost_par[t][j];
    }
}
#endif

/*
 * bushSPTT -- specialized SPTT finding using bush structures as a warm start
 *
 * This function is also where reduced-cost bins are updated, because we
 * already have exact shortest path labels.
 */
double bushSPTT(network_type *network, bushes_type *bushes,
              algorithmBParameters_type *parameters) {
    int b, r, ij, i, j, c, lastClass = IS_MISSING, originNode;
    double frac, rc, acceptanceGap = 0, rejectionGap = INFINITY, consistency;
#ifdef PARALLELISM
    if (parameters->calculateBins == FALSE) { /* IVES FORK: any class count */
        double psptt = 0;
        int spClass = IS_MISSING;
        spttArgs_type *args = newVector(network->batchSize, spttArgs_type);
        int nQueued = 0, nScanned = 0; /* IVES FORK 18: all / active */
        readSPTQueueDiscipline(); /* serial, before any worker reads sptQueue */
        for (r = 0; r < network->batchSize; r++) {
            if (outOfOrigins(network, r) == TRUE) break;
            c = origin2class(network, r);
            if (c != spClass) { /* IVES FORK: drain, then switch class costs */
                thpool_wait(thpool);
                changeFixedCosts(network, c);
                spClass = c;
            }
            /* IVES FORK: an inactive origin's SPTT term was demand 0 x label,
             * += 0.0; only its class's switch above is kept (IVES-FORK.md
             * 18).  Its args row stays a zero term in the sums below, in
             * origin order. */
            args[r].sptt = 0;
            args[r].tScan = 0;
            args[r].tBF = 0;
            nQueued++;
            if (network->isActive[r] == FALSE) continue;
            nScanned++;
            args[r].origin = r;
            args[r].network = network;
            args[r].bushes = bushes;
            args[r].parameters = parameters;
            thpool_add_work(thpool, (void (*)(void *)) bushSPTTPool,
                            (void *) &args[r]);
        }
        thpool_wait(thpool);
        for (r = 0; r < nQueued; r++) psptt += args[r].sptt;
        /* IVES FORK: per-class report -- a separate accumulator, so the
         * aggregate's summation order (and value) is untouched. */
        if (parameters->classSPTT != NULL) {
            for (r = 0; r < nQueued; r++)
                parameters->classSPTT[origin2class(network, r)] += args[r].sptt;
        }
        /* IVES FORK: <GAP TIMING>.  These sum per-origin wall times across
         * threads, so they are CPU-seconds, not wall -- their ratio is the
         * split, and their total over the phase's wall time is the achieved
         * parallelism. */
        if (parameters->gapTiming) {
            parameters->gapScanTime = 0;
            parameters->gapBFTime = 0;
            for (r = 0; r < nQueued; r++) {
                parameters->gapScanTime += args[r].tScan;
                parameters->gapBFTime += args[r].tBF;
            }
        }
        deleteVector(args);
        /* prove-it-fired line: absent from a log means the serial loop ran.
         * The queue name is printed here rather than assumed from the
         * environment, so a log records which arm actually ran. */
        displayMessage(LOW_NOTIFICATIONS,
                       "Parallel SPTT path engaged (%d origins, queue %s)\n",
                       nScanned, sptQueueName);
        return psptt;
    }
#endif
    double sptt = 0;
    if (parameters->calculateBins == TRUE) {
        for (b = 0; b < parameters->numBins; b++) {
            parameters->includedBin[b] = 0;
            parameters->excludedBin[b] = 0;
        }
    }
    for (r = 0; r < network->batchSize; r++) {
        if (outOfOrigins(network, r) == TRUE) break;
        originNode = origin2node(network, r);
        c = origin2class(network, r);
        if (c != lastClass) {
            changeFixedCosts(network, c);
        }
        if (network->isActive[r] == FALSE) { /* IVES FORK 18: switch only */
            lastClass = c;
            continue;
        }
        scanBushes(r, network, bushes, parameters, NO_LONGEST_PATH);
        BellmanFord_NoLabel(originNode, bushes->SPcost, network, DEQUE,
                            bushes->SPcost, bushes->bushOrder[r]);
        for (j = 0; j < network->numZones; j++) {
            sptt += network->demand[r][j] * bushes->SPcost[j];
        }
        if (parameters->classSPTT != NULL) { /* IVES FORK: per-class report */
            double rsptt = 0;
            for (j = 0; j < network->numZones; j++) {
                rsptt += network->demand[r][j] * bushes->SPcost[j];
            }
            parameters->classSPTT[c] += rsptt;
        }
        if (parameters->calculateBins == TRUE) {
#ifdef PARALLELISM
            /* Ensures bushes->flows has the right values.  IVES FORK: was a
             * memcpy of flow_par[r], the row the last pooled task for origin r
             * left behind; the rows are now per worker (IVES-FORK.md 16), so
             * recompute this origin's flows here, serially. */
            calculateBushFlows(r, network, bushes);
#endif
            for (ij = 0; ij < network->numArcs; ij++) {
                i = network->arcs[ij].tail;
                j = network->arcs[ij].head;
                rc = network->arcs[ij].cost + bushes->SPcost[i] 
                    - bushes->SPcost[j];
                if (isInBush(r, ij, network, bushes) == TRUE
                        && bushes->flow[ij] > 0) {
                    acceptanceGap = max(rc, acceptanceGap);
                    /*if (rc > 15) {
                        displayMessage(FULL_DEBUG, "High accept gap in bush %d\n", r);
                        displayMessage(FULL_DEBUG, "(%d,%d) RC %f from %f + %f - %f\n",
                               i+1, j+1, rc,
                               bushes->SPcost[i], network->arcs[ij].cost,
                               bushes->SPcost[j]); 
                    }*/
                } else if (rc > parameters->minReducedCost) {
                    rejectionGap = min(rc, rejectionGap);
                }
                /* displayMessage(FULL_DEBUG, "(%d,%d) RC %f from %f + %f - %f\n",
                               i+1, j+1, rc,
                               bushes->SPcost[i], network->arcs[ij].cost,
                               bushes->SPcost[j]); */

                if (rc == 0) { /* Map zero reduced costs to smallest bin */
                    if (isInBush(r, ij, network, bushes) == TRUE) {
                        parameters->includedBin[0]++;
                    } else {
                        parameters->excludedBin[0]++;
                    }
                } else {
                    frac = frexp(rc, &b); /* Grab raw exponent in b */
                    //displayMessage(FULL_DEBUG, "frac %f exp %d\n", frac, b);
                    /* Now convert to bin index */
                    b -= parameters->smallestBin;
                    //displayMessage(FULL_DEBUG, "bin offset %d\n", b);
                    b = max(min(b, parameters->numBins - 1), 0);
                    //displayMessage(FULL_DEBUG, "trimed bin %d\n", b);
                    if (isInBush(r, ij, network, bushes) == TRUE
                        && bushes->flow[ij] > 0) {
                        parameters->includedBin[b]++;
                    } else {
                        parameters->excludedBin[b]++;
                    }
                }
            }
        }
        lastClass = c;
    }
    if (parameters->calculateBins == TRUE) {
        displayMessage(DEBUG, "In,");
        for (b = 0; b < parameters->numBins; b++) {
            displayMessage(DEBUG, "%d,", parameters->includedBin[b]);
        }
        displayMessage(DEBUG, "Out,");
        for (b = 0; b < parameters->numBins; b++) {
            displayMessage(DEBUG, "%d,", parameters->excludedBin[b]);
        }
        consistency = rejectionGap / acceptanceGap;
        displayMessage(DEBUG, "%e,%e,%e\n",
                       acceptanceGap, rejectionGap, consistency);
    }
    return sptt;
    /* Suppress compiler warning... frac is never used but it must be
     * set when calling frexp */
    displayMessage(FULL_DEBUG, "%f", frac); 
}

double bushTSTT(network_type *network, bushes_type *bushes,
                double *classTSTT) {
    int r, ij, c, lastClass = IS_MISSING;
    double tstt = 0, rtstt;
    for (r = 0; r < network->batchSize; r++) {
        if (outOfOrigins(network, r) == TRUE) break;
        c = origin2class(network, r);
        if (c != lastClass) {
            changeFixedCosts(network, c);
        }
        lastClass = c;
        /* IVES FORK: multi-batch only, where every origin is active
         * (IVES-FORK.md 18); the guard keeps a NULL row unreachable. */
        if (network->isActive[r] == FALSE) continue;
        calculateBushFlows(r, network, bushes);
        rtstt = 0; /* IVES FORK: per-class report, separate accumulator */
        for (ij = 0; ij < network->numArcs; ij++) {
            tstt += bushes->flow[ij] * network->arcs[ij].cost;
            rtstt += bushes->flow[ij] * network->arcs[ij].cost;
        }
        if (classTSTT != NULL) classTSTT[c] += rtstt;
    }
    return tstt;
}

/* IVES FORK: TSTT(network) with each class's term kept (per-class report).
 * The same calls in the same order as TSTT in tap.c, so the aggregate it
 * returns is bit-identical. */
static double TSTTByClass(network_type *network, double *classTSTT) {
    double sum = 0, term;
    int c;
    for (c = 0; c < network->numClasses; c++) {
        term = classGeneralizedCost(network, c);
        sum += term;
        if (classTSTT != NULL) classTSTT[c] += term;
    }
    if (isnan(sum)) displayNetwork(DEBUG, network);
    return sum;
}

double bushRelativeGap(network_type *network, bushes_type *bushes,
                     algorithmBParameters_type *parameters) {

    /* IVES FORK: <GAP TIMING>.  bushSPTT and TSTT/bushTSTT are timed
     * separately so the two can be told apart in the untimed residual --
     * see cx-cold-solve-cost's brief.  clock_gettime(CLOCK_MONOTONIC_RAW,...)
     * per the fork's existing convention (clock() is CPU time summed across
     * threads and reads backwards once a phase is pooled). */
    struct timespec sT0, sT1, tT0, tT1;
    if (parameters->gapTiming) clock_gettime(CLOCK_MONOTONIC_RAW, &sT0);
    double sptt = bushSPTT(network, bushes, parameters);
    if (parameters->gapTiming) {
        clock_gettime(CLOCK_MONOTONIC_RAW, &sT1);
        parameters->gapSPTTTime = (double)(sT1.tv_sec - sT0.tv_sec)
            + (sT1.tv_nsec - sT0.tv_nsec) / 1e9;
        clock_gettime(CLOCK_MONOTONIC_RAW, &tT0);
    }
    double tstt = network->numBatches == 1 ?
                         TSTTByClass(network, parameters->classTSTT) :
                         bushTSTT(network, bushes, parameters->classTSTT);
    if (parameters->gapTiming) {
        clock_gettime(CLOCK_MONOTONIC_RAW, &tT1);
        parameters->gapTSTTTime = (double)(tT1.tv_sec - tT0.tv_sec)
            + (tT1.tv_nsec - tT0.tv_nsec) / 1e9;
    }
    displayMessage(DEBUG, "Current relative gap:\nCurrent TSTT: %f\nShortest "
                          "path TSTT: %f\n", tstt, sptt);
    /* if (tstt < sptt) warning(LOW_NOTIFICATIONS, "Negative gap.  TSTT and "
                                "denom are %f %f\n", tstt, sptt); */
    if (sptt == 0 && tstt == 0) {
        warning(LOW_NOTIFICATIONS, "No flow or demand on bush\n");
        return 0;
    } else if(sptt == 0) {
        warning(LOW_NOTIFICATIONS, "SPTT is zero\n");
    }
    return (tstt / sptt - 1);
}

double bushEntropy(network_type *network, bushes_type *bushes,
                   algorithmBParameters_type *parameters) {
    int ij, r;
    double entropy = 0.0;
    for (r = 0; r < network->batchSize; r++) {
        if (outOfOrigins(network, r) == TRUE) break;
        /* IVES FORK: an empty bush adds no term (no flow reaches
         * minLinkFlow); inactive origins have none (IVES-FORK.md 18) */
        if (network->isActive[r] == FALSE) continue;
        calculateBushFlows(r, network, bushes);
        for (ij = 0; ij < network->numArcs; ij++) {
            if (isInBush(r, ij, network, bushes) == TRUE && bushes->flow[ij] >= parameters->minLinkFlow && bushes->nodeFlow[network->arcs[ij].head] >= parameters->minLinkFlow) {
                entropy += bushes->flow[ij] * log(bushes->flow[ij] / bushes->nodeFlow[network->arcs[ij].head]);
            }
        }
        displayMessage(FULL_DEBUG, "Entropy for bush(%d) %f\n", r, entropy);
    }

    return -entropy;
}

double bushAEC(network_type *network, bushes_type *bushes,
             algorithmBParameters_type *parameters) {
    double sptt = bushSPTT(network, bushes, parameters);
    double tstt = TSTT(network);
    if (tstt < sptt) warning(LOW_NOTIFICATIONS, "ANegative gap.  TSTT and SPTT "
                                                "are %f %f\n", tstt, sptt);
    if (network->totalODFlow == 0) {
        warning(LOW_NOTIFICATIONS, "No flow or demand on bush\n");
        return 0;
    }
    return ((tstt - sptt) / network->totalODFlow);
}

double bushMEC(network_type *network, bushes_type *bushes,
             algorithmBParameters_type *parameters) {
    double mec = 0;
    int j, r, c, lastClass = IS_MISSING, originNode;
    for (r = 0; r < network->batchSize; r++) {
        if (outOfOrigins(network, r) == TRUE) break;
        originNode = origin2node(network, r);
        c = origin2class(network, r);
        if (c != lastClass) {
            changeFixedCosts(network, c);
        }
        if (network->isActive[r] == FALSE) continue; /* IVES FORK 18 */
        scanBushes(r, network, bushes, parameters, LONGEST_USED_PATH);
        BellmanFord_NoLabel(originNode, bushes->SPcost, network, DEQUE,
                            bushes->SPcost, bushes->bushOrder[r]);
        for (j = 0; j < network->numZones; j++) {
            mec = max(mec, bushes->LPcost[j] - bushes->SPcost[j]);
        }
    }
    return mec;
}


/*
 * createBushes -- Initialize the bushes data structure for a particular
 * network, allocating memory as needed.
 */
bushes_type *createBushes(network_type *network) {
    declareScalar(bushes_type, bushes);
    int i;

    bushes->network = network;
    bushes->LPcost = newVector(network->numNodes, double);
    bushes->SPcost = newVector(network->numNodes, double);
    bushes->flow = newVector(network->numArcs, double);
    bushes->nodeFlow = newVector(network->numNodes, double);
    /* IVES FORK: rows only for active origins; an inactive origin's pred,
     * bushOrder and merges rows are NULL, so any site that still reaches one
     * crashes in the ladder instead of reading an empty bush (IVES-FORK.md
     * 18).  With the skip off every origin is active: upstream's allocation. */
    bushes->pred = newVector(network->batchSize, int *);
    bushes->bushOrder = newVector(network->batchSize, int *);
    for (i = 0; i < network->batchSize; i++) {
        bool active = network->isActive[i];
        bushes->pred[i] = active ? newVector(network->numNodes, int) : NULL;
        bushes->bushOrder[i] = active ? newVector(network->numNodes, int)
                                      : NULL;
    }
    bushes->lastMerge = newVector(network->batchSize, int);
    bushes->numMerges = newVector(network->batchSize, int);
    bushes->merges = newVector(network->batchSize, merge_type**);
    bushes->updateBush = newVector(network->batchSize, bool);

#if PARALLELISM
    /* IVES FORK: one scratch row per pool thread, not per origin
     * (IVES-FORK.md 16).  At Washington DC scale the [origin] rows were
     * ~3.6 MB per origin per class -- more than the bushes themselves. */
    bushes->numScratchRows = thpool_num_threads(thpool);
    bushes->LPcost_par = newMatrix(bushes->numScratchRows, network->numNodes,
                                   double);
    bushes->SPcost_par = newMatrix(bushes->numScratchRows, network->numNodes,
                                   double);
    bushes->flow_par = newMatrix(bushes->numScratchRows, network->numArcs,
                                 double);
    bushes->nodeFlow_par = newMatrix(bushes->numScratchRows, network->numNodes,
                                     double);
#endif
    for (i = 0; i < network->batchSize; i++) {
       bushes->numMerges[i] = 0;
       bushes->lastMerge[i] = 0;
       bushes->merges[i] = network->isActive[i] ? newVector(1, merge_type*)
                                                : NULL; /* IVES FORK 18 */
       bushes->updateBush[i] = TRUE;
    }
    return bushes;
}

/*
 * deleteBushes -- Cleans up when done, deallocating memory associated with
 * bushes.
 */
void deleteBushes(network_type *network, bushes_type *bushes) {
    int i, m;

    deleteVector(bushes->LPcost);
    deleteVector(bushes->SPcost);
    deleteVector(bushes->flow);
    deleteVector(bushes->nodeFlow);
    deleteMatrix(bushes->pred, network->batchSize);
    deleteMatrix(bushes->bushOrder, network->batchSize);
    deleteVector(bushes->lastMerge);
    for (i = 0; i < network->batchSize; i++) {
        /* IVES FORK: an inactive origin's row is NULL with numMerges 0, and
         * free(NULL) (killMatrix, deleteVector) is a no-op (IVES-FORK.md 18) */
        for (m = 0; m < bushes->numMerges[i]; m++) {
            deleteMerge(bushes->merges[i][m]);
        }
        deleteVector(bushes->merges[i]);
    }
    deleteVector(bushes->numMerges);
    deleteVector(bushes->merges);
    deleteVector(bushes->updateBush);
#if PARALLELISM
    deleteMatrix(bushes->LPcost_par, bushes->numScratchRows);
    deleteMatrix(bushes->SPcost_par, bushes->numScratchRows);
    deleteMatrix(bushes->flow_par, bushes->numScratchRows);
    deleteMatrix(bushes->nodeFlow_par, bushes->numScratchRows);
#endif
    deleteScalar(bushes);
}


/*
 * IVES FORK: initializeMissingBushes -- a warm start's cold build for the
 * active origins its bush file lacked (loaded[origin] == FALSE; IVES-FORK.md
 * 18): typically an origin that had no demand when the file was written.
 * The same construction as initializeBushesB -- the free-flow shortest-path
 * tree under the origin's own class's costs, pooled where initializeBushesB
 * pools -- but switching class costs only for classes with a bush to build,
 * so origins read from the file are untouched.  Runs before
 * initializeAlgorithmB's loading loop, where every active origin's flows are
 * then loaded in ascending order.
 */
static void initializeMissingBushes(network_type *network, bushes_type *bushes,
                                    algorithmBParameters_type *parameters,
                                    const bool *loaded) {
    int c, origin, lastClass = IS_MISSING, nBuilt = 0;
    bool pooled = FALSE;
#ifdef PARALLELISM
    pooled = parameters->serialBushInit == FALSE
             && parameters->createInitialBush == &initialBushShortestPath
             && parameters->topologicalOrder == &genericTopologicalOrder;
    struct thread_args *args = newVector(network->batchSize,
                                         struct thread_args);
    coldSPReset(); /* IVES FORK 21 */
#endif
    for (origin = 0; origin < network->batchSize; origin++) {
        if (outOfOrigins(network, origin) == TRUE) break;
        if (network->isActive[origin] == FALSE || loaded[origin] == TRUE)
            continue;
        c = origin2class(network, origin);
        if (c != lastClass) {
#ifdef PARALLELISM
            thpool_wait(thpool); /* drain, then switch (IVES-FORK.md 14) */
#endif
            changeFixedCosts(network, c);
            lastClass = c;
        }
        nBuilt++;
#ifdef PARALLELISM
        if (pooled == TRUE) {
            args[origin].id = origin;
            args[origin].network = network;
            args[origin].bushes = bushes;
            args[origin].parameters = parameters;
            args[origin].update_flows_ret = FALSE;
            thpool_add_work(thpool, (void (*)(void *)) initBushPool,
                            (void *) &args[origin]);
            continue;
        }
#endif
        parameters->createInitialBush(origin, network, bushes, parameters);
        calculateBushFlows(origin, network, bushes);
    }
#ifdef PARALLELISM
    thpool_wait(thpool);
    deleteVector(args);
#endif
    displayMessage(LOW_NOTIFICATIONS, "Warm start: built %d bushes cold "
                   "(%s; origins not in the bush file)\n", nBuilt,
                   pooled == TRUE ? "pooled" : "serial");
#ifdef PARALLELISM
    if (pooled == TRUE) coldSPReport();
#endif
}

/*
 * initializeBushesB -- set up initial bushes at the beginning of the algorithm
 * (as distinct from createBushes, which merely allocates memory).  This
 * involves the following steps:
    1. Zero out flow on all links, set travel times to free-flow
    2. Cycle through bushes, call getInitialBush.
    3. Calculate bush link flows with a downward pass
    4. Increase global link flows based on the bush
    5. Optionally recalculate travel times, depending on parameters -- doing so
       produces a more accurate initial solution, at the cost of some more BPR
       function evaluations.  This is controlled by setting calculateCost to
       point to a different function.
    6. At end, update derivatives.
*/
void initializeBushesB(network_type *network, bushes_type *bushes,
                       algorithmBParameters_type *parameters) {
    int c, origin, lastClass = IS_MISSING;

#ifdef PARALLELISM
    /* IVES FORK: pooled initial-bush construction.
     *
     * The loop below is a serial per-origin shortest-path tree build, while the
     * update phase it feeds is fully pooled.  On a Washington DC network (1,814
     * origins, ~85k nodes, ~195k arcs) it was measured at 14.8 minutes -- paid
     * once per cold start, i.e. once per scenario entry and after every
     * topology-changing mutation.  Each origin's work is independent once the
     * shared SPcost scratch is replaced by a SPcost_par row (per worker since
     * IVES-FORK.md 16; see
     * initialBushShortestPath_par), so dispatch it through the existing pool in
     * the same shape updateBatchBushes uses.
     *
     * The fast path is taken only where it is provably the same computation:
     *
     *  - the changeFixedCosts sequencing the serial loop performs is kept:
     *    origins are class-ordered, and the dispatcher drains the pool before
     *    each class switch, so every tree is built under its own class's
     *    costs.  With one class this is the single call at origin 0 the
     *    serial loop makes too, because lastClass starts at IS_MISSING.
     *    (IVES-FORK.md 15; this path was single-class only before.)
     *  - the two function pointers are the stock implementations, which are the
     *    ones audited for per-origin independence.  A future createInitialBush
     *    or topologicalOrder gets the serial loop until someone checks it.
     *
     * Anything else falls through to the untouched loop.  Serial builds never
     * see this block.
     */
    if (parameters->serialBushInit == FALSE
            && parameters->createInitialBush == &initialBushShortestPath
            && parameters->topologicalOrder == &genericTopologicalOrder) {
        struct thread_args *args =
            newVector(network->batchSize, struct thread_args);
        int nQueued = 0;
        coldSPReset(); /* IVES FORK 21 */
        for (origin = 0; origin < network->batchSize; origin++) {
            if (outOfOrigins(network, origin) == TRUE) break;
            c = origin2class(network, origin);
            if (c != lastClass) { /* IVES FORK: drain, then switch */
                thpool_wait(thpool);
                changeFixedCosts(network, c);
                lastClass = c;
            }
            /* IVES FORK: no bush for an inactive origin, only its class's
             * switch (IVES-FORK.md 18) */
            if (network->isActive[origin] == FALSE) continue;
            args[origin].id = origin;
            args[origin].network = network;
            args[origin].bushes = bushes;
            args[origin].parameters = parameters;
            args[origin].update_flows_ret = FALSE;
            thpool_add_work(thpool, (void (*)(void *)) initBushPool,
                            (void *) &args[origin]);
            nQueued++;
        }
        thpool_wait(thpool);
        deleteVector(args);
        /* prove-it-fired line: absent from a log means the serial loop ran */
        displayMessage(LOW_NOTIFICATIONS,
                       "Parallel bush init engaged (%d origins)\n", nQueued);
        coldSPReport();
        return;
    }
#endif

    for (origin = 0; origin < network->batchSize; origin++) {
        if (outOfOrigins(network, origin) == TRUE) break;
        c = origin2class(network, origin);
        if (c != lastClass) {
            changeFixedCosts(network, c);
        }
        lastClass = c;
        if (network->isActive[origin] == FALSE) continue; /* IVES FORK 18 */
        /* createInitialBush also sets preds, bushOrder */
        parameters->createInitialBush(origin, network, bushes, parameters);
        calculateBushFlows(origin, network, bushes);
    }

}

/*
 * scanBushes -- simultaneously find shortest and longest paths for a given
 * bush.  If the longestUsed argument is TRUE, the longest path search will
 * restrict attention to longest *used* paths.  If FALSE, longest bush paths
 * will be calculated regardless of whether there is flow on them.
*/
void scanBushes(int origin, network_type *network, bushes_type *bushes,
                algorithmBParameters_type *parameters, scan_type LPrule) {
    int h, i, hi, m, curnode, curarc;
    double tempcost;
    merge_type *merge;

    for (i = 0; i < network->numNodes; i++) {
        bushes->LPcost[i] = -INFINITY;
        bushes->SPcost[i] = INFINITY;
    }

    /* Ensure costs are up to date */
    if (parameters->linkShiftB != &exactCostUpdate) updateAllCosts(network);

    bushes->SPcost[origin2node(network, origin)] = 0;
    bushes->LPcost[origin2node(network, origin)] = 0;
    for (curnode = 1; curnode < network->numNodes; curnode++) {
        i = bushes->bushOrder[origin][curnode];
        /* Iterate over incoming links */
        if (isMergeNode(origin, i, bushes) == TRUE) {
            m = pred2merge(bushes->pred[origin][i]);
            merge = bushes->merges[origin][m];
            /* Find shortest incoming link */
            for (curarc = 0; curarc < merge->numApproaches; curarc++) {
                hi = merge->approach[curarc];
                h = network->arcs[hi].tail;
                tempcost = bushes->SPcost[h] + network->arcs[hi].cost;
                if (tempcost < bushes->SPcost[i]) {
                    bushes->SPcost[i] = tempcost;
                    merge->SPlink = curarc;
                }
            }
            /* Find longest (need to separate out depending on LPrule) */
            if (LPrule == NO_LONGEST_PATH) continue;
            for (curarc = 0; curarc < merge->numApproaches; curarc++) {
                hi = merge->approach[curarc];
                h = network->arcs[hi].tail;
                tempcost = bushes->LPcost[h] + network->arcs[hi].cost;     
                if (tempcost > bushes->LPcost[i]
                  && (LPrule == LONGEST_BUSH_PATH
                    || (LPrule == LONGEST_USED_PATH
                      && merge->approachFlow[curarc] > parameters->minLinkFlow)
                    || (LPrule == LONGEST_USED_OR_SP
                      &&(merge->approachFlow[curarc] > parameters->minLinkFlow
                      || merge->SPlink == curarc)))) {
                    
                    bushes->LPcost[i] = tempcost;
                    merge->LPlink = curarc;
                }
            }
        } else { /* Only one incoming bush link, not much to do */
            hi = bushes->pred[origin][i];
            h = network->arcs[hi].tail;
            bushes->LPcost[i] = bushes->LPcost[h] + network->arcs[hi].cost;
            bushes->SPcost[i] = bushes->SPcost[h] + network->arcs[hi].cost;
        }
    }


}

/*
 * updateBushB -- updates the topology of a bush: deleting unused links, and
 * adding links which can serve as shortcuts.  Follows Nie (2009) for how this
 * is done, first checking a stronger criterion for adding bush links, then as
 * a fallback checking a weaker one.
 *
 * New links are marked using the NEW_LINK constant, for use in
 * reconstructMerges (the function which rebuilds the merge data structures
 * after bush updating.)
 */
void updateBushB(int origin, network_type *network, bushes_type *bushes,
                 algorithmBParameters_type *parameters) {
    int ij, i, j, newArcs = 0;

    diagResetNewArcs(); /* IVES F1 DIAGNOSTIC */

    /* First update labels... ignoring longest unused paths since those will be
     * removed in the next step. */
    scanBushes(origin, network, bushes, parameters, parameters->updateBushScanType);
    calculateBushFlows(origin, network, bushes);
  
    /* Make a first pass... */
    for (ij = 0; ij < network->numArcs; ij++) {
        /* Mark links with near-zero contribution for removal by setting to
         * exactly zero */
        if (bushes->flow[ij] < parameters->minLinkFlow) {
            if (isInBush(origin, ij, network, bushes) == TRUE)
            bushes->flow[ij] = 0;
        }
        if (bushes->flow[ij] > 0) continue; /* Link is already in the bush, no
                                               need to add it again */
        /* See if the link provides a shortcut using the strict criterion */
        i = network->arcs[ij].tail;
        j = network->arcs[ij].head;
        if (bushes->LPcost[i] == -INFINITY && bushes->LPcost[j] > -INFINITY)
            continue; /* No path to extend */
        if (bushes->SPcost[i] + network->arcs[ij].cost < bushes->SPcost[j]
            && bushes->LPcost[i] < bushes->LPcost[j]
            && (network->arcs[ij].tail == origin2node(network, origin)
                || network->arcs[ij].tail >= network->firstThroughNode)) 
        {
            bushes->flow[ij] = NEW_LINK;
            diagRecordNewArc(ij, 1); /* IVES F1 DIAGNOSTIC */
            newArcs++;
        /* Never delete shortest path tree... should be OK with floating point
         * comparison since this is how SPcost is calculated */
        } else if (bushes->SPcost[i]+network->arcs[ij].cost==bushes->SPcost[j] 
                   && bushes->flow[ij] == 0
                   && isInBush(origin, ij, network, bushes) == TRUE) {
            bushes->flow[ij] = NEW_LINK;
            diagRecordNewArc(ij, 2); /* IVES F1 DIAGNOSTIC */
        }
    }
   
    /* If strict criterion fails, try a looser one.  IVES FORK: gated on its
     * own parameter, not on updateBushScanType == LONGEST_BUSH_PATH as
     * upstream has it -- that coupling hard-stalls SiouxFalls now that the
     * full-LP scan is the default (IVES-FORK.md section 10). */
    if (newArcs == 0 && parameters->useLooseCriterion == TRUE) {
        for (ij = 0; ij < network->numArcs; ij++) {
            i = network->arcs[ij].tail;
            j = network->arcs[ij].head;
            if (bushes->LPcost[i]==-INFINITY && bushes->LPcost[j]>-INFINITY)
                continue; /* No path to extend */
            if (bushes->flow[ij] == 0 && bushes->LPcost[i] < bushes->LPcost[j]
                && (network->arcs[ij].tail == origin2node(network, origin)
                    || network->arcs[ij].tail >= network->firstThroughNode))
            {
                bushes->flow[ij] = NEW_LINK;
                diagRecordNewArc(ij, 3); /* IVES FORK cycle diagnostics */
            }
        }
    }

    /* IVES FORK test hook, off by default -- see diagInjectTwoCycle */
    if (parameters->selftestInjectCycle == TRUE)
        diagInjectTwoCycle(origin, network, bushes);

   /* Finally update bush data structures: delete/add merges, find a new
    * topological order, rectify approach proportions */
    reconstructMerges(origin, network, bushes);
    parameters->topologicalOrder(origin, network, bushes, parameters);
}

/*
 * reconstructMerges -- update the merge data structures after a bush is
 * updated by adding and removing links.  In particular, for each node we do
 * the following...
 * 
 * 1. Normalize approach proportions for incoming links -- if there are zero
 *    such links for a non-origin, throw an error.
 * 2. Set pred if there is just one incoming link, otherwise create a merge.
 * 
 * Stores merges in a linked list at first, so they can be created in one pass.
 * Then transfer into an array for fast indexing.
 */
void reconstructMerges(int origin, network_type *network, bushes_type *bushes){
    int i, hi, lastApproach, m, arc, numApproaches;
    arcListElt *curArc;
    merge_type *merge;
    mergeDLL *mergeList = createMergeDLL();
    mergeDLLelt *curMerge;

   
    /* Create necessary merges */
    for (i = 0; i < network->numNodes; i++) {
        if (i == origin2node(network, origin)) continue;
        numApproaches = 0;
        for (curArc = network->nodes[i].reverseStar.head; curArc != NULL;
                curArc = curArc->next) {
            hi = ptr2arc(network, curArc->arc);
            if (bushes->flow[hi] > 0 || bushes->flow[hi] == NEW_LINK) {
                numApproaches++;
                lastApproach = hi;
            }
        }
      
        if (numApproaches == 0)
            fatalError("Cannot have non-origin node %d in bush %d without "
                       "incoming contributing links", i, origin);
        if (numApproaches == 1) { /* No merge */
            bushes->pred[origin][i] = lastApproach;
            if (bushes->flow[lastApproach] == NEW_LINK) bushes->flow[lastApproach] = 0;
        } else { /* Must create a merge */
            merge = createMerge(numApproaches);
            arc = 0;
            for (curArc = network->nodes[i].reverseStar.head; curArc != NULL;
                 curArc = curArc->next) {
                hi = ptr2arc(network, curArc->arc);
                if (bushes->flow[hi] > 0 || bushes->flow[hi] == NEW_LINK) {
                    if (bushes->flow[hi] == NEW_LINK) bushes->flow[hi] = 0;
                    merge->approach[arc] = hi;
                    merge->approachFlow[arc] = bushes->flow[hi];
                    arc++;               
                }
            }
            insertMergeDLL(mergeList, merge, i, mergeList->tail);
        }
    }

    /* Now transfer to array, deleting old merges and replacing with new ones*/
    for (m = 0; m < bushes->numMerges[origin]; m++) {
        deleteMerge(bushes->merges[origin][m]);
    }
    deleteVector(bushes->merges[origin]);
    bushes->numMerges[origin] = mergeList->size;
    bushes->merges[origin] = newVector(mergeList->size, merge_type *);
    m = 0;
    for (curMerge = mergeList->head; curMerge != NULL;
         curMerge = curMerge->next) {
        bushes->merges[origin][m] = curMerge->merge;
        bushes->pred[origin][curMerge->node] = merge2pred(m);
        m++;
    }

    deleteMergeDLL(mergeList);
}

/* 
 * findDivergenceNodes -- For a particular bush, find a divergence node
 * corresponding to every merge node.  For AlgorithmB, this means tracing the
 * longest and shortest path trees backward until they intersect.  Setting this
 * node once after bushes are created saves time during flow shifts.
 */
void findDivergenceNodes(int origin, network_type *network,
                         bushes_type *bushes) {
    int i, m, n, SPnode, LPnode, diverge;
    bool found_diverge;
    merge_type *merge;
    declareVector(int, mark, network->numNodes);

    for (i = 0; i < network->numNodes; i++) mark[i] = NO_PATH_EXISTS;

    for (m = 0; m < bushes->numMerges[origin]; m++) {
        i = network->arcs[bushes->merges[origin][m]->approach[0]].head;
        found_diverge = FALSE;
        SPnode = i;
        LPnode = i;
        /* Sometimes there is no longest used path to a node (zero demand),
         * nothing to do. */
        if (bushes->merges[origin][m]->LPlink == NO_PATH_EXISTS) {
            bushes->merges[origin][m]->divergenceNode = NO_PATH_EXISTS;
            continue;
        }
        while (found_diverge == FALSE) {
            if (SPnode != origin2node(network, origin)) {
                if (isMergeNode(origin, SPnode, bushes) == FALSE) {
                    SPnode = network->arcs[bushes->pred[origin][SPnode]].tail;
                } else {
                    n = pred2merge(bushes->pred[origin][SPnode]);
                    merge = bushes->merges[origin][n];
                    SPnode=network->arcs[merge->approach[merge->SPlink]].tail;
                }
                if (mark[SPnode] == i) {
                    diverge = SPnode;
                    found_diverge = TRUE;
                }
                mark[SPnode] = i;
            }
            if (LPnode != origin2node(network, origin)) {
                if (isMergeNode(origin, LPnode, bushes) == FALSE) {
                    LPnode = network->arcs[bushes->pred[origin][LPnode]].tail;
                } else {
                    n = pred2merge(bushes->pred[origin][LPnode]);
                    merge = bushes->merges[origin][n];               
                    LPnode=network->arcs[merge->approach[merge->LPlink]].tail;
                }
                if (mark[LPnode] == i) {
                    diverge = LPnode;
                    found_diverge = TRUE;
                }
                mark[LPnode] = i;
            }
        }
        bushes->merges[origin][m]->divergenceNode = diverge;
    }

    deleteVector(mark);
}


/*
 * updateFlowsB -- shift flows on a bush to move closer to equilibrium.
 * This function is fairly short, as it mainly just manages a few other
 * functions that do the actual work.
 * - calculateBushFlows gives current flows (remember, these are not stored
 *   persistently).
 * - rescanAndCheck both updates longtest/shortest path labels, but also checks
 *   whether these are different enough to actually do anything -- depending
 *   on parameters we can skip bushes which are closer to equilibrium, to 
 *   spend more time on bushes further away.
 * - updateFlowPass then does the actual flow shifting, inside of a loop in
 *   case we want to do multiple shifts per origin.
 */
bool updateFlowsB(int origin, network_type *network, bushes_type *bushes,
                  algorithmBParameters_type *parameters) {
    int i;
 
    /* Recompute bush flows for this origin */
    calculateBushFlows(origin, network, bushes);

    /* Update longest/shortest paths, check whether there is work to do */
    if (rescanAndCheck(origin, network, bushes, parameters) == FALSE) {
        bushes->updateBush[origin] = FALSE;
        return FALSE;
    }

    /* Now do (possibly multiple) shifts per origin */
    for (i = 0; i < parameters->shiftReps; i++) {
        updateFlowPass(origin, network, bushes, parameters);
        parameters->numFlowShifts++;
        /* Uncomment next line for extra validation checking */
        /* checkFlows(network, bushes); */
        if (parameters->rescanAfterShift == TRUE
                && i + 1 < parameters->shiftReps) {
            if (rescanAndCheck(origin, network, bushes, parameters) == FALSE)
                return TRUE;
        }
    }
    
    return TRUE;
}

/*
 * rescanAndCheck -- calls functions updating the longest/shortest path labels
 * on the bush, aint with divergence nodes; and then checks whether the bush
 * is close enough to equilibrium to skip for now (in which case the function
 * returns FALSE).  If we need to shift flows, it returns TRUE.
 */
bool rescanAndCheck(int origin, network_type *network, bushes_type *bushes,
                    algorithmBParameters_type *parameters) {
    int i, j, ij;
    double maxgap = 0;
    double bushSPTT = 0, bushExcess = 0;

    scanBushes(origin, network, bushes, parameters, LONGEST_USED_PATH);
    findDivergenceNodes(origin, network, bushes);
    for (i = 0; i < network->numZones; i++) {
        bushSPTT += network->demand[origin][i] * bushes->SPcost[i];
        maxgap = max(maxgap, fabs(bushes->LPcost[i] -bushes->SPcost[i]));
    }
    for (; i < network->numNodes; i++) {
        maxgap = max(maxgap, fabs(bushes->LPcost[i] -bushes->SPcost[i]));
    }
    for (ij = 0; ij < network->numArcs; ij++) {
        i = network->arcs[ij].tail;
        j = network->arcs[ij].head;
        bushExcess += bushes->flow[ij] * (network->arcs[ij].cost +
                        bushes->SPcost[i] - bushes->SPcost[j]);
    }
    //displayMessage(DEBUG, "Scanning %d, gap is %f\n", origin, 
    //                bushExcess / bushSPTT);
    //displayMessage(DEBUG, "Max gap, threshold, threshold AEC: %f %f %f\n",
    //                maxgap, parameters->thresholdGap, parameters->thresholdAEC);
    if (maxgap < parameters->thresholdGap) return FALSE;
    if (bushExcess / bushSPTT < parameters->thresholdAEC) return FALSE;

    return TRUE;
}

/*
 * updateFlowPass -- does the actual work of shifting flows from longest to
 * shortest paths, through a pass in descending topological order. 
 */
void updateFlowPass(int origin, network_type *network, bushes_type *bushes,
                    algorithmBParameters_type *parameters) {
    int i, j, k, m, node;
    merge_type *merge;

    /* Initialize node flows with OD matrix */
    for (i = 0; i < network->numZones; i++)
        bushes->nodeFlow[i] = network->demand[origin][i];

    for (; i < network->numNodes; i++) bushes->nodeFlow[i] = 0;

    /* Descending pass for flow shifts */
    for (node = network->numNodes - 1; node > 0; node--) {
        j = bushes->bushOrder[origin][node];
        if (isMergeNode(origin, j, bushes) == FALSE) { /* Nothing to do */
            pushBackFlowSimple(j, origin, network, bushes);
        } else {
            m = pred2merge(bushes->pred[origin][j]);
            merge = bushes->merges[origin][m];
            if (merge->LPlink == merge->SPlink
                || (fabs(bushes->LPcost[j] - bushes->SPcost[j])
                        < parameters->minCostDifference)
                || bushes->nodeFlow[j] < parameters->minLinkFlowShift
                || merge->LPlink == NO_PATH_EXISTS)
            { /* Also nothing to do */
                pushBackFlowMerge(merge, network, bushes);
            } else {
                for (k = 0; k < parameters->numNewtonShifts; k++) {
                    newtonFlowShift(j,merge,origin,network,bushes,parameters);
                }
            }
        }
    }
}

/* 
 * calculateBushFlows -- a key feature of this implementation is that bush
 * flows are not persistently stored, but generated as needed.  This saves
 * memory at the expense of a little extra computation.  calculateBushFlows
 * does this by making a pass in descending topological order, loading flows
 * from the OD matrix, and splitting flows as needed.
 */
void calculateBushFlows(int origin,network_type *network,bushes_type *bushes) {
    int i, j, ij, m, node;
    merge_type *merge;

    /* Initialize node flows with OD matrix */
    for (i = 0; i < network->numZones; i++)
        bushes->nodeFlow[i] = network->demand[origin][i];
    for (; i < network->numNodes; i++)
        bushes->nodeFlow[i] = 0;
    for (ij = 0; ij < network->numArcs; ij++)
        bushes->flow[ij] = 0;

    /* Descending pass for flow calculations  */
    for (node = network->numNodes - 1; node > 0; node--) {
        j = bushes->bushOrder[origin][node];
        if (isMergeNode(origin, j, bushes) == FALSE) { /* Nothing to do */
            pushBackFlowSimple(j, origin, network, bushes);
        } else {
            m = pred2merge(bushes->pred[origin][j]);
            merge = bushes->merges[origin][m];
            pushBackFlowMerge(merge, network, bushes);
        }
    }

}

/*
 * pushBackFlowSimple -- the easy way to "split" flow.  For a non-merge node,
 * just push flow onto the predecessor.
 */
void pushBackFlowSimple(int j, int origin, network_type *network,
                        bushes_type *bushes) {
    int i, ij;

    ij = bushes->pred[origin][j];
    i = network->arcs[ij].tail;
    bushes->flow[ij] = bushes->nodeFlow[j];
    bushes->nodeFlow[i] += bushes->nodeFlow[j];
}

/*
 * pushBackFlowMerge -- the harder way to split flow, when there are multiple
 * approaches to a merge node.
 */
void pushBackFlowMerge(merge_type *merge, network_type *network,
                       bushes_type *bushes) {
    int i, ij, arc;
    double flow;

    for (arc = 0; arc < merge->numApproaches; arc++) {
        ij = merge->approach[arc];
        i = network->arcs[ij].tail;
        flow = merge->approachFlow[arc];
        bushes->flow[ij] = flow;
        bushes->nodeFlow[i] += flow;
    }
}

/*
 * rectifyMerge -- to guard against numerical errors at a particular merge
 * node, recalculates the approach proportions.  In the degenerate case of zero
 * node flow, push everything onto the shortest path. 
 */
void rectifyMerge(int j, merge_type *merge, bushes_type *bushes) {
    int arc;
    double totalFlow = 0;

    for (arc = 0; arc < merge->numApproaches; arc++) {
        totalFlow += merge->approachFlow[arc];
    }

    if (totalFlow > 0) {
        for (arc = 0; arc < merge->numApproaches; arc++) {
            merge->approachFlow[arc] *= bushes->nodeFlow[j] / totalFlow;
        }
    } else {
        for (arc = 0; arc < merge->numApproaches; arc++) {
            merge->approachFlow[arc] = 0;
        }
        merge->approachFlow[merge->SPlink] = bushes->nodeFlow[j];
    }

}

/* 
 * rectifyBushFlows -- identical to calculateBushFlows but rectifying each
 * merge along the way.  Especially useful when warm-starting or initializing
 * one class with another's OD matrix... it will keep the same proportions
 * but with new demand.
 */
void rectifyBushFlows(int origin, network_type *network,bushes_type *bushes) {
    rectifyBushFlowsInto(origin, network, bushes, bushes->flow,
                         bushes->nodeFlow);
}

/*
 * IVES FORK: rectifyBushFlowsInto -- rectifyBushFlows with the arc and node
 * flow rows passed in, so the pooled initial loading (initializeAlgorithmB,
 * IVES-FORK.md 20) can rectify several origins at once, each into its own
 * row.  It is the only implementation: rectifyBushFlows above calls it with
 * the serial scratch.  The body is upstream's, with rectifyMerge,
 * pushBackFlowSimple and pushBackFlowMerge written out against the explicit
 * rows -- the same operations in the same order, so the same bits.  It
 * writes only flow[], nodeFlow[] and this origin's merges' approachFlow.
 */
void rectifyBushFlowsInto(int origin, network_type *network,
                          bushes_type *bushes, double *flow,
                          double *nodeFlow) {
    int i, j, ij, m, node, arc;
    double totalFlow, f;
    merge_type *merge;

    /* Initialize node flows with OD matrix */
    for (i = 0; i < network->numZones; i++)
        nodeFlow[i] = network->demand[origin][i];
    for (; i < network->numNodes; i++)
        nodeFlow[i] = 0;
    for (ij = 0; ij < network->numArcs; ij++)
        flow[ij] = 0;

    /* Descending pass for flow calculations  */
    for (node = network->numNodes - 1; node > 0; node--) {
        j = bushes->bushOrder[origin][node];
        if (isMergeNode(origin, j, bushes) == FALSE) {
            /* pushBackFlowSimple */
            ij = bushes->pred[origin][j];
            i = network->arcs[ij].tail;
            flow[ij] = nodeFlow[j];
            nodeFlow[i] += nodeFlow[j];
        } else {
            m = pred2merge(bushes->pred[origin][j]);
            merge = bushes->merges[origin][m];
            /* rectifyMerge */
            totalFlow = 0;
            for (arc = 0; arc < merge->numApproaches; arc++) {
                totalFlow += merge->approachFlow[arc];
            }
            if (totalFlow > 0) {
                for (arc = 0; arc < merge->numApproaches; arc++) {
                    merge->approachFlow[arc] *= nodeFlow[j] / totalFlow;
                }
            } else {
                for (arc = 0; arc < merge->numApproaches; arc++) {
                    merge->approachFlow[arc] = 0;
                }
                merge->approachFlow[merge->SPlink] = nodeFlow[j];
            }
            /* pushBackFlowMerge */
            for (arc = 0; arc < merge->numApproaches; arc++) {
                ij = merge->approach[arc];
                i = network->arcs[ij].tail;
                f = merge->approachFlow[arc];
                flow[ij] = f;
                nodeFlow[i] += f;
            }
        }
    }

}


/*
 * newtonFlowShift -- For a given merge node, use Newton's method to shift flow
 * from the inter segment to the shorter one.
 */
void newtonFlowShift(int j, merge_type *merge, int origin,
                     network_type *network, bushes_type *bushes,
                     algorithmBParameters_type *parameters) {
    double flow1, flow2, cost1, cost2, der1, der2, shift;
    int i, hi, m, c;
    merge_type *segmentMerge;

    c = origin2class(network, origin);

    /* Calculate information for longest path segment */
    i = j;
    cost1 = 0;
    der1 = 0;
    flow1 = merge->approachFlow[merge->LPlink];
    while (i != merge->divergenceNode) {
        if (isMergeNode(origin, i, bushes) == FALSE) {
            hi = bushes->pred[origin][i];
        } else {
            m = pred2merge(bushes->pred[origin][i]);
            segmentMerge = bushes->merges[origin][m];
            hi = segmentMerge->approach[segmentMerge->LPlink];
            flow1=min(flow1,segmentMerge->approachFlow[segmentMerge->LPlink]);
        }
        cost1 += network->arcs[hi].cost;
        der1 += network->arcs[hi].der;
        i = network->arcs[hi].tail;
    }

   /* Do same for shortest path segment */
    i = j;
    cost2 = 0;
    der2 = 0;
    flow2 = merge->approachFlow[merge->SPlink];
    while (i != merge->divergenceNode) {
        if (isMergeNode(origin, i, bushes) == FALSE) {
            hi = bushes->pred[origin][i];
        } else {
            m = pred2merge(bushes->pred[origin][i]);
            segmentMerge = bushes->merges[origin][m];
            hi = segmentMerge->approach[segmentMerge->SPlink];
            flow2=min(flow2,segmentMerge->approachFlow[segmentMerge->SPlink]);
        }
        cost2 += network->arcs[hi].cost;
        der2 += network->arcs[hi].der;
        i = network->arcs[hi].tail;      
    }

    /* Determine Newton shift, truncating if need be to ensure feasibility */
    if (der1 + der2 == 0) der1 = parameters->minDerivative;
    shift = parameters->newtonStep * (cost1 - cost2) / (der1 + der2);
    shift = min(shift, flow1);
    shift = max(shift, -flow2);

    /* Now apply shift */
    i = j;
    while (i != merge->divergenceNode) {
        if (isMergeNode(origin, i, bushes) == FALSE) {
            hi = bushes->pred[origin][i];
        } else {
            m = pred2merge(bushes->pred[origin][i]);
            segmentMerge = bushes->merges[origin][m];
            hi = segmentMerge->approach[segmentMerge->LPlink];
            segmentMerge->approachFlow[segmentMerge->LPlink] -= shift;
        }
        bushes->flow[hi] -= shift;
        network->arcs[hi].classFlow[c] -= shift;
        parameters->linkShiftB(hi, -shift, network);
        i = network->arcs[hi].tail;      
    }
    i = j;
    while (i != merge->divergenceNode) {
        if (isMergeNode(origin, i, bushes) == FALSE) {
            hi = bushes->pred[origin][i];
        } else {
            m = pred2merge(bushes->pred[origin][i]);
            segmentMerge = bushes->merges[origin][m];
            hi = segmentMerge->approach[segmentMerge->SPlink];
            segmentMerge->approachFlow[segmentMerge->SPlink] += shift;         
        }
        bushes->flow[hi] += shift;
        network->arcs[hi].classFlow[c] += shift;
        parameters->linkShiftB(hi, shift, network);
        i = network->arcs[hi].tail;      
    }
}

/*
 * checkFlows -- an error-checking routine which can be invoked to see if flow
 * conservation is properly maintained on the bushes.  In the release
 * implementation, all calls to this function are commented out.
 */
#define FLOW_TOLERANCE 1e-5
void checkFlows(network_type *network, bushes_type *bushes) {
    int r, i, ij, kl;
    arcListElt *curArc;
    double balance;
   
    declareVector(double, flowCheck, network->numArcs);
    for (ij = 0; ij < network->numArcs; ij++) {
        flowCheck[ij] = 0;
    }
   
    for (r = 0; r < network->batchSize; r++) {
        if (outOfOrigins(network, r) == TRUE) break;
        if (network->isActive[r] == FALSE) continue; /* IVES FORK 18 */
        calculateBushFlows(r, network, bushes);
        /* First check bush flow consistency */
        for (ij = 0; ij < network->numArcs; ij++) {
            flowCheck[ij] += bushes->flow[ij];
            if (bushes->flow[ij] < 0) {
                for (kl = 0; kl < network->numArcs; kl++) {            
                    displayMessage(DEBUG, "(%ld,%ld) %f\n",
                                   network->arcs[kl].tail + 1,
                                   network->arcs[kl].head + 1,
                                   bushes->flow[kl]);
                }            
                fatalError("Flow validation failed: origin %d, link (%ld,%ld)"
                           "has negative flow.", r, network->arcs[ij].tail + 1,
                           network->arcs[ij].head + 1);
            }
        }
        for (i = 0; i < network->numNodes; i++) {
            if (i == origin2node(network, r)) continue;
            balance = 0;
            for (curArc = network->nodes[i].reverseStar.head; curArc != NULL;
                    curArc = curArc->next) {
                balance += bushes->flow[ptr2arc(network, curArc->arc)];
            }
            for (curArc = network->nodes[i].forwardStar.head; curArc != NULL;
                    curArc = curArc->next) {
                balance -= bushes->flow[ptr2arc(network, curArc->arc)];
            }         
            if (i < network->numZones) balance -= network->demand[r][i];
            if (fabs(balance) > FLOW_TOLERANCE) {
                for (kl = 0; kl < network->numArcs; kl++) {            
                    displayMessage(DEBUG, "(%ld,%ld) %f\n",
                                    network->arcs[kl].tail + 1,
                                    network->arcs[kl].head + 1,
                                    bushes->flow[kl]);
                }            
                fatalError("Flow validation failed: origin %d, node %ld"
                           "violates conservation.", r, i + 1);
         
            }
        }
      
    }
   
    /* Then check overall link flow consistency */
    for (ij = 0; ij < network->numArcs; ij++) {
        if (fabs(flowCheck[ij] - network->arcs[ij].flow) > FLOW_TOLERANCE) {
            fatalError("Flow validation failed: link (%ld,%ld) has aggregate "
                       "flow %f, but %f when disaggregated.",
                       network->arcs[ij].tail + 1,
                       network->arcs[ij].head + 1,
                       network->arcs[ij].flow, flowCheck[ij]);
        }
    }
   
    deleteVector(flowCheck);
}

/*
 * printBush -- DEBUG dump of one bush.  IVES FORK: takes the scratch it prints
 * explicitly (IVES-FORK.md 16).  The parallel build's version read the
 * per-origin rows, which no longer exist; the serial build's recomputed flows
 * itself.  Callers now pass flows they have just computed for this origin --
 * from inside the origin's task, or after a serial calculateBushFlows -- and
 * the labels if they have them (NULL prints nan).  One implementation for
 * both builds.
 */
static double printBushValue(const double *v, int i) {
    return v == NULL ? NAN : v[i];
}

void printBush(int minVerbosity, int origin, network_type *network,
               bushes_type *bushes, const double *flow,
               const double *nodeFlow, const double *SPcost,
               const double *LPcost) {
    int a, i, ij, m, curnode;
    merge_type *merge;
    if (verbosity < minVerbosity) return;
    displayMessage(minVerbosity, "#%d: Printing bush information for bush %d\n",
                    origin + 1, origin + 1);
    displayMessage(minVerbosity, "#%d: %d %f %f %f [1]\n",
                   origin + 1,
                   origin + 1,
                   printBushValue(nodeFlow, origin),
                   printBushValue(SPcost, origin),
                   printBushValue(LPcost, origin));
    for (curnode = 1; curnode < network->numNodes; curnode++) {
        i = bushes->bushOrder[origin][curnode];
        displayMessage(minVerbosity, "#%d: Node %d %f %f %f [%d]\n", 
                       origin + 1,
                       i + 1,
                       printBushValue(nodeFlow, i),
                       printBushValue(SPcost, i),
                       printBushValue(LPcost, i),
                       curnode + 1);
        if (isMergeNode(origin, i, bushes) == TRUE) {
            m = pred2merge(bushes->pred[origin][i]);
            merge = bushes->merges[origin][m];
            for (a = 0; a < merge->numApproaches; a++) {
                ij = merge->approach[a];
                displayMessage(minVerbosity, "#%d: (%d,%d) %f %f %c%c\n",
                               origin + 1,
                               network->arcs[ij].tail + 1,
                               network->arcs[ij].head + 1,
                               printBushValue(flow, ij),
                               network->arcs[ij].cost,
                               a == merge->SPlink ? 'S' : ' ',
                               a == merge->LPlink ? 'L' : ' ');
            }
        } else {
            ij = bushes->pred[origin][i];
            displayMessage(minVerbosity, "#%d: (%d,%d) %f %f\n",
                           origin + 1,
                           network->arcs[ij].tail + 1,
                           network->arcs[ij].head + 1,
                           printBushValue(flow, ij),
                           network->arcs[ij].cost);
        }
    }
}

/*
 * exactCostUpdate -- The most precise way to update the cost on a link after
 * changing its flow, by explicitly recomputing the BPR function and its
 * derivative.
 */
void exactCostUpdate(int ij, double shift, network_type *network) {
    network->arcs[ij].flow += shift;
    network->arcs[ij].cost=network->arcs[ij].calculateCost(&network->arcs[ij]);
    network->arcs[ij].der = network->arcs[ij].calculateDer(&network->arcs[ij]);
}

/*
 * linearCostUpdate -- A faster way to approximately update costs, using a
 * linear approximation to the BPR function (and keeping the derivative
 * unchanged.)
 */
void linearCostUpdate(int ij, double shift, network_type *network) {
    network->arcs[ij].flow += shift;
    network->arcs[ij].cost += shift * network->arcs[ij].der;
}

/*
 * noCostUpdate -- The laziest way to "update" costs -- do nothing except shift
 * the flow.  Be careful to update the cost explicitly somewhere else.
 */
void noCostUpdate(int ij, double shift, network_type *network) {
    network->arcs[ij].flow += shift;
}

/************************
 ** MERGE LINKED LISTS **
 ************************/

merge_type *createMerge(int numApproaches) {
    declareScalar(merge_type, merge);
    merge->numApproaches = numApproaches;
    merge->approach = newVector(numApproaches, int);
    merge->approachFlow = newVector(numApproaches, double);
    merge->LPlink = NO_PATH_EXISTS;
    merge->SPlink = NO_PATH_EXISTS;
    merge->divergenceNode = NO_PATH_EXISTS;
    return merge;
}

void deleteMerge(merge_type *merge) {
    deleteVector(merge->approach);
    deleteVector(merge->approachFlow);
    deleteScalar(merge);
}

void displayMerge(int minVerbosity, merge_type *merge, network_type *network) {
    int a;
   
    if (verbosity < minVerbosity) return;
   
    displayMessage(minVerbosity, "Merge with %d approaches: \n",
                   merge->numApproaches);
    for (a = 0; a < merge->numApproaches; a++) {
        displayMessage(minVerbosity, "(%ld,%ld) %f %s %s\n",
                        network->arcs[merge->approach[a]].tail,
                        network->arcs[merge->approach[a]].head,
                        merge->approachFlow[a],
                        merge->SPlink == a ? "SP" : "  ",
                        merge->LPlink == a ? "LP" : "  ");
        }
    displayMessage(minVerbosity,"Divergence node: %d\n",merge->divergenceNode);
}

mergeDLL *createMergeDLL() {
    declareScalar(mergeDLL, newdll);
    newdll->head = NULL;
    newdll->tail = NULL;
    newdll->size = 0;
    return newdll;
}

mergeDLLelt *insertMergeDLL(mergeDLL *list, merge_type *merge, int i,
                            mergeDLLelt *after) {
    declareScalar(mergeDLLelt, newNode);
    newNode->merge = merge;
    newNode->node = i;
    if (after != NULL) {
        newNode->prev = after;
        newNode->next = after->next;
        if (list->tail != after)
            newNode->next->prev = newNode;
        else
            list->tail = newNode;
        after->next = newNode;
    } else {
        newNode->prev = NULL;
        newNode->next = list->head;
        if (list->tail != after)
            newNode->next->prev = newNode;
        else
            list->tail = newNode;
        list->head = newNode;
    }
    list->size++;
    return newNode;
}

void deleteMergeDLL(mergeDLL *list) {
    while (list->head != NULL)
        deleteMergeDLLelt(list, list->tail);
    killScalar(list);
}

void deleteMergeDLLelt(mergeDLL *list, mergeDLLelt *elt) {
    if (list->tail != elt) {
        if (list->head != elt)
            elt->prev->next = elt->next;
        else
            list->head = elt->next;
        elt->next->prev = elt->prev;
    } else {
        list->tail = elt->prev;
        if (list->head != elt)
            elt->prev->next = elt->next;
        else
            list->head = elt->next;
    }
    list->size--;
    killScalar(elt);
}

void displayMergeDLL(int minVerbosity, mergeDLL *list) {
    mergeDLLelt *curnode = list->head;
    displayMessage(minVerbosity,"Start of the list: %p\n", (void *)list->head);
    while (curnode != NULL) {
        displayMessage(minVerbosity, "%p %d %p %p\n", (void *)curnode,
                curnode->node, (void *)curnode->prev, (void *)curnode->next);
        curnode = (*curnode).next;
    }
    displayMessage(minVerbosity, "End of the list: %p\n", (void *)list->tail);
}


void writeBushes(network_type *network, bushes_type *bushes, char *filename) {
    int m, origin, check;
    merge_type *merge;
    FILE *batchFile = openFile(filename, "wb");
        
    /* Write batch size as header */
    check = network->batchSize;
    fwrite(&check, sizeof(check), 1, batchFile);
    
    /* Now write each origin in turn.  IVES FORK: active origins only, in
     * ascending order, each behind its id tag as before -- the subset bush
     * file (IVES-FORK.md 18).  The header is unchanged, so a run with no
     * empty origin writes the byte-identical file 81d8e14 wrote. */
    for (origin = 0; origin < network->batchSize; origin++) {
        if (outOfOrigins(network, origin) == TRUE) break;
        if (network->isActive[origin] == FALSE) continue;

        /* First write the origin ID as a check */
        check = origin + network->batchSize * network->curBatch;
        fwrite(&check, sizeof(check), 1, batchFile);
        
        /* Now write last merge and number of merges*/
        fwrite(&bushes->lastMerge[origin], sizeof(bushes->lastMerge[0]),
               1, batchFile);
        fwrite(&bushes->numMerges[origin], sizeof(bushes->numMerges[0]),
               1, batchFile);

        /* Now write the topological order */
        fwrite(bushes->bushOrder[origin], sizeof(bushes->bushOrder[origin][0]),
               network->numNodes, batchFile);
        
        /* Now write the predecessors */
        fwrite(bushes->pred[origin], sizeof(bushes->pred[origin][0]),
               network->numNodes, batchFile);
               
        /* Finally write the merge information */
        for (m = 0; m < bushes->numMerges[origin]; m++) {
            merge = bushes->merges[origin][m];        
            fwrite(&merge->numApproaches, sizeof(merge->numApproaches),
                   1, batchFile);
            fwrite(merge->approach, sizeof(merge->approach[0]),
                   merge->numApproaches, batchFile);
            fwrite(merge->approachFlow, sizeof(merge->approachFlow[0]),
                   merge->numApproaches, batchFile);                   
            fwrite(&merge->SPlink, sizeof(merge->SPlink), 1, batchFile);
            fwrite(&merge->LPlink, sizeof(merge->LPlink), 1, batchFile);            
            fwrite(&merge->divergenceNode, sizeof(merge->divergenceNode),
                   1, batchFile);  
        }
    }
    
    fclose(batchFile);
}

/*
 * readBushes -- IVES FORK: id-driven, for the subset bush file (IVES-FORK.md
 * 18).  Reads a file with every origin (81d8e14's, or ours with no empty
 * origin) or only some, in ascending id order.  A stored bush whose origin is
 * now inactive is read and discarded.  An active origin absent from the file
 * is reported through loaded[] (FALSE) and the return value, for the caller
 * to build cold; with loaded == NULL (multi-batch reloads, where nothing can
 * be built mid-run) an absent origin is fatal, as it always was.  Ids out of
 * range or out of order are refused with 81d8e14's message.
 */
int readBushes(network_type *network, bushes_type **bushes, char *filename,
               bool *loaded) {
    int m, origin, check, numApproaches, prev = -1, numRead = 0, numMissing;
    int numDiscarded = 0, discardCap = 0, *discard = NULL;
    merge_type *merge;
    FILE *batchFile = openFile(filename, "rb");
    
    /* First do a check */
    my_fread(&check, sizeof(check), 1, batchFile);
    if (check != network->batchSize) {
        fatalError("File %s has the wrong batch size for this network.",
                   filename);
    }
    
    /* First clear out all existing bush data */
    deleteBushes(network, *bushes);
    *bushes = createBushes(network);
    declareVector(bool, seen, network->batchSize);
    for (origin = 0; origin < network->batchSize; origin++)
        seen[origin] = FALSE;
    
    /* Now read each stored origin in turn, by its id tag */
    while (fread(&check, sizeof(check), 1, batchFile) == 1) {
        origin = check - network->batchSize * network->curBatch;
        if (origin <= prev || origin >= network->batchSize
                || outOfOrigins(network, origin) == TRUE) {
            fatalError("Reading wrong origin from file %s.", filename);
        }
        prev = origin;
        if (network->isActive[origin] == FALSE) {
            /* No demand now: read the stored bush past, keep nothing */
            int lastMerge, numMerges;
            my_fread(&lastMerge, sizeof(lastMerge), 1, batchFile);
            my_fread(&numMerges, sizeof(numMerges), 1, batchFile);
            if (discardCap < 2 * network->numNodes) {
                discardCap = 2 * network->numNodes;
                deleteVector(discard);
                discard = newVector(discardCap, int);
            }
            my_fread(discard, sizeof(int), 2 * network->numNodes, batchFile);
            for (m = 0; m < numMerges; m++) {
                my_fread(&numApproaches, sizeof(numApproaches), 1, batchFile);
                merge = createMerge(numApproaches);
                my_fread(merge->approach, sizeof(merge->approach[0]),
                         numApproaches, batchFile);
                my_fread(merge->approachFlow, sizeof(merge->approachFlow[0]),
                         numApproaches, batchFile);
                my_fread(discard, sizeof(int), 3, batchFile);
                deleteMerge(merge);
            }
            numDiscarded++;
            continue;
        }
        seen[origin] = TRUE;
        numRead++;
        
        /* Now read last merge and number of merges*/
        my_fread(&(*bushes)->lastMerge[origin],sizeof((*bushes)->lastMerge[0]),
               1, batchFile);
        my_fread(&(*bushes)->numMerges[origin],sizeof((*bushes)->numMerges[0]),
               1, batchFile);

        /* Now read the topological order */
        my_fread((*bushes)->bushOrder[origin],
               sizeof((*bushes)->bushOrder[origin][0]),
               network->numNodes, batchFile);
        
        /* Now read the predecessors */
        my_fread((*bushes)->pred[origin], sizeof((*bushes)->pred[origin][0]),
               network->numNodes, batchFile);
               
        /* Finally read the merge information */
        deleteVector((*bushes)->merges[origin]);
        (*bushes)->merges[origin] = newVector((*bushes)->numMerges[origin],
                                           merge_type *);
        for (m = 0; m < (*bushes)->numMerges[origin]; m++) {
            my_fread(&numApproaches, sizeof(numApproaches), 1, batchFile);
            merge = createMerge(numApproaches); 
            my_fread(merge->approach, sizeof(merge->approach[0]),
                   merge->numApproaches, batchFile);
            my_fread(merge->approachFlow, sizeof(merge->approachFlow[0]),
                   merge->numApproaches, batchFile);                   
            my_fread(&merge->SPlink, sizeof(merge->SPlink), 1, batchFile);
            my_fread(&merge->LPlink, sizeof(merge->LPlink), 1, batchFile);
            my_fread(&merge->divergenceNode, sizeof(int),
                   1, batchFile);  
            (*bushes)->merges[origin][m] = merge;        
        }
    }
    if (ferror(batchFile)) fatalError("Error reading from file %s.", filename);
    fclose(batchFile);
    deleteVector(discard);

    numMissing = 0;
    for (origin = 0; origin < network->batchSize; origin++) {
        if (outOfOrigins(network, origin) == TRUE) break;
        if (network->isActive[origin] == FALSE) continue;
        if (seen[origin] == FALSE) numMissing++;
        if (loaded != NULL) loaded[origin] = seen[origin];
    }
    deleteVector(seen);
    if (numMissing > 0 && loaded == NULL) {
        fatalError("File %s has no stored bush for %d origins with demand.",
                   filename, numMissing);
    }
    displayMessage(LOW_NOTIFICATIONS, "Warm start bush file: %d bushes read, "
                   "%d discarded (origin now without demand), %d to build "
                   "cold (origin not in the file)\n", numRead, numDiscarded,
                   numMissing);
    return numMissing;
}

/*
 * Reads a binary OD matrix into the network, for network->curBatch
 */
void readBinaryMatrix(network_type *network,
                      algorithmBParameters_type *parameters) {
    int check, r;
    char filename[2*STRING_SIZE];
    FILE* matrixFile;

    snprintf(filename, 2*STRING_SIZE, "%s%d.bin", parameters->matrixStem,
            network->curBatch);
    matrixFile = openFile(filename, "rb");
    my_fread(&check, sizeof(check), 1, matrixFile);
    if (check != network->curBatch) fatalError("Reading wrong binary matrix.");
    for (r = 0; r < network->batchSize; r++) {
        my_fread(network->demand[r], sizeof(network->demand[r][0]),
                  network->numZones, matrixFile);
    }
    fclose(matrixFile);
}

/*
 * writePathFlows: determine path flows corresponding to current bush
 * solutions and write to file.  No attempt is made to maximize entropy,
 * just calculate a path flow solution using current bushes.
 */
void writePathFlows(network_type *network,
                    bushes_type *bushes,
                    algorithmBParameters_type *parameters) {
    int i, m, r, s, arc, ij;
    int pathLen;
    int numPaths;
    double totalFlow;
    merge_type *merge;
    bool done;
    FILE *pathFlowsFile = openFile(parameters->pathFlowsFile, "w");
    if (network->numBatches > 1) {
        fatalError("writePathFlows does not yet support multiple batches.");
    }
    
    /* We will do depth-first search to find all the paths, these arrays
     * will store the path we have found so far as well as the amount of
     * flow on it. */
    declareVector(int, nodeStack, network->numNodes);
    declareVector(double, flowStack, network->numNodes);
    /* mergeStack will store where we are in each merge; once all the 
     * values equal the number of approaches we are done. 
     * linkProportion precomputes fraction of incoming flow on each
     * approach node to avoid redundant calculations. */
    declareVector(int, mergeStack, network->numNodes);
    declareVector(double, linkProportion, network->numArcs);

    for (r = 0; r < network->numZones; r++) {
        /* IVES FORK: an inactive origin has no demand, so 81d8e14 printed no
         * path for it; it also has no bush to read (IVES-FORK.md 18) */
        if (network->isActive[r] == FALSE) continue;
        /* Compute merge proportions for this bush */
        for (i = 0; i < network->numNodes; i++) {
            totalFlow = 0;
            if (isMergeNode(r, i, bushes) == TRUE) {
                totalFlow = 0;
                merge = bushes->merges[r][pred2merge(bushes->pred[r][i])];
                for (arc = 0; arc < merge->numApproaches; arc++) {
                    totalFlow += merge->approachFlow[arc];
                }
                for (arc = 0; arc < merge->numApproaches; arc++) {
                    ij = merge->approach[arc];
                    linkProportion[ij] = merge->approachFlow[arc]
                                         / totalFlow;
                }
            }
        }
        for (s = 0; s < network->numZones; s++) {
            if (r == s || network->demand[r][s] == 0) continue;
            numPaths = 0;
            /* Set up stack variables for this OD pair */
            for (i = 0; i < network->numNodes; i++) {
                mergeStack[i] = 0;
            }
            pathLen = 0;
            nodeStack[0] = s;
            flowStack[0] = network->demand[r][s];
            done = FALSE;
            do { /* Outer loop to do depth-first search over all paths */
                /* Inner loop to find flow on a specific path */
                while (nodeStack[pathLen] != r && flowStack[pathLen] > 0) {
                    i = nodeStack[pathLen];
                    pathLen++;
                    if (pathLen >= network->numNodes)
                        fatalError("writePathFlows: path too long");
                    if (isMergeNode(r, i, bushes) == FALSE) {
                        /* Simple case, just push flow back and extend path */
                        ij = bushes->pred[r][i];
                        nodeStack[pathLen] = network->arcs[ij].tail;
                        flowStack[pathLen] = flowStack[pathLen - 1];
                    } else {
                        /* Split flow proportionally */
                        m = pred2merge(bushes->pred[r][i]);
                        arc = mergeStack[i];
                        if (arc >= bushes->merges[r][m]->numApproaches)
                            fatalError("writePathFlows: invalid merge access");
                        ij = bushes->merges[r][m]->approach[arc];
                        nodeStack[pathLen] = network->arcs[ij].tail;
                        flowStack[pathLen] = flowStack[pathLen - 1]
                                             * linkProportion[ij];
                    }
                }
                if (nodeStack[pathLen] == r && flowStack[pathLen] > 0) {
                    /* Found a path, print it */
                    numPaths++;
                    fprintf(pathFlowsFile, "[%d", nodeStack[pathLen]+1);
                    for (i = pathLen - 1; i >= 0; i--) {
                        fprintf(pathFlowsFile, ",%d", nodeStack[i]+1);
                    }
                    fprintf(pathFlowsFile, "] : %f\n", flowStack[pathLen]);
                    if (verbosity >= DEBUG) fflush(pathFlowsFile);
                }
                /* Now find next path by backtracking; what is next
                 * merge that still has paths to explore? */
                for (;; pathLen--) {
                    if (pathLen < 0) { /* Fully explored everything */
                        done = TRUE;
                        break;
                    }
                    i = nodeStack[pathLen];
                    if (isMergeNode(r, i, bushes) == FALSE) continue;
                    m = pred2merge(bushes->pred[r][i]);
                    /* If we find a merge that has explored all paths,
                     * keep moving back, but reset its mergeStack so that
                     * it can be explored again if there is another path
                     * that uses it.  (A bush is not a tree!) */
                    if (mergeStack[i] + 1
                            == bushes->merges[r][m]->numApproaches) {
                        mergeStack[i] = 0;
                        continue;
                    }
                    /* If we reach this point, i is a merge node that
                     * still has approaches left to explore; we can stop
                     * backtracking and increment the approach. */
                    mergeStack[i]++;
                    break;
                }
            } while (done == FALSE);
            displayMessage(DEBUG, "%d paths for %d->%d\n",
                           numPaths, r+1, s+1);
        }
    }
    fclose(pathFlowsFile);
    deleteVector(nodeStack);
    deleteVector(flowStack);
    deleteVector(mergeStack);
    deleteVector(linkProportion);
}

/*
 * IVES FORK: writeOriginVehLength -- <ORIGIN VEH LENGTH FILE>.  For each
 * origin (one row per origin x class, in origin order), the assigned
 * vehicle-length its bush carries at the final state: sum over arcs of the
 * origin's bush flow times the arc's Length, in the network file's flow and
 * length units.  Bush flows are assigned flow alone, so <PRELOAD FILE>
 * background flow is excluded by construction.
 *
 * <ORIGIN VEH LENGTH DESTINATIONS> n restricts the count to the demand bound
 * for destinations 1..n (default: every zone).  The restricted flows come from
 * a descending pass that loads only that demand and splits it at each merge in
 * the proportions of the bush's own approach flows -- the proportional
 * decomposition, under which every destination of an origin shares the
 * origin's merge splits.  With every zone counted it is the same pass
 * calculateBushFlows makes.  Connectome numbers its analysis zones before its
 * gateway centroids, so n = analysis zones drops the internal-to-external
 * trips that share these origins' bushes.
 *
 * The sum is split by arc type: VehLength over arcs with neither end at a
 * zone node, ZoneArcVehLength over arcs with a zone at either end.  Under a
 * <FIRST THRU NODE> layout where zones are pure centroids (Connectome's
 * export) the second column is exactly the centroid connectors.
 *
 * Reconciliation: with every zone counted, VehLength + ZoneArcVehLength summed
 * over origins equals sum(arc flow x Length) on the aggregate link flows to
 * rounding; the line printed at the end reports both so a caller can assert
 * it.  Single batch only -- with several batches, only the last batch's bushes
 * are in memory here (the same restriction as writePathFlows).
 */
static void restrictedBushFlows(int origin, int numDests, double *flow,
                                double *nodeFlow, network_type *network,
                                bushes_type *bushes) {
    int i, j, ij, a, m, node;
    double total;
    merge_type *merge;

    for (i = 0; i < network->numNodes; i++)
        nodeFlow[i] = (i < numDests) ? network->demand[origin][i] : 0;
    for (ij = 0; ij < network->numArcs; ij++)
        flow[ij] = 0;

    for (node = network->numNodes - 1; node > 0; node--) {
        j = bushes->bushOrder[origin][node];
        if (nodeFlow[j] == 0) continue;
        if (isMergeNode(origin, j, bushes) == FALSE) {
            ij = bushes->pred[origin][j];
            flow[ij] = nodeFlow[j];
            nodeFlow[network->arcs[ij].tail] += nodeFlow[j];
        } else {
            m = pred2merge(bushes->pred[origin][j]);
            merge = bushes->merges[origin][m];
            total = 0;
            for (a = 0; a < merge->numApproaches; a++)
                total += merge->approachFlow[a];
            for (a = 0; a < merge->numApproaches; a++) {
                ij = merge->approach[a];
                if (total > 0)
                    flow[ij] = nodeFlow[j] * merge->approachFlow[a] / total;
                else
                    flow[ij] = (a == merge->SPlink) ? nodeFlow[j] : 0;
                nodeFlow[network->arcs[ij].tail] += flow[ij];
            }
        }
    }
}

void writeOriginVehLength(network_type *network, bushes_type *bushes,
                          algorithmBParameters_type *parameters) {
    int r, i, ij, tail, head, numDests, written = 0;
    double demand, netLen, zoneLen, x;
    double totNet = 0, totZone = 0, aggregate = 0;

    if (network->numBatches > 1) {
        fatalError("writeOriginVehLength does not support multiple batches.");
    }
    numDests = parameters->originVehLengthDests;
    if (numDests <= 0) numDests = network->numZones;
    if (numDests > network->numZones) {
        fatalError("<ORIGIN VEH LENGTH DESTINATIONS> %d exceeds the %d zones.",
                   numDests, network->numZones);
    }
    declareVector(double, flow, network->numArcs);
    declareVector(double, nodeFlow, network->numNodes);

    FILE *f = openFile(parameters->originVehLengthFile, "w");
    fprintf(f, "<NUMBER OF ORIGINS> %d\n", network->numOrigins);
    fprintf(f, "<NUMBER OF ZONES> %d\n", network->numZones);
    fprintf(f, "<NUMBER OF CLASSES> %d\n", network->numClasses);
    fprintf(f, "<DESTINATIONS COUNTED> %d\n", numDests);
    fprintf(f, "<END OF METADATA>\n\n");
    fprintf(f, "~\tOrigin\tClass\tDemand\tVehLength\tZoneArcVehLength\t;\n");

    for (r = 0; r < network->batchSize; r++) {
        if (outOfOrigins(network, r) == TRUE) break;
        demand = 0;
        for (i = 0; i < numDests; i++) demand += network->demand[r][i];
        netLen = 0;
        zoneLen = 0;
        /* IVES FORK: an inactive origin keeps its row -- connectome reads
         * exactly zones x classes of them -- with the zeros 81d8e14's empty
         * bush produced: no flow, so nothing to sum (IVES-FORK.md 18). */
        if (network->isActive[r] == TRUE)
            restrictedBushFlows(r, numDests, flow, nodeFlow, network, bushes);
        for (ij = 0; ij < network->numArcs; ij++) {
            if (network->isActive[r] == FALSE) break;
            if (flow[ij] == 0) continue;
            x = flow[ij] * network->arcs[ij].length;
            tail = network->arcs[ij].tail;
            head = network->arcs[ij].head;
            if (tail < network->numZones || head < network->numZones)
                zoneLen += x;
            else
                netLen += x;
        }
        fprintf(f, "%d\t%d\t%.17g\t%.17g\t%.17g\t;\n",
                origin2node(network, r) + 1, origin2class(network, r) + 1,
                demand, netLen, zoneLen);
        totNet += netLen;
        totZone += zoneLen;
        written++;
    }
    fclose(f);
    deleteVector(flow);
    deleteVector(nodeFlow);

    for (ij = 0; ij < network->numArcs; ij++)
        aggregate += network->arcs[ij].flow * network->arcs[ij].length;
    displayMessage(LOW_NOTIFICATIONS, "Origin veh-length written: %d origins, "
                   "destinations 1..%d of %d, %.10g network + %.10g zone-arc "
                   "veh-length (aggregate link flows, all destinations: "
                   "%.10g)\n", written, numDests, network->numZones, totNet,
                   totZone, aggregate);
}
