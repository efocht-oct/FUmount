/*
 * FUmount2 — Low-level FUSE passthrough filesystem with noexec bypass
 *
 * Uses the low-level (inode-based) FUSE API, which allows the mountpoint
 * to be the same directory as the source.  This works because the source
 * directory fd is opened with O_PATH *before* the FUSE mount is established,
 * so all subsequent openat()/fstatat() calls operate against the underlying
 * filesystem, not the FUSE layer.
 *
 * Build:
 *   gcc -Wall -Wextra -O2 -o fumount2 fumount2.c $(pkg-config fuse3 --cflags --libs)
 *
 * Usage:
 *   fumount2 [options] <mountpoint>
 *   fumount2 -o source=/path/to/dir <mountpoint>
 *   fusermount3 -u <mountpoint>
 *
 * If source is omitted, the mountpoint itself is used as the source.
 */

#define _GNU_SOURCE
#define FUSE_USE_VERSION FUSE_MAKE_VERSION(3, 12)

#include <fuse_lowlevel.h>
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Inode tracking                                                              */
/* -------------------------------------------------------------------------- */

/*
 * Each lo_inode holds an O_PATH fd that refers to the underlying file.
 * We cast lo_inode pointers to/from fuse_ino_t (the kernel inode handle).
 * The root inode is stored inline in lo_data and is never freed.
 */
struct lo_inode {
    struct lo_inode *next;    /* doubly-linked list, protected by lo->mutex */
    struct lo_inode *prev;
    int              fd;      /* O_PATH fd into the real filesystem */
    ino_t            ino;     /* real st_ino   */
    dev_t            dev;     /* real st_dev   */
    uint64_t         nlookup; /* FUSE reference count */
};

struct lo_data {
    pthread_mutex_t  mutex;
    char            *source;
    double           timeout;
    int              debug;
    struct lo_inode  root;   /* sentinel for the inode list */
};

/* -------------------------------------------------------------------------- */
/* Configuration options                                                       */
/* -------------------------------------------------------------------------- */

static const struct fuse_opt lo_opts[] = {
    { "source=%s",   offsetof(struct lo_data, source),  0 },
    { "timeout=%lf", offsetof(struct lo_data, timeout), 0 },
    FUSE_OPT_END
};

/* -------------------------------------------------------------------------- */
/* Helpers                                                                     */
/* -------------------------------------------------------------------------- */

static struct lo_data *lo_data_get(fuse_req_t req)
{
    return (struct lo_data *)fuse_req_userdata(req);
}

static struct lo_inode *lo_inode_get(fuse_req_t req, fuse_ino_t ino)
{
    if (ino == FUSE_ROOT_ID)
        return &lo_data_get(req)->root;
    return (struct lo_inode *)(uintptr_t)ino;
}

static int lo_fd(fuse_req_t req, fuse_ino_t ino)
{
    return lo_inode_get(req, ino)->fd;
}

/* Format /proc/self/fd/N for an O_PATH fd — needed for operations that
 * require a path string (chmod, truncate, xattr, etc.). */
static void procfd(char *buf, size_t bufsz, int fd)
{
    snprintf(buf, bufsz, "/proc/self/fd/%d", fd);
}

/* Find an existing inode by dev+ino.  Returns it with nlookup incremented. */
static struct lo_inode *lo_find(struct lo_data *lo, struct stat *st)
{
    struct lo_inode *p;
    struct lo_inode *ret = NULL;

    pthread_mutex_lock(&lo->mutex);
    for (p = lo->root.next; p != &lo->root; p = p->next) {
        if (p->ino == st->st_ino && p->dev == st->st_dev) {
            assert(p->nlookup > 0);
            ret = p;
            ret->nlookup++;
            break;
        }
    }
    pthread_mutex_unlock(&lo->mutex);
    return ret;
}

/* Insert a new inode into the list and return it. */
static struct lo_inode *lo_insert(struct lo_data *lo, int fd, struct stat *st)
{
    struct lo_inode *inode = calloc(1, sizeof(*inode));
    if (!inode)
        return NULL;

    inode->fd      = fd;
    inode->ino     = st->st_ino;
    inode->dev     = st->st_dev;
    inode->nlookup = 1;

    pthread_mutex_lock(&lo->mutex);
    struct lo_inode *prev = &lo->root;
    struct lo_inode *next = prev->next;
    next->prev  = inode;
    inode->next = next;
    inode->prev = prev;
    prev->next  = inode;
    pthread_mutex_unlock(&lo->mutex);

    return inode;
}

static void unref_inode(struct lo_data *lo, struct lo_inode *inode, uint64_t n)
{
    if (!inode)
        return;

    pthread_mutex_lock(&lo->mutex);
    assert(inode->nlookup >= n);
    inode->nlookup -= n;
    if (!inode->nlookup) {
        struct lo_inode *prev = inode->prev;
        struct lo_inode *next = inode->next;
        next->prev = prev;
        prev->next = next;
        pthread_mutex_unlock(&lo->mutex);
        close(inode->fd);
        free(inode);
    } else {
        pthread_mutex_unlock(&lo->mutex);
    }
}

/* Common lookup: openat(parent_fd, name, O_PATH), stat, find-or-insert,
 * fill fuse_entry_param. Returns 0 on success, errno on failure. */
static int lo_do_lookup(fuse_req_t req, fuse_ino_t parent,
                        const char *name, struct fuse_entry_param *e)
{
    struct lo_data *lo = lo_data_get(req);
    int newfd;
    int saverr;
    struct lo_inode *inode;

    memset(e, 0, sizeof(*e));
    e->attr_timeout  = lo->timeout;
    e->entry_timeout = lo->timeout;

    newfd = openat(lo_fd(req, parent), name, O_PATH | O_NOFOLLOW);
    if (newfd == -1)
        return errno;

    if (fstatat(newfd, "", &e->attr, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) == -1) {
        saverr = errno;
        close(newfd);
        return saverr;
    }

    inode = lo_find(lo, &e->attr);
    if (inode) {
        close(newfd);
    } else {
        inode = lo_insert(lo, newfd, &e->attr);
        if (!inode) {
            close(newfd);
            return ENOMEM;
        }
    }

    e->ino = (uintptr_t)inode;
    return 0;
}

/* -------------------------------------------------------------------------- */
/* mknod wrapper — create regular files, dirs, symlinks, fifos, devices       */
/* -------------------------------------------------------------------------- */

static int mknod_wrapper(int dirfd, const char *path,
                         const char *link, int mode, dev_t rdev)
{
    int res;

    if (S_ISREG(mode)) {
        res = openat(dirfd, path, O_CREAT | O_EXCL | O_WRONLY, mode);
        if (res >= 0)
            res = close(res);
    } else if (S_ISDIR(mode)) {
        res = mkdirat(dirfd, path, mode);
    } else if (S_ISLNK(mode) && link != NULL) {
        res = symlinkat(link, dirfd, path);
    } else if (S_ISFIFO(mode)) {
        res = mkfifoat(dirfd, path, mode);
    } else {
        res = mknodat(dirfd, path, mode, rdev);
    }
    return res;
}

/* -------------------------------------------------------------------------- */
/* FUSE low-level callbacks                                                    */
/* -------------------------------------------------------------------------- */

static void lo_init(void *userdata, struct fuse_conn_info *conn)
{
    (void)userdata;
    (void)conn;
}

static void lo_destroy(void *userdata)
{
    struct lo_data *lo = (struct lo_data *)userdata;

    while (lo->root.next != &lo->root) {
        struct lo_inode *next = lo->root.next;
        lo->root.next = next->next;
        close(next->fd);
        free(next);
    }
}

static void lo_lookup(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    struct fuse_entry_param e;
    int err = lo_do_lookup(req, parent, name, &e);
    if (err)
        fuse_reply_err(req, err);
    else
        fuse_reply_entry(req, &e);
}

static void lo_forget(fuse_req_t req, fuse_ino_t ino, uint64_t nlookup)
{
    unref_inode(lo_data_get(req), lo_inode_get(req, ino), nlookup);
    fuse_reply_none(req);
}

static void lo_forget_multi(fuse_req_t req, size_t count,
                            struct fuse_forget_data *forgets)
{
    struct lo_data *lo = lo_data_get(req);
    for (size_t i = 0; i < count; i++)
        unref_inode(lo, lo_inode_get(req, forgets[i].ino), forgets[i].nlookup);
    fuse_reply_none(req);
}

static void lo_getattr(fuse_req_t req, fuse_ino_t ino,
                       struct fuse_file_info *fi)
{
    struct stat buf;
    struct lo_data *lo = lo_data_get(req);
    int fd = fi ? (int)fi->fh : lo_fd(req, ino);

    if (fstatat(fd, "", &buf, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) == -1)
        fuse_reply_err(req, errno);
    else
        fuse_reply_attr(req, &buf, lo->timeout);
}

static void lo_setattr(fuse_req_t req, fuse_ino_t ino, struct stat *attr,
                       int valid, struct fuse_file_info *fi)
{
    struct lo_inode *inode = lo_inode_get(req, ino);
    int ifd = inode->fd;
    int res;
    char proc[64];

    if (valid & FUSE_SET_ATTR_MODE) {
        if (fi) {
            res = fchmod((int)fi->fh, attr->st_mode);
        } else {
            procfd(proc, sizeof(proc), ifd);
            res = chmod(proc, attr->st_mode);
        }
        if (res == -1) goto out_err;
    }

    if (valid & (FUSE_SET_ATTR_UID | FUSE_SET_ATTR_GID)) {
        uid_t uid = (valid & FUSE_SET_ATTR_UID) ? attr->st_uid : (uid_t)-1;
        gid_t gid = (valid & FUSE_SET_ATTR_GID) ? attr->st_gid : (gid_t)-1;
        res = fchownat(ifd, "", uid, gid, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW);
        if (res == -1) goto out_err;
    }

    if (valid & FUSE_SET_ATTR_SIZE) {
        if (fi) {
            res = ftruncate((int)fi->fh, attr->st_size);
        } else {
            procfd(proc, sizeof(proc), ifd);
            res = truncate(proc, attr->st_size);
        }
        if (res == -1) goto out_err;
    }

    if (valid & (FUSE_SET_ATTR_ATIME | FUSE_SET_ATTR_MTIME)) {
        struct timespec tv[2] = {
            { .tv_sec = 0, .tv_nsec = UTIME_OMIT },
            { .tv_sec = 0, .tv_nsec = UTIME_OMIT },
        };
        if (valid & FUSE_SET_ATTR_ATIME_NOW)
            tv[0].tv_nsec = UTIME_NOW;
        else if (valid & FUSE_SET_ATTR_ATIME)
            tv[0] = attr->st_atim;

        if (valid & FUSE_SET_ATTR_MTIME_NOW)
            tv[1].tv_nsec = UTIME_NOW;
        else if (valid & FUSE_SET_ATTR_MTIME)
            tv[1] = attr->st_mtim;

        if (fi)
            res = futimens((int)fi->fh, tv);
        else {
            procfd(proc, sizeof(proc), ifd);
            res = utimensat(AT_FDCWD, proc, tv, 0);
        }
        if (res == -1) goto out_err;
    }

    lo_getattr(req, ino, fi);
    return;

out_err:
    fuse_reply_err(req, errno);
}

static void lo_readlink(fuse_req_t req, fuse_ino_t ino)
{
    char buf[PATH_MAX + 1];
    ssize_t res = readlinkat(lo_fd(req, ino), "", buf, sizeof(buf));
    if (res == -1)
        return (void)fuse_reply_err(req, errno);
    if ((size_t)res == sizeof(buf))
        return (void)fuse_reply_err(req, ENAMETOOLONG);
    buf[res] = '\0';
    fuse_reply_readlink(req, buf);
}

static void lo_mknod(fuse_req_t req, fuse_ino_t parent,
                     const char *name, mode_t mode, dev_t rdev)
{
    struct lo_inode *dir = lo_inode_get(req, parent);
    struct fuse_entry_param e;
    int saverr;

    int res = mknod_wrapper(dir->fd, name, NULL, (int)mode, rdev);
    saverr = errno;
    if (res == -1)
        return (void)fuse_reply_err(req, saverr);

    saverr = lo_do_lookup(req, parent, name, &e);
    if (saverr)
        fuse_reply_err(req, saverr);
    else
        fuse_reply_entry(req, &e);
}

static void lo_mkdir(fuse_req_t req, fuse_ino_t parent,
                     const char *name, mode_t mode)
{
    struct lo_inode *dir = lo_inode_get(req, parent);
    struct fuse_entry_param e;
    int saverr;

    int res = mkdirat(dir->fd, name, mode);
    saverr = errno;
    if (res == -1)
        return (void)fuse_reply_err(req, saverr);

    saverr = lo_do_lookup(req, parent, name, &e);
    if (saverr)
        fuse_reply_err(req, saverr);
    else
        fuse_reply_entry(req, &e);
}

static void lo_symlink(fuse_req_t req, const char *link,
                       fuse_ino_t parent, const char *name)
{
    struct lo_inode *dir = lo_inode_get(req, parent);
    struct fuse_entry_param e;
    int saverr;

    int res = symlinkat(link, dir->fd, name);
    saverr = errno;
    if (res == -1)
        return (void)fuse_reply_err(req, saverr);

    saverr = lo_do_lookup(req, parent, name, &e);
    if (saverr)
        fuse_reply_err(req, saverr);
    else
        fuse_reply_entry(req, &e);
}

static void lo_link(fuse_req_t req, fuse_ino_t ino,
                    fuse_ino_t parent, const char *name)
{
    struct lo_data *lo = lo_data_get(req);
    struct lo_inode *inode = lo_inode_get(req, ino);
    struct fuse_entry_param e;
    char proc[64];

    memset(&e, 0, sizeof(e));
    e.attr_timeout  = lo->timeout;
    e.entry_timeout = lo->timeout;

    procfd(proc, sizeof(proc), inode->fd);
    int res = linkat(AT_FDCWD, proc, lo_fd(req, parent), name,
                     AT_SYMLINK_FOLLOW);
    if (res == -1)
        return (void)fuse_reply_err(req, errno);

    if (fstatat(inode->fd, "", &e.attr, AT_EMPTY_PATH | AT_SYMLINK_NOFOLLOW) == -1)
        return (void)fuse_reply_err(req, errno);

    pthread_mutex_lock(&lo->mutex);
    inode->nlookup++;
    pthread_mutex_unlock(&lo->mutex);
    e.ino = (uintptr_t)inode;

    fuse_reply_entry(req, &e);
}

static void lo_unlink(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    int res = unlinkat(lo_fd(req, parent), name, 0);
    fuse_reply_err(req, res == -1 ? errno : 0);
}

static void lo_rmdir(fuse_req_t req, fuse_ino_t parent, const char *name)
{
    int res = unlinkat(lo_fd(req, parent), name, AT_REMOVEDIR);
    fuse_reply_err(req, res == -1 ? errno : 0);
}

static void lo_rename(fuse_req_t req, fuse_ino_t parent, const char *name,
                      fuse_ino_t newparent, const char *newname,
                      unsigned int flags)
{
    int res;
    if (flags) {
        res = (int)syscall(SYS_renameat2,
                           lo_fd(req, parent), name,
                           lo_fd(req, newparent), newname,
                           flags);
    } else {
        res = renameat(lo_fd(req, parent), name,
                       lo_fd(req, newparent), newname);
    }
    fuse_reply_err(req, res == -1 ? errno : 0);
}

/* -------------------------------------------------------------------------- */
/* Directory operations                                                        */
/* -------------------------------------------------------------------------- */

struct lo_dirp {
    DIR    *dp;
    struct  dirent *entry;
    off_t   offset;
};

static struct lo_dirp *lo_dirp(struct fuse_file_info *fi)
{
    return (struct lo_dirp *)(uintptr_t)fi->fh;
}

static void lo_opendir(fuse_req_t req, fuse_ino_t ino,
                       struct fuse_file_info *fi)
{
    struct lo_dirp *d = calloc(1, sizeof(*d));
    if (!d)
        return (void)fuse_reply_err(req, ENOMEM);

    int fd = openat(lo_fd(req, ino), ".", O_RDONLY);
    if (fd == -1) {
        free(d);
        return (void)fuse_reply_err(req, errno);
    }

    d->dp = fdopendir(fd);
    if (!d->dp) {
        int err = errno;
        close(fd);
        free(d);
        return (void)fuse_reply_err(req, err);
    }

    fi->fh = (uintptr_t)d;
    fuse_reply_open(req, fi);
}

static void lo_readdir(fuse_req_t req, fuse_ino_t ino, size_t size,
                       off_t offset, struct fuse_file_info *fi)
{
    struct lo_dirp *d = lo_dirp(fi);
    char *buf;
    char *p;
    size_t rem = size;

    (void)ino;

    buf = calloc(1, size);
    if (!buf)
        return (void)fuse_reply_err(req, ENOMEM);
    p = buf;

    if (offset != d->offset) {
        seekdir(d->dp, offset);
        d->entry  = NULL;
        d->offset = offset;
    }

    while (1) {
        if (!d->entry) {
            errno = 0;
            d->entry = readdir(d->dp);
            if (!d->entry)
                break;
        }

        off_t nextoff = d->entry->d_off;
        struct stat st = {
            .st_ino  = d->entry->d_ino,
            .st_mode = (mode_t)(d->entry->d_type << 12),
        };

        size_t entsize = fuse_add_direntry(req, p, rem, d->entry->d_name,
                                           &st, nextoff);
        if (entsize > rem)
            break;

        p   += entsize;
        rem -= entsize;
        d->entry  = NULL;
        d->offset = nextoff;
    }

    fuse_reply_buf(req, buf, size - rem);
    free(buf);
}

static void lo_releasedir(fuse_req_t req, fuse_ino_t ino,
                          struct fuse_file_info *fi)
{
    struct lo_dirp *d = lo_dirp(fi);
    (void)ino;
    closedir(d->dp);
    free(d);
    fuse_reply_err(req, 0);
}

static void lo_fsyncdir(fuse_req_t req, fuse_ino_t ino, int datasync,
                        struct fuse_file_info *fi)
{
    int fd = dirfd(lo_dirp(fi)->dp);
    (void)ino;
    int res = datasync ? fdatasync(fd) : fsync(fd);
    fuse_reply_err(req, res == -1 ? errno : 0);
}

/* -------------------------------------------------------------------------- */
/* File operations                                                             */
/* -------------------------------------------------------------------------- */

static void lo_open(fuse_req_t req, fuse_ino_t ino,
                    struct fuse_file_info *fi)
{
    char proc[64];
    procfd(proc, sizeof(proc), lo_fd(req, ino));

    int fd = open(proc, fi->flags & ~O_NOFOLLOW);
    if (fd == -1)
        return (void)fuse_reply_err(req, errno);

    fi->fh = (uint64_t)fd;
    fuse_reply_open(req, fi);
}

static void lo_create(fuse_req_t req, fuse_ino_t parent,
                      const char *name, mode_t mode,
                      struct fuse_file_info *fi)
{
    struct fuse_entry_param e;

    int fd = openat(lo_fd(req, parent), name,
                    (fi->flags | O_CREAT) & ~O_NOFOLLOW, mode);
    if (fd == -1)
        return (void)fuse_reply_err(req, errno);

    fi->fh = (uint64_t)fd;

    int err = lo_do_lookup(req, parent, name, &e);
    if (err)
        fuse_reply_err(req, err);
    else
        fuse_reply_create(req, &e, fi);
}

static void lo_read(fuse_req_t req, fuse_ino_t ino, size_t size,
                    off_t offset, struct fuse_file_info *fi)
{
    (void)ino;
    struct fuse_bufvec buf = FUSE_BUFVEC_INIT(size);
    buf.buf[0].flags = FUSE_BUF_IS_FD | FUSE_BUF_FD_SEEK;
    buf.buf[0].fd    = (int)fi->fh;
    buf.buf[0].pos   = offset;
    fuse_reply_data(req, &buf, FUSE_BUF_SPLICE_MOVE);
}

static void lo_write_buf(fuse_req_t req, fuse_ino_t ino,
                         struct fuse_bufvec *in_buf, off_t off,
                         struct fuse_file_info *fi)
{
    (void)ino;
    struct fuse_bufvec out_buf = FUSE_BUFVEC_INIT(fuse_buf_size(in_buf));
    out_buf.buf[0].flags = FUSE_BUF_IS_FD | FUSE_BUF_FD_SEEK;
    out_buf.buf[0].fd    = (int)fi->fh;
    out_buf.buf[0].pos   = off;

    ssize_t res = fuse_buf_copy(&out_buf, in_buf, 0);
    if (res < 0)
        fuse_reply_err(req, (int)-res);
    else
        fuse_reply_write(req, (size_t)res);
}

static void lo_release(fuse_req_t req, fuse_ino_t ino,
                       struct fuse_file_info *fi)
{
    (void)ino;
    close((int)fi->fh);
    fuse_reply_err(req, 0);
}

static void lo_flush(fuse_req_t req, fuse_ino_t ino,
                     struct fuse_file_info *fi)
{
    (void)ino;
    int res = close(dup((int)fi->fh));
    fuse_reply_err(req, res == -1 ? errno : 0);
}

static void lo_fsync(fuse_req_t req, fuse_ino_t ino, int datasync,
                     struct fuse_file_info *fi)
{
    (void)ino;
    int res = datasync ? fdatasync((int)fi->fh) : fsync((int)fi->fh);
    fuse_reply_err(req, res == -1 ? errno : 0);
}

static void lo_statfs(fuse_req_t req, fuse_ino_t ino)
{
    struct statvfs stbuf;
    int res = fstatvfs(lo_fd(req, ino), &stbuf);
    if (res == -1)
        fuse_reply_err(req, errno);
    else
        fuse_reply_statfs(req, &stbuf);
}

static void lo_fallocate(fuse_req_t req, fuse_ino_t ino, int mode,
                         off_t offset, off_t length,
                         struct fuse_file_info *fi)
{
    (void)ino;
    int res = fallocate((int)fi->fh, mode, offset, length);
    fuse_reply_err(req, res == -1 ? errno : 0);
}

static void lo_flock(fuse_req_t req, fuse_ino_t ino,
                     struct fuse_file_info *fi, int op)
{
    (void)ino;
    int res = flock((int)fi->fh, op);
    fuse_reply_err(req, res == -1 ? errno : 0);
}

static void lo_copy_file_range(fuse_req_t req,
                               fuse_ino_t ino_in, off_t off_in,
                               struct fuse_file_info *fi_in,
                               fuse_ino_t ino_out, off_t off_out,
                               struct fuse_file_info *fi_out,
                               size_t len, int flags)
{
    (void)ino_in;
    (void)ino_out;
    ssize_t res = copy_file_range((int)fi_in->fh, &off_in,
                                  (int)fi_out->fh, &off_out,
                                  len, (unsigned int)flags);
    if (res < 0)
        fuse_reply_err(req, errno);
    else
        fuse_reply_write(req, (size_t)res);
}

static void lo_lseek(fuse_req_t req, fuse_ino_t ino, off_t off,
                     int whence, struct fuse_file_info *fi)
{
    (void)ino;
    off_t res = lseek((int)fi->fh, off, whence);
    if (res != -1)
        fuse_reply_lseek(req, res);
    else
        fuse_reply_err(req, errno);
}

/* -------------------------------------------------------------------------- */
/* Extended attributes                                                         */
/* -------------------------------------------------------------------------- */

static void lo_getxattr(fuse_req_t req, fuse_ino_t ino,
                        const char *name, size_t size)
{
    char proc[64];
    procfd(proc, sizeof(proc), lo_inode_get(req, ino)->fd);

    if (size) {
        char *value = malloc(size);
        if (!value)
            return (void)fuse_reply_err(req, ENOMEM);
        ssize_t ret = getxattr(proc, name, value, size);
        if (ret == -1) {
            free(value);
            return (void)fuse_reply_err(req, errno);
        }
        fuse_reply_buf(req, value, (size_t)ret);
        free(value);
    } else {
        ssize_t ret = getxattr(proc, name, NULL, 0);
        if (ret == -1)
            fuse_reply_err(req, errno);
        else
            fuse_reply_xattr(req, (size_t)ret);
    }
}

static void lo_listxattr(fuse_req_t req, fuse_ino_t ino, size_t size)
{
    char proc[64];
    procfd(proc, sizeof(proc), lo_inode_get(req, ino)->fd);

    if (size) {
        char *value = malloc(size);
        if (!value)
            return (void)fuse_reply_err(req, ENOMEM);
        ssize_t ret = listxattr(proc, value, size);
        if (ret == -1) {
            free(value);
            return (void)fuse_reply_err(req, errno);
        }
        fuse_reply_buf(req, value, (size_t)ret);
        free(value);
    } else {
        ssize_t ret = listxattr(proc, NULL, 0);
        if (ret == -1)
            fuse_reply_err(req, errno);
        else
            fuse_reply_xattr(req, (size_t)ret);
    }
}

static void lo_setxattr(fuse_req_t req, fuse_ino_t ino,
                        const char *name, const char *value,
                        size_t size, int flags)
{
    char proc[64];
    procfd(proc, sizeof(proc), lo_inode_get(req, ino)->fd);
    int ret = setxattr(proc, name, value, size, flags);
    fuse_reply_err(req, ret == -1 ? errno : 0);
}

static void lo_removexattr(fuse_req_t req, fuse_ino_t ino, const char *name)
{
    char proc[64];
    procfd(proc, sizeof(proc), lo_inode_get(req, ino)->fd);
    int ret = removexattr(proc, name);
    fuse_reply_err(req, ret == -1 ? errno : 0);
}

/* -------------------------------------------------------------------------- */
/* Operations table                                                            */
/* -------------------------------------------------------------------------- */

static const struct fuse_lowlevel_ops lo_oper = {
    .init            = lo_init,
    .destroy         = lo_destroy,
    .lookup          = lo_lookup,
    .forget          = lo_forget,
    .forget_multi    = lo_forget_multi,
    .getattr         = lo_getattr,
    .setattr         = lo_setattr,
    .readlink        = lo_readlink,
    .mknod           = lo_mknod,
    .mkdir           = lo_mkdir,
    .symlink         = lo_symlink,
    .unlink          = lo_unlink,
    .rmdir           = lo_rmdir,
    .rename          = lo_rename,
    .link            = lo_link,
    .open            = lo_open,
    .create          = lo_create,
    .read            = lo_read,
    .write_buf       = lo_write_buf,
    .release         = lo_release,
    .flush           = lo_flush,
    .fsync           = lo_fsync,
    .opendir         = lo_opendir,
    .readdir         = lo_readdir,
    .releasedir      = lo_releasedir,
    .fsyncdir        = lo_fsyncdir,
    .statfs          = lo_statfs,
    .fallocate       = lo_fallocate,
    .flock           = lo_flock,
    .copy_file_range = lo_copy_file_range,
    .lseek           = lo_lseek,
    .getxattr        = lo_getxattr,
    .listxattr       = lo_listxattr,
    .setxattr        = lo_setxattr,
    .removexattr     = lo_removexattr,
};

/* -------------------------------------------------------------------------- */
/* Entry point                                                                 */
/* -------------------------------------------------------------------------- */

static void show_help(const char *progname)
{
    fprintf(stderr,
"Usage: %s [options] <mountpoint>\n"
"\n"
"FUmount2 — Low-level FUSE passthrough filesystem.\n"
"Mirrors a source directory at <mountpoint>, allowing execution of files\n"
"even when the source is on a noexec mount. The source directory can be\n"
"the mountpoint itself (mount-over-self).\n"
"\n"
"Options:\n"
"    -o source=<dir>   Source directory to mirror (default: mountpoint)\n"
"    -o timeout=<N>    Cache timeout in seconds (default: 0)\n"
"    -o allow_other    Allow other users to access the mount\n"
"    -f                Run in foreground\n"
"    -d                Debug output (implies -f)\n"
"    -s                Single-threaded operation\n"
"    -h, --help        This help message\n"
"\n"
"Examples:\n"
"    # Mount on top of itself (source == mountpoint):\n"
"    %s /mnt/noexec\n"
"    /mnt/noexec/tool  # now executable\n"
"\n"
"    # Explicit source:\n"
"    %s -o source=/mnt/noexec /mnt/exec\n"
"\n"
"    # Unmount:\n"
"    fusermount3 -u <mountpoint>\n"
"\n",
        progname, progname, progname);
}

int main(int argc, char *argv[])
{
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);
    struct fuse_session *se;
    struct fuse_cmdline_opts opts;
    struct fuse_loop_config *config;
    struct lo_data lo = { .debug = 0, .timeout = 0.0 };
    int ret = -1;

    umask(0);
    pthread_mutex_init(&lo.mutex, NULL);
    lo.root.next    = &lo.root;
    lo.root.prev    = &lo.root;
    lo.root.fd      = -1;
    lo.root.nlookup = 2; /* root is always referenced */
    lo.source       = NULL;

    if (fuse_parse_cmdline(&args, &opts) != 0)
        return 1;

    if (opts.show_help) {
        show_help(argv[0]);
        fuse_cmdline_help();
        fuse_lowlevel_help();
        ret = 0;
        goto err_out1;
    }
    if (opts.show_version) {
        printf("FUSE library version %s\n", fuse_pkgversion());
        fuse_lowlevel_version();
        ret = 0;
        goto err_out1;
    }

    if (!opts.mountpoint) {
        fprintf(stderr, "Error: no mountpoint specified.\n");
        show_help(argv[0]);
        ret = 1;
        goto err_out1;
    }

    if (fuse_opt_parse(&args, &lo, lo_opts, NULL) == -1)
        return 1;

    lo.debug = opts.debug;

    /* If no source specified, use the mountpoint itself */
    if (!lo.source) {
        lo.source = strdup(opts.mountpoint);
        if (!lo.source) {
            fprintf(stderr, "Error: memory allocation failed\n");
            goto err_out1;
        }
    }

    /* Resolve to absolute path */
    char *real_source = realpath(lo.source, NULL);
    if (!real_source) {
        fprintf(stderr, "Error: cannot resolve source path '%s': %s\n",
                lo.source, strerror(errno));
        goto err_out1;
    }
    free(lo.source);
    lo.source = real_source;

    /* Verify source is a directory */
    struct stat st;
    if (lstat(lo.source, &st) == -1) {
        fprintf(stderr, "Error: cannot stat source '%s': %s\n",
                lo.source, strerror(errno));
        goto err_out1;
    }
    if (!S_ISDIR(st.st_mode)) {
        fprintf(stderr, "Error: source '%s' is not a directory\n", lo.source);
        goto err_out1;
    }

    /* Open the source directory BEFORE mounting — this is the key trick
     * that makes mount-over-self work.  The O_PATH fd refers to the
     * underlying inode, not the FUSE mount that will appear on top. */
    lo.root.fd = open(lo.source, O_PATH);
    if (lo.root.fd == -1) {
        fprintf(stderr, "Error: open(\"%s\", O_PATH): %s\n",
                lo.source, strerror(errno));
        goto err_out1;
    }
    lo.root.ino = st.st_ino;
    lo.root.dev = st.st_dev;

    if (lo.debug)
        fprintf(stderr, "fumount2: source=%s  fd=%d  mounting on %s\n",
                lo.source, lo.root.fd, opts.mountpoint);

    se = fuse_session_new(&args, &lo_oper, sizeof(lo_oper), &lo);
    if (!se)
        goto err_out1;

    if (fuse_set_signal_handlers(se) != 0)
        goto err_out2;

    if (fuse_session_mount(se, opts.mountpoint) != 0)
        goto err_out3;

    fuse_daemonize(opts.foreground);

    if (opts.singlethread) {
        ret = fuse_session_loop(se);
    } else {
        config = fuse_loop_cfg_create();
        fuse_loop_cfg_set_clone_fd(config, opts.clone_fd);
        fuse_loop_cfg_set_max_threads(config, opts.max_threads);
        ret = fuse_session_loop_mt(se, config);
        fuse_loop_cfg_destroy(config);
    }

    fuse_session_unmount(se);
err_out3:
    fuse_remove_signal_handlers(se);
err_out2:
    fuse_session_destroy(se);
err_out1:
    free(opts.mountpoint);
    fuse_opt_free_args(&args);
    if (lo.root.fd >= 0)
        close(lo.root.fd);
    free(lo.source);
    return ret ? 1 : 0;
}
