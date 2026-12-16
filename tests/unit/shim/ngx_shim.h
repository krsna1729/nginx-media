#ifndef NGX_MEDIA_TEST_SHIM_H
#define NGX_MEDIA_TEST_SHIM_H

/*
 * Test-only stand-in for the NGINX runtime surface used by the portable media
 * core.  Unit tests compile the core sources with -DNGX_MEDIA_UNIT_TEST so that
 * ngx_media_platform.h pulls this header instead of the NGINX headers.
 * Keep this surface tiny: only types and primitives the core actually uses.
 */

/*
 * The production build is handed its POSIX feature macros by ngx_config.h,
 * which is included before any libc header.  Host-side sources the unit
 * harness compiles - the HLS readers, which sleep with usleep() and read a
 * directory with stdio - are written against that surface, so the same macro
 * has to be set here, and before the first libc header below.
 */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include <stddef.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>
#include <strings.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <unistd.h>

#define ngx_strlen(s)  strlen((const char *) (s))
#define ngx_string(str) { sizeof(str) - 1, (u_char *) (str) }
#define ngx_null_string { 0, NULL }
#define ngx_strncmp(s1, s2, n) \
    strncmp((const char *) (s1), (const char *) (s2), (n))
#define ngx_strncasecmp(s1, s2, n) \
    strncasecmp((const char *) (s1), (const char *) (s2), (n))
#define ngx_strlchr(s, last, c) \
    ((u_char *) memchr((s), (c), (size_t) ((last) - (s))))

typedef intptr_t                    ngx_int_t;
typedef uintptr_t                   ngx_uint_t;
typedef ngx_uint_t                  ngx_msec_t;
typedef ngx_int_t                   ngx_flag_t;
typedef uintptr_t                   ngx_atomic_uint_t;
typedef volatile ngx_atomic_uint_t  ngx_atomic_t;
typedef unsigned char               u_char;

typedef struct {
    size_t   len;
    u_char  *data;
} ngx_str_t;

typedef struct ngx_pool_s  ngx_pool_t;
typedef struct ngx_log_s   ngx_log_t;

/*
 * The portable media core opens and reads regular files through nginx's small
 * fd wrappers.  The unit build maps them onto the host POSIX calls so the same
 * source (including the file reader thread) compiles and links unchanged.
 */
typedef int                         ngx_fd_t;
typedef off_t                       ngx_off_t;
typedef struct stat                 ngx_file_info_t;

typedef struct {
    ngx_fd_t    fd;
    ngx_off_t   offset;
    ngx_log_t  *log;
    ngx_str_t   name;
} ngx_file_t;

#define NGX_INVALID_FILE         ((ngx_fd_t) -1)
#define NGX_FILE_ERROR           (-1)
#define NGX_FILE_RDONLY          O_RDONLY
#define NGX_FILE_WRONLY          O_WRONLY
#define NGX_FILE_CREATE_OR_OPEN  O_CREAT
#define NGX_FILE_OPEN            0
#define NGX_FILE_TRUNCATE        O_TRUNC
#define NGX_FILE_NONBLOCK        O_NONBLOCK

#define ngx_open_file(name, mode, create, access)                             \
    open((const char *) (name), (mode) | (create), (access))
#define ngx_read_fd(fd, buf, size)  read((fd), (buf), (size))
#define ngx_close_file(fd)          close(fd)
#define ngx_fd_info(fd, fi)         fstat((fd), (fi))
#define ngx_is_file(fi)             S_ISREG((fi)->st_mode)

/* the small part of the nginx cycle the portable core can rely on */
typedef struct ngx_cycle_s {
    ngx_pool_t  *pool;
    ngx_log_t   *log;
} ngx_cycle_t;
typedef struct ngx_queue_s ngx_queue_t;

struct ngx_queue_s {
    ngx_queue_t  *prev;
    ngx_queue_t  *next;
};

/* the queue macros mirror nginx's ngx_queue.h */
#define ngx_queue_init(q)                                                     \
    (q)->prev = q;                                                            \
    (q)->next = q

#define ngx_queue_empty(h) (h == (h)->prev)

#define ngx_queue_insert_head(h, x)                                           \
    (x)->next = (h)->next;                                                    \
    (x)->next->prev = x;                                                      \
    (x)->prev = h;                                                            \
    (h)->next = x

#define ngx_queue_insert_tail(h, x)                                           \
    (x)->prev = (h)->prev;                                                    \
    (x)->prev->next = x;                                                      \
    (x)->next = h;                                                            \
    (h)->prev = x

#define ngx_queue_head(h) (h)->next
#define ngx_queue_last(h) (h)->prev

#define ngx_queue_remove(x)                                                   \
    (x)->next->prev = (x)->prev;                                              \
    (x)->prev->next = (x)->next

#define ngx_queue_data(q, type, link)                                         \
    (type *) ((u_char *) q - offsetof(type, link))

/*
 * The policy keeps its switch flag in nginx's flag-slot sentinel so that
 * ngx_conf_set_flag_slot can own it.  Test builds have no nginx headers, so
 * the same value has to exist here; nginx defines it as -1.
 */
#ifndef NGX_CONF_UNSET
#define NGX_CONF_UNSET  -1
#endif

#define NGX_OK          0
#define NGX_ERROR      -1
#define NGX_AGAIN      -2
#define NGX_BUSY       -3
#define NGX_DONE       -4
#define NGX_DECLINED   -5

/* allocation accounting: lets tests prove buffer and feed lifetimes */
extern size_t ngx_media_test_allocs;
extern size_t ngx_media_test_frees;

/* set to 1 to make every allocation fail, for NULL handling tests */
extern int ngx_media_test_fail_alloc;

/*
 * Logging: portable core sources call ngx_log_error.  A unit build has no log
 * target, so the level constants exist and the call is a no-op - tests assert
 * behaviour, never log text.
 */
#define NGX_LOG_EMERG   1
#define NGX_LOG_ALERT   2
#define NGX_LOG_CRIT    3
#define NGX_LOG_ERR     4
#define NGX_LOG_WARN    5
#define NGX_LOG_NOTICE  6
#define NGX_LOG_INFO    7
#define NGX_LOG_DEBUG   8

#define ngx_errno       errno
#define NGX_EINTR       EINTR

/*
 * nginx keeps the millisecond clock in a global its event loop refreshes.
 * A unit build has no event loop, so the shim reads the monotonic clock on
 * every use instead of caching it: the value the health model sees is then
 * always fresh and never goes backwards.
 */
ngx_msec_t ngx_media_test_msec(void);

#define ngx_current_msec  ngx_media_test_msec()

void ngx_log_error(ngx_uint_t level, ngx_log_t *log, int err,
    const char *fmt, ...);

void *ngx_media_test_alloc(size_t size, ngx_log_t *log);
void ngx_media_test_free(void *ptr);

/*
 * Minimal pool: the test double tracks every allocation so leaks are visible
 * and frees them all on destroy.  Like nginx, palloc/pnalloc leave memory
 * uninitialized (or poisoned in explicit poison mode); only pcalloc zeroes it.
 */
ngx_pool_t *ngx_create_pool(size_t size, ngx_log_t *log);
void *ngx_palloc(ngx_pool_t *pool, size_t size);
void *ngx_pnalloc(ngx_pool_t *pool, size_t size);
void *ngx_pcalloc(ngx_pool_t *pool, size_t size);
void ngx_destroy_pool(ngx_pool_t *pool);

#define ngx_alloc(size, log)     ngx_media_test_alloc((size), (log))
#define ngx_free(p)              ngx_media_test_free(p)

/*
 * nginx defines this in ngx_config.h, which the unit build does not include.
 * The module headers use it, so the shim has to supply it.
 */
#define ngx_inline               inline

#define ngx_memzero(buf, n)      (void) memset((buf), 0, (n))
#define ngx_memcpy(dst, src, n)  (void) memcpy((dst), (src), (n))
#define ngx_memcmp(s1, s2, n)    memcmp((s1), (s2), (n))

#define ngx_atomic_fetch_add(p, n) \
    __atomic_fetch_add((p), (n), __ATOMIC_SEQ_CST)

#define ngx_atomic_cmp_set(lock, old, set) \
    __sync_bool_compare_and_swap((lock), (old), (set))

#endif /* NGX_MEDIA_TEST_SHIM_H */
