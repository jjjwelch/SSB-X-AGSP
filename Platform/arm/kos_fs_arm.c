/* kos_fs_arm.c -- KallistiOS's VFS calls over plain POSIX files. See kos/fs.h for the mount points.
 *
 * Handles are small integers into a table, as in KOS (FILEHND_INVALID is -1). The table is guarded by a lock:
 * the port's asset reads, its read-ahead thread and its memory-card writer can all open files. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <kos/fs.h>
#include <kos/dbglog.h>

#define FS_MAX 64

/* the data the Dreamcast build puts on its disc sits in data/ beside the program (the AGSP tool writes it there) */
#define ARM_DATA_ROOT "data"

typedef struct
{
    int used;
    int is_dir;
    int fd;
    DIR *dir;
    dirent_t de;
} FsSlot;

static FsSlot sSlots[FS_MAX];
static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;

static void lock(void) { pthread_mutex_lock(&sLock); }
static void unlock(void) { pthread_mutex_unlock(&sLock); }

int xbox_fs_translate(const char *kos_path, char *out, size_t size)
{
    const char *rest;
    size_t n;

    if (kos_path == NULL)
        return -1;
    if (strncmp(kos_path, "/cd", 3) == 0 && (kos_path[3] == '/' || kos_path[3] == '\0'))
        rest = kos_path + 3;
    else if (strncmp(kos_path, "/rd", 3) == 0 && (kos_path[3] == '/' || kos_path[3] == '\0'))
        rest = kos_path + 3;
    else
        return -1;              /* /pc, /vmu ... : not on this console */
    n = (size_t)snprintf(out, size, "%s%s", ARM_DATA_ROOT, rest);
    if (n >= size)
        return -1;
    if (n > 1 && out[n - 1] == '/')
        out[n - 1] = '\0';
    return 0;
}

static FsSlot *slot_of(file_t f)
{
    if (f < 0 || f >= FS_MAX || !sSlots[f].used)
        return NULL;
    return &sSlots[f];
}

static file_t slot_take(void)
{
    int i;

    for (i = 0; i < FS_MAX; i++)
    {
        if (!sSlots[i].used)
        {
            memset(&sSlots[i], 0, sizeof(sSlots[i]));
            sSlots[i].used = 1;
            sSlots[i].fd = -1;
            return i;
        }
    }
    return FILEHND_INVALID;
}

file_t fs_open(const char *fn, int mode)
{
    char path[512];
    file_t f;
    FsSlot *s;

    if (xbox_fs_translate(fn, path, sizeof(path)) < 0)
        return FILEHND_INVALID;
    lock();
    f = slot_take();
    if (f == FILEHND_INVALID)
    {
        unlock();
        dbglog(DBG_ERROR, "fs_open: out of handles opening %s\n", fn);
        return FILEHND_INVALID;
    }
    s = &sSlots[f];
    if (mode & O_DIR)
    {
        s->dir = opendir(path);
        if (s->dir == NULL)
        {
            s->used = 0;
            unlock();
            return FILEHND_INVALID;
        }
        s->is_dir = 1;
    }
    else
    {
        int flags = 0, acc = mode & 3;

        flags = acc == 1 ? O_WRONLY : acc == 2 ? O_RDWR : O_RDONLY;
        if (mode & 0x40) flags |= O_CREAT;      /* the values <fcntl.h> gives the port's sources */
        if (mode & 0x200) flags |= O_TRUNC;
        if (mode & 0x400) flags |= O_APPEND;
        s->fd = open(path, flags | O_CLOEXEC, 0644);
        if (s->fd < 0)
        {
            s->used = 0;
            unlock();
            return FILEHND_INVALID;
        }
    }
    unlock();
    return f;
}

int fs_close(file_t hnd)
{
    FsSlot *s;

    lock();
    s = slot_of(hnd);
    if (s == NULL)
    {
        unlock();
        return -1;
    }
    if (s->is_dir)
        closedir(s->dir);
    else
        close(s->fd);
    s->used = 0;
    unlock();
    return 0;
}

static int file_of(file_t hnd)
{
    FsSlot *s;
    int fd;

    lock();
    s = slot_of(hnd);
    fd = (s != NULL && !s->is_dir) ? s->fd : -1;
    unlock();
    return fd;
}

ssize_t fs_read(file_t hnd, void *buffer, size_t cnt)
{
    int fd = file_of(hnd);
    size_t got = 0;

    if (fd < 0)
        return -1;
    while (got < cnt)
    {
        ssize_t r = read(fd, (char *)buffer + got, cnt - got);

        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            return got ? (ssize_t)got : -1;
        }
        if (r == 0)
            break;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

ssize_t fs_write(file_t hnd, const void *buffer, size_t cnt)
{
    int fd = file_of(hnd);
    size_t put = 0;

    if (fd < 0)
        return -1;
    while (put < cnt)
    {
        ssize_t r = write(fd, (const char *)buffer + put, cnt - put);

        if (r < 0)
        {
            if (errno == EINTR)
                continue;
            return -1;
        }
        put += (size_t)r;
    }
    return (ssize_t)put;
}

off_t fs_seek(file_t hnd, off_t offset, int whence)
{
    int fd = file_of(hnd);

    return fd < 0 ? -1 : lseek(fd, offset, whence);
}

off_t fs_tell(file_t hnd)
{
    return fs_seek(hnd, 0, SEEK_CUR);
}

ssize_t fs_total(file_t hnd)
{
    int fd = file_of(hnd);
    struct stat st;

    if (fd < 0 || fstat(fd, &st) != 0)
        return -1;
    return (ssize_t)st.st_size;
}

const dirent_t *fs_readdir(file_t hnd)
{
    FsSlot *s;
    const dirent_t *rv = NULL;

    lock();
    s = slot_of(hnd);
    if (s != NULL && s->is_dir)
    {
        struct dirent *e;

        while ((e = readdir(s->dir)) != NULL)
        {
            if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0)
                continue;
            memset(&s->de, 0, sizeof(s->de));
            strncpy(s->de.name, e->d_name, sizeof(s->de.name) - 1);
            s->de.size = e->d_type == DT_DIR ? -1 : 0;
            s->de.attr = e->d_type == DT_DIR ? O_DIR : 0;
            rv = &s->de;
            break;
        }
    }
    unlock();
    return rv;
}

/* KOS maps a file into memory only on the romdisk; there is none here (data/ is read like /cd): NULL, read it */
void *fs_mmap(file_t hnd)
{
    (void)hnd;
    return NULL;
}

int fs_unlink(const char *fn)
{
    char path[512];

    if (xbox_fs_translate(fn, path, sizeof(path)) < 0)
        return -1;
    return unlink(path) == 0 ? 0 : -1;
}

int fs_mkdir(const char *fn)
{
    char path[512];

    if (xbox_fs_translate(fn, path, sizeof(path)) < 0)
        return -1;
    return mkdir(path, 0755) == 0 ? 0 : -1;
}
