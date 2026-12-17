/*
 * hw_parallel_for(n, fn, user) runs fn(0) .. fn(n - 1) on a pool of threads and returns when all
 * are done. The caller's thread helps.
 *
 * The pool starts on first use with one thread per core (at most HW_MAX_THREADS), or RH_3D_THREADS.
 * Without Win32 or POSIX threads, or with RH_3D_THREADS=1, the calls just run in order.
 */
#include "hw.h"

#include <stdlib.h>

#define HW_MAX_THREADS 16

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef SRWLOCK PLock;
typedef CONDITION_VARIABLE PCond;
#define LOCK_INIT(l) InitializeSRWLock(l)
#define LOCK(l) AcquireSRWLockExclusive(l)
#define UNLOCK(l) ReleaseSRWLockExclusive(l)
#define COND_INIT(c) InitializeConditionVariable(c)
#define COND_WAIT(c, l) SleepConditionVariableSRW((c), (l), INFINITE, 0)
#define COND_WAKE_ALL(c) WakeAllConditionVariable(c)
#define COND_WAKE(c) WakeConditionVariable(c)
#define FETCH_ADD(p) (InterlockedIncrement(p) - 1)
typedef volatile LONG PCounter;
#define HAVE_THREADS 1
#elif defined(__unix__) || defined(__APPLE__)
#include <pthread.h>
#include <unistd.h>
typedef pthread_mutex_t PLock;
typedef pthread_cond_t PCond;
#define LOCK_INIT(l) pthread_mutex_init((l), NULL)
#define LOCK(l) pthread_mutex_lock(l)
#define UNLOCK(l) pthread_mutex_unlock(l)
#define COND_INIT(c) pthread_cond_init((c), NULL)
#define COND_WAIT(c, l) pthread_cond_wait((c), (l))
#define COND_WAKE_ALL(c) pthread_cond_broadcast(c)
#define COND_WAKE(c) pthread_cond_signal(c)
#define FETCH_ADD(p) __atomic_fetch_add((p), 1, __ATOMIC_SEQ_CST)
typedef int PCounter;
#define HAVE_THREADS 1
#else
#define HAVE_THREADS 0
#endif

static int sThreads; /* 0 until the pool is set up; the caller counts as one */

#if HAVE_THREADS
static struct {
    PLock lock;
    PCond work, done;
    unsigned gen; /* bumped for every job */
    int busy;     /* workers still running the job */
    PCounter next;
    int n;
    HwTaskFn fn;
    void *user;
} P;

static void run_tasks(void) {
    for (;;) {
        int i = (int)FETCH_ADD(&P.next);
        if (i >= P.n) return;
        P.fn(i, P.user);
    }
}

static void worker_loop(void) {
    unsigned seen = 0;
    LOCK(&P.lock);
    for (;;) {
        while (P.gen == seen) COND_WAIT(&P.work, &P.lock);
        seen = P.gen;
        UNLOCK(&P.lock);
        run_tasks();
        LOCK(&P.lock);
        if (--P.busy == 0) COND_WAKE(&P.done);
    }
}

#if defined(_WIN32)
static DWORD WINAPI worker_main(LPVOID arg) {
    (void)arg;
    worker_loop();
    return 0;
}

static int cpu_count(void) {
    return (int)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
}

static BOOL start_worker(void) {
    HANDLE h = CreateThread(NULL, 0, worker_main, NULL, 0, NULL);
    if (h == NULL) return FALSE;
    CloseHandle(h);
    return TRUE;
}
#else
static void *worker_main(void *arg) {
    (void)arg;
    worker_loop();
    return NULL;
}

static int cpu_count(void) {
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? (int)n : 1;
}

static BOOL start_worker(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, worker_main, NULL) != 0) return FALSE;
    pthread_detach(t);
    return TRUE;
}
#endif

static void pool_init(void) {
    const char *e = getenv("RH_3D_THREADS");
    int want = e ? atoi(e) : cpu_count(), i;
    if (want < 1) want = 1;
    if (want > HW_MAX_THREADS) want = HW_MAX_THREADS;
    LOCK_INIT(&P.lock);
    COND_INIT(&P.work);
    COND_INIT(&P.done);
    sThreads = 1;
    for (i = 1; i < want && start_worker(); i++) sThreads++;
}
#endif

int hw_parallel_threads(void) {
#if HAVE_THREADS
    if (!sThreads) pool_init();
#else
    sThreads = 1;
#endif
    return sThreads;
}

void hw_parallel_for(int n, HwTaskFn fn, void *user) {
    int i;
    if (hw_parallel_threads() <= 1 || n <= 1) {
        for (i = 0; i < n; i++) fn(i, user);
        return;
    }
#if HAVE_THREADS
    LOCK(&P.lock);
    P.fn = fn;
    P.user = user;
    P.n = n;
    P.next = 0;
    P.busy = sThreads - 1;
    P.gen++;
    COND_WAKE_ALL(&P.work);
    UNLOCK(&P.lock);
    run_tasks();
    LOCK(&P.lock);
    while (P.busy > 0) COND_WAIT(&P.done, &P.lock);
    UNLOCK(&P.lock);
#endif
}
