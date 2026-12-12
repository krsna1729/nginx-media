#include "ngx_media_record.h"
#include "ngx_media_compat.h"
#include "ngx_media_hls_segmenter.h"
#include "ngx_media_graph.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

void
ngx_media_record_conf_default(ngx_media_record_conf_t *conf)
{
    if (conf == NULL) {
        return;
    }

    ngx_memzero(conf, sizeof(ngx_media_record_conf_t));

    conf->tap = NGX_MEDIA_RECORD_PROGRAM;
    conf->max_part_bytes = 512 * 1024 * 1024;
    conf->max_pending_bytes = 32 * 1024 * 1024;
    conf->max_jobs = 1024;
}

/*
 * Splits a configured recording file into the directory it is in and its
 * name; a file named without a directory is relative to ".".
 */
static ngx_int_t
ngx_media_record_split(const ngx_str_t *file, ngx_str_t *root,
    ngx_str_t *base)
{
    u_char  *slash;

    if (file == NULL || file->len == 0) {
        return NGX_ERROR;
    }

    slash = ngx_media_strrlchr(file->data, file->data + file->len, '/');

    if (slash == NULL) {
        root->data = (u_char *) ".";
        root->len = 1;
        base->data = file->data;

    } else if (slash == file->data) {
        root->data = (u_char *) "/";
        root->len = 1;
        base->data = slash + 1;

    } else {
        root->data = file->data;
        root->len = (size_t) (slash - file->data);
        base->data = slash + 1;
    }

    base->len = (size_t) (file->data + file->len - base->data);

    return base->len > 0 ? NGX_OK : NGX_ERROR;
}

/*
 * The next component of a directory, skipping the empty ones a run of '/'
 * leaves and "." ones: "./rec", ".//rec", "rec/." and "rec//" all read as
 * "rec".  0 at the end.
 */
static ngx_uint_t
ngx_media_record_dir_next(const ngx_str_t *dir, size_t *at, ngx_str_t *part)
{
    size_t  i = *at, start;

    for ( ;; ) {
        while (i < dir->len && dir->data[i] == '/') {
            i++;
        }

        if (i == dir->len) {
            *at = i;
            return 0;
        }

        start = i;

        while (i < dir->len && dir->data[i] != '/') {
            i++;
        }

        if (i - start == 1 && dir->data[start] == '.') {
            continue;
        }

        part->data = dir->data + start;
        part->len = i - start;
        *at = i;

        return 1;
    }
}

/*
 * Textual comparison only: ".." components, symbolic links, and a relative
 * path against an absolute one naming the same file are not resolved.
 */
ngx_uint_t
ngx_media_record_same_file(const ngx_str_t *a, const ngx_str_t *b)
{
    ngx_str_t   root_a, base_a, root_b, base_b, part_a, part_b;
    size_t      at_a = 0, at_b = 0;
    ngx_uint_t  more_a, more_b;

    if (ngx_media_record_split(a, &root_a, &base_a) != NGX_OK
        || ngx_media_record_split(b, &root_b, &base_b) != NGX_OK
        || base_a.len != base_b.len
        || ngx_memcmp(base_a.data, base_b.data, base_a.len) != 0
        || (root_a.data[0] == '/') != (root_b.data[0] == '/'))
    {
        return 0;
    }

    for ( ;; ) {
        more_a = ngx_media_record_dir_next(&root_a, &at_a, &part_a);
        more_b = ngx_media_record_dir_next(&root_b, &at_b, &part_b);

        if (!more_a || !more_b) {
            return !more_a && !more_b;
        }

        if (part_a.len != part_b.len
            || ngx_memcmp(part_a.data, part_b.data, part_a.len) != 0)
        {
            return 0;
        }
    }
}

static ngx_str_t *
ngx_media_record_join(ngx_pool_t *pool, const ngx_str_t *dir,
    const ngx_str_t *base)
{
    ngx_str_t  *path;

    path = ngx_pcalloc(pool, sizeof(ngx_str_t));

    if (path == NULL) {
        return NULL;
    }

    path->len = dir->len + 1 + base->len;
    path->data = ngx_pnalloc(pool, path->len + 1);

    if (path->data == NULL) {
        return NULL;
    }

    ngx_memcpy(path->data, dir->data, dir->len);
    path->data[dir->len] = '/';
    ngx_memcpy(path->data + dir->len + 1, base->data, base->len);
    path->data[path->len] = '\0';

    return path;
}

ngx_str_t *
ngx_media_record_program_path(ngx_pool_t *pool, const ngx_str_t *file,
    const ngx_str_t *application, const ngx_str_t *name)
{
    ngx_str_t   root, base, *dir;

    if (pool == NULL || ngx_media_record_split(file, &root, &base) != NGX_OK) {
        return NULL;
    }

    dir = ngx_media_hls_program_dir(pool, &root, application, name);

    if (dir == NULL) {
        return NULL;
    }

    return ngx_media_record_join(pool, dir, &base);
}

ngx_str_t *
ngx_media_record_worker_path(ngx_pool_t *pool, const ngx_str_t *file,
    ngx_uint_t worker)
{
    ngx_str_t  root, base, *path;
    int        n;

    if (pool == NULL || ngx_media_record_split(file, &root, &base) != NGX_OK
        || root.len > NGX_MEDIA_GRAPH_MAX_PATH)
    {
        return NULL;
    }

    if (root.len == 1 && root.data[0] == '/') {
        root.len = 0;                       /* "/worker-N", not "//worker-N" */
    }

    path = ngx_pcalloc(pool, sizeof(ngx_str_t));

    if (path == NULL) {
        return NULL;
    }

    n = snprintf(NULL, 0, "%.*s/worker-%lu/%.*s", (int) root.len,
                 (char *) root.data, (unsigned long) worker, (int) base.len,
                 (char *) base.data);

    path->data = ngx_pnalloc(pool, (size_t) n + 1);

    if (path->data == NULL) {
        return NULL;
    }

    path->len = (size_t) snprintf((char *) path->data, (size_t) n + 1,
                                  "%.*s/worker-%lu/%.*s", (int) root.len,
                                  (char *) root.data, (unsigned long) worker,
                                  (int) base.len, (char *) base.data);

    return path;
}

/*
 * The part's file, creating its missing parent directories first: a program's
 * recording sits in a directory of its own that may not exist yet.  name is
 * the writer's own terminated copy, cut at each '/' in place.
 */
static int
ngx_media_record_create(u_char *name)
{
    u_char  *p;
    int      fd;

    fd = open((const char *) name, O_WRONLY | O_CREAT | O_EXCL, 0644);

    if (fd != -1 || errno != ENOENT) {
        return fd;
    }

    for (p = name + 1; *p != '\0'; p++) {
        if (*p != '/') {
            continue;
        }

        *p = '\0';
        (void) mkdir((const char *) name, 0755);
        *p = '/';
    }

    return open((const char *) name, O_WRONLY | O_CREAT | O_EXCL, 0644);
}

/* part 1 is the configured path; later parts insert a sequence number */
static u_char *
ngx_media_record_part_name(ngx_media_record_t *rec)
{
    u_char  *dot, *p, *name;
    size_t   len;

    if (rec->stats.parts == 1) {
        len = rec->conf.path.len + 1;
        name = ngx_alloc(len, NULL);

        if (name == NULL) {
            return NULL;
        }

        ngx_memcpy(name, rec->conf.path.data, rec->conf.path.len);
        name[rec->conf.path.len] = '\0';

    } else {
        /* path.ts -> path-0002.ts */
        dot = NULL;

        for (p = rec->conf.path.data + rec->conf.path.len;
             p > rec->conf.path.data; p--)
        {
            if (*(p - 1) == '.') {
                dot = p - 1;
                break;
            }

            if (*(p - 1) == '/') {
                break;
            }
        }

        if (dot != NULL) {
            size_t  prefix = (size_t) (dot - rec->conf.path.data);
            size_t  suffix = rec->conf.path.len - prefix;

            /*
             * The suffix is a slice, not a string: dot points into an
             * ngx_str_t with no NUL guarantee, so %s would read past
             * path.len.  Size for the longest uint64 part number.
             */
            len = prefix + 1 + 20 + suffix + 1;

        } else {
            len = rec->conf.path.len + 1 + 20 + 1;
        }

        name = ngx_alloc(len, NULL);

        if (name == NULL) {
            return NULL;
        }

        if (dot != NULL) {
            size_t  prefix = (size_t) (dot - rec->conf.path.data);
            size_t  suffix = rec->conf.path.len - prefix;
            int     n;

            n = snprintf((char *) name, len, "%.*s-%04llu%.*s", (int) prefix,
                         (char *) rec->conf.path.data,
                         (unsigned long long) rec->stats.parts,
                         (int) suffix, (char *) dot);

            if (n < 0 || (size_t) n >= len) {
                ngx_free(name);
                return NULL;
            }

        } else {
            snprintf((char *) name, len, "%.*s-%04llu",
                     (int) rec->conf.path.len, (char *) rec->conf.path.data,
                     (unsigned long long) rec->stats.parts);
        }
    }

    return name;
}

/*
 * The number of a part file's name, 0 when the name is not one of this
 * recording's parts: <base> is part 1, <prefix>-<digits><suffix> part n.
 */
static uint64_t
ngx_media_record_part_number(const char *entry, const ngx_str_t *base,
    size_t prefix)
{
    size_t        len = strlen(entry), suffix = base->len - prefix, i;
    uint64_t      n = 0;

    if (len == base->len && ngx_memcmp(entry, base->data, len) == 0) {
        return 1;
    }

    if (len < prefix + 2 + suffix
        || ngx_memcmp(entry, base->data, prefix) != 0
        || entry[prefix] != '-'
        || ngx_memcmp(entry + len - suffix, base->data + prefix, suffix) != 0)
    {
        return 0;
    }

    for (i = prefix + 1; i < len - suffix; i++) {
        if (entry[i] < '0' || entry[i] > '9'
            || n > (NGX_MEDIA_RECORD_MAX_PART - 9) / 10)
        {
            return 0;
        }

        n = n * 10 + (uint64_t) (entry[i] - '0');
    }

    return n;
}

/*
 * The highest part already in the recording's directory, so a restarted
 * writer continues after it and part numbers follow time order even when
 * a retention job removed the oldest parts.  The scan stops after
 * NGX_MEDIA_RECORD_SCAN_MAX entries; O_EXCL still keeps any part it missed
 * from being overwritten.
 */
static uint64_t
ngx_media_record_highest_part(const ngx_str_t *path)
{
    ngx_str_t       root, base;
    u_char         *dot;
    size_t          prefix;
    char           *dir;
    DIR            *d;
    struct dirent  *e;
    uint64_t        n, highest = 0;
    ngx_uint_t      seen = 0;

    if (ngx_media_record_split(path, &root, &base) != NGX_OK) {
        return 0;
    }

    dot = ngx_media_strrlchr(base.data, base.data + base.len, '.');
    prefix = dot != NULL ? (size_t) (dot - base.data) : base.len;

    dir = ngx_alloc(root.len + 1, NULL);

    if (dir == NULL) {
        return 0;
    }

    ngx_memcpy(dir, root.data, root.len);
    dir[root.len] = '\0';

    d = opendir(dir);
    ngx_free(dir);

    if (d == NULL) {
        return 0;
    }

    while (seen++ < NGX_MEDIA_RECORD_SCAN_MAX && (e = readdir(d)) != NULL) {
        n = ngx_media_record_part_number(e->d_name, &base, prefix);

        if (n > highest) {
            highest = n;
        }
    }

    (void) closedir(d);

    return highest;
}

/*
 * A part is never opened over an existing file: after a reload the old
 * generation's worker may still be writing it, and after a restart it is an
 * earlier recording.  A writer's first part follows the highest one already
 * there; an existing part still moves the writer to the next number.
 */
static ngx_int_t
ngx_media_record_open_part(ngx_media_record_t *rec)
{
    u_char  *name;
    int      fd, err;

    if (rec->stats.parts == 0) {
        rec->stats.parts = ngx_media_record_highest_part(&rec->conf.path);
    }

    do {
        if (rec->stats.parts >= NGX_MEDIA_RECORD_MAX_PART) {
            rec->stats.write_errors++;
            return NGX_ERROR;
        }

        rec->stats.parts++;

        name = ngx_media_record_part_name(rec);

        if (name == NULL) {
            return NGX_ERROR;
        }

        fd = ngx_media_record_create(name);
        err = errno;

        ngx_free(name);

    } while (fd == -1 && err == EEXIST);

    if (fd == -1) {
        rec->stats.write_errors++;
        return NGX_ERROR;
    }

    rec->fd = fd;
    rec->part_bytes = 0;

    return NGX_OK;
}

static void
ngx_media_record_close_part(ngx_media_record_t *rec)
{
    if (rec->fd != -1) {
        (void) close(rec->fd);
        rec->fd = -1;
    }
}

static void
ngx_media_record_write_job(ngx_media_record_t *rec,
    ngx_media_record_job_t *job)
{
    const u_char  *p = ngx_media_buf_data(job->buf) + job->offset;
    size_t         left = job->len;

    if (rec->fd == -1 && ngx_media_record_open_part(rec) != NGX_OK) {
        rec->stats.bytes_dropped += job->len;
        return;
    }

    while (left > 0) {
        ssize_t  n = write(rec->fd, p, left);

        if (n <= 0) {
            if (n == -1 && errno == EINTR) {
                continue;
            }

            rec->stats.write_errors++;
            rec->stats.bytes_dropped += left;
            return;
        }

        p += n;
        left -= (size_t) n;
        rec->part_bytes += (size_t) n;
        rec->stats.bytes_written += (uint64_t) n;
    }

    if (rec->part_bytes >= rec->conf.max_part_bytes) {
        /* roll to a new part rather than growing one file forever */
        ngx_media_record_close_part(rec);
    }
}

static void *
ngx_media_record_thread(void *data)
{
    ngx_media_record_t     *rec = data;
    ngx_media_record_job_t  job;
    ngx_uint_t              have;

    for ( ;; ) {
        (void) pthread_mutex_lock(&rec->mutex);

        have = (rec->jobs_head != rec->jobs_tail);

        while (!have && !rec->stop) {
            (void) pthread_cond_wait(&rec->cond, &rec->mutex);
            have = (rec->jobs_head != rec->jobs_tail);
        }

        if (!have && rec->stop) {
            (void) pthread_mutex_unlock(&rec->mutex);
            break;
        }

        job = rec->jobs[rec->jobs_head];
        rec->jobs_head = (rec->jobs_head + 1) % rec->jobs_capacity;

        rec->stats.pending_jobs--;
        rec->stats.pending_bytes -= job.len;

        (void) pthread_mutex_unlock(&rec->mutex);

        ngx_media_record_write_job(rec, &job);

        ngx_media_buf_unref(job.buf);
    }

    return NULL;
}

ngx_int_t
ngx_media_record_init(ngx_media_record_t *rec,
    const ngx_media_record_conf_t *conf, ngx_log_t *log)
{
    (void) log;

    if (rec == NULL || conf == NULL || conf->path.len == 0) {
        return NGX_ERROR;
    }

    ngx_memzero(rec, sizeof(ngx_media_record_t));

    rec->conf = *conf;

    if (rec->conf.max_jobs == 0) {
        rec->conf.max_jobs = 1024;
    }

    if (rec->conf.max_pending_bytes == 0) {
        rec->conf.max_pending_bytes = 32 * 1024 * 1024;
    }

    if (rec->conf.max_part_bytes == 0) {
        rec->conf.max_part_bytes = 512 * 1024 * 1024;
    }

    rec->jobs = ngx_alloc(rec->conf.max_jobs * sizeof(ngx_media_record_job_t),
                          log);

    if (rec->jobs == NULL) {
        return NGX_ERROR;
    }

    ngx_memzero(rec->jobs,
                rec->conf.max_jobs * sizeof(ngx_media_record_job_t));

    rec->jobs_capacity = rec->conf.max_jobs;
    rec->fd = -1;

    if (pthread_mutex_init(&rec->mutex, NULL) != 0) {
        ngx_free(rec->jobs);
        rec->jobs = NULL;
        return NGX_ERROR;
    }

    if (pthread_cond_init(&rec->cond, NULL) != 0) {
        (void) pthread_mutex_destroy(&rec->mutex);
        ngx_free(rec->jobs);
        rec->jobs = NULL;
        return NGX_ERROR;
    }

    if (pthread_create(&rec->thread, NULL, ngx_media_record_thread, rec)
        != 0)
    {
        (void) pthread_cond_destroy(&rec->cond);
        (void) pthread_mutex_destroy(&rec->mutex);
        ngx_free(rec->jobs);
        rec->jobs = NULL;
        return NGX_ERROR;
    }

    rec->thread_started = 1;

    return NGX_OK;
}

void
ngx_media_record_stop(ngx_media_record_t *rec)
{
    ngx_uint_t  i;

    if (rec == NULL || rec->jobs == NULL) {
        return;
    }

    (void) pthread_mutex_lock(&rec->mutex);
    rec->stop = 1;
    (void) pthread_cond_signal(&rec->cond);
    (void) pthread_mutex_unlock(&rec->mutex);

    if (rec->thread_started) {
        (void) pthread_join(rec->thread, NULL);
        rec->thread_started = 0;
    }

    /* any job that never reached the writer is released here */
    for (i = rec->jobs_head; i != rec->jobs_tail;
         i = (i + 1) % rec->jobs_capacity)
    {
        ngx_media_buf_unref(rec->jobs[i].buf);
    }

    ngx_media_record_close_part(rec);

    (void) pthread_cond_destroy(&rec->cond);
    (void) pthread_mutex_destroy(&rec->mutex);

    ngx_free(rec->jobs);
    rec->jobs = NULL;
    rec->jobs_capacity = 0;
    rec->stopped = 1;
}

ngx_int_t
ngx_media_record_append(ngx_media_record_t *rec, ngx_media_buf_t *buf,
    size_t offset, size_t len)
{
    ngx_uint_t  next;

    if (rec == NULL || rec->jobs == NULL || rec->stopped || buf == NULL
        || len == 0)
    {
        return NGX_ERROR;
    }

    if (offset + len > ngx_media_buf_size(buf)) {
        return NGX_ERROR;
    }

    (void) pthread_mutex_lock(&rec->mutex);

    next = (rec->jobs_tail + 1) % rec->jobs_capacity;

    if (next == rec->jobs_head
        || rec->stats.pending_bytes + len > rec->conf.max_pending_bytes)
    {
        /* bounded: drop and count instead of blocking the media path */
        rec->stats.jobs_dropped++;
        rec->stats.bytes_dropped += len;

        (void) pthread_mutex_unlock(&rec->mutex);

        return NGX_AGAIN;
    }

    rec->jobs[rec->jobs_tail].buf = ngx_media_buf_ref(buf);
    rec->jobs[rec->jobs_tail].offset = offset;
    rec->jobs[rec->jobs_tail].len = len;
    rec->jobs_tail = next;

    rec->stats.jobs++;
    rec->stats.pending_jobs++;
    rec->stats.pending_bytes += len;

    (void) pthread_cond_signal(&rec->cond);
    (void) pthread_mutex_unlock(&rec->mutex);

    return NGX_OK;
}

void
ngx_media_record_stats(ngx_media_record_t *rec, ngx_media_record_stats_t *out)
{
    if (out == NULL) {
        return;
    }

    if (rec == NULL) {
        ngx_memzero(out, sizeof(ngx_media_record_stats_t));
        return;
    }

    if (rec->stopped) {
        /* the writer is gone: the counters are stable, no lock needed */
        *out = rec->stats;
        return;
    }

    (void) pthread_mutex_lock(&rec->mutex);
    *out = rec->stats;
    (void) pthread_mutex_unlock(&rec->mutex);
}

ngx_int_t
ngx_media_record_append_bytes(ngx_media_record_t *rec, const u_char *data,
    size_t len)
{
    ngx_media_buf_t  *buf;
    ngx_int_t         rc;

    if (rec == NULL || data == NULL || len == 0) {
        return NGX_ERROR;
    }

    buf = ngx_media_buf_alloc(len);

    if (buf == NULL) {
        return NGX_ERROR;
    }

    ngx_memcpy(ngx_media_buf_data(buf), data, len);
    (void) ngx_media_buf_freeze(buf, len);

    rc = ngx_media_record_append(rec, buf, 0, len);

    ngx_media_buf_unref(buf);

    return rc;
}
