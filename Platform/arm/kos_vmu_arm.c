/* kos_vmu_arm.c -- the Dreamcast memory card on the console: a VMU whose files live in the save/ folder beside the
 * program (it goes with the SD card).
 *
 * The port's save code (src/dc/vmucard.c, vmusave.c, dcmemcard.c) talks to a card through vmufs: read the root block,
 * list the directory, read a file, write a file, count free blocks. Each VMU file is a file of the same name in save/,
 * holding the same bytes a VMU would (a VMS package, kos_vmu_pkg.c).
 *
 * The card behaves as a freshly formatted 200-block VMU that holds only this game's files: the root block reads as
 * formatted, a file takes ceil(size / 512) blocks, and free blocks are 200 less those. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>

#include <dc/maple.h>
#include <dc/maple/vmu.h>
#include <dc/vmufs.h>
#include <kos/dbglog.h>

#define VMU_BLOCKS      200     /* a VMU's user area */
#define VMU_BLOCK_SIZE  512
#define VMU_ROOT_BLOCK  255
#define SAVE_DIR        "save"

static pthread_mutex_t sLock = PTHREAD_MUTEX_INITIALIZER;
static int sDirState;               /* 0 untried, 1 ready, -1 failed */

static void lock(void) { pthread_mutex_lock(&sLock); }
static void unlock(void) { pthread_mutex_unlock(&sLock); }

static int is_card(maple_device_t *dev)
{
    return dev != NULL && (dev->info.functions & MAPLE_FUNC_MEMCARD) != 0;
}

/* the save folder, made on first use. Locked by the caller. */
static const char *save_dir(void)
{
    if (sDirState == 0)
    {
        if (mkdir(SAVE_DIR, 0755) == 0 || errno == EEXIST)
            sDirState = 1;
        else
        {
            dbglog(DBG_ERROR, "vmu: cannot make %s: %s\n", SAVE_DIR, strerror(errno));
            sDirState = -1;
        }
    }
    return sDirState > 0 ? SAVE_DIR : NULL;
}

static int is_meta(const char *name)
{
    return name[0] == '.' || strstr(name, ".new") != NULL;
}

static uint8_t bcd(int v)
{
    return (uint8_t)(((v / 10) % 10) << 4 | (v % 10));
}

static void stamp_of(time_t t, vmu_timestamp_t *ts)
{
    struct tm tmv;

    memset(ts, 0, sizeof(*ts));
    if (localtime_r(&t, &tmv) == NULL)
        return;
    ts->cent = bcd((tmv.tm_year + 1900) / 100);
    ts->year = bcd((tmv.tm_year + 1900) % 100);
    ts->month = bcd(tmv.tm_mon + 1);
    ts->day = bcd(tmv.tm_mday);
    ts->hour = bcd(tmv.tm_hour);
    ts->min = bcd(tmv.tm_min);
    ts->sec = bcd(tmv.tm_sec);
    ts->dow = (uint8_t)((tmv.tm_wday + 6) % 7);     /* VMU: 0 = Monday */
}

static int blocks_of(long size)
{
    return (int)((size + VMU_BLOCK_SIZE - 1) / VMU_BLOCK_SIZE);
}

/* the card's files, counted. Locked by the caller. -1 when the folder cannot be read. */
static int list(vmu_dir_t *out, int max, int *used_blocks)
{
    const char *dir = save_dir();
    DIR *d;
    struct dirent *e;
    int n = 0, used = 0;

    if (dir == NULL)
        return -1;
    d = opendir(dir);
    if (d != NULL)
    {
        while ((e = readdir(d)) != NULL)
        {
            char path[300];
            struct stat st;

            if (is_meta(e->d_name) || strlen(e->d_name) > 12)
                continue;
            snprintf(path, sizeof(path), "%s/%s", dir, e->d_name);
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode))
                continue;
            used += blocks_of((long)st.st_size);
            if (out != NULL && n < max)
            {
                vmu_dir_t *v = &out[n];

                memset(v, 0, sizeof(*v));
                v->filetype = 0x33;     /* data */
                v->firstblk = (uint16_t)(VMU_BLOCKS - 1 - used);
                memcpy(v->filename, e->d_name, strlen(e->d_name));
                stamp_of(st.st_mtime, &v->timestamp);
                v->filesize = (uint16_t)blocks_of((long)st.st_size);
                v->hdroff = 0;
            }
            n++;
        }
        closedir(d);
    }
    if (used_blocks)
        *used_blocks = used;
    return n;
}

int vmu_block_read(maple_device_t *dev, uint16_t blocknum, uint8_t *buffer)
{
    int ok;

    if (!is_card(dev) || buffer == NULL)
        return MAPLE_EINVALID;
    lock();
    ok = save_dir() != NULL;
    unlock();
    if (!ok)
        return MAPLE_ETIMEOUT;      /* no answer: the card is not there */
    memset(buffer, 0, VMU_BLOCK_SIZE);
    if (blocknum == VMU_ROOT_BLOCK)
    {
        /* a formatted card's root block starts with sixteen 0x55 */
        memset(buffer, 0x55, 16);
        buffer[0x46] = VMU_ROOT_BLOCK - 1;  /* FAT location, as a VMU has it */
        buffer[0x48] = 1;
        buffer[0x4a] = 253;                 /* directory location */
        buffer[0x4c] = 13;
        buffer[0x50] = VMU_BLOCKS;          /* user blocks */
    }
    return MAPLE_EOK;
}

int vmu_block_write(maple_device_t *dev, uint16_t blocknum, const uint8_t *buffer)
{
    (void)dev;      /* nothing in the port writes raw blocks */
    (void)blocknum;
    (void)buffer;
    return MAPLE_ENOTSUPP;
}

int vmufs_readdir(maple_device_t *dev, vmu_dir_t **outbuf, int *outcnt)
{
    vmu_dir_t *d;
    int n;

    if (!is_card(dev) || outbuf == NULL || outcnt == NULL)
        return -1;
    lock();
    n = list(NULL, 0, NULL);
    if (n < 0)
    {
        unlock();
        return -1;
    }
    d = (vmu_dir_t *)calloc((size_t)(n > 0 ? n : 1), sizeof(*d));
    if (d == NULL)
    {
        unlock();
        return -1;
    }
    n = list(d, n, NULL);
    unlock();
    *outbuf = d;
    *outcnt = n < 0 ? 0 : n;
    return 0;
}

static int read_file(const char *name, void **outbuf, int *outsize)
{
    const char *dir = save_dir();
    char path[300];
    FILE *f;
    long size;
    uint8_t *buf;

    if (dir == NULL)
        return -1;
    snprintf(path, sizeof(path), "%s/%s", dir, name);
    f = fopen(path, "rb");
    if (f == NULL)
        return -1;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (uint8_t *)calloc(1, (size_t)blocks_of(size) * VMU_BLOCK_SIZE + 1);   /* a VMU hands back whole blocks */
    if (buf == NULL || size < 0 || fread(buf, 1, (size_t)size, f) != (size_t)size)
    {
        free(buf);
        fclose(f);
        return -1;
    }
    fclose(f);
    *outbuf = buf;
    *outsize = blocks_of(size) * VMU_BLOCK_SIZE;
    return 0;
}

int vmufs_read(maple_device_t *dev, const char *fn, void **outbuf, int *outsize)
{
    int rv;

    if (!is_card(dev) || fn == NULL || outbuf == NULL || outsize == NULL)
        return -1;
    lock();
    rv = read_file(fn, outbuf, outsize);
    unlock();
    return rv;
}

int vmufs_read_dirent(maple_device_t *dev, vmu_dir_t *dirent, void **outbuf, int *outsize)
{
    char name[13];

    if (dirent == NULL)
        return -1;
    memcpy(name, dirent->filename, 12);
    name[12] = '\0';
    return vmufs_read(dev, name, outbuf, outsize);
}

/* written to "<name>.new" and then moved over the old file, so a power cut mid-write leaves the previous save intact */
int vmufs_write(maple_device_t *dev, const char *fn, void *inbuf, int insize, int flags)
{
    const char *dir;
    char path[300], tmp[320];
    int fd, ok;

    if (!is_card(dev) || fn == NULL || strlen(fn) > 12 || inbuf == NULL || insize < 0)
        return -1;
    lock();
    dir = save_dir();
    if (dir == NULL)
    {
        unlock();
        return -1;
    }
    snprintf(path, sizeof(path), "%s/%s", dir, fn);
    snprintf(tmp, sizeof(tmp), "%s/%s.new", dir, fn);
    if (!(flags & VMUFS_OVERWRITE) && access(path, F_OK) == 0)
    {
        unlock();
        return -1;
    }
    fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
    {
        unlock();
        return -1;
    }
    ok = write(fd, inbuf, (size_t)insize) == insize;
    ok = (fsync(fd) == 0) && ok;
    close(fd);
    if (ok)
        ok = rename(tmp, path) == 0;
    if (!ok)
        unlink(tmp);
    unlock();
    return ok ? 0 : -1;
}

int vmufs_delete(maple_device_t *dev, const char *fn)
{
    const char *dir;
    char path[300];
    int ok = 0;

    if (!is_card(dev) || fn == NULL)
        return -1;
    lock();
    dir = save_dir();
    if (dir != NULL)
    {
        snprintf(path, sizeof(path), "%s/%s", dir, fn);
        ok = unlink(path) == 0;
    }
    unlock();
    return ok ? 0 : -1;
}

int vmufs_free_blocks(maple_device_t *dev)
{
    struct statvfs sv;
    int used = 0, free_blocks;

    if (!is_card(dev))
        return -1;
    lock();
    if (list(NULL, 0, &used) < 0)
    {
        unlock();
        return -1;
    }
    unlock();
    free_blocks = VMU_BLOCKS - used;
    if (free_blocks < 0)
        free_blocks = 0;
    if (statvfs(SAVE_DIR, &sv) == 0)
    {
        unsigned long long disk = (unsigned long long)sv.f_bavail * sv.f_frsize / VMU_BLOCK_SIZE;

        if (disk < (unsigned long long)free_blocks)
            free_blocks = (int)disk;
    }
    return free_blocks;
}

/* the console may be switched off with a save still waiting; writes here are synchronous, so there is nothing held */
void arm_save_flush(void)
{
}
