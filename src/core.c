/*
 * Argon2 reference source code package - reference C implementations
 *
 * Copyright 2015
 * Daniel Dinu, Dmitry Khovratovich, Jean-Philippe Aumasson, and Samuel Neves
 *
 * You may use this work under the terms of a Creative Commons CC0 1.0
 * License/Waiver or the Apache Public License 2.0, at your option. The terms of
 * these licenses can be found at:
 *
 * - CC0 1.0 Universal : https://creativecommons.org/publicdomain/zero/1.0
 * - Apache 2.0        : https://www.apache.org/licenses/LICENSE-2.0
 *
 * You should have received a copy of both of these licenses along with this
 * software. If not, they may be obtained at the above URLs.
 */

/*For memory wiping*/
#ifdef _WIN32
#include <windows.h>
#include <winbase.h> /* For SecureZeroMemory */
#endif
#if defined __STDC_LIB_EXT1__
#define __STDC_WANT_LIB_EXT1__ 1
#endif
#define VC_GE_2005(version) (version >= 1400)

/* for explicit_bzero() on glibc */
#define _DEFAULT_SOURCE

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core.h"
#include "thread.h"
#include "blake2/blake2.h"
#include "blake2/blake2-impl.h"

#ifdef GENKAT
#include "genkat.h"
#endif

#if defined(__clang__)
#if __has_attribute(optnone)
#define NOT_OPTIMIZED __attribute__((optnone))
#endif
#elif defined(__GNUC__)
#define GCC_VERSION                                                            \
    (__GNUC__ * 10000 + __GNUC_MINOR__ * 100 + __GNUC_PATCHLEVEL__)
#if GCC_VERSION >= 40400
#define NOT_OPTIMIZED __attribute__((optimize("O0")))
#endif
#endif
#ifndef NOT_OPTIMIZED
#define NOT_OPTIMIZED
#endif

/***************Instance and Position constructors**********/
void init_block_value(block *b, uint8_t in) { memset(b->v, in, sizeof(b->v)); }

void copy_block(block *dst, const block *src) {
    memcpy(dst->v, src->v, sizeof(uint64_t) * ARGON2_QWORDS_IN_BLOCK);
}

void xor_block(block *dst, const block *src) {
    int i;
    for (i = 0; i < ARGON2_QWORDS_IN_BLOCK; ++i) {
        dst->v[i] ^= src->v[i];
    }
}

static void load_block(block *dst, const void *input) {
    unsigned i;
    for (i = 0; i < ARGON2_QWORDS_IN_BLOCK; ++i) {
        dst->v[i] = load64((const uint8_t *)input + i * sizeof(dst->v[i]));
    }
}

static void store_block(void *output, const block *src) {
    unsigned i;
    for (i = 0; i < ARGON2_QWORDS_IN_BLOCK; ++i) {
        store64((uint8_t *)output + i * sizeof(src->v[i]), src->v[i]);
    }
}

/***************Memory functions*****************/

int allocate_memory(const argon2_context *context, uint8_t **memory,
                    size_t num, size_t size) {
    size_t memory_size = num*size;
    if (memory == NULL) {
        return ARGON2_MEMORY_ALLOCATION_ERROR;
    }

    /* 1. Check for multiplication overflow */
    if (size != 0 && memory_size / size != num) {
        return ARGON2_MEMORY_ALLOCATION_ERROR;
    }

    /* 2. Try to allocate with appropriate allocator */
    if (context->allocate_cbk) {
        (context->allocate_cbk)(memory, memory_size);
    } else {
        *memory = malloc(memory_size);
    }

    if (*memory == NULL) {
        return ARGON2_MEMORY_ALLOCATION_ERROR;
    }

    return ARGON2_OK;
}

void free_memory(const argon2_context *context, uint8_t *memory,
                 size_t num, size_t size) {
    size_t memory_size = num*size;
    clear_internal_memory(memory, memory_size);
    if (context->free_cbk) {
        (context->free_cbk)(memory, memory_size);
    } else {
        free(memory);
    }
}

#if defined(__OpenBSD__)
#define HAVE_EXPLICIT_BZERO 1
#elif defined(__GLIBC__) && defined(__GLIBC_PREREQ)
#if __GLIBC_PREREQ(2,25)
#define HAVE_EXPLICIT_BZERO 1
#endif
#endif

void NOT_OPTIMIZED secure_wipe_memory(void *v, size_t n) {
#if defined(_MSC_VER) && VC_GE_2005(_MSC_VER) || defined(__MINGW32__)
    SecureZeroMemory(v, n);
#elif defined memset_s
    memset_s(v, n, 0, n);
#elif defined(HAVE_EXPLICIT_BZERO)
    explicit_bzero(v, n);
#else
    static void *(*const volatile memset_sec)(void *, int, size_t) = &memset;
    memset_sec(v, 0, n);
#endif
}

/* Memory clear flag defaults to true. */
int FLAG_clear_internal_memory = 1;
void clear_internal_memory(void *v, size_t n) {
  if (FLAG_clear_internal_memory && v) {
    secure_wipe_memory(v, n);
  }
}

void finalize(const argon2_context *context, argon2_instance_t *instance) {
    if (context != NULL && instance != NULL) {
        block blockhash;
        uint32_t l;

        copy_block(&blockhash, instance->memory + instance->lane_length - 1);

        /* XOR the last blocks */
        for (l = 1; l < instance->lanes; ++l) {
            uint32_t last_block_in_lane =
                l * instance->lane_length + (instance->lane_length - 1);
            xor_block(&blockhash, instance->memory + last_block_in_lane);
        }

        /* Hash the result */
        {
            uint8_t blockhash_bytes[ARGON2_BLOCK_SIZE];
            store_block(blockhash_bytes, &blockhash);
            blake2b_long(context->out, context->outlen, blockhash_bytes,
                         ARGON2_BLOCK_SIZE);
            /* clear blockhash and blockhash_bytes */
            clear_internal_memory(blockhash.v, ARGON2_BLOCK_SIZE);
            clear_internal_memory(blockhash_bytes, ARGON2_BLOCK_SIZE);
        }

#ifdef GENKAT
        print_tag(context->out, context->outlen);
#endif

        free_memory(context, (uint8_t *)instance->memory,
                    instance->memory_blocks, sizeof(block));
    }
}

uint32_t index_alpha(const argon2_instance_t *instance,
                     const argon2_position_t *position, uint32_t pseudo_rand,
                     int same_lane) {
    /*
     * Pass 0:
     *      This lane : all already finished segments plus already constructed
     * blocks in this segment
     *      Other lanes : all already finished segments
     * Pass 1+:
     *      This lane : (SYNC_POINTS - 1) last segments plus already constructed
     * blocks in this segment
     *      Other lanes : (SYNC_POINTS - 1) last segments
     */
    uint32_t reference_area_size;
    uint64_t relative_position;
    uint32_t start_position, absolute_position;

    if (0 == position->pass) {
        /* First pass */
        if (0 == position->slice) {
            /* First slice */
            reference_area_size =
                position->index - 1; /* all but the previous */
        } else {
            if (same_lane) {
                /* The same lane => add current segment */
                reference_area_size =
                    position->slice * instance->segment_length +
                    position->index - 1;
            } else {
                reference_area_size =
                    position->slice * instance->segment_length +
                    ((position->index == 0) ? (-1) : 0);
            }
        }
    } else {
        /* Second pass */
        if (same_lane) {
            reference_area_size = instance->lane_length -
                                  instance->segment_length + position->index -
                                  1;
        } else {
            reference_area_size = instance->lane_length -
                                  instance->segment_length +
                                  ((position->index == 0) ? (-1) : 0);
        }
    }

    /* 1.2.4. Mapping pseudo_rand to 0..<reference_area_size-1> and produce
     * relative position */
    relative_position = pseudo_rand;
    relative_position = relative_position * relative_position >> 32;
    relative_position = reference_area_size - 1 -
                        (reference_area_size * relative_position >> 32);

    /* 1.2.5 Computing starting position */
    start_position = 0;

    if (0 != position->pass) {
        start_position = (position->slice == ARGON2_SYNC_POINTS - 1)
                             ? 0
                             : (position->slice + 1) * instance->segment_length;
    }

    /* 1.2.6. Computing absolute position */
    absolute_position = (start_position + relative_position) %
                        instance->lane_length; /* absolute position */
    return absolute_position;
}

/* Single-threaded version for p=1 case */
static int fill_memory_blocks_st(argon2_instance_t *instance) {
    uint32_t r, s, l;

    for (r = 0; r < instance->passes; ++r) {
        for (s = 0; s < ARGON2_SYNC_POINTS; ++s) {
            for (l = 0; l < instance->lanes; ++l) {
                argon2_position_t position = {r, l, (uint8_t)s, 0};
                fill_segment(instance, position);
            }
        }
#ifdef GENKAT
        internal_kat(instance, r); /* Print all memory blocks */
#endif
    }
    return ARGON2_OK;
}

#if !defined(ARGON2_NO_THREADS)

#ifdef _WIN32
static unsigned __stdcall fill_segment_thr(void *thread_data)
#else
static void *fill_segment_thr(void *thread_data)
#endif
{
    argon2_thread_data *my_data = thread_data;
    fill_segment(my_data->instance_ptr, my_data->pos);
    argon2_thread_exit();
    return 0;
}

#if defined(ARGON2_EXPERIMENT_PERSISTENT_WORKERS) && defined(__linux__) && \
    !defined(_WIN32) && !defined(ARGON2_NO_THREADS) && !defined(GENKAT)

/*
 * Linux-only experimental optimization (disabled unless
 * -DARGON2_EXPERIMENT_PERSISTENT_WORKERS is passed and the platform is
 * Linux with POSIX threads):
 *
 * The original fill_memory_blocks_mt() creates and joins a pthread for
 * every (pass, slice, lane) triple; for the t=3, p=4 workload that is 48
 * pthread_create()+join() pairs per hash. This experimental variant, for
 * the lanes == threads >= 2 case only, creates the worker threads once per
 * hash. Each worker owns one lane and runs all passes and all slices of
 * that lane, waiting on a reusable barrier after every slice so that no
 * lane can read a not-yet-written segment of another lane. The set of
 * fill_segment() calls, and therefore the computation and the digest, is
 * byte-identical to the original.
 *
 * The thread pool is created inside fill_memory_blocks_mt_persistent()
 * and every worker is joined before the function returns, so no thread
 * outlives a single hash.
 *
 * Lifecycle and failure policy:
 *
 * 1. Startup gate. Workers do not enter the compute loop until every worker
 *    has been spawned and is waiting at a gate barrier. The main thread
 *    creates all threads, then participates once in the gate. Only after the
 *    gate releases does any worker run fill_segment(), so a partially
 *    spawned pool can never begin a compute round that could not complete.
 *
 * 2. Partial spawn. If pthread_create() fails after some workers have
 *    started, the main thread breaks both barriers (waking every started
 *    worker), joins everything that started, and returns ARGON2_THREAD_FAIL.
 *    The started workers are all either waiting at the gate or, if the gate
 *    already released, waiting at the sync barrier; breaking wakes them all,
 *    so joining them cannot deadlock.
 *
 * 3. Bounded barrier wait. Every barrier wait uses pthread_cond_timedwait()
 *    against CLOCK_MONOTONIC with a default 30 s budget
 *    (ARGON2_EXP_BARRIER_TIMEOUT_SEC). If a worker's pthread_mutex_lock()
 *    fails before it can mark the barrier failed or wake the others, the
 *    remaining workers cannot be woken by that worker; the bounded wait
 *    releases them instead of stranding them. NOTE: the timed wait bounds
 *    only the condition wait of the remaining participants. It is NOT a
 *    bound for every possible mutex failure: a failed pthread_mutex_unlock()
 *    or pthread_cond_broadcast() (or a lock that is never released because
 *    the holder is cancelled inside pthread_cond_timedwait) leaves the mutex
 *    locked and cannot be recovered by any waiter, so those are treated as
 *    unrecoverable and fail-stop (see 4 and 5).
 *
 * 4. Synchronization error checks. Every return code of pthread_mutex_lock,
 *    pthread_cond_timedwait, pthread_cond_broadcast, pthread_mutex_unlock,
 *    pthread_cond_destroy and pthread_mutex_destroy is checked. A failed
 *    broadcast, unlock or destroy is unrecoverable (the mutex may stay
 *    locked, or a waiter may still be using the object) and triggers a
 *    documented fail-stop: a diagnostic is printed and the process aborts
 *    rather than returning success or freeing shared state under a live
 *    thread.
 *
 * 5. Join. argon2_thread_join() is retried on EINTR. A permanent join
 *    failure means the function cannot prove the worker has terminated and
 *    cannot prove the worker is not still accessing shared memory. The code
 *    therefore never reports success after an interrupted computation and
 *    never cancels a worker (cancelling a thread inside
 *    pthread_cond_timedwait without a cleanup handler can leave the mutex
 *    locked): it prints a diagnostic and aborts (fail-stop). The instance
 *    memory is not freed by the caller afterwards because the process is
 *    already terminating.
 *
 * Every recoverable failure above is reported as ARGON2_THREAD_FAIL (or
 * ARGON2_MEMORY_ALLOCATION_ERROR for the impossible allocation failures).
 * On those recoverable paths all workers have been joined, so the function
 * securely clears and releases the Argon2 instance memory (via the context's
 * free callback) before returning; finalize() is not reached, so nothing is
 * freed twice. No POSIX error is silently ignored.
 *
 * GENKAT is explicitly excluded: the KAT driver prints the memory contents
 * between passes from the main thread, which is only possible with the
 * original join-per-slice scheduling. Keeping the original path for GENKAT
 * builds keeps the stored KAT files byte-identical.
 */

#include <errno.h>
#include <time.h>

#define ARGON2_EXP_BARRIER_TIMEOUT_DEFAULT 30
#define ARGON2_EXP_BARRIER_TIMEOUT_MAX 600

#ifdef ARGON2_EXPERIMENT_TEST_HOOKS
/* Controlled failure injection for the automated fault tests. Values are read
 * from the environment once per hash, so a test can force:
 *   - pthread_create() to fail at a specific worker index
 *     (ARGON2_PW_FAIL_CREATE_AT);
 *   - a sync-barrier wait to fail exactly as a pthread_mutex_lock() failure
 *     would (ARGON2_PW_FAIL_SYNC_AT);
 *   - a worker's startup-gate wait to fail (ARGON2_PW_FAIL_WORKER_GATE);
 *   - the main thread's startup-gate wait to fail (ARGON2_PW_FAIL_MAIN_GATE);
 *   - a pthread_join() to fail permanently, which triggers the intentional
 *     fail-stop path (ARGON2_PW_FAIL_JOIN_AT). */
static long g_inject_fail_create_at = -1;
static long g_inject_fail_sync_at = -1;
static long g_inject_sync_calls = 0;
static long g_inject_fail_gate_at = -1;
static long g_inject_gate_calls = 0;
static long g_inject_fail_main_gate = 0;
static long g_inject_fail_join_at = -1;
#endif

typedef struct Argon2_exp_barrier_t {
    pthread_mutex_t mutex;
    pthread_cond_t cond;
    unsigned count;
    unsigned participants;
    unsigned epoch;
    int failed;
    int is_sync;      /* 1 = per-slice sync barrier, 0 = startup gate */
    long timeout_ns;  /* one-wait budget, CLOCK_MONOTONIC */
} argon2_exp_barrier;

typedef struct Argon2_exp_worker_t {
    argon2_instance_t *instance;
    argon2_exp_barrier *gate;
    argon2_exp_barrier *barrier;
    uint32_t lane;
    int sync_error;
} argon2_exp_worker_data;

static long argon2_exp_env_long(const char *name, long dflt) {
    const char *e = getenv(name);
    char *end = NULL;
    long v;
    if (e == NULL || *e == '\0') {
        return dflt;
    }
    v = strtol(e, &end, 10);
    if (end == e || *end != '\0') {
        return dflt;
    }
    return v;
}

static int argon2_exp_barrier_init(argon2_exp_barrier *b, unsigned n,
                                   int is_sync) {
    pthread_condattr_t attr;
    long timeout_s;
    int r;
    memset(b, 0, sizeof(*b));
    if (pthread_mutex_init(&b->mutex, NULL) != 0) {
        return -1;
    }
    r = pthread_condattr_init(&attr);
    if (r != 0) {
        pthread_mutex_destroy(&b->mutex);
        return -1;
    }
    r = pthread_condattr_setclock(&attr, CLOCK_MONOTONIC);
    if (r != 0) {
        pthread_condattr_destroy(&attr);
        pthread_mutex_destroy(&b->mutex);
        return -1;
    }
    r = pthread_cond_init(&b->cond, &attr);
    pthread_condattr_destroy(&attr);
    if (r != 0) {
        pthread_mutex_destroy(&b->mutex);
        return -1;
    }
    b->participants = n;
    b->is_sync = is_sync;
    timeout_s = argon2_exp_env_long("ARGON2_EXP_BARRIER_TIMEOUT_SEC",
                                    ARGON2_EXP_BARRIER_TIMEOUT_DEFAULT);
    if (timeout_s < 1 || timeout_s > ARGON2_EXP_BARRIER_TIMEOUT_MAX) {
        timeout_s = ARGON2_EXP_BARRIER_TIMEOUT_DEFAULT;
    }
    b->timeout_ns = timeout_s * 1000000000L;
    return 0;
}

/* Fail-stop for unrecoverable synchronization failures: print a diagnostic and
 * abort. Used when a failed broadcast/unlock/destroy could leave the mutex
 * locked or a thread still using a freed object, so no waiter's timed wait can
 * recover, and returning would free shared data under a live thread. */
static void argon2_exp_failstop(const char *why) {
    fprintf(stderr,
            "argon2: unrecoverable pthread synchronization failure (%s); "
            "aborting (fail-stop)\n", why);
    abort();
}

/* Mark the barrier failed and wake all waiters. The caller must hold
 * b->mutex. Returns -1. A failed broadcast or unlock is unrecoverable
 * (fail-stop), because the mutex may stay locked and no bounded wait can
 * help threads that then block on the lock itself. */
static int argon2_exp_barrier_abort_all(argon2_exp_barrier *b,
                                        const char *why) {
    b->failed = 1;
    b->count = 0;
    if (pthread_cond_broadcast(&b->cond) != 0 ||
        pthread_mutex_unlock(&b->mutex) != 0) {
        argon2_exp_failstop(why);
    }
    return -1;
}

static void argon2_exp_barrier_destroy(argon2_exp_barrier *b) {
    /* Destruction happens only after every participant has been joined, so a
     * failure here means a thread is still using the object. */
    if (pthread_cond_destroy(&b->cond) != 0 ||
        pthread_mutex_destroy(&b->mutex) != 0) {
        argon2_exp_failstop("barrier destroy");
    }
}

/* Reusable barrier with a bounded wait. On a real synchronization failure, or
 * on timeout, the barrier is marked failed and every waiter is woken and
 * released, so no thread can block forever. A failed broadcast or unlock is
 * unrecoverable (fail-stop). */
static int argon2_exp_barrier_wait(argon2_exp_barrier *b) {
    unsigned epoch;
    struct timespec deadline;
    int r;

#ifdef ARGON2_EXPERIMENT_TEST_HOOKS
    if (b->is_sync && g_inject_fail_sync_at >= 0) {
        long n = __atomic_fetch_add(&g_inject_sync_calls, 1, __ATOMIC_RELAXED);
        if (n == g_inject_fail_sync_at) {
            /* Simulate a pthread_mutex_lock() failure: the worker cannot mark
             * the barrier failed or wake the others, so the bounded wait below
             * is what releases the remaining workers instead of stranding
             * them. */
            return -1;
        }
    }
    if (!b->is_sync && g_inject_fail_gate_at >= 0) {
        long n = __atomic_fetch_add(&g_inject_gate_calls, 1, __ATOMIC_RELAXED);
        if (n == g_inject_fail_gate_at) {
            /* Simulate a worker's pthread_mutex_lock() failure at the startup
             * gate; the main thread's bounded gate wait times out and breaks
             * the gate. */
            return -1;
        }
    }
#endif

    if (pthread_mutex_lock(&b->mutex) != 0) {
        /* Unrecoverable from here for this caller: it cannot mark the barrier
         * failed or wake the waiters. The bounded wait in the remaining
         * participants is what releases them instead of stranding them. */
        return -1;
    }
    if (b->failed) {
        if (pthread_mutex_unlock(&b->mutex) != 0) {
            argon2_exp_failstop("unlock (failed barrier)");
        }
        return -1;
    }
    if (clock_gettime(CLOCK_MONOTONIC, &deadline) != 0) {
        return argon2_exp_barrier_abort_all(b, "clock_gettime");
    }
    deadline.tv_sec += b->timeout_ns / 1000000000L;
    deadline.tv_nsec += b->timeout_ns % 1000000000L;
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_nsec -= 1000000000L;
        deadline.tv_sec += 1;
    }
    epoch = b->epoch;
    ++b->count;
    if (b->count == b->participants) {
        b->count = 0;
        ++b->epoch;
        if (pthread_cond_broadcast(&b->cond) != 0 ||
            pthread_mutex_unlock(&b->mutex) != 0) {
            argon2_exp_failstop("broadcast/unlock (last arrival)");
        }
        return 0;
    }
    while (epoch == b->epoch) {
        r = pthread_cond_timedwait(&b->cond, &b->mutex, &deadline);
        if (r == ETIMEDOUT) {
            /* A participant vanished without marking the barrier failed.
             * Break the barrier so every waiter can leave and be joined. */
            return argon2_exp_barrier_abort_all(b, "barrier timeout");
        }
        if (r != 0 && r != EINTR) {
            return argon2_exp_barrier_abort_all(b, "cond_timedwait");
        }
        if (b->failed) {
            if (pthread_mutex_unlock(&b->mutex) != 0) {
                argon2_exp_failstop("unlock (failed barrier, waiter)");
            }
            return -1;
        }
    }
    if (pthread_mutex_unlock(&b->mutex) != 0) {
        argon2_exp_failstop("unlock (epoch released)");
    }
    return 0;
}

/* Force all blocked waiters to fail and leave. Used when a worker could not
 * be spawned so that the already-running workers are released and can be
 * joined instead of waiting forever for the missing participant. If the
 * mutex cannot be locked here, the bounded barrier wait is the fallback that
 * still releases the waiters. A failed broadcast or unlock is unrecoverable
 * (fail-stop). */
static void argon2_exp_barrier_break(argon2_exp_barrier *b) {
    if (pthread_mutex_lock(&b->mutex) != 0) {
        return;
    }
    b->failed = 1;
    b->count = 0;
    if (pthread_cond_broadcast(&b->cond) != 0 ||
        pthread_mutex_unlock(&b->mutex) != 0) {
        argon2_exp_failstop("break broadcast/unlock");
    }
}

static void *fill_lane_thr(void *thread_data) {
    argon2_exp_worker_data *data = (argon2_exp_worker_data *)thread_data;
    argon2_instance_t *instance = data->instance;
    uint32_t r, s;

    /* Startup gate: no worker runs fill_segment() until every worker has been
     * spawned, so a partial spawn cannot start a compute round. */
    if (argon2_exp_barrier_wait(data->gate) != 0) {
        data->sync_error = 1;
        argon2_thread_exit();
    }
    for (r = 0; r < instance->passes; ++r) {
        for (s = 0; s < ARGON2_SYNC_POINTS; ++s) {
            argon2_position_t position;
            position.pass = r;
            position.lane = data->lane;
            position.slice = (uint8_t)s;
            position.index = 0;
            fill_segment(instance, position);
            if (argon2_exp_barrier_wait(data->barrier) != 0) {
                data->sync_error = 1;
                argon2_thread_exit();
            }
        }
    }
    argon2_thread_exit();
    return 0;
}

/* Join threads [start, end). EINTR is retried. A permanent join failure is
 * treated as unrecoverable: the worker may still be running and accessing
 * shared memory, and the code cannot prove otherwise. It therefore does NOT
 * cancel the worker (cancelling a thread blocked in pthread_cond_timedwait
 * without a cleanup handler can leave the barrier mutex locked) and does NOT
 * report success after an interrupted computation; it prints a diagnostic and
 * aborts (fail-stop). */
static void argon2_exp_join_range(argon2_thread_handle_t *thread,
                                  unsigned start, unsigned end) {
    unsigned i = start;
    while (i < end) {
        int r;
#ifdef ARGON2_EXPERIMENT_TEST_HOOKS
        if (g_inject_fail_join_at >= 0 && (long)i == g_inject_fail_join_at) {
            /* Simulated permanent pthread_join failure, used to exercise the
             * intentional fail-stop path in a subprocess. */
            fprintf(stderr,
                    "argon2: injected pthread_join failure at worker %u\n", i);
            r = -1;
        } else {
            do {
                r = argon2_thread_join(thread[i]);
            } while (r == EINTR);
        }
#else
        do {
            r = argon2_thread_join(thread[i]);
        } while (r == EINTR);
#endif
        if (r != 0) {
            fprintf(stderr,
                    "argon2: unrecoverable pthread_join(%u) failure (%d); "
                    "aborting (fail-stop)\n", i, r);
            abort();
        }
        ++i;
    }
}

static int fill_memory_blocks_mt_persistent(argon2_instance_t *instance) {
    uint32_t l;
    uint32_t spawned = 0;
    argon2_thread_handle_t *thread = NULL;
    argon2_exp_worker_data *thr_data = NULL;
    argon2_exp_barrier gate;
    argon2_exp_barrier sync;
    int rc = ARGON2_OK;
    int gate_ok = 0;
    int sync_ok = 0;
    int spawn_rc = ARGON2_OK;

#ifdef ARGON2_EXPERIMENT_PERSISTENT_WORKERS_DEBUG
    fprintf(stderr,
            "argon2: experimental persistent workers active (lanes=%u)\n",
            (unsigned)instance->lanes);
#endif
#ifdef ARGON2_EXPERIMENT_TEST_HOOKS
    g_inject_fail_create_at =
        argon2_exp_env_long("ARGON2_PW_FAIL_CREATE_AT", -1);
    g_inject_fail_sync_at = argon2_exp_env_long("ARGON2_PW_FAIL_SYNC_AT", -1);
    g_inject_sync_calls = 0;
    g_inject_fail_gate_at =
        argon2_exp_env_long("ARGON2_PW_FAIL_WORKER_GATE", -1);
    g_inject_gate_calls = 0;
    g_inject_fail_main_gate =
        argon2_exp_env_long("ARGON2_PW_FAIL_MAIN_GATE", 0);
    g_inject_fail_join_at = argon2_exp_env_long("ARGON2_PW_FAIL_JOIN_AT", -1);
#endif

    /* This variant is only used for the one-worker-per-lane case. */
    if (instance->lanes < 2 || instance->lanes != instance->threads) {
        rc = ARGON2_THREAD_FAIL;
        goto fail;
    }

    thread = calloc(instance->lanes, sizeof(argon2_thread_handle_t));
    if (thread == NULL) {
        rc = ARGON2_MEMORY_ALLOCATION_ERROR;
        goto fail;
    }
    thr_data = calloc(instance->lanes, sizeof(argon2_exp_worker_data));
    if (thr_data == NULL) {
        rc = ARGON2_MEMORY_ALLOCATION_ERROR;
        goto fail;
    }
    /* The gate has one extra participant: the main thread, which releases it
     * once after all workers have been spawned. */
    if (argon2_exp_barrier_init(&gate, (unsigned)instance->lanes + 1, 0) !=
        0) {
        rc = ARGON2_THREAD_FAIL;
        goto fail;
    }
    gate_ok = 1;
    if (argon2_exp_barrier_init(&sync, (unsigned)instance->lanes, 1) != 0) {
        rc = ARGON2_THREAD_FAIL;
        goto fail;
    }
    sync_ok = 1;

    for (l = 0; l < instance->lanes; ++l) {
        thr_data[l].instance = instance;
        thr_data[l].gate = &gate;
        thr_data[l].barrier = &sync;
        thr_data[l].lane = l;
        thr_data[l].sync_error = 0;
#ifdef ARGON2_EXPERIMENT_TEST_HOOKS
        if (g_inject_fail_create_at == (long)l) {
            fprintf(stderr,
                    "argon2: injected pthread_create failure at worker %u\n",
                    (unsigned)l);
            spawn_rc = ARGON2_THREAD_FAIL;
            break;
        }
#endif
        if (argon2_thread_create(&thread[l], &fill_lane_thr,
                                 (void *)&thr_data[l])) {
            fprintf(stderr, "argon2: pthread_create(%u) failed\n",
                    (unsigned)l);
            spawn_rc = ARGON2_THREAD_FAIL;
            break;
        }
        ++spawned;
    }

    if (spawn_rc != ARGON2_OK) {
        /* Some workers may be waiting at the gate or, if the gate already
         * released, at the sync barrier. Break both and join everything that
         * started. */
        argon2_exp_barrier_break(&gate);
        argon2_exp_barrier_break(&sync);
        argon2_exp_join_range(thread, 0, spawned);
        rc = ARGON2_THREAD_FAIL;
        goto fail;
    }

    /* All workers are alive and waiting at the gate. Release them. */
#ifdef ARGON2_EXPERIMENT_TEST_HOOKS
    if (g_inject_fail_main_gate) {
        /* Simulate a pthread_mutex_lock() failure in the MAIN thread's gate
         * wait: the gate is broken, every spawned worker is joined, and the
         * instance memory is released below. */
        fprintf(stderr, "argon2: injected main-thread gate failure\n");
        argon2_exp_barrier_break(&gate);
        argon2_exp_barrier_break(&sync);
        argon2_exp_join_range(thread, 0, (unsigned)instance->lanes);
        rc = ARGON2_THREAD_FAIL;
    } else
#endif
    if (argon2_exp_barrier_wait(&gate) != 0) {
        /* A worker failed during the gate (e.g. a real mutex/lock failure).
         * Release both barriers and join every spawned worker before the
         * synchronization objects are destroyed and the worker data freed. */
        argon2_exp_barrier_break(&gate);
        argon2_exp_barrier_break(&sync);
        argon2_exp_join_range(thread, 0, (unsigned)instance->lanes);
        rc = ARGON2_THREAD_FAIL;
    } else {
        argon2_exp_join_range(thread, 0, (unsigned)instance->lanes);
        for (l = 0; l < instance->lanes; ++l) {
            if (thr_data[l].sync_error) {
                rc = ARGON2_THREAD_FAIL;
            }
        }
    }

fail:
    /* Every recoverable path above has joined all spawned workers before this
     * point, so it is safe to destroy the synchronization objects and free
     * the worker data. */
    if (sync_ok) {
        argon2_exp_barrier_destroy(&sync);
    }
    if (gate_ok) {
        argon2_exp_barrier_destroy(&gate);
    }
    if (thread != NULL) {
        free(thread);
    }
    if (thr_data != NULL) {
        free(thr_data);
    }
    if (rc != ARGON2_OK && instance->memory != NULL &&
        instance->context_ptr != NULL) {
        /* Recoverable experimental failure: securely wipe and release the
         * Argon2 instance memory through the context's free callback
         * (custom allocators included). finalize() is not reached because
         * argon2_ctx returns the error first, so nothing is freed twice. */
        free_memory(instance->context_ptr, (uint8_t *)instance->memory,
                    instance->memory_blocks, sizeof(block));
        instance->memory = NULL;
    }
    return rc;
}

#endif /* ARGON2_EXPERIMENT_PERSISTENT_WORKERS */

/* Multi-threaded version for p > 1 case */
static int fill_memory_blocks_mt(argon2_instance_t *instance) {
#if defined(ARGON2_EXPERIMENT_PERSISTENT_WORKERS) && defined(__linux__) && \
    !defined(_WIN32) && !defined(ARGON2_NO_THREADS) && !defined(GENKAT)
    /* Experimental: one persistent worker per lane for the lanes == threads
     * case (e.g. the t=3, m=65536 KiB, p=4 workload). Any unsupported
     * configuration falls through to the original implementation. */
    if (instance->lanes == instance->threads && instance->lanes >= 2) {
        return fill_memory_blocks_mt_persistent(instance);
    }
#endif
    uint32_t r, s;
    argon2_thread_handle_t *thread = NULL;
    argon2_thread_data *thr_data = NULL;
    int rc = ARGON2_OK;

    /* 1. Allocating space for threads */
    thread = calloc(instance->lanes, sizeof(argon2_thread_handle_t));
    if (thread == NULL) {
        rc = ARGON2_MEMORY_ALLOCATION_ERROR;
        goto fail;
    }

    thr_data = calloc(instance->lanes, sizeof(argon2_thread_data));
    if (thr_data == NULL) {
        rc = ARGON2_MEMORY_ALLOCATION_ERROR;
        goto fail;
    }

    for (r = 0; r < instance->passes; ++r) {
        for (s = 0; s < ARGON2_SYNC_POINTS; ++s) {
            uint32_t l, ll;

            /* 2. Calling threads */
            for (l = 0; l < instance->lanes; ++l) {
                argon2_position_t position;

                /* 2.1 Join a thread if limit is exceeded */
                if (l >= instance->threads) {
                    if (argon2_thread_join(thread[l - instance->threads])) {
                        rc = ARGON2_THREAD_FAIL;
                        goto fail;
                    }
                }

                /* 2.2 Create thread */
                position.pass = r;
                position.lane = l;
                position.slice = (uint8_t)s;
                position.index = 0;
                thr_data[l].instance_ptr =
                    instance; /* preparing the thread input */
                memcpy(&(thr_data[l].pos), &position,
                       sizeof(argon2_position_t));
                if (argon2_thread_create(&thread[l], &fill_segment_thr,
                                         (void *)&thr_data[l])) {
                    /* Wait for already running threads */
                    for (ll = 0; ll < l; ++ll)
                        argon2_thread_join(thread[ll]);
                    rc = ARGON2_THREAD_FAIL;
                    goto fail;
                }

                /* fill_segment(instance, position); */
                /*Non-thread equivalent of the lines above */
            }

            /* 3. Joining remaining threads */
            for (l = instance->lanes - instance->threads; l < instance->lanes;
                 ++l) {
                if (argon2_thread_join(thread[l])) {
                    rc = ARGON2_THREAD_FAIL;
                    goto fail;
                }
            }
        }

#ifdef GENKAT
        internal_kat(instance, r); /* Print all memory blocks */
#endif
    }

fail:
    if (thread != NULL) {
        free(thread);
    }
    if (thr_data != NULL) {
        free(thr_data);
    }
    return rc;
}

#endif /* ARGON2_NO_THREADS */

int fill_memory_blocks(argon2_instance_t *instance) {
	if (instance == NULL || instance->lanes == 0) {
	    return ARGON2_INCORRECT_PARAMETER;
    }
#if defined(ARGON2_NO_THREADS)
    return fill_memory_blocks_st(instance);
#else
    return instance->threads == 1 ?
			fill_memory_blocks_st(instance) : fill_memory_blocks_mt(instance);
#endif
}

int validate_inputs(const argon2_context *context) {
    if (NULL == context) {
        return ARGON2_INCORRECT_PARAMETER;
    }

    if (NULL == context->out) {
        return ARGON2_OUTPUT_PTR_NULL;
    }

    /* Validate output length */
    if (ARGON2_MIN_OUTLEN > context->outlen) {
        return ARGON2_OUTPUT_TOO_SHORT;
    }

    if (ARGON2_MAX_OUTLEN < context->outlen) {
        return ARGON2_OUTPUT_TOO_LONG;
    }

    /* Validate password (required param) */
    if (NULL == context->pwd) {
        if (0 != context->pwdlen) {
            return ARGON2_PWD_PTR_MISMATCH;
        }
    }

    if (ARGON2_MIN_PWD_LENGTH > context->pwdlen) {
      return ARGON2_PWD_TOO_SHORT;
    }

    if (ARGON2_MAX_PWD_LENGTH < context->pwdlen) {
        return ARGON2_PWD_TOO_LONG;
    }

    /* Validate salt (required param) */
    if (NULL == context->salt) {
        if (0 != context->saltlen) {
            return ARGON2_SALT_PTR_MISMATCH;
        }
    }

    if (ARGON2_MIN_SALT_LENGTH > context->saltlen) {
        return ARGON2_SALT_TOO_SHORT;
    }

    if (ARGON2_MAX_SALT_LENGTH < context->saltlen) {
        return ARGON2_SALT_TOO_LONG;
    }

    /* Validate secret (optional param) */
    if (NULL == context->secret) {
        if (0 != context->secretlen) {
            return ARGON2_SECRET_PTR_MISMATCH;
        }
    } else {
        if (ARGON2_MIN_SECRET > context->secretlen) {
            return ARGON2_SECRET_TOO_SHORT;
        }
        if (ARGON2_MAX_SECRET < context->secretlen) {
            return ARGON2_SECRET_TOO_LONG;
        }
    }

    /* Validate associated data (optional param) */
    if (NULL == context->ad) {
        if (0 != context->adlen) {
            return ARGON2_AD_PTR_MISMATCH;
        }
    } else {
        if (ARGON2_MIN_AD_LENGTH > context->adlen) {
            return ARGON2_AD_TOO_SHORT;
        }
        if (ARGON2_MAX_AD_LENGTH < context->adlen) {
            return ARGON2_AD_TOO_LONG;
        }
    }

    /* Validate memory cost */
    if (ARGON2_MIN_MEMORY > context->m_cost) {
        return ARGON2_MEMORY_TOO_LITTLE;
    }

    if (ARGON2_MAX_MEMORY < context->m_cost) {
        return ARGON2_MEMORY_TOO_MUCH;
    }

    if (context->m_cost < 8 * context->lanes) {
        return ARGON2_MEMORY_TOO_LITTLE;
    }

    /* Validate time cost */
    if (ARGON2_MIN_TIME > context->t_cost) {
        return ARGON2_TIME_TOO_SMALL;
    }

    if (ARGON2_MAX_TIME < context->t_cost) {
        return ARGON2_TIME_TOO_LARGE;
    }

    /* Validate lanes */
    if (ARGON2_MIN_LANES > context->lanes) {
        return ARGON2_LANES_TOO_FEW;
    }

    if (ARGON2_MAX_LANES < context->lanes) {
        return ARGON2_LANES_TOO_MANY;
    }

    /* Validate threads */
    if (ARGON2_MIN_THREADS > context->threads) {
        return ARGON2_THREADS_TOO_FEW;
    }

    if (ARGON2_MAX_THREADS < context->threads) {
        return ARGON2_THREADS_TOO_MANY;
    }

    if (NULL != context->allocate_cbk && NULL == context->free_cbk) {
        return ARGON2_FREE_MEMORY_CBK_NULL;
    }

    if (NULL == context->allocate_cbk && NULL != context->free_cbk) {
        return ARGON2_ALLOCATE_MEMORY_CBK_NULL;
    }

    return ARGON2_OK;
}

void fill_first_blocks(uint8_t *blockhash, const argon2_instance_t *instance) {
    uint32_t l;
    /* Make the first and second block in each lane as G(H0||0||i) or
       G(H0||1||i) */
    uint8_t blockhash_bytes[ARGON2_BLOCK_SIZE];
    for (l = 0; l < instance->lanes; ++l) {

        store32(blockhash + ARGON2_PREHASH_DIGEST_LENGTH, 0);
        store32(blockhash + ARGON2_PREHASH_DIGEST_LENGTH + 4, l);
        blake2b_long(blockhash_bytes, ARGON2_BLOCK_SIZE, blockhash,
                     ARGON2_PREHASH_SEED_LENGTH);
        load_block(&instance->memory[l * instance->lane_length + 0],
                   blockhash_bytes);

        store32(blockhash + ARGON2_PREHASH_DIGEST_LENGTH, 1);
        blake2b_long(blockhash_bytes, ARGON2_BLOCK_SIZE, blockhash,
                     ARGON2_PREHASH_SEED_LENGTH);
        load_block(&instance->memory[l * instance->lane_length + 1],
                   blockhash_bytes);
    }
    clear_internal_memory(blockhash_bytes, ARGON2_BLOCK_SIZE);
}

void initial_hash(uint8_t *blockhash, argon2_context *context,
                  argon2_type type) {
    blake2b_state BlakeHash;
    uint8_t value[sizeof(uint32_t)];

    if (NULL == context || NULL == blockhash) {
        return;
    }

    blake2b_init(&BlakeHash, ARGON2_PREHASH_DIGEST_LENGTH);

    store32(&value, context->lanes);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    store32(&value, context->outlen);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    store32(&value, context->m_cost);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    store32(&value, context->t_cost);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    store32(&value, context->version);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    store32(&value, (uint32_t)type);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    store32(&value, context->pwdlen);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    if (context->pwd != NULL) {
        blake2b_update(&BlakeHash, (const uint8_t *)context->pwd,
                       context->pwdlen);

        if (context->flags & ARGON2_FLAG_CLEAR_PASSWORD) {
            secure_wipe_memory(context->pwd, context->pwdlen);
            context->pwdlen = 0;
        }
    }

    store32(&value, context->saltlen);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    if (context->salt != NULL) {
        blake2b_update(&BlakeHash, (const uint8_t *)context->salt,
                       context->saltlen);
    }

    store32(&value, context->secretlen);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    if (context->secret != NULL) {
        blake2b_update(&BlakeHash, (const uint8_t *)context->secret,
                       context->secretlen);

        if (context->flags & ARGON2_FLAG_CLEAR_SECRET) {
            secure_wipe_memory(context->secret, context->secretlen);
            context->secretlen = 0;
        }
    }

    store32(&value, context->adlen);
    blake2b_update(&BlakeHash, (const uint8_t *)&value, sizeof(value));

    if (context->ad != NULL) {
        blake2b_update(&BlakeHash, (const uint8_t *)context->ad,
                       context->adlen);
    }

    blake2b_final(&BlakeHash, blockhash, ARGON2_PREHASH_DIGEST_LENGTH);
}

int initialize(argon2_instance_t *instance, argon2_context *context) {
    uint8_t blockhash[ARGON2_PREHASH_SEED_LENGTH];
    int result = ARGON2_OK;

    if (instance == NULL || context == NULL)
        return ARGON2_INCORRECT_PARAMETER;
    instance->context_ptr = context;

    /* 1. Memory allocation */
    result = allocate_memory(context, (uint8_t **)&(instance->memory),
                             instance->memory_blocks, sizeof(block));
    if (result != ARGON2_OK) {
        return result;
    }

    /* 2. Initial hashing */
    /* H_0 + 8 extra bytes to produce the first blocks */
    /* uint8_t blockhash[ARGON2_PREHASH_SEED_LENGTH]; */
    /* Hashing all inputs */
    initial_hash(blockhash, context, instance->type);
    /* Zeroing 8 extra bytes */
    clear_internal_memory(blockhash + ARGON2_PREHASH_DIGEST_LENGTH,
                          ARGON2_PREHASH_SEED_LENGTH -
                              ARGON2_PREHASH_DIGEST_LENGTH);

#ifdef GENKAT
    initial_kat(blockhash, context, instance->type);
#endif

    /* 3. Creating first blocks, we always have at least two blocks in a slice
     */
    fill_first_blocks(blockhash, instance);
    /* Clearing the hash */
    clear_internal_memory(blockhash, ARGON2_PREHASH_SEED_LENGTH);

    return ARGON2_OK;
}
