/*
 * FUmount — FUSE passthrough filesystem with noexec bypass
 *
 * Mirrors a source directory at a new mountpoint. Because the FUSE mount
 * is a separate VFS mount with its own mount options, files can be executed
 * through the FUSE mountpoint even when the source directory resides on a
 * filesystem mounted with the noexec option.
 *
 * The noexec kernel check applies per-mount. The FUSE daemon reads source
 * file data via ordinary read() (unaffected by noexec). execve() against
 * the FUSE mountpoint is checked against the FUSE mount's flags, not the
 * underlying source mount's flags.
 *
 * Build:
 *   gcc -Wall -Wextra -O2 -o fumount fumount.c $(pkg-config fuse3 --cflags --libs)
 *
 * Usage:
 *   fumount --source=<dir> <mountpoint> [FUSE options]
 *   fusermount3 -u <mountpoint>
 */

#define _GNU_SOURCE
#define FUSE_USE_VERSION 31

#include <fuse.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/limits.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/xattr.h>
#include <unistd.h>

/* -------------------------------------------------------------------------- */
/* Option parsing                                                              */
/* -------------------------------------------------------------------------- */

static struct {
    const char *source;
    int show_help;
} options;

#define OPTION(t, p) { t, offsetof(__typeof__(options), p), 1 }

static const struct fuse_opt option_spec[] = {
    OPTION("--source=%s", source),
    OPTION("-h",          show_help),
    OPTION("--help",      show_help),
    FUSE_OPT_END
};

/* -------------------------------------------------------------------------- */
/* Path helpers                                                                */
/* -------------------------------------------------------------------------- */

/*
 * Allocate and return the full path in the source directory corresponding to
 * the FUSE-relative path. The caller must free() the returned pointer.
 * Returns NULL and sets errno on allocation failure.
 */
static char *fullpath(const char *path)
{
    size_t srclen  = strlen(options.source);
    size_t pathlen = strlen(path);

    /* source never has a trailing slash after realpath() in main(), but
     * handle it defensively. */
    if (srclen > 1 && options.source[srclen - 1] == '/')
        srclen--;

    /* path always starts with '/' from FUSE; buffer needs srclen + pathlen + NUL */
    char *fp = malloc(srclen + pathlen + 1);
    if (!fp)
        return NULL;

    memcpy(fp, options.source, srclen);
    /* path begins with '/', so concatenate directly */
    memcpy(fp + srclen, path, pathlen + 1); /* +1 copies the NUL */
    return fp;
}

/* -------------------------------------------------------------------------- */
/* FUSE callbacks                                                              */
/* -------------------------------------------------------------------------- */

static void *xmp_init(struct fuse_conn_info *conn, struct fuse_config *cfg)
{
    (void)conn;
    cfg->use_ino           = 1; /* expose real inode numbers */
    cfg->entry_timeout     = 0; /* don't cache directory entry lookups */
    cfg->attr_timeout      = 0; /* don't cache file attributes */
    cfg->negative_timeout  = 0; /* don't cache negative lookups */
    return NULL;
}

static int xmp_getattr(const char *path, struct stat *stbuf,
                       struct fuse_file_info *fi)
{
    (void)fi;
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int res = lstat(fp, stbuf);
    free(fp);
    return res == -1 ? -errno : 0;
}

static int xmp_access(const char *path, int mask)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int res = access(fp, mask);
    free(fp);
    return res == -1 ? -errno : 0;
}

static int xmp_readlink(const char *path, char *buf, size_t size)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    ssize_t res = readlink(fp, buf, size - 1);
    free(fp);
    if (res == -1) return -errno;
    buf[res] = '\0';
    return 0;
}

static int xmp_readdir(const char *path, void *buf, fuse_fill_dir_t filler,
                       off_t offset, struct fuse_file_info *fi,
                       enum fuse_readdir_flags flags)
{
    (void)offset;
    (void)fi;
    (void)flags;

    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;

    DIR *dp = opendir(fp);
    free(fp);
    if (!dp) return -errno;

    struct dirent *de;
    while ((de = readdir(dp)) != NULL) {
        struct stat st = {0};
        st.st_ino  = de->d_ino;
        st.st_mode = (mode_t)(de->d_type << 12);
        if (filler(buf, de->d_name, &st, 0, 0) != 0)
            break;
    }
    closedir(dp);
    return 0;
}

static int xmp_mknod(const char *path, mode_t mode, dev_t rdev)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int res = S_ISFIFO(mode) ? mkfifo(fp, mode) : mknod(fp, mode, rdev);
    free(fp);
    return res == -1 ? -errno : 0;
}

static int xmp_mkdir(const char *path, mode_t mode)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int res = mkdir(fp, mode);
    free(fp);
    return res == -1 ? -errno : 0;
}

static int xmp_unlink(const char *path)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int res = unlink(fp);
    free(fp);
    return res == -1 ? -errno : 0;
}

static int xmp_rmdir(const char *path)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int res = rmdir(fp);
    free(fp);
    return res == -1 ? -errno : 0;
}

/* target is the link path (destination of the symlink, inside the mount) */
static int xmp_symlink(const char *target, const char *linkpath)
{
    char *fp = fullpath(linkpath);
    if (!fp) return -ENOMEM;
    int res = symlink(target, fp);
    free(fp);
    return res == -1 ? -errno : 0;
}

static int xmp_rename(const char *from, const char *to, unsigned int flags)
{
    char *fpfrom = fullpath(from);
    if (!fpfrom) return -ENOMEM;
    char *fpto = fullpath(to);
    if (!fpto) { free(fpfrom); return -ENOMEM; }

    int res;
    if (flags == 0) {
        res = rename(fpfrom, fpto);
    } else {
        /* Use renameat2 syscall to pass RENAME_NOREPLACE / RENAME_EXCHANGE */
        res = (int)syscall(SYS_renameat2,
                           AT_FDCWD, fpfrom,
                           AT_FDCWD, fpto,
                           flags);
    }

    free(fpfrom);
    free(fpto);
    return res == -1 ? -errno : 0;
}

static int xmp_link(const char *from, const char *to)
{
    char *fpfrom = fullpath(from);
    if (!fpfrom) return -ENOMEM;
    char *fpto = fullpath(to);
    if (!fpto) { free(fpfrom); return -ENOMEM; }
    int res = link(fpfrom, fpto);
    free(fpfrom);
    free(fpto);
    return res == -1 ? -errno : 0;
}

static int xmp_chmod(const char *path, mode_t mode,
                     struct fuse_file_info *fi)
{
    int res;
    if (fi)
        res = fchmod((int)fi->fh, mode);
    else {
        char *fp = fullpath(path);
        if (!fp) return -ENOMEM;
        res = chmod(fp, mode);
        free(fp);
    }
    return res == -1 ? -errno : 0;
}

static int xmp_chown(const char *path, uid_t uid, gid_t gid,
                     struct fuse_file_info *fi)
{
    int res;
    if (fi)
        res = fchown((int)fi->fh, uid, gid);
    else {
        char *fp = fullpath(path);
        if (!fp) return -ENOMEM;
        res = lchown(fp, uid, gid);
        free(fp);
    }
    return res == -1 ? -errno : 0;
}

static int xmp_truncate(const char *path, off_t size,
                        struct fuse_file_info *fi)
{
    int res;
    if (fi)
        res = ftruncate((int)fi->fh, size);
    else {
        char *fp = fullpath(path);
        if (!fp) return -ENOMEM;
        res = truncate(fp, size);
        free(fp);
    }
    return res == -1 ? -errno : 0;
}

static int xmp_open(const char *path, struct fuse_file_info *fi)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int fd = open(fp, fi->flags);
    free(fp);
    if (fd == -1) return -errno;
    fi->fh = (uint64_t)fd;
    return 0;
}

static int xmp_create(const char *path, mode_t mode,
                      struct fuse_file_info *fi)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int fd = open(fp, fi->flags, mode);
    free(fp);
    if (fd == -1) return -errno;
    fi->fh = (uint64_t)fd;
    return 0;
}

static int xmp_read(const char *path, char *buf, size_t size, off_t offset,
                    struct fuse_file_info *fi)
{
    (void)path;
    ssize_t res = pread((int)fi->fh, buf, size, offset);
    return res == -1 ? -errno : (int)res;
}

static int xmp_write(const char *path, const char *buf, size_t size,
                     off_t offset, struct fuse_file_info *fi)
{
    (void)path;
    ssize_t res = pwrite((int)fi->fh, buf, size, offset);
    return res == -1 ? -errno : (int)res;
}

static int xmp_statfs(const char *path, struct statvfs *stbuf)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int res = statvfs(fp, stbuf);
    free(fp);
    return res == -1 ? -errno : 0;
}

static int xmp_release(const char *path, struct fuse_file_info *fi)
{
    (void)path;
    close((int)fi->fh);
    return 0;
}

static int xmp_fsync(const char *path, int isdatasync,
                     struct fuse_file_info *fi)
{
    (void)path;
    int res = isdatasync ? fdatasync((int)fi->fh) : fsync((int)fi->fh);
    return res == -1 ? -errno : 0;
}

static int xmp_utimens(const char *path, const struct timespec ts[2],
                       struct fuse_file_info *fi)
{
    int res;
    if (fi)
        res = futimens((int)fi->fh, ts);
    else {
        char *fp = fullpath(path);
        if (!fp) return -ENOMEM;
        res = utimensat(AT_FDCWD, fp, ts, AT_SYMLINK_NOFOLLOW);
        free(fp);
    }
    return res == -1 ? -errno : 0;
}

static int xmp_fallocate(const char *path, int mode, off_t offset,
                         off_t length, struct fuse_file_info *fi)
{
    (void)path;
    /* Use fallocate() directly to support all mode flags
     * (FALLOC_FL_KEEP_SIZE, FALLOC_FL_PUNCH_HOLE, etc.) */
    int res = fallocate((int)fi->fh, mode, offset, length);
    return res == -1 ? -errno : 0;
}

static ssize_t xmp_copy_file_range(const char *path_in,
                                   struct fuse_file_info *fi_in,
                                   off_t off_in,
                                   const char *path_out,
                                   struct fuse_file_info *fi_out,
                                   off_t off_out,
                                   size_t len, int flags)
{
    (void)path_in;
    (void)path_out;
    ssize_t res = copy_file_range((int)fi_in->fh,  &off_in,
                                  (int)fi_out->fh, &off_out,
                                  len, (unsigned int)flags);
    return res == -1 ? -errno : res;
}

static int xmp_setxattr(const char *path, const char *name,
                        const char *value, size_t size, int flags)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int res = lsetxattr(fp, name, value, size, flags);
    free(fp);
    return res == -1 ? -errno : 0;
}

static int xmp_getxattr(const char *path, const char *name,
                        char *value, size_t size)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    ssize_t res = lgetxattr(fp, name, value, size);
    free(fp);
    return res == -1 ? -errno : (int)res;
}

static int xmp_listxattr(const char *path, char *list, size_t size)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    ssize_t res = llistxattr(fp, list, size);
    free(fp);
    return res == -1 ? -errno : (int)res;
}

static int xmp_removexattr(const char *path, const char *name)
{
    char *fp = fullpath(path);
    if (!fp) return -ENOMEM;
    int res = lremovexattr(fp, name);
    free(fp);
    return res == -1 ? -errno : 0;
}

/* -------------------------------------------------------------------------- */
/* Operations table                                                            */
/* -------------------------------------------------------------------------- */

static const struct fuse_operations xmp_oper = {
    .init           = xmp_init,
    .getattr        = xmp_getattr,
    .access         = xmp_access,
    .readlink       = xmp_readlink,
    .readdir        = xmp_readdir,
    .mknod          = xmp_mknod,
    .mkdir          = xmp_mkdir,
    .symlink        = xmp_symlink,
    .unlink         = xmp_unlink,
    .rmdir          = xmp_rmdir,
    .rename         = xmp_rename,
    .link           = xmp_link,
    .chmod          = xmp_chmod,
    .chown          = xmp_chown,
    .truncate       = xmp_truncate,
    .open           = xmp_open,
    .create         = xmp_create,
    .read           = xmp_read,
    .write          = xmp_write,
    .statfs         = xmp_statfs,
    .release        = xmp_release,
    .fsync          = xmp_fsync,
    .utimens        = xmp_utimens,
    .fallocate      = xmp_fallocate,
    .copy_file_range = xmp_copy_file_range,
    .setxattr       = xmp_setxattr,
    .getxattr       = xmp_getxattr,
    .listxattr      = xmp_listxattr,
    .removexattr    = xmp_removexattr,
};

/* -------------------------------------------------------------------------- */
/* Entry point                                                                 */
/* -------------------------------------------------------------------------- */

static void show_help(const char *progname)
{
    fprintf(stderr,
"Usage: %s --source=<dir> <mountpoint> [options]\n"
"\n"
"FUmount — FUSE passthrough filesystem that exposes <dir> at <mountpoint>,\n"
"allowing execution of files even when <dir> is on a noexec mount.\n"
"\n"
"Required options:\n"
"    --source=<dir>      Source directory to mirror\n"
"\n"
"Common FUSE options:\n"
"    -o allow_other      Allow other users to access the mount\n"
"                        (requires 'user_allow_other' in /etc/fuse.conf)\n"
"    -f                  Run in foreground\n"
"    -d                  Debug output (implies -f)\n"
"    -s                  Single-threaded operation\n"
"    -h, --help          This help message\n"
"\n"
"Examples:\n"
"    # Mount and execute binaries through the FUSE filesystem:\n"
"    %s --source=/mnt/noexec/bin /mnt/exec\n"
"    /mnt/exec/mytool\n"
"\n"
"    # Unmount:\n"
"    fusermount3 -u /mnt/exec\n"
"\n",
        progname, progname);
}

int main(int argc, char *argv[])
{
    struct fuse_args args = FUSE_ARGS_INIT(argc, argv);

    options.source    = NULL;
    options.show_help = 0;

    if (fuse_opt_parse(&args, &options, option_spec, NULL) == -1)
        return 1;

    if (options.show_help) {
        show_help(argv[0]);
        /* Let libfuse also print its own option list */
        fuse_opt_add_arg(&args, "--help");
        args.argv[0][0] = '\0';
        fuse_main(args.argc, args.argv, &xmp_oper, NULL);
        fuse_opt_free_args(&args);
        return 0;
    }

    if (!options.source) {
        fprintf(stderr, "Error: --source=<dir> is required.\n\n");
        show_help(argv[0]);
        fuse_opt_free_args(&args);
        return 1;
    }

    /* Canonicalize source path to an absolute, resolved path */
    char *real_source = realpath(options.source, NULL);
    if (!real_source) {
        fprintf(stderr, "Error: cannot resolve source path '%s': %s\n",
                options.source, strerror(errno));
        fuse_opt_free_args(&args);
        return 1;
    }
    options.source = real_source;

    int ret = fuse_main(args.argc, args.argv, &xmp_oper, NULL);

    free(real_source);
    fuse_opt_free_args(&args);
    return ret;
}
