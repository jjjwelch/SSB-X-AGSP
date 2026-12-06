/* kos/sem.h -- Xbox shim: KallistiOS counting semaphores over kernel
 * semaphores (Platform/xbox/kos_thread_xbox.c). */
#ifndef XBOX_KOS_SEM_H
#define XBOX_KOS_SEM_H

#include <kos/cdefs.h>

__BEGIN_DECLS

/* glibc has sem_init/sem_wait/...; the program's own definitions would replace them for SDL and ALSA too, so the
 * KOS names are macros for private ones (Platform/arm/kos_thread_arm.c) */
#define sem_init kos_sem_init
#define sem_destroy kos_sem_destroy
#define sem_wait kos_sem_wait
#define sem_trywait kos_sem_trywait
#define sem_wait_timed kos_sem_wait_timed
#define sem_signal kos_sem_signal

typedef struct kos_semaphore {
    int initialized;
    void *handle;            /* HANDLE */
} semaphore_t;

#define SEM_INITIALIZER(value) { 0, NULL }

int sem_init(semaphore_t *sm, int count);
int sem_destroy(semaphore_t *sm);
int sem_wait(semaphore_t *sm);
int sem_trywait(semaphore_t *sm);
int sem_wait_timed(semaphore_t *sm, int timeout);
int sem_signal(semaphore_t *sm);

__END_DECLS

#endif /* XBOX_KOS_SEM_H */
