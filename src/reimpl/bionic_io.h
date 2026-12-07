#ifndef BLADESLINGER_BIONIC_IO_H
#define BLADESLINGER_BIONIC_IO_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <dirent.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint64_t st_dev;
    uint8_t  __pad0[4];
    uint32_t __st_ino;
    uint32_t st_mode;
    uint32_t st_nlink;
    uint32_t st_uid;
    uint32_t st_gid;
    uint64_t st_rdev;
    uint8_t  __pad3[4];
    int64_t  st_size;
    uint32_t st_blksize;
    uint64_t st_blocks;
    struct { uint32_t tv_sec; uint32_t tv_nsec; } st_atim;
    struct { uint32_t tv_sec; uint32_t tv_nsec; } st_mtim;
    struct { uint32_t tv_sec; uint32_t tv_nsec; } st_ctim;
    uint64_t st_ino;
} stat_bionic;

_Static_assert(sizeof(stat_bionic) == 104, "stat_bionic must be 104 bytes");
_Static_assert(offsetof(stat_bionic, st_size) == 48, "st_size offset 48");
_Static_assert(offsetof(stat_bionic, st_ino) == 96, "st_ino offset 96");

typedef struct __attribute__((packed)) {
    uint64_t d_ino;
    int64_t  d_off;
    uint16_t d_reclen;
    uint8_t  d_type;
    char     d_name[256];
} dirent_bionic;

void bionic_io_remap_path(const char *in, char *out, size_t out_sz);
void bionic_io_write_proc_self(uintptr_t mono_text_s, uintptr_t mono_text_e,
                               uintptr_t mono_data_s, uintptr_t mono_data_e,
                               uintptr_t unity_text_s, uintptr_t unity_text_e,
                               uintptr_t unity_data_s, uintptr_t unity_data_e);

FILE   *bionic_fopen(const char *path, const char *mode);
FILE   *bionic_fdopen(int fd, const char *mode);
int     bionic_fclose(FILE *f);
size_t  bionic_fread(void *ptr, size_t size, size_t nmemb, FILE *f);
size_t  bionic_fwrite(const void *ptr, size_t size, size_t nmemb, FILE *f);
int     bionic_fseek(FILE *f, long offset, int whence);
long    bionic_ftell(FILE *f);
int     bionic_fgetpos(FILE *f, void *pos);
int     bionic_fsetpos(FILE *f, const void *pos);
int     bionic_fflush(FILE *f);
int     bionic_ferror(FILE *f);
int     bionic_feof(FILE *f);
char   *bionic_fgets(char *s, int size, FILE *f);
int     bionic_getc(FILE *f);
int     bionic_ungetc(int c, FILE *f);
int     bionic_fputc(int c, FILE *f);
int     bionic_fputs(const char *s, FILE *f);
int     bionic_setvbuf(FILE *f, char *buf, int mode, size_t size);

int     bionic_open(const char *path, int flags, ...);
int     bionic_close(int fd);
ssize_t bionic_read(int fd, void *buf, size_t count);
ssize_t bionic_write(int fd, const void *buf, size_t count);
off_t   bionic_lseek(int fd, off_t offset, int whence);
int     bionic_stat(const char *path, stat_bionic *buf);
int     bionic_lstat(const char *path, stat_bionic *buf);
int     bionic_fstat(int fd, stat_bionic *buf);
int     bionic_access(const char *path, int mode);
int     bionic_mkdir(const char *path, mode_t mode);
int     bionic_rmdir(const char *path);
int     bionic_unlink(const char *path);
int     bionic_rename(const char *oldpath, const char *newpath);
int     bionic_chmod(const char *path, mode_t mode);
int     bionic_chdir(const char *path);
char   *bionic_getcwd(char *buf, size_t size);
ssize_t bionic_readlink(const char *path, char *buf, size_t bufsiz);
int     bionic_truncate(const char *path, off_t length);
int     bionic_ftruncate(int fd, off_t length);
int     bionic_fsync(int fd);
int     bionic_mkstemp(char *tmpl);
int     bionic_utime(const char *filename, const void *times);
int     bionic_fcntl(int fd, int cmd, ...);
int     bionic_flock(int fd, int operation);
DIR    *bionic_opendir(const char *path);
dirent_bionic *bionic_readdir(DIR *dir);
int     bionic_closedir(DIR *dir);

#ifdef __cplusplus
}
#endif

#endif // BLADESLINGER_BIONIC_IO_H
