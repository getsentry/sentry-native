#include "sentry_core.h"
#include "sentry_sync.h"
#include "sentry_testsupport.h"
#include "sentry_utils.h"
#include <limits.h>

#define RWLOCK_WAIT_TIMEOUT_MS 2000

static bool
wait_for_atomic_value(volatile long *value, long expected)
{
    uint64_t deadline = sentry__monotonic_time() + RWLOCK_WAIT_TIMEOUT_MS;
    while (sentry__atomic_fetch(value) != expected) {
        if (sentry__monotonic_time() >= deadline) {
            return false;
        }
        sentry__thread_yield();
        sleep_ms(1);
    }
    return true;
}

#ifdef SENTRY__RWLOCK_INIT_DYN
SENTRY__RWLOCK_INIT_DYN(static_rwlock)
#else
static sentry_rwlock_t static_rwlock = SENTRY__RWLOCK_INIT;
#endif

SENTRY_TEST(rwlock_static_init)
{
    SENTRY__RWLOCK_INIT_DYN_ONCE(static_rwlock);

    sentry__rwlock_read_lock(&static_rwlock);
    sentry__rwlock_read_unlock(&static_rwlock);

    sentry__rwlock_write_lock(&static_rwlock);
    sentry__rwlock_write_unlock(&static_rwlock);
}

typedef struct {
    sentry_rwlock_t *rwlock;
    volatile long start;
    volatile long release;
    volatile long entered;
    volatile long active_readers;
} rwlock_readers_state_t;

SENTRY_THREAD_FN
rwlock_reader_thread(void *data)
{
    rwlock_readers_state_t *state = (rwlock_readers_state_t *)data;
    while (!sentry__atomic_fetch(&state->start)) {
        sentry__thread_yield();
    }

    sentry__rwlock_read_lock(state->rwlock);
    sentry__atomic_fetch_and_add(&state->active_readers, 1);
    sentry__atomic_fetch_and_add(&state->entered, 1);
    while (!sentry__atomic_fetch(&state->release)) {
        sentry__thread_yield();
    }
    sentry__atomic_fetch_and_add(&state->active_readers, -1);
    sentry__rwlock_read_unlock(state->rwlock);
    return 0;
}

SENTRY_TEST(rwlock_shared_readers)
{
    enum { NUM_READERS = 8 };

    sentry_rwlock_t rwlock;
    sentry__rwlock_init(&rwlock);

    rwlock_readers_state_t state = { &rwlock, 0, 0, 0, 0 };
    sentry_threadid_t threads[NUM_READERS];
    for (int i = 0; i < NUM_READERS; i++) {
        sentry__thread_init(&threads[i]);
        TEST_CHECK_INT_EQUAL(
            sentry__thread_spawn(&threads[i], rwlock_reader_thread, &state), 0);
    }

    sentry__atomic_store(&state.start, 1);
    TEST_CHECK(wait_for_atomic_value(&state.entered, NUM_READERS));
    TEST_CHECK_INT_EQUAL(
        sentry__atomic_fetch(&state.active_readers), NUM_READERS);

    sentry__atomic_store(&state.release, 1);
    for (int i = 0; i < NUM_READERS; i++) {
        sentry__thread_join(threads[i]);
    }

    sentry__rwlock_free(&rwlock);
}

typedef struct {
    sentry_rwlock_t *rwlock;
    bool write;
    volatile long attempting;
    volatile long entered;
    volatile long release;
} rwlock_waiter_state_t;

SENTRY_THREAD_FN
rwlock_waiter_thread(void *data)
{
    rwlock_waiter_state_t *state = (rwlock_waiter_state_t *)data;
    sentry__atomic_store(&state->attempting, 1);
    if (state->write) {
        sentry__rwlock_write_lock(state->rwlock);
    } else {
        sentry__rwlock_read_lock(state->rwlock);
    }
    sentry__atomic_store(&state->entered, 1);
    while (!sentry__atomic_fetch(&state->release)) {
        sentry__thread_yield();
    }
    if (state->write) {
        sentry__rwlock_write_unlock(state->rwlock);
    } else {
        sentry__rwlock_read_unlock(state->rwlock);
    }
    return 0;
}

static void
check_rwlock_blocks_waiter(bool holder_write, bool waiter_write)
{
    sentry_rwlock_t rwlock;
    sentry__rwlock_init(&rwlock);

    if (holder_write) {
        sentry__rwlock_write_lock(&rwlock);
    } else {
        sentry__rwlock_read_lock(&rwlock);
    }

    rwlock_waiter_state_t state = { &rwlock, waiter_write, 0, 0, 0 };
    sentry_threadid_t thread;
    sentry__thread_init(&thread);
    TEST_CHECK_INT_EQUAL(
        sentry__thread_spawn(&thread, rwlock_waiter_thread, &state), 0);

    TEST_CHECK(wait_for_atomic_value(&state.attempting, 1));
    sleep_ms(100);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.entered), 0);

    if (holder_write) {
        sentry__rwlock_write_unlock(&rwlock);
    } else {
        sentry__rwlock_read_unlock(&rwlock);
    }

    TEST_CHECK(wait_for_atomic_value(&state.entered, 1));
    sentry__atomic_store(&state.release, 1);
    sentry__thread_join(thread);

    sentry__rwlock_free(&rwlock);
}

SENTRY_TEST(rwlock_read_blocks_writer)
{
    check_rwlock_blocks_waiter(false /* read */, true /* write */);
}

SENTRY_TEST(rwlock_write_blocks_reader)
{
    check_rwlock_blocks_waiter(true /* write */, false /* read */);
}

SENTRY_TEST(rwlock_write_blocks_writer)
{
    check_rwlock_blocks_waiter(true /* write */, true /* write */);
}

typedef struct {
    sentry_rwlock_t *rwlock;
    volatile long start;
    volatile long writers_done;
    volatile long failed;
    long writers_total;
    long counter;
} rwlock_stress_state_t;

SENTRY_THREAD_FN
rwlock_stress_writer_thread(void *data)
{
    rwlock_stress_state_t *state = (rwlock_stress_state_t *)data;
    while (!sentry__atomic_fetch(&state->start)) {
        sentry__thread_yield();
    }

    for (int i = 0; i < 1000; i++) {
        sentry__rwlock_write_lock(state->rwlock);
        state->counter++;
        sentry__rwlock_write_unlock(state->rwlock);
        if (i % 16 == 0) {
            sentry__thread_yield();
        }
    }
    sentry__atomic_fetch_and_add(&state->writers_done, 1);
    return 0;
}

SENTRY_THREAD_FN
rwlock_stress_reader_thread(void *data)
{
    rwlock_stress_state_t *state = (rwlock_stress_state_t *)data;
    long previous = 0;
    while (!sentry__atomic_fetch(&state->start)) {
        sentry__thread_yield();
    }

    while (sentry__atomic_fetch(&state->writers_done) < state->writers_total) {
        sentry__rwlock_read_lock(state->rwlock);
        long current = state->counter;
        sentry__rwlock_read_unlock(state->rwlock);
        if (current < previous) {
            sentry__atomic_store(&state->failed, 1);
        }
        previous = current;
        sentry__thread_yield();
    }
    return 0;
}

SENTRY_TEST(rwlock_stress)
{
    enum { NUM_WRITERS = 4, NUM_READERS = 4 };

    sentry_rwlock_t rwlock;
    sentry__rwlock_init(&rwlock);

    rwlock_stress_state_t state = { &rwlock, 0, 0, 0, NUM_WRITERS, 0 };
    sentry_threadid_t writers[NUM_WRITERS];
    sentry_threadid_t readers[NUM_READERS];

    for (int i = 0; i < NUM_WRITERS; i++) {
        sentry__thread_init(&writers[i]);
        TEST_CHECK_INT_EQUAL(sentry__thread_spawn(&writers[i],
                                 rwlock_stress_writer_thread, &state),
            0);
    }
    for (int i = 0; i < NUM_READERS; i++) {
        sentry__thread_init(&readers[i]);
        TEST_CHECK_INT_EQUAL(sentry__thread_spawn(&readers[i],
                                 rwlock_stress_reader_thread, &state),
            0);
    }

    sentry__atomic_store(&state.start, 1);
    for (int i = 0; i < NUM_WRITERS; i++) {
        sentry__thread_join(writers[i]);
    }
    for (int i = 0; i < NUM_READERS; i++) {
        sentry__thread_join(readers[i]);
    }

    TEST_CHECK_INT_EQUAL(state.counter, NUM_WRITERS * 1000);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.failed), 0);

    sentry__rwlock_free(&rwlock);
}

struct task_state {
    int executed;
    bool running;
};

static void
task_func(void *data, void *UNUSED(state))
{
    struct task_state *state = data;
    state->executed++;
}

static void
cleanup_func(void *data)
{
    struct task_state *state = data;
    state->running = false;
}

SENTRY_TEST(background_worker)
{
    for (size_t i = 0; i < 100; i++) {
        sentry_bgworker_t *bgw = sentry__bgworker_new(NULL, NULL);
        TEST_ASSERT(!!bgw);

        sentry__bgworker_start(bgw);

        struct task_state ts;
        ts.executed = 0;
        ts.running = true;
        for (size_t j = 0; j < 10; j++) {
            sentry__bgworker_submit(bgw, task_func, cleanup_func, &ts);
        }

        TEST_CHECK_INT_EQUAL(sentry__bgworker_shutdown(bgw, 5000), 0);
        sentry__bgworker_decref(bgw);

        TEST_CHECK_INT_EQUAL(ts.executed, 10);
        TEST_CHECK(!ts.running);
    }
}

static void
sleep_task(void *UNUSED(data), void *UNUSED(state))
{
    sleep_s(1);
}

static sentry_cond_t trailing_task_done;
#ifdef SENTRY__MUTEX_INIT_DYN
SENTRY__MUTEX_INIT_DYN(executed_lock)
#else
static sentry_mutex_t executed_lock = SENTRY__MUTEX_INIT;
#endif

static void
trailing_task(void *data, void *UNUSED(state))
{
    SENTRY__MUTEX_INIT_DYN_ONCE(executed_lock);

    sentry__mutex_lock(&executed_lock);
    bool *executed = (bool *)data;
    *executed = true;
    sentry__cond_wake(&trailing_task_done);
    sentry__mutex_unlock(&executed_lock);
}

static bool
drop_lessthan(void *task, void *data)
{
    return (size_t)task < (size_t)data;
}

static bool
drop_greaterthan(void *task, void *data)
{
    return (size_t)task > (size_t)data;
}

static bool
collect(void *task, void *data)
{
    sentry_value_t *list = (sentry_value_t *)data;
    sentry_value_append(*list, sentry_value_new_int32((int32_t)(size_t)task));
    return true;
}

SENTRY_TEST(task_queue)
{
    SENTRY__MUTEX_INIT_DYN_ONCE(executed_lock);

    sentry__cond_init(&trailing_task_done);
    sentry_bgworker_t *bgw = sentry__bgworker_new(NULL, NULL);
    TEST_ASSERT(!!bgw);
    sentry__bgworker_submit(bgw, sleep_task, NULL, NULL);
    sentry__bgworker_decref(bgw);

    bgw = sentry__bgworker_new(NULL, NULL);
    TEST_ASSERT(!!bgw);

    // submit before starting
    for (size_t i = 0; i < 20; i++) {
        sentry__bgworker_submit(bgw, sleep_task, NULL, (void *)(i % 10));
    }

    sentry__bgworker_start(bgw);

    size_t dropped = 0;
    dropped = sentry__bgworker_foreach_matching(
        bgw, sleep_task, drop_lessthan, (void *)4);
    TEST_CHECK_INT_EQUAL(dropped, 8);
    dropped = sentry__bgworker_foreach_matching(
        bgw, sleep_task, drop_greaterthan, (void *)6);
    TEST_CHECK_INT_EQUAL(dropped, 6);

    int shutdown = sentry__bgworker_shutdown(bgw, 500);
    TEST_CHECK_INT_EQUAL(shutdown, 1);

    // submit another task to the worker which is still in shutdown
    bool executed_after_shutdown = false;
    sentry__bgworker_submit(bgw, trailing_task, NULL, &executed_after_shutdown);

    sentry_value_t list = sentry_value_new_list();
    dropped
        = sentry__bgworker_foreach_matching(bgw, sleep_task, collect, &list);
    TEST_CHECK_INT_EQUAL(dropped, 6);
    TEST_CHECK_JSON_VALUE(list, "[4,5,6,4,5,6]");
    sentry_value_decref(list);

    sentry__bgworker_decref(bgw);

    // wait for the trailing task to be finished
    sentry__mutex_lock(&executed_lock);
    sentry__cond_wait_timeout(&trailing_task_done, &executed_lock, 1000);
    TEST_CHECK(executed_after_shutdown);
    sentry__cond_free(&trailing_task_done);
    sentry__mutex_unlock(&executed_lock);
}

static void
noop_task(void *UNUSED(data), void *UNUSED(state))
{
}

static void
incr_cleanup(void *data)
{
    (*(int *)data)++;
}

static sentry_cond_t blocker_signal;
#ifdef SENTRY__MUTEX_INIT_DYN
SENTRY__MUTEX_INIT_DYN(blocker_lock)
#else
static sentry_mutex_t blocker_lock = SENTRY__MUTEX_INIT;
#endif
static bool blocker_released;
static volatile long blocker_started;

static void
blocker_task(void *UNUSED(data), void *UNUSED(state))
{
    SENTRY__MUTEX_INIT_DYN_ONCE(blocker_lock);
    sentry__mutex_lock(&blocker_lock);
    while (!blocker_released) {
        sentry__cond_wait_timeout(&blocker_signal, &blocker_lock, 100);
    }
    sentry__mutex_unlock(&blocker_lock);
}

SENTRY_TEST(bgworker_flush)
{
    SENTRY__MUTEX_INIT_DYN_ONCE(blocker_lock);
    sentry__cond_init(&blocker_signal);
    blocker_released = false;

    sentry_bgworker_t *bgw = sentry__bgworker_new(NULL, NULL);
    TEST_ASSERT(!!bgw);
    sentry__bgworker_submit(bgw, blocker_task, NULL, NULL);

    sentry__bgworker_start(bgw);

    // first flush times out
    int flush = sentry__bgworker_flush(bgw, 500);
    TEST_CHECK_INT_EQUAL(flush, 1);

    sentry__mutex_lock(&blocker_lock);
    blocker_released = true;
    sentry__cond_wake(&blocker_signal);
    sentry__mutex_unlock(&blocker_lock);

    // second flush succeeds
    flush = sentry__bgworker_flush(bgw, 5000);
    TEST_CHECK_INT_EQUAL(flush, 0);

    int shutdown = sentry__bgworker_shutdown(bgw, 500);
    TEST_CHECK_INT_EQUAL(shutdown, 0);
    sentry__bgworker_decref(bgw);
    sentry__cond_free(&blocker_signal);
}

struct order_state {
    int order[10];
    int count;
};

static void
record_order_task(void *data, void *_state)
{
    struct order_state *state = (struct order_state *)_state;
    state->order[state->count++] = (int)(size_t)data;
}

SENTRY_TEST(bgworker_task_delay)
{
    struct order_state os;
    os.count = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(&os, NULL);
    TEST_ASSERT(!!bgw);

    uint64_t before = sentry__monotonic_time();
    sentry__bgworker_submit_delayed(
        bgw, record_order_task, NULL, (void *)1, 50);

    sentry__bgworker_start(bgw);
    TEST_CHECK_INT_EQUAL(sentry__bgworker_flush(bgw, 500), 0);
    uint64_t after = sentry__monotonic_time();

    TEST_CHECK_INT_EQUAL(os.count, 1);
    TEST_CHECK_INT_EQUAL(os.order[0], 1);
    TEST_CHECK(after - before >= 50);

    sentry__bgworker_shutdown(bgw, 500);
    sentry__bgworker_decref(bgw);
}

SENTRY_TEST(bgworker_delayed_flush)
{
    struct order_state os;
    os.count = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(&os, NULL);
    TEST_ASSERT(!!bgw);

    uint64_t base = sentry__monotonic_time();

    // immediate + eligible delayed + far-future delayed
    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)1, base);
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)2, base + 50);
    sentry__bgworker_submit_delayed(
        bgw, record_order_task, NULL, (void *)3, UINT64_MAX);

    sentry__bgworker_start(bgw);

    // flush covers the immediate and the 50ms task but skips the far-future one
    TEST_CHECK_INT_EQUAL(sentry__bgworker_flush(bgw, 2000), 0);
    TEST_CHECK_INT_EQUAL(os.count, 2);
    TEST_CHECK_INT_EQUAL(os.order[0], 1);
    TEST_CHECK_INT_EQUAL(os.order[1], 2);

    sentry__bgworker_shutdown(bgw, 500);
    sentry__bgworker_decref(bgw);
}

SENTRY_TEST(bgworker_delayed_tasks)
{
    struct order_state os;
    os.count = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(&os, NULL);
    TEST_ASSERT(!!bgw);

    // submit_at with a fixed base so ordering is deterministic regardless
    // of OS preemption between submissions (submit_delayed reads the clock
    // per call, so a pause between calls could shift execute_after values
    // and change the expected sort order)
    uint64_t base = sentry__monotonic_time();

    // all tasks sorted by execute_after: immediate (0) first, then delayed
    // by deadline
    //
    // queue after each submit:
    //   i(1)
    //   i(1) d100(3)
    //   i(1) i(6) d100(3)
    //   i(1) i(6) d50(2) d100(3)
    //   i(1) i(6) i(7) d50(2) d100(3)
    //   i(1) i(6) i(7) d50(2) d100(3) d200(5)
    //   i(1) i(6) i(7) d50(2) d100(3) d150(4) d200(5)
    //   i(1) i(6) i(7) i(8) d50(2) d100(3) d150(4) d200(5)
    //   i(1) i(6) i(7) i(8) d50(2) d75(9) d100(3) d150(4) d200(5)
    //   i(1) i(6) i(7) i(8) i(10) d50(2) d75(9) d100(3) d150(4) d200(5)
    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)1, base);
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)3, base + 100);
    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)6, base);
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)2, base + 50);
    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)7, base);
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)5, base + 200);
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)4, base + 150);
    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)8, base);
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)9, base + 75);
    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)10, base);

    sentry__bgworker_start(bgw);
    TEST_CHECK_INT_EQUAL(sentry__bgworker_flush(bgw, 5000), 0);

    // all tasks execute: immediate first, then delayed in deadline order
    TEST_CHECK_INT_EQUAL(os.count, 10);
    TEST_CHECK_INT_EQUAL(os.order[0], 1);
    TEST_CHECK_INT_EQUAL(os.order[1], 6);
    TEST_CHECK_INT_EQUAL(os.order[2], 7);
    TEST_CHECK_INT_EQUAL(os.order[3], 8);
    TEST_CHECK_INT_EQUAL(os.order[4], 10);
    TEST_CHECK_INT_EQUAL(os.order[5], 2);
    TEST_CHECK_INT_EQUAL(os.order[6], 9);
    TEST_CHECK_INT_EQUAL(os.order[7], 3);
    TEST_CHECK_INT_EQUAL(os.order[8], 4);
    TEST_CHECK_INT_EQUAL(os.order[9], 5);

    sentry__bgworker_shutdown(bgw, 500);
    sentry__bgworker_decref(bgw);
}

SENTRY_TEST(bgworker_delayed_priority)
{
    SENTRY__MUTEX_INIT_DYN_ONCE(blocker_lock);
    sentry__cond_init(&blocker_signal);
    blocker_released = false;

    struct order_state os;
    os.count = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(&os, NULL);
    TEST_ASSERT(!!bgw);

    // blocker holds the worker busy
    sentry__bgworker_submit(bgw, blocker_task, NULL, NULL);
    // delayed task queued behind the blocker
    sentry__bgworker_submit_delayed(
        bgw, record_order_task, NULL, (void *)1, 50);

    sentry__bgworker_start(bgw);

    // wait for the delayed task to become ready
    sleep_ms(100);

    // submit an immediate task — should NOT bypass the ready delayed task
    sentry__bgworker_submit(bgw, record_order_task, NULL, (void *)2);

    // release the blocker
    sentry__mutex_lock(&blocker_lock);
    blocker_released = true;
    sentry__cond_wake(&blocker_signal);
    sentry__mutex_unlock(&blocker_lock);

    TEST_CHECK_INT_EQUAL(sentry__bgworker_shutdown(bgw, 5000), 0);

    TEST_CHECK_INT_EQUAL(os.count, 2);
    TEST_CHECK_INT_EQUAL(os.order[0], 1); // delayed (was ready first)
    TEST_CHECK_INT_EQUAL(os.order[1], 2); // immediate (submitted later)

    sentry__bgworker_decref(bgw);
    sentry__cond_free(&blocker_signal);
}

static void
blocking_record_task(void *data, void *_state)
{
    struct order_state *state = (struct order_state *)_state;
    state->order[state->count++] = (int)(size_t)data;
    sentry__atomic_store(&blocker_started, 1);

    SENTRY__MUTEX_INIT_DYN_ONCE(blocker_lock);
    sentry__mutex_lock(&blocker_lock);
    while (!blocker_released) {
        sentry__cond_wait_timeout(&blocker_signal, &blocker_lock, 100);
    }
    sentry__mutex_unlock(&blocker_lock);
}

SENTRY_TEST(bgworker_delayed_current)
{
    SENTRY__MUTEX_INIT_DYN_ONCE(blocker_lock);
    sentry__cond_init(&blocker_signal);
    blocker_released = false;
    blocker_started = 0;

    struct order_state os;
    os.count = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(&os, NULL);
    TEST_ASSERT(!!bgw);

    // head task that blocks and records execution
    sentry__bgworker_submit(bgw, blocking_record_task, NULL, (void *)1);

    sentry__bgworker_start(bgw);
    TEST_CHECK(wait_for_atomic_value(&blocker_started, 1));

    // submit_at(0) would insert before head without the current_task guard
    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)2, 0);

    sentry__mutex_lock(&blocker_lock);
    blocker_released = true;
    sentry__cond_wake(&blocker_signal);
    sentry__mutex_unlock(&blocker_lock);

    TEST_CHECK_INT_EQUAL(sentry__bgworker_shutdown(bgw, 5000), 0);

    // head task must not be re-executed
    TEST_CHECK_INT_EQUAL(os.count, 2);
    TEST_CHECK_INT_EQUAL(os.order[0], 1);
    TEST_CHECK_INT_EQUAL(os.order[1], 2);

    sentry__bgworker_decref(bgw);
    sentry__cond_free(&blocker_signal);
}

SENTRY_TEST(bgworker_delayed_head)
{
    struct order_state os;
    os.count = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(&os, NULL);
    TEST_ASSERT(!!bgw);

    uint64_t base = sentry__monotonic_time();

    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)1, base);
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)2, base + 1);
    // earlier than first_task -> triggers insert-before-head
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)3, base - 1);

    sentry__bgworker_start(bgw);
    TEST_CHECK_INT_EQUAL(sentry__bgworker_flush(bgw, 5000), 0);

    TEST_CHECK_INT_EQUAL(os.count, 3);
    TEST_CHECK_INT_EQUAL(os.order[0], 3);
    TEST_CHECK_INT_EQUAL(os.order[1], 1);
    TEST_CHECK_INT_EQUAL(os.order[2], 2);

    sentry__bgworker_shutdown(bgw, 500);
    sentry__bgworker_decref(bgw);
}

SENTRY_TEST(bgworker_delayed_drop_current)
{
    SENTRY__MUTEX_INIT_DYN_ONCE(blocker_lock);
    sentry__cond_init(&blocker_signal);
    blocker_released = false;
    blocker_started = 0;

    struct order_state os;
    os.count = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(&os, NULL);
    TEST_ASSERT(!!bgw);

    // A blocks the worker; B is queued behind
    sentry__bgworker_submit(bgw, blocking_record_task, NULL, (void *)1);
    sentry__bgworker_submit(bgw, record_order_task, NULL, (void *)2);

    sentry__bgworker_start(bgw);
    TEST_CHECK(wait_for_atomic_value(&blocker_started, 1));

    // drop the currently executing task A
    sentry__bgworker_foreach_matching(
        bgw, blocking_record_task, drop_lessthan, (void *)2);

    // without the fix, this links to stale current_task
    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)3, 0);

    sentry__mutex_lock(&blocker_lock);
    blocker_released = true;
    sentry__cond_wake(&blocker_signal);
    sentry__mutex_unlock(&blocker_lock);

    TEST_CHECK_INT_EQUAL(sentry__bgworker_shutdown(bgw, 5000), 0);

    TEST_CHECK_INT_EQUAL(os.count, 3);
    TEST_CHECK_INT_EQUAL(os.order[0], 1);
    TEST_CHECK_INT_EQUAL(os.order[1], 3);
    TEST_CHECK_INT_EQUAL(os.order[2], 2);

    sentry__bgworker_decref(bgw);
    sentry__cond_free(&blocker_signal);
}

SENTRY_TEST(bgworker_delayed_drop_next)
{
    SENTRY__MUTEX_INIT_DYN_ONCE(blocker_lock);
    sentry__cond_init(&blocker_signal);
    blocker_released = false;
    blocker_started = 0;

    struct order_state os;
    os.count = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(&os, NULL);
    TEST_ASSERT(!!bgw);

    // A blocks the worker; B and C are queued behind
    sentry__bgworker_submit(bgw, blocking_record_task, NULL, (void *)1);
    sentry__bgworker_submit(bgw, record_order_task, NULL, (void *)2);
    sentry__bgworker_submit(bgw, record_order_task, NULL, (void *)3);

    sentry__bgworker_start(bgw);
    TEST_CHECK(wait_for_atomic_value(&blocker_started, 1));

    // drop B (next after current_task A)
    sentry__bgworker_foreach_matching(
        bgw, record_order_task, drop_lessthan, (void *)3);

    // walks from current_task->next_task which must be valid
    sentry__bgworker_submit_at(bgw, record_order_task, NULL, (void *)4, 0);

    sentry__mutex_lock(&blocker_lock);
    blocker_released = true;
    sentry__cond_wake(&blocker_signal);
    sentry__mutex_unlock(&blocker_lock);

    TEST_CHECK_INT_EQUAL(sentry__bgworker_shutdown(bgw, 5000), 0);

    TEST_CHECK_INT_EQUAL(os.count, 3);
    TEST_CHECK_INT_EQUAL(os.order[0], 1);
    TEST_CHECK_INT_EQUAL(os.order[1], 4);
    TEST_CHECK_INT_EQUAL(os.order[2], 3);

    sentry__bgworker_decref(bgw);
    sentry__cond_free(&blocker_signal);
}

SENTRY_TEST(bgworker_delayed_cleanup)
{
    int cleaned = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(NULL, NULL);
    TEST_ASSERT(!!bgw);

    // immediate tasks (cleanup after execution)
    sentry__bgworker_submit(bgw, noop_task, incr_cleanup, &cleaned);
    sentry__bgworker_submit(bgw, noop_task, incr_cleanup, &cleaned);

    // far-future delayed tasks (discarded on shutdown, cleanup in decref)
    sentry__bgworker_submit_at(
        bgw, noop_task, incr_cleanup, &cleaned, UINT64_MAX);
    sentry__bgworker_submit_at(
        bgw, noop_task, incr_cleanup, &cleaned, UINT64_MAX);
    sentry__bgworker_submit_at(
        bgw, noop_task, incr_cleanup, &cleaned, UINT64_MAX);

    sentry__bgworker_start(bgw);
    TEST_CHECK_INT_EQUAL(sentry__bgworker_shutdown(bgw, 1000), 0);
    sentry__bgworker_decref(bgw);

    TEST_CHECK_INT_EQUAL(cleaned, 5);
}

SENTRY_TEST(bgworker_delayed_shutdown)
{
    struct order_state os;
    os.count = 0;

    sentry_bgworker_t *bgw = sentry__bgworker_new(&os, NULL);
    TEST_ASSERT(!!bgw);

    // immediate tasks
    sentry__bgworker_submit(bgw, record_order_task, NULL, (void *)1);
    sentry__bgworker_submit(bgw, record_order_task, NULL, (void *)2);
    sentry__bgworker_submit(bgw, record_order_task, NULL, (void *)3);

    // pending delayed tasks are discarded on shutdown
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)4, UINT64_MAX);
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)5, UINT64_MAX);
    sentry__bgworker_submit_at(
        bgw, record_order_task, NULL, (void *)6, UINT64_MAX);

    sentry__bgworker_start(bgw);
    TEST_CHECK_INT_EQUAL(sentry__bgworker_shutdown(bgw, 1000), 0);

    TEST_CHECK_INT_EQUAL(os.count, 3);
    TEST_CHECK_INT_EQUAL(os.order[0], 1);
    TEST_CHECK_INT_EQUAL(os.order[1], 2);
    TEST_CHECK_INT_EQUAL(os.order[2], 3);

    sentry__bgworker_decref(bgw);
}

struct threadpool_test_state {
    sentry_mutex_t lock;
    sentry_cond_t cond;
    volatile long first_started;
    volatile long release_first;
    volatile long second_ran;
    int completion_order[2];
    int completion_count;
    int cleanup_count;
};

struct threadpool_test_task {
    struct threadpool_test_state *state;
    int id;
};

static void
threadpool_test_exec(void *data)
{
    struct threadpool_test_task *task = data;
    struct threadpool_test_state *state = task->state;

    if (task->id == 0) {
        sentry__mutex_lock(&state->lock);
        sentry__atomic_store(&state->first_started, 1);
        sentry__cond_wake(&state->cond);
        while (!sentry__atomic_fetch(&state->release_first)) {
            sentry__cond_wait(&state->cond, &state->lock);
        }
        sentry__mutex_unlock(&state->lock);
    } else {
        sentry__mutex_lock(&state->lock);
        while (!sentry__atomic_fetch(&state->first_started)) {
            sentry__cond_wait(&state->cond, &state->lock);
        }
        sentry__atomic_store(&state->second_ran, 1);
        sentry__atomic_store(&state->release_first, 1);
        sentry__cond_wake(&state->cond);
        sentry__mutex_unlock(&state->lock);
    }
}

static void
threadpool_test_complete(void *data)
{
    struct threadpool_test_task *task = data;
    struct threadpool_test_state *state = task->state;
    state->completion_order[state->completion_count++] = task->id;
}

static void
threadpool_test_cleanup(void *data)
{
    struct threadpool_test_task *task = data;
    task->state->cleanup_count++;
}

struct threadpool_flush_state {
    sentry_threadpool_t *pool;
    sentry_mutex_t lock;
    sentry_cond_t cond;
    int flushing;
    int flushed;
};

SENTRY_THREAD_FN
threadpool_flush_thread(void *data)
{
    struct threadpool_flush_state *state = data;

    sentry__mutex_lock(&state->lock);
    state->flushing++;
    sentry__cond_wake_all(&state->cond);
    sentry__mutex_unlock(&state->lock);

    sentry__threadpool_flush(state->pool);

    sentry__mutex_lock(&state->lock);
    state->flushed++;
    sentry__cond_wake_all(&state->cond);
    sentry__mutex_unlock(&state->lock);

    return 0;
}

SENTRY_TEST(threadpool_flush_wakes_all)
{
    enum { FLUSH_THREADS = 2 };
    struct threadpool_test_state task_state = { 0 };
    struct threadpool_test_task task = { &task_state, 0 };
    struct threadpool_flush_state flush_state = { 0 };
    sentry_threadid_t flush_threads[FLUSH_THREADS];
    sentry_threadpool_t *pool = sentry__threadpool_new(1, 1);
    TEST_ASSERT(!!pool);

    flush_state.pool = pool;
    sentry__mutex_init(&task_state.lock);
    sentry__cond_init(&task_state.cond);
    sentry__mutex_init(&flush_state.lock);
    sentry__cond_init(&flush_state.cond);
    TEST_ASSERT(sentry__threadpool_start(pool) == 0);
    TEST_ASSERT(
        sentry__threadpool_submit(pool, threadpool_test_exec, NULL, NULL, &task)
        == 0);

    sentry__mutex_lock(&task_state.lock);
    while (!sentry__atomic_fetch(&task_state.first_started)) {
        sentry__cond_wait(&task_state.cond, &task_state.lock);
    }
    sentry__mutex_unlock(&task_state.lock);

    for (int i = 0; i < FLUSH_THREADS; i++) {
        sentry__thread_init(&flush_threads[i]);
        TEST_ASSERT(sentry__thread_spawn(&flush_threads[i],
                        threadpool_flush_thread, &flush_state)
            == 0);
    }

    sentry__mutex_lock(&flush_state.lock);
    while (flush_state.flushing < FLUSH_THREADS) {
        sentry__cond_wait(&flush_state.cond, &flush_state.lock);
    }
    sentry__mutex_unlock(&flush_state.lock);

    // Give both callers time to block in flush before draining the task.
    sleep_ms(100);
    sentry__mutex_lock(&task_state.lock);
    sentry__atomic_store(&task_state.release_first, 1);
    sentry__cond_wake(&task_state.cond);
    sentry__mutex_unlock(&task_state.lock);

    sentry__mutex_lock(&flush_state.lock);
    const uint64_t started = sentry__monotonic_time();
    while (flush_state.flushed < FLUSH_THREADS) {
        const uint64_t elapsed = sentry__monotonic_time() - started;
        if (elapsed >= 5000) {
            break;
        }
        sentry__cond_wait_timeout(
            &flush_state.cond, &flush_state.lock, 5000 - elapsed);
    }
    const bool woke_all = flush_state.flushed == FLUSH_THREADS;
    sentry__mutex_unlock(&flush_state.lock);

    sentry__threadpool_shutdown(pool);
    for (int i = 0; i < FLUSH_THREADS; i++) {
        sentry__thread_join(flush_threads[i]);
        sentry__thread_free(&flush_threads[i]);
    }
    sentry__threadpool_free(pool);

    TEST_CHECK(woke_all);
    sentry__cond_free(&flush_state.cond);
    sentry__cond_free(&task_state.cond);
    sentry__mutex_free(&flush_state.lock);
    sentry__mutex_free(&task_state.lock);
}

SENTRY_TEST(threadpool_ordered_parallel)
{
    struct threadpool_test_state state = { 0 };
    struct threadpool_test_task tasks[] = {
        { &state, 0 },
        { &state, 1 },
    };
    sentry_threadpool_t *pool = sentry__threadpool_new(2, 2);
    TEST_ASSERT(!!pool);
    sentry__mutex_init(&state.lock);
    sentry__cond_init(&state.cond);
    TEST_ASSERT(sentry__threadpool_start(pool) == 0);

    for (size_t i = 0; i < 2; i++) {
        TEST_ASSERT(
            sentry__threadpool_submit(pool, threadpool_test_exec,
                threadpool_test_complete, threadpool_test_cleanup, &tasks[i])
            == 0);
    }
    sentry__threadpool_flush(pool);

    TEST_CHECK(sentry__atomic_fetch(&state.second_ran));
    TEST_CHECK_INT_EQUAL(state.completion_count, 2);
    TEST_CHECK_INT_EQUAL(state.completion_order[0], 0);
    TEST_CHECK_INT_EQUAL(state.completion_order[1], 1);
    TEST_CHECK_INT_EQUAL(state.cleanup_count, 2);

    sentry__threadpool_shutdown(pool);
    sentry__threadpool_free(pool);
    sentry__cond_free(&state.cond);
    sentry__mutex_free(&state.lock);
}

struct threadpool_restart_state {
    int executed;
    int completed;
    int cleaned_up;
};

static void
threadpool_restart_exec(void *data)
{
    struct threadpool_restart_state *state = data;
    state->executed++;
}

static void
threadpool_restart_complete(void *data)
{
    struct threadpool_restart_state *state = data;
    state->completed++;
}

static void
threadpool_restart_cleanup(void *data)
{
    struct threadpool_restart_state *state = data;
    state->cleaned_up++;
}

SENTRY_TEST(threadpool_restart)
{
    struct threadpool_restart_state state = { 0 };
    sentry_threadpool_t *pool = sentry__threadpool_new(1, 1);
    TEST_ASSERT(!!pool);

    for (int i = 0; i < 2; i++) {
        TEST_ASSERT(sentry__threadpool_start(pool) == 0);
        TEST_ASSERT(
            sentry__threadpool_submit(pool, threadpool_restart_exec,
                threadpool_restart_complete, threadpool_restart_cleanup, &state)
            == 0);
        sentry__threadpool_flush(pool);
        sentry__threadpool_shutdown(pool);
    }

    TEST_CHECK_INT_EQUAL(state.executed, 2);
    TEST_CHECK_INT_EQUAL(state.completed, 2);
    TEST_CHECK_INT_EQUAL(state.cleaned_up, 2);

    sentry__threadpool_free(pool);
}

struct threadpool_count_state {
    volatile long executed;
    volatile long completed;
    volatile long cleaned_up;
};

static void
threadpool_count_exec(void *data)
{
    struct threadpool_count_state *state = data;
    sentry__atomic_fetch_and_add(&state->executed, 1);
}

static void
threadpool_count_complete(void *data)
{
    struct threadpool_count_state *state = data;
    sentry__atomic_fetch_and_add(&state->completed, 1);
}

static void
threadpool_count_cleanup(void *data)
{
    struct threadpool_count_state *state = data;
    sentry__atomic_fetch_and_add(&state->cleaned_up, 1);
}

struct threadpool_max_pending_state {
    sentry_mutex_t lock;
    sentry_cond_t cond;
    bool started;
    bool release;
    volatile long executed;
    volatile long completed;
    volatile long cleaned_up;
};

static void
threadpool_max_pending_exec(void *data)
{
    struct threadpool_max_pending_state *state = data;
    sentry__mutex_lock(&state->lock);
    state->started = true;
    sentry__cond_wake(&state->cond);
    while (!state->release) {
        sentry__cond_wait(&state->cond, &state->lock);
    }
    sentry__mutex_unlock(&state->lock);
    sentry__atomic_fetch_and_add(&state->executed, 1);
}

static void
threadpool_max_pending_complete(void *data)
{
    struct threadpool_max_pending_state *state = data;
    sentry__atomic_fetch_and_add(&state->completed, 1);
}

static void
threadpool_max_pending_cleanup(void *data)
{
    struct threadpool_max_pending_state *state = data;
    sentry__atomic_fetch_and_add(&state->cleaned_up, 1);
}

SENTRY_TEST(threadpool_max_pending)
{
    struct threadpool_max_pending_state state = { 0 };
    sentry_threadpool_t *pool = sentry__threadpool_new(1, 2);
    TEST_ASSERT(!!pool);
    sentry__mutex_init(&state.lock);
    sentry__cond_init(&state.cond);
    TEST_ASSERT(sentry__threadpool_start(pool) == 0);

    TEST_ASSERT(sentry__threadpool_submit(pool, threadpool_max_pending_exec,
                    threadpool_max_pending_complete,
                    threadpool_max_pending_cleanup, &state)
        == 0);
    sentry__mutex_lock(&state.lock);
    while (!state.started) {
        sentry__cond_wait(&state.cond, &state.lock);
    }
    sentry__mutex_unlock(&state.lock);

    TEST_ASSERT(sentry__threadpool_submit(pool, threadpool_max_pending_exec,
                    threadpool_max_pending_complete,
                    threadpool_max_pending_cleanup, &state)
        == 0);
    TEST_CHECK(sentry__threadpool_submit(pool, threadpool_max_pending_exec,
                   threadpool_max_pending_complete,
                   threadpool_max_pending_cleanup, &state)
        == 1);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.cleaned_up), 1);

    sentry__mutex_lock(&state.lock);
    state.release = true;
    sentry__cond_wake(&state.cond);
    sentry__mutex_unlock(&state.lock);
    sentry__threadpool_flush(pool);

    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.executed), 2);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.completed), 2);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.cleaned_up), 3);

    TEST_ASSERT(sentry__threadpool_submit(pool, threadpool_max_pending_exec,
                    threadpool_max_pending_complete,
                    threadpool_max_pending_cleanup, &state)
        == 0);
    sentry__threadpool_flush(pool);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.executed), 3);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.completed), 3);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.cleaned_up), 4);

    sentry__threadpool_shutdown(pool);
    sentry__threadpool_free(pool);
    sentry__cond_free(&state.cond);
    sentry__mutex_free(&state.lock);
}

struct threadpool_reentry_state {
    sentry_mutex_t lock;
    sentry_cond_t cond;
    bool first_complete_entered;
    bool second_exec_done;
    bool first_complete_left;
    volatile long second_complete_ran;
    volatile long second_complete_before_first_left;
    volatile long completion_count;
    volatile long cleanup_count;
    int completion_order[2];
};

struct threadpool_reentry_task {
    struct threadpool_reentry_state *state;
    int id;
};

static void
threadpool_reentry_exec(void *data)
{
    struct threadpool_reentry_task *task = data;
    struct threadpool_reentry_state *state = task->state;

    if (task->id != 1) {
        return;
    }

    sentry__mutex_lock(&state->lock);
    while (!state->first_complete_entered) {
        sentry__cond_wait(&state->cond, &state->lock);
    }
    state->second_exec_done = true;
    sentry__cond_wake(&state->cond);
    sentry__mutex_unlock(&state->lock);
}

static void
threadpool_reentry_complete(void *data)
{
    struct threadpool_reentry_task *task = data;
    struct threadpool_reentry_state *state = task->state;
    long pos = sentry__atomic_fetch_and_add(&state->completion_count, 1);
    if (pos < 2) {
        state->completion_order[pos] = task->id;
    }

    if (task->id == 0) {
        sentry__mutex_lock(&state->lock);
        state->first_complete_entered = true;
        sentry__cond_wake(&state->cond);
        while (!state->second_exec_done) {
            sentry__cond_wait(&state->cond, &state->lock);
        }
        state->first_complete_left = true;
        sentry__mutex_unlock(&state->lock);
    } else {
        sentry__mutex_lock(&state->lock);
        bool first_complete_left = state->first_complete_left;
        sentry__mutex_unlock(&state->lock);
        if (!first_complete_left) {
            sentry__atomic_store(&state->second_complete_before_first_left, 1);
        }
    }

    if (task->id == 1) {
        sentry__atomic_store(&state->second_complete_ran, 1);
    }
}

static void
threadpool_reentry_cleanup(void *data)
{
    struct threadpool_reentry_task *task = data;
    sentry__atomic_fetch_and_add(&task->state->cleanup_count, 1);
}

SENTRY_TEST(threadpool_commit_reentry)
{
    struct threadpool_reentry_state state = { 0 };
    struct threadpool_reentry_task tasks[] = {
        { &state, 0 },
        { &state, 1 },
    };
    sentry_threadpool_t *pool = sentry__threadpool_new(2, 2);
    TEST_ASSERT(!!pool);
    sentry__mutex_init(&state.lock);
    sentry__cond_init(&state.cond);
    TEST_ASSERT(sentry__threadpool_start(pool) == 0);

    for (size_t i = 0; i < 2; i++) {
        TEST_ASSERT(sentry__threadpool_submit(pool, threadpool_reentry_exec,
                        threadpool_reentry_complete, threadpool_reentry_cleanup,
                        &tasks[i])
            == 0);
    }
    sentry__threadpool_flush(pool);

    TEST_CHECK(sentry__atomic_fetch(&state.second_complete_ran));
    TEST_CHECK(!sentry__atomic_fetch(&state.second_complete_before_first_left));
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.completion_count), 2);
    TEST_CHECK_INT_EQUAL(state.completion_order[0], 0);
    TEST_CHECK_INT_EQUAL(state.completion_order[1], 1);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.cleanup_count), 2);

    sentry__threadpool_shutdown(pool);
    sentry__threadpool_free(pool);
    sentry__cond_free(&state.cond);
    sentry__mutex_free(&state.lock);
}

struct callback_pool_state {
    sentry_threadpool_t *pool;
    volatile long flush_calls;
    volatile long shutdown_calls;
    volatile long free_calls;
};

static void
callback_flush(void *data)
{
    struct callback_pool_state *state = data;
    sentry__threadpool_flush(state->pool);
    sentry__atomic_fetch_and_add(&state->flush_calls, 1);
}

static void
callback_shutdown(void *data)
{
    struct callback_pool_state *state = data;
    sentry__threadpool_shutdown(state->pool);
    sentry__atomic_fetch_and_add(&state->shutdown_calls, 1);
}

static void
threadpool_noop_exec(void *UNUSED(data))
{
}

static void
callback_free(void *data)
{
    struct callback_pool_state *state = data;
    sentry__threadpool_free(state->pool);
    sentry__atomic_fetch_and_add(&state->free_calls, 1);
}

SENTRY_TEST(threadpool_guard)
{
    struct callback_pool_state state = { 0 };
    sentry_threadpool_t *pool = sentry__threadpool_new(1, 3);
    TEST_ASSERT(!!pool);
    state.pool = pool;
    TEST_ASSERT(sentry__threadpool_start(pool) == 0);
    TEST_ASSERT(sentry__threadpool_submit(pool, callback_flush, callback_flush,
                    callback_flush, &state)
        == 0);
    TEST_ASSERT(sentry__threadpool_submit(
                    pool, threadpool_noop_exec, callback_shutdown, NULL, &state)
        == 0);
    TEST_ASSERT(sentry__threadpool_submit(
                    pool, threadpool_noop_exec, callback_free, NULL, &state)
        == 0);

    sentry__threadpool_flush(pool);

    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.flush_calls), 3);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.shutdown_calls), 1);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.free_calls), 1);

    sentry__threadpool_shutdown(pool);
    sentry__threadpool_free(pool);
}

SENTRY_TEST(threadpool_invalid_args)
{
    struct threadpool_count_state state = { 0 };

    TEST_CHECK_PTR_EQUAL(sentry__threadpool_new(0, 1), NULL);
    TEST_CHECK_PTR_EQUAL(sentry__threadpool_new(1, 0), NULL);
#if SIZE_MAX > LONG_MAX
    TEST_CHECK_PTR_EQUAL(sentry__threadpool_new(1, (size_t)LONG_MAX + 1), NULL);
#endif
    if (sizeof(sentry_threadid_t) > 1) {
        TEST_CHECK_PTR_EQUAL(
            sentry__threadpool_new(SIZE_MAX / sizeof(sentry_threadid_t) + 1, 1),
            NULL);
    }

    TEST_CHECK(sentry__threadpool_start(NULL) != 0);
    TEST_CHECK(sentry__threadpool_submit(NULL, threadpool_count_exec,
                   threadpool_count_complete, threadpool_count_cleanup, &state)
        == -1);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.cleaned_up), 1);
    sentry__threadpool_setname(NULL, "ignored");
    sentry__threadpool_flush(NULL);
    sentry__threadpool_shutdown(NULL);
    sentry__threadpool_free(NULL);

    sentry_threadpool_t *pool = sentry__threadpool_new(1, 1);
    TEST_ASSERT(!!pool);
    TEST_ASSERT(sentry__threadpool_start(pool) == 0);
    TEST_CHECK_INT_EQUAL(sentry__threadpool_start(pool), 0);
    TEST_CHECK(sentry__threadpool_submit(pool, NULL, threadpool_count_complete,
                   threadpool_count_cleanup, &state)
        == -1);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.cleaned_up), 2);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.completed), 0);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.executed), 0);

    sentry__threadpool_shutdown(pool);
    sentry__threadpool_shutdown(pool);
    sentry__threadpool_free(pool);
}

SENTRY_TEST(threadpool_no_completion_callback_cleans_up)
{
    struct threadpool_count_state state = { 0 };
    sentry_threadpool_t *pool = sentry__threadpool_new(1, 1);
    TEST_ASSERT(!!pool);
    TEST_ASSERT(sentry__threadpool_start(pool) == 0);

    TEST_ASSERT(sentry__threadpool_submit(pool, threadpool_count_exec, NULL,
                    threadpool_count_cleanup, &state)
        == 0);
    sentry__threadpool_flush(pool);

    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.executed), 1);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.completed), 0);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.cleaned_up), 1);

    sentry__threadpool_shutdown(pool);
    sentry__threadpool_free(pool);
}

SENTRY_TEST(threadpool_shutdown_drains)
{
    enum { TASKS = 16 };
    struct threadpool_count_state state = { 0 };
    sentry_threadpool_t *pool = sentry__threadpool_new(2, TASKS);
    TEST_ASSERT(!!pool);
    TEST_ASSERT(sentry__threadpool_start(pool) == 0);

    for (int i = 0; i < TASKS; i++) {
        TEST_ASSERT(
            sentry__threadpool_submit(pool, threadpool_count_exec,
                threadpool_count_complete, threadpool_count_cleanup, &state)
            == 0);
    }
    sentry__threadpool_shutdown(pool);

    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.executed), TASKS);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.completed), TASKS);
    TEST_CHECK_INT_EQUAL(sentry__atomic_fetch(&state.cleaned_up), TASKS);
    sentry__threadpool_free(pool);
}

#if defined(SENTRY_PLATFORM_LINUX) && !defined(SENTRY_PLATFORM_ANDROID)
struct threadpool_name_state {
    char thread_name[16];
    volatile long captured;
};

static void
threadpool_name_exec(void *data)
{
    struct threadpool_name_state *state = data;
    pthread_getname_np(
        pthread_self(), state->thread_name, sizeof(state->thread_name));
    sentry__atomic_store(&state->captured, 1);
}
#endif

SENTRY_TEST(threadpool_thread_name)
{
#if !defined(SENTRY_PLATFORM_LINUX) || defined(SENTRY_PLATFORM_ANDROID)
    SKIP_TEST();
#else
    struct threadpool_name_state state = { 0 };
    sentry_threadpool_t *pool = sentry__threadpool_new(1, 1);
    TEST_ASSERT(!!pool);

    sentry__threadpool_setname(pool, "tp");
    TEST_ASSERT(sentry__threadpool_start(pool) == 0);
    sentry__threadpool_setname(pool, "ignored");
    sentry__threadpool_shutdown(pool);

    TEST_ASSERT(sentry__threadpool_start(pool) == 0);
    TEST_ASSERT(sentry__threadpool_submit(
                    pool, threadpool_name_exec, NULL, NULL, &state)
        == 0);
    sentry__threadpool_flush(pool);

    TEST_CHECK(sentry__atomic_fetch(&state.captured));
    TEST_CHECK_STRING_EQUAL(state.thread_name, "tp-0");

    sentry__threadpool_shutdown(pool);
    sentry__threadpool_free(pool);
#endif
}

SENTRY_TEST(threadpool_rejected_submit_cleans_up)
{
    struct threadpool_test_state state = { 0 };
    struct threadpool_test_task task = { &state, 0 };
    sentry_threadpool_t *pool = sentry__threadpool_new(1, 1);
    TEST_ASSERT(!!pool);

    TEST_CHECK(sentry__threadpool_submit(pool, threadpool_test_exec,
                   threadpool_test_complete, threadpool_test_cleanup, &task)
        == -1);
    TEST_CHECK_INT_EQUAL(state.cleanup_count, 1);
    TEST_CHECK_INT_EQUAL(state.completion_count, 0);

    sentry__threadpool_free(pool);
}

#define COND_WAKE_ALL_THREADS 2

struct cond_wake_all_state {
    sentry_mutex_t mutex;
    sentry_cond_t waiting_cond;
    sentry_cond_t ready_cond;
    volatile long waiting;
    volatile long woke;
    bool ready;
};

SENTRY_THREAD_FN
cond_wake_all_thread(void *data)
{
    struct cond_wake_all_state *state = data;

    sentry__mutex_lock(&state->mutex);
    sentry__atomic_fetch_and_add(&state->waiting, 1);
    sentry__cond_wake(&state->waiting_cond);
    while (!state->ready) {
        sentry__cond_wait(&state->ready_cond, &state->mutex);
    }
    sentry__atomic_fetch_and_add(&state->woke, 1);
    sentry__mutex_unlock(&state->mutex);

    return 0;
}

SENTRY_TEST(cond_wake_all)
{
    struct cond_wake_all_state state = { 0 };
    sentry_threadid_t threads[COND_WAKE_ALL_THREADS];

    sentry__mutex_init(&state.mutex);
    sentry__cond_init(&state.waiting_cond);
    sentry__cond_init(&state.ready_cond);

    for (int i = 0; i < COND_WAKE_ALL_THREADS; i++) {
        sentry__thread_init(&threads[i]);
        TEST_ASSERT(
            sentry__thread_spawn(&threads[i], cond_wake_all_thread, &state)
            == 0);
    }

    sentry__mutex_lock(&state.mutex);
    while (sentry__atomic_fetch(&state.waiting) < COND_WAKE_ALL_THREADS) {
        sentry__cond_wait(&state.waiting_cond, &state.mutex);
    }
    state.ready = true;
    sentry__cond_wake_all(&state.ready_cond);
    sentry__mutex_unlock(&state.mutex);

    for (int i = 0; i < COND_WAKE_ALL_THREADS; i++) {
        sentry__thread_join(threads[i]);
    }

    TEST_CHECK_INT_EQUAL(
        sentry__atomic_fetch(&state.woke), COND_WAKE_ALL_THREADS);

    sentry__cond_free(&state.ready_cond);
    sentry__cond_free(&state.waiting_cond);
    sentry__mutex_free(&state.mutex);
}

SENTRY_TEST(cond_wait_timeout_overflow)
{
#if !(defined(SENTRY_PLATFORM_MACOS)                                           \
    || (defined(SENTRY_PLATFORM_LINUX) && !defined(SENTRY_PLATFORM_ANDROID)))
    SKIP_TEST();
#else
    sentry_cond_t cond;
    sentry_mutex_t mutex;
    sentry__cond_init(&cond);
    sentry__mutex_init(&mutex);

    // Opportunistic guard: in the vulnerable time window (tv_usec >= 750000),
    // old code returned EINVAL immediately and callers could busy-spin.
    sentry__mutex_lock(&mutex);
    TEST_CHECK_INT_EQUAL(
        sentry__cond_wait_timeout(&cond, &mutex, 250), ETIMEDOUT);
    sentry__mutex_unlock(&mutex);

    sentry__mutex_free(&mutex);
    sentry__cond_free(&cond);
#endif
}

SENTRY_THREAD_FN
current_tid_thread(void *data)
{
    *(uint64_t *)data = sentry__current_tid();
    return 0;
}

SENTRY_TEST(current_tid)
{
    const uint64_t current = sentry__current_tid();
    TEST_CHECK(current != 0);
    TEST_CHECK(sentry__current_tid() == current);

    uint64_t other = 0;
    sentry_threadid_t thread;
    sentry__thread_init(&thread);
    TEST_ASSERT(sentry__thread_spawn(&thread, current_tid_thread, &other) == 0);
    sentry__thread_join(thread);
    sentry__thread_free(&thread);
    TEST_CHECK(other != 0);
    TEST_CHECK(other != current);
}
