/* kos_thread_arm.c -- KallistiOS threads and synchronisation on pthreads: threads, mutexes, counting semaphores,
 * condition variables. See Platform/arm/kos/{thread,mutex,sem,cond}.h. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/resource.h>
#include <sys/syscall.h>

#include <kos/thread.h>
#include <kos/mutex.h>
#include <kos/sem.h>
#include <kos/cond.h>
#include <kos/dbglog.h>
#include "arm_glue.h"

/* ================================================================ threads
 * Every thread the port creates gets a kthread_t for its whole life; the main thread (and any thread not created
 * here) is registered on first thd_get_current. The list is only walked by thd_each. */

static pthread_mutex_t sThdLock = PTHREAD_MUTEX_INITIALIZER;
static pthread_key_t sKey;
static pthread_once_t sKeyOnce = PTHREAD_ONCE_INIT;
static kthread_t *sThdList;
static volatile int sNextTid = 1;
static unsigned sThdHz = 100;

static void key_make(void) { pthread_key_create(&sKey, NULL); }

static void thd_list_add(kthread_t *t)
{
    pthread_mutex_lock(&sThdLock);
    t->next = sThdList;
    sThdList = t;
    pthread_mutex_unlock(&sThdLock);
}

static void thd_list_remove(kthread_t *t)
{
    kthread_t **p;

    pthread_mutex_lock(&sThdLock);
    for (p = &sThdList; *p != NULL; p = &(*p)->next)
        if (*p == t)
        {
            *p = t->next;
            break;
        }
    pthread_mutex_unlock(&sThdLock);
}

/* KOS: a LOWER number runs first, PRIO_DEFAULT (10) is normal. The audio thread is raised, the loader and the
 * memory-card writer lowered (a nice value of the thread alone, as Linux has it). */
static void apply_prio(kthread_t *t)
{
    int nice = t->prio <= PRIO_DEFAULT / 2 ? -8 : t->prio < PRIO_DEFAULT ? -3 : t->prio == PRIO_DEFAULT ? 0 : 5;

    if (t->xbox_tid != 0)
        setpriority(PRIO_PROCESS, (id_t)t->xbox_tid, nice);
}

static void *thd_entry(void *p)
{
    kthread_t *t = (kthread_t *)p;

    arm_fpu_setup();
    pthread_once(&sKeyOnce, key_make);
    pthread_setspecific(sKey, t);
    t->xbox_tid = (uint32_t)syscall(SYS_gettid);
    apply_prio(t);
    t->rv = t->routine(t->param);
    thd_exit(t->rv);
    return NULL;
}

kthread_t *thd_create_ex(const kthread_attr_t *attr, void *(*routine)(void *param), void *param)
{
    kthread_t *t;
    size_t stack = THD_STACK_SIZE;
    pthread_attr_t pa;
    pthread_t th;

    pthread_once(&sKeyOnce, key_make);
    t = (kthread_t *)calloc(1, sizeof(*t));
    if (t == NULL)
        return NULL;
    t->tid = (tid_t)__sync_add_and_fetch(&sNextTid, 1);
    t->prio = PRIO_DEFAULT;
    t->routine = routine;
    t->param = param;
    strcpy(t->label, "[user]");
    if (attr != NULL)
    {
        if (attr->stack_size)
            stack = attr->stack_size;
        if (attr->prio)
            t->prio = attr->prio;
        if (attr->label)
        {
            strncpy(t->label, attr->label, sizeof(t->label) - 1);
            t->label[sizeof(t->label) - 1] = '\0';
        }
        t->detached = attr->create_detached;
    }
    /* the port sizes some stacks for SH-4 frames; ARM code with the compiler's inlining can need more */
    if (stack < 64 * 1024)
        stack = 64 * 1024;
    thd_list_add(t);
    pthread_attr_init(&pa);
    pthread_attr_setstacksize(&pa, stack);
    if (pthread_create(&th, &pa, thd_entry, t) != 0)
    {
        pthread_attr_destroy(&pa);
        thd_list_remove(t);
        free(t);
        return NULL;
    }
    pthread_attr_destroy(&pa);
    t->handle = (void *)(uintptr_t)th;
    return t;
}

kthread_t *thd_create(bool detach, void *(*routine)(void *param), void *param)
{
    kthread_attr_t attr;

    memset(&attr, 0, sizeof(attr));
    attr.create_detached = detach;
    return thd_create_ex(&attr, routine, param);
}

void thd_exit(void *rv)
{
    kthread_t *t = thd_get_current();

    if (t != NULL)
    {
        t->rv = rv;
        t->state = 1;           /* finished: thd_join may reap it */
        if (t->detached)
        {
            thd_list_remove(t);
            pthread_detach(pthread_self());
            free(t);
        }
    }
    pthread_exit(NULL);
    for (;;)
        ;
}

int thd_join(kthread_t *thd, void **value_ptr)
{
    if (thd == NULL || thd->detached || thd == thd_get_current())
        return -1;
    pthread_join((pthread_t)(uintptr_t)thd->handle, NULL);
    if (value_ptr)
        *value_ptr = thd->rv;
    thd_list_remove(thd);
    free(thd);
    return 0;
}

int thd_detach(kthread_t *thd)
{
    if (thd == NULL || thd->detached)
        return -1;
    thd->detached = true;
    return 0;
}

int thd_destroy(kthread_t *thd)
{
    (void)thd;
    dbglog(DBG_ERROR, "thd_destroy: not supported\n");
    return -1;
}

void thd_pass(void)
{
    sched_yield();
}

void thd_sleep(unsigned ms)
{
    struct timespec ts;

    ts.tv_sec = ms / 1000u;
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR)
        ;
}

int thd_set_prio(kthread_t *thd, prio_t prio)
{
    if (thd == NULL)
        return -1;
    thd->prio = prio;
    apply_prio(thd);
    return 0;
}

prio_t thd_get_prio(const kthread_t *thd) { return thd ? thd->prio : PRIO_DEFAULT; }
tid_t thd_get_id(const kthread_t *thd) { return thd ? thd->tid : 0; }

kthread_t *thd_get_current(void)
{
    kthread_t *t;

    pthread_once(&sKeyOnce, key_make);
    t = (kthread_t *)pthread_getspecific(sKey);
    if (t == NULL)
    {
        /* a thread this file did not create (the main thread): give it a kthread_t of its own, once */
        t = (kthread_t *)calloc(1, sizeof(*t));
        if (t == NULL)
            return NULL;
        t->tid = (tid_t)__sync_add_and_fetch(&sNextTid, 1);
        t->prio = PRIO_DEFAULT;
        t->xbox_tid = (uint32_t)syscall(SYS_gettid);
        t->handle = NULL;
        t->detached = true;
        strcpy(t->label, "[kernel]");
        pthread_setspecific(sKey, t);
        thd_list_add(t);
    }
    return t;
}

const char *thd_get_label(const kthread_t *thd) { return thd ? thd->label : ""; }

void thd_set_label(kthread_t *__RESTRICT thd, const char *__RESTRICT label)
{
    if (thd == NULL || label == NULL)
        return;
    strncpy(thd->label, label, sizeof(thd->label) - 1);
    thd->label[sizeof(thd->label) - 1] = '\0';
}

int thd_set_hz(unsigned int hertz)
{
    if (hertz == 0 || hertz > 1000)
        return -1;
    sThdHz = hertz;
    return 0;
}

unsigned thd_get_hz(void) { return sThdHz; }

int thd_each(int (*cb)(kthread_t *thd, void *user_data), void *data)
{
    kthread_t *t;
    int rv = 0;

    pthread_mutex_lock(&sThdLock);
    for (t = sThdList; t != NULL; t = t->next)
        if ((rv = cb(t, data)) != 0)
            break;
    pthread_mutex_unlock(&sThdLock);
    return rv;
}

/* ================================================================ mutexes
 * Lazy: MUTEX_INITIALIZER objects are first touched by mutex_lock. The CAS makes the first-use race between two
 * threads safe. Recursive, as the Xbox build's critical sections were. */

_Static_assert(sizeof(((mutex_t *)0)->cs) >= sizeof(pthread_mutex_t), "mutex_t has no room for a pthread_mutex_t");

static pthread_mutex_t *mutex_pm(mutex_t *m)
{
    if (m->state != 2)
    {
        if (__sync_bool_compare_and_swap((int *)&m->state, 0, 1))
        {
            pthread_mutexattr_t a;

            pthread_mutexattr_init(&a);
            pthread_mutexattr_settype(&a, PTHREAD_MUTEX_RECURSIVE);
            pthread_mutex_init((pthread_mutex_t *)m->cs, &a);
            pthread_mutexattr_destroy(&a);
            __sync_synchronize();
            m->state = 2;
        }
        while (m->state != 2)
            sched_yield();
    }
    return (pthread_mutex_t *)m->cs;
}

int mutex_init(mutex_t *m, int mtype)
{
    memset(m, 0, sizeof(*m));
    m->type = mtype;
    mutex_pm(m);
    return 0;
}

int mutex_destroy(mutex_t *m)
{
    if (m->state == 2)
        pthread_mutex_destroy((pthread_mutex_t *)m->cs);
    m->state = 0;
    return 0;
}

int mutex_lock(mutex_t *m) { return pthread_mutex_lock(mutex_pm(m)) == 0 ? 0 : -1; }
int mutex_trylock(mutex_t *m) { return pthread_mutex_trylock(mutex_pm(m)) == 0 ? 0 : -1; }
int mutex_unlock(mutex_t *m) { return pthread_mutex_unlock(mutex_pm(m)) == 0 ? 0 : -1; }

int mutex_is_locked(mutex_t *m)
{
    pthread_mutex_t *pm = mutex_pm(m);

    if (pthread_mutex_trylock(pm) != 0)
        return 1;
    pthread_mutex_unlock(pm);
    return 0;
}

/* ============================================================ semaphores
 * A count under a mutex and a condition variable (not <semaphore.h>: its names are glibc's). */

typedef struct
{
    pthread_mutex_t mu;
    pthread_cond_t cv;
    int count;
} ArmSem;

static void abs_after(struct timespec *ts, int ms)
{
    clock_gettime(CLOCK_MONOTONIC, ts);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L)
    {
        ts->tv_sec++;
        ts->tv_nsec -= 1000000000L;
    }
}

static pthread_condattr_t sMonoAttr;
static pthread_once_t sMonoOnce = PTHREAD_ONCE_INIT;

static void mono_make(void)
{
    pthread_condattr_init(&sMonoAttr);
    pthread_condattr_setclock(&sMonoAttr, CLOCK_MONOTONIC);
}

int sem_init(semaphore_t *sm, int count)
{
    ArmSem *s;

    if (count < 0)
        return -1;
    pthread_once(&sMonoOnce, mono_make);
    s = (ArmSem *)calloc(1, sizeof(*s));
    if (s == NULL)
        return -1;
    pthread_mutex_init(&s->mu, NULL);
    pthread_cond_init(&s->cv, &sMonoAttr);
    s->count = count;
    sm->handle = s;
    sm->initialized = 1;
    return 0;
}

int sem_destroy(semaphore_t *sm)
{
    if (sm->initialized)
    {
        ArmSem *s = (ArmSem *)sm->handle;

        pthread_mutex_destroy(&s->mu);
        pthread_cond_destroy(&s->cv);
        free(s);
    }
    sm->initialized = 0;
    sm->handle = NULL;
    return 0;
}

int sem_wait_timed(semaphore_t *sm, int timeout)
{
    ArmSem *s = (ArmSem *)sm->handle;
    struct timespec ts;
    int rv = 0;

    if (timeout > 0)
        abs_after(&ts, timeout);
    pthread_mutex_lock(&s->mu);
    while (s->count == 0)
    {
        int r = timeout > 0 ? pthread_cond_timedwait(&s->cv, &s->mu, &ts) : pthread_cond_wait(&s->cv, &s->mu);

        if (r == ETIMEDOUT)
        {
            rv = -1;
            break;
        }
    }
    if (rv == 0)
        s->count--;
    pthread_mutex_unlock(&s->mu);
    return rv;
}

int sem_wait(semaphore_t *sm) { return sem_wait_timed(sm, 0); }

int sem_trywait(semaphore_t *sm)
{
    ArmSem *s = (ArmSem *)sm->handle;
    int rv = -1;

    pthread_mutex_lock(&s->mu);
    if (s->count > 0)
    {
        s->count--;
        rv = 0;
    }
    pthread_mutex_unlock(&s->mu);
    return rv;
}

int sem_signal(semaphore_t *sm)
{
    ArmSem *s = (ArmSem *)sm->handle;

    pthread_mutex_lock(&s->mu);
    s->count++;
    pthread_cond_signal(&s->cv);
    pthread_mutex_unlock(&s->mu);
    return 0;
}

/* ================================================ condition variables
 * A pthread_cond_t made on first use and kept in cv->sem. */

static pthread_cond_t *cond_pc(condvar_t *cv)
{
    if (cv->state != 2)
    {
        if (__sync_bool_compare_and_swap((int *)&cv->state, 0, 1))
        {
            pthread_cond_t *pc = (pthread_cond_t *)calloc(1, sizeof(*pc));

            pthread_once(&sMonoOnce, mono_make);
            pthread_cond_init(pc, &sMonoAttr);
            cv->sem = pc;
            __sync_synchronize();
            cv->state = 2;
        }
        while (cv->state != 2)
            sched_yield();
    }
    return (pthread_cond_t *)cv->sem;
}

int cond_init(condvar_t *cv)
{
    memset(cv, 0, sizeof(*cv));
    return cond_pc(cv) != NULL ? 0 : -1;
}

int cond_destroy(condvar_t *cv)
{
    if (cv->state == 2 && cv->sem != NULL)
    {
        pthread_cond_destroy((pthread_cond_t *)cv->sem);
        free(cv->sem);
    }
    cv->state = 0;
    cv->sem = NULL;
    return 0;
}

int cond_wait_timed(condvar_t *cv, mutex_t *m, int timeout)
{
    pthread_cond_t *pc = cond_pc(cv);
    pthread_mutex_t *pm = mutex_pm(m);
    int r;

    if (timeout > 0)
    {
        struct timespec ts;

        abs_after(&ts, timeout);
        r = pthread_cond_timedwait(pc, pm, &ts);
    }
    else
        r = pthread_cond_wait(pc, pm);
    return r == 0 ? 0 : -1;
}

int cond_wait(condvar_t *cv, mutex_t *m) { return cond_wait_timed(cv, m, 0); }
int cond_signal(condvar_t *cv) { pthread_cond_signal(cond_pc(cv)); return 0; }
int cond_broadcast(condvar_t *cv) { pthread_cond_broadcast(cond_pc(cv)); return 0; }
