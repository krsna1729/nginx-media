#include "ngx_media_hls_segmenter.h"
#include "ngx_media_hls_push.h"
#include "ngx_media_graph.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>


static ngx_uint_t
ngx_media_hls_plain_name(const ngx_str_t *name)
{
    size_t  i;
    u_char  c;

    if (name->len == 0 || name->len > 255) {
        return 0;
    }
    for (i = 0; i < name->len; i++) {
        c = name->data[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')
              || (c >= '0' && c <= '9') || c == '-' || c == '_'))
        {
            return 0;
        }
    }
    return 1;
}

static size_t
ngx_media_hls_identity_size(const ngx_str_t *name, ngx_uint_t plain)
{
    size_t  digits = 1, n;

    if (plain) {
        return 1 + name->len;
    }
    for (n = name->len; n >= 10; n /= 10) {
        digits++;
    }
    return 2 + digits + (name->len ? 1 + name->len * 2
                                      + (name->len - 1) / 120 : 0);
}

static u_char *
ngx_media_hls_identity_write(u_char *p, const ngx_str_t *name, ngx_uint_t plain)
{
    static const u_char  hex[] = "0123456789abcdef";
    size_t              i;

    *p++ = '/';
    if (plain) {
        ngx_memcpy(p, name->data, name->len);
        return p + name->len;
    }
    p += sprintf((char *) p, "~%zu", name->len);
    for (i = 0; i < name->len; i++) {
        if (i % 120 == 0) {
            *p++ = '/';
        }
        *p++ = hex[name->data[i] >> 4];
        *p++ = hex[name->data[i] & 15];
    }
    return p;
}

ngx_str_t *
ngx_media_hls_program_dir(ngx_pool_t *pool, const ngx_str_t *root,
    const ngx_str_t *application, const ngx_str_t *name)
{
    ngx_str_t  *path;
    size_t      extra;
    u_char     *p;
    ngx_uint_t  app_plain, name_plain;

    /* Program identities have the graph's 256-byte admission ceiling. */
    if (pool == NULL || root == NULL || application == NULL || name == NULL
        || application->len > NGX_MEDIA_GRAPH_MAX_NAME
        || name->len == 0 || name->len > NGX_MEDIA_GRAPH_MAX_NAME)
    {
        return NULL;
    }
    app_plain = ngx_media_hls_plain_name(application);
    name_plain = ngx_media_hls_plain_name(name);
    extra = ngx_media_hls_identity_size(application, app_plain)
            + ngx_media_hls_identity_size(name, name_plain);
    if (root->len == 0 || root->len > NGX_MEDIA_GRAPH_MAX_PATH
        || extra > NGX_MEDIA_GRAPH_MAX_PATH)
    {
        return NULL;
    }
    path = ngx_pcalloc(pool, sizeof(*path));
    if (path == NULL) {
        return NULL;
    }
    path->len = root->len + extra;
    path->data = ngx_pnalloc(pool, path->len + 1);
    if (path->data == NULL) {
        return NULL;
    }
    p = path->data;
    ngx_memcpy(p, root->data, root->len);
    p = ngx_media_hls_identity_write(p + root->len, application, app_plain);
    p = ngx_media_hls_identity_write(p, name, name_plain);
    *p = '\0';
    return path;
}
#define NGX_MEDIA_HLS_MS(dts)  ((ngx_msec_t) ((dts) / 90))

static ngx_int_t ngx_media_hls_cut(ngx_media_hls_t *hls);
static ngx_int_t ngx_media_hls_piece(ngx_media_hls_t *hls,
    ngx_media_buf_t *buf, size_t offset, size_t len);
static ngx_int_t ngx_media_hls_path(ngx_media_hls_t *hls,
    const ngx_str_t *name, ngx_str_t *out, ngx_pool_t *pool);
static u_char *ngx_media_hls_printf(u_char *p, u_char *end,
    const char *fmt, ...);
static uint64_t ngx_media_hls_error(ngx_media_hls_t *hls);
static void ngx_media_hls_reset_pieces(ngx_media_hls_t *hls);
static void ngx_media_hls_free_job(ngx_media_hls_job_t *job);
static void *ngx_media_hls_writer(void *data);
static void ngx_media_hls_write_job(ngx_media_hls_t *hls,
    ngx_media_hls_job_t *job);
static void ngx_media_hls_stop_writer(ngx_media_hls_t *hls);

static u_char *
ngx_media_hls_printf(u_char *p, u_char *end, const char *fmt, ...)
{
    va_list  ap;
    size_t   avail;
    int      n;

    avail = (size_t) (end - p);

    if (avail == 0) {
        return p;
    }

    va_start(ap, fmt);
    n = vsnprintf((char *) p, avail, fmt, ap);
    va_end(ap);

    if (n < 0) {
        return p;
    }

    if ((size_t) n >= avail) {
        return end;
    }

    return p + n;
}

void
ngx_media_hls_conf_default(ngx_media_hls_conf_t *conf)
{
    if (conf == NULL) {
        return;
    }

    ngx_memzero(conf, sizeof(ngx_media_hls_conf_t));

    /*
     * The defaults are YouTube's HLS ingest contract, the strictest of the
     * platforms that take HLS push: segments of 1-4 s and a rolling playlist
     * of at most five.  A segment is cut at the first keyframe after 2 s and
     * forced at 4 s, so a source with keyframes every 2 s (what platforms ask
     * encoders for) produces 2 s segments; one with rarer keyframes is cut at
     * 4 s regardless and says so in forced_cuts.
     */
    conf->target_duration = 2000;
    conf->min_duration = 2000;
    conf->max_duration = 4000;
    conf->max_segment_bytes = 8 * 1024 * 1024;
    conf->max_segments = 5;
    conf->max_retained_bytes = 64 * 1024 * 1024;
    conf->max_jobs = 64;
    conf->max_pending_bytes = 32 * 1024 * 1024;
}

/*
 * Creates the directory the playlist and the segments are written to, and every
 * directory above it.
 *
 * One mkdir() is not enough once a program's output is a directory of its own
 * under the configured root: the root may not exist yet either, and a failure
 * to create the program's directory would show up as a playlist that never
 * appears rather than as an error.
 */
static void
ngx_media_hls_mkdir_p(const ngx_str_t *path, ngx_log_t *log)
{
    u_char  *dir;
    size_t   i;

    if (path->len == 0) {
        return;
    }

    /*
     * The configured directory is an ngx_str_t, not a C string: build a
     * terminated copy before handing components to mkdir().
     */
    dir = ngx_alloc(path->len + 1, log);

    if (dir == NULL) {
        return;
    }

    ngx_memcpy(dir, path->data, path->len);
    dir[path->len] = '\0';

    for (i = 1; i <= path->len; i++) {

        if (i < path->len && dir[i] != '/') {
            continue;
        }

        dir[i] = '\0';

        if (dir[0] != '\0') {
            (void) mkdir((const char *) dir, 0755);
        }

        if (i < path->len) {
            dir[i] = '/';
        }
    }

    ngx_free(dir);
}

ngx_int_t
ngx_media_hls_init(ngx_media_hls_t *hls, const ngx_media_hls_conf_t *conf,
    ngx_log_t *log)
{
    ngx_uint_t  capacity;

    if (hls == NULL || conf == NULL || conf->path.len == 0) {
        return NGX_ERROR;
    }

    ngx_memzero(hls, sizeof(ngx_media_hls_t));

    /* after the memzero: setting it first is how it gets wiped */
    hls->log = log;

    hls->conf = *conf;

    if (hls->conf.playlist_name.len == 0) {
        hls->conf.playlist_name.data = (u_char *) "index.m3u8";
        hls->conf.playlist_name.len = sizeof("index.m3u8") - 1;
    }

    if (hls->conf.segment_prefix.len == 0) {
        hls->conf.segment_prefix.data = (u_char *) "seg-";
        hls->conf.segment_prefix.len = sizeof("seg-") - 1;
    }

    if (hls->conf.max_segments == 0) {
        hls->conf.max_segments = 5;
    }

    if (hls->conf.target_duration == 0) {
        hls->conf.target_duration = 2000;
    }

    if (hls->conf.min_duration > hls->conf.target_duration) {
        hls->conf.min_duration = hls->conf.target_duration;
    }

    if (hls->conf.max_duration < hls->conf.target_duration) {
        hls->conf.max_duration = hls->conf.target_duration * 2;
    }

    if (hls->conf.max_segments > NGX_MEDIA_HLS_SEGMENTS_MAX) {
        hls->conf.max_segments = NGX_MEDIA_HLS_SEGMENTS_MAX;
    }

    if (hls->conf.max_jobs == 0) {
        hls->conf.max_jobs = 64;
    }

    if (hls->conf.max_pending_bytes == 0) {
        hls->conf.max_pending_bytes = 32 * 1024 * 1024;
    }

    capacity = NGX_MEDIA_HLS_SEGMENTS_MAX + 1;

    hls->segments = ngx_alloc(capacity * sizeof(ngx_media_hls_segment_t), log);
    if (hls->segments == NULL) {
        return NGX_ERROR;
    }

    ngx_memzero(hls->segments, capacity * sizeof(ngx_media_hls_segment_t));

    hls->segments_capacity = capacity;

    hls->jobs = ngx_alloc(hls->conf.max_jobs * sizeof(ngx_media_hls_job_t),
                          log);
    if (hls->jobs == NULL) {
        ngx_free(hls->segments);
        hls->segments = NULL;
        return NGX_ERROR;
    }

    ngx_memzero(hls->jobs,
                hls->conf.max_jobs * sizeof(ngx_media_hls_job_t));

    hls->jobs_capacity = hls->conf.max_jobs;

    if (pthread_mutex_init(&hls->mutex, NULL) != 0) {
        goto failed_jobs;
    }

    if (pthread_cond_init(&hls->cond, NULL) != 0) {
        (void) pthread_mutex_destroy(&hls->mutex);
        goto failed_jobs;
    }

    if (pthread_create(&hls->thread, NULL, ngx_media_hls_writer, hls) != 0) {
        (void) pthread_cond_destroy(&hls->cond);
        (void) pthread_mutex_destroy(&hls->mutex);
        goto failed_jobs;
    }

    hls->thread_started = 1;

    ngx_media_hls_mkdir_p(&hls->conf.path, log);

    return NGX_OK;

failed_jobs:

    ngx_free(hls->jobs);
    hls->jobs = NULL;
    ngx_free(hls->segments);
    hls->segments = NULL;

    return NGX_ERROR;
}

static uint64_t
ngx_media_hls_error(ngx_media_hls_t *hls)
{
    uint64_t  errors;

    (void) pthread_mutex_lock(&hls->mutex);
    errors = ++hls->errors;
    (void) pthread_mutex_unlock(&hls->mutex);

    return errors;
}

static void
ngx_media_hls_reset_pieces(ngx_media_hls_t *hls)
{
    ngx_uint_t  i;

    for (i = 0; i < hls->npieces; i++) {
        if (hls->pieces[i].buf != NULL) {
            ngx_media_buf_unref(hls->pieces[i].buf);
            hls->pieces[i].buf = NULL;
        }
    }

    hls->npieces = 0;
    hls->bytes = 0;
    hls->first_dts = 0;
    hls->last_dts = 0;
    hls->step = 0;
}

static void
ngx_media_hls_free_job(ngx_media_hls_job_t *job)
{
    ngx_uint_t  i;

    if (job->pieces != NULL) {
        for (i = 0; i < job->npieces; i++) {
            if (job->pieces[i].buf != NULL) {
                ngx_media_buf_unref(job->pieces[i].buf);
            }
        }

        ngx_free(job->pieces);
    }

    if (job->name.data != NULL) {
        ngx_free(job->name.data);
    }

    ngx_memzero(job, sizeof(ngx_media_hls_job_t));
}

static void
ngx_media_hls_stop_writer(ngx_media_hls_t *hls)
{
    if (hls == NULL || hls->jobs == NULL) {
        return;
    }

    (void) pthread_mutex_lock(&hls->mutex);
    hls->stop = 1;
    (void) pthread_cond_broadcast(&hls->cond);
    (void) pthread_mutex_unlock(&hls->mutex);

    if (hls->thread_started) {
        (void) pthread_join(hls->thread, NULL);
        hls->thread_started = 0;
    }

    hls->stopped = 1;

    (void) pthread_cond_destroy(&hls->cond);
    (void) pthread_mutex_destroy(&hls->mutex);

    ngx_free(hls->jobs);
    hls->jobs = NULL;
    hls->jobs_capacity = 0;
    hls->jobs_head = 0;
    hls->jobs_tail = 0;
    hls->jobs_queued = 0;
    hls->pending_jobs = 0;
    hls->pending_bytes = 0;
}

void
ngx_media_hls_destroy(ngx_media_hls_t *hls)
{
    ngx_uint_t  i;

    if (hls == NULL) {
        return;
    }

    ngx_media_hls_stop_writer(hls);

    for (i = 0; i < hls->nsegments; i++) {
        ngx_free(hls->segments[i].name.data);
    }

    for (i = 0; i < hls->npending_unlink; i++) {
        ngx_free(hls->pending_unlink[i].data);
    }

    ngx_media_hls_reset_pieces(hls);

    ngx_free(hls->segments);

    ngx_memzero(hls, sizeof(ngx_media_hls_t));
}

static ngx_int_t
ngx_media_hls_path(ngx_media_hls_t *hls, const ngx_str_t *name, ngx_str_t *out,
    ngx_pool_t *pool)
{
    u_char  *p;

    out->len = hls->conf.path.len + 1 + name->len;

    if (pool != NULL) {
        out->data = ngx_pnalloc(pool, out->len + 1);

    } else {
        out->data = ngx_alloc(out->len + 1, NULL);
    }

    if (out->data == NULL) {
        return NGX_ERROR;
    }

    p = out->data;
    ngx_memcpy(p, hls->conf.path.data, hls->conf.path.len);
    p += hls->conf.path.len;
    *p++ = '/';
    ngx_memcpy(p, name->data, name->len);
    p += name->len;
    *p = '\0';   /* open(), unlink() and rename() take C strings */

    return NGX_OK;
}

ngx_msec_t
ngx_media_hls_pending_duration(const ngx_media_hls_t *hls)
{
    if (hls == NULL || hls->npieces == 0) {
        return 0;
    }

    return NGX_MEDIA_HLS_MS(hls->last_dts - hls->first_dts);
}

ngx_uint_t
ngx_media_hls_segments(const ngx_media_hls_t *hls)
{
    ngx_uint_t  n;

    if (hls == NULL) {
        return 0;
    }

    if (hls->jobs != NULL && !hls->stopped) {
        ngx_media_hls_t  *mutable = (ngx_media_hls_t *) hls;

        (void) pthread_mutex_lock(&mutable->mutex);
        n = mutable->nsegments;
        (void) pthread_mutex_unlock(&mutable->mutex);

        return n;
    }

    return hls->nsegments;
}

void
ngx_media_hls_drain(ngx_media_hls_t *hls)
{
    if (hls == NULL || hls->jobs == NULL) {
        return;
    }

    (void) pthread_mutex_lock(&hls->mutex);

    while (hls->pending_jobs > 0 && !hls->stopped) {
        (void) pthread_cond_wait(&hls->cond, &hls->mutex);
    }

    (void) pthread_mutex_unlock(&hls->mutex);
}

ngx_int_t
ngx_media_hls_add_burst(ngx_media_hls_t *hls,
    const ngx_media_ts_burst_t *burst)
{
    ngx_uint_t  i;

    if (hls == NULL || burst == NULL || burst->backing == NULL) {
        return NGX_ERROR;
    }

    for (i = 0; i < burst->nslices; i++) {
        const ngx_media_ts_slice_t  *slice = &burst->slices[i];
        ngx_msec_t                   duration;

        /*
         * A segment may only start at a video sync boundary: everything else
         * is dropped rather than written into an undecodable segment.
         */
        if (!hls->started) {

            if (slice->media_type == NGX_MEDIA_TYPE_VIDEO
                && slice->keyframe)
            {
                hls->started = 1;
                hls->first_dts = slice->dts;
                hls->last_dts = slice->dts;
                hls->step = 0;

            } else {
                hls->dropped_frames++;
                continue;
            }
        }

        /*
         * A segment that ends here ends at this frame, not at the one before
         * it: measured to the previous frame, a segment of exactly the
         * minimum at a keyframe interval of the minimum is one frame short,
         * is not cut, and runs to the next keyframe - 3 s segments for 2 s
         * asked, and an EXTINF a frame short of the media it covers.
         */
        if (hls->npieces > 0 && slice->dts > hls->last_dts
            && slice->dts - hls->last_dts > hls->step)
        {
            hls->step = slice->dts - hls->last_dts;
        }

        if (slice->dts > hls->first_dts) {
            duration = NGX_MEDIA_HLS_MS(slice->dts - hls->first_dts);

        } else {
            duration = NGX_MEDIA_HLS_MS(hls->last_dts - hls->first_dts);
        }

        if (hls->npieces > 0
            && slice->media_type == NGX_MEDIA_TYPE_VIDEO
            && slice->keyframe
            && duration >= hls->conf.min_duration)
        {
            if (slice->dts > hls->last_dts) {
                hls->last_dts = slice->dts;
            }

            (void) ngx_media_hls_cut(hls);

            hls->started = 1;
            hls->first_dts = slice->dts;
            hls->last_dts = slice->dts;
            hls->step = 0;

        } else if (hls->npieces > 0
                   && (duration >= hls->conf.max_duration
                       || duration + NGX_MEDIA_HLS_MS(hls->step)
                          > hls->conf.max_duration))
        {
            /*
             * Forced one frame early: cut where the next frame, at the
             * largest step this segment has seen, would pass the maximum, so
             * the segment ends at or before it.  A platform that takes 1-4 s
             * means 4, not 4.008.
             */
            if (slice->dts > hls->last_dts) {
                hls->last_dts = slice->dts;
            }

            (void) ngx_media_hls_cut(hls);
            hls->forced_cuts++;

            hls->started = 1;
            hls->first_dts = slice->dts;
            hls->last_dts = slice->dts;
            hls->step = 0;
        }

        if (hls->npieces >= NGX_MEDIA_HLS_MAX_PIECES) {
            /* hard ceiling: the piece list never grows without bound */
            (void) ngx_media_hls_cut(hls);
            hls->forced_cuts++;

            hls->started = 0;
            hls->dropped_frames++;
            continue;
        }
        if (hls->npieces == 0 && burst->psi_len > 0) {
            if (ngx_media_hls_piece(hls, burst->backing, 0,
                                   burst->psi_len) != NGX_OK)
            {
                (void) ngx_media_hls_error(hls);
            }
        }

        if (ngx_media_hls_piece(hls, burst->backing, slice->offset,
                                slice->len) != NGX_OK)
        {
            (void) ngx_media_hls_error(hls);
            continue;
        }

        /*
         * Program DTS is monotonic per track, not across tracks: audio can
         * trail the keyframe that opened the segment.  The segment ends at
         * the latest DTS it holds, so its duration never goes negative.
         */
        if (slice->dts > hls->last_dts) {
            hls->last_dts = slice->dts;
        }

        if (hls->bytes > hls->conf.max_segment_bytes) {
            (void) ngx_media_hls_cut(hls);
            hls->forced_cuts++;

            hls->started = 0;
        }
    }

    return NGX_OK;
}

static ngx_int_t
ngx_media_hls_piece(ngx_media_hls_t *hls, ngx_media_buf_t *buf, size_t offset,
    size_t len)
{
    if (hls->npieces >= NGX_MEDIA_HLS_MAX_PIECES) {
        return NGX_ERROR;
    }

    hls->pieces[hls->npieces].buf = ngx_media_buf_ref(buf);
    hls->pieces[hls->npieces].offset = offset;
    hls->pieces[hls->npieces].len = len;
    hls->npieces++;

    hls->bytes += len;

    return NGX_OK;
}

ngx_int_t
ngx_media_hls_discontinuity(ngx_media_hls_t *hls)
{
    if (hls == NULL) {
        return NGX_ERROR;
    }

    if (hls->npieces > 0) {
        (void) ngx_media_hls_cut(hls);
    }

    hls->discontinuity_next = 1;
    hls->started = 0;

    return NGX_OK;
}

ngx_int_t
ngx_media_hls_finish(ngx_media_hls_t *hls)
{
    if (hls == NULL) {
        return NGX_ERROR;
    }

    if (hls->npieces == 0) {
        return NGX_OK;
    }

    return ngx_media_hls_cut(hls);
}

static ngx_int_t
ngx_media_hls_cut(ngx_media_hls_t *hls)
{
    ngx_media_hls_job_t     *job;
    ngx_media_hls_piece_t   *pieces;
    ngx_str_t                name;
    uint64_t                 sequence, errors;
    size_t                   accounted, meta;
    ngx_uint_t               i;

    if (hls->npieces == 0) {
        return NGX_OK;
    }

    name.data = NULL;
    name.len = 0;
    pieces = NULL;

    sequence = hls->next_sequence++;

    name.len = hls->conf.segment_prefix.len + 6 + 3;
    name.data = ngx_alloc(name.len + 1, hls->log);

    if (name.data == NULL) {
        errors = ngx_media_hls_error(hls);
        ngx_log_error(NGX_LOG_ERR, hls->log, 0,
                      "media: hls could not allocate a segment name; "
                      "%uL segment(s) dropped so far", errors);
        goto reset;
    }

    (void) snprintf((char *) name.data, name.len + 1,
                    "%.*s%06lu.ts",
                    (int) hls->conf.segment_prefix.len,
                    (char *) hls->conf.segment_prefix.data,
                    (unsigned long) sequence);

    meta = hls->npieces * sizeof(ngx_media_hls_piece_t);
    accounted = hls->bytes;

    if (meta > SIZE_MAX - accounted) {
        accounted = SIZE_MAX;
    } else {
        accounted += meta;
    }

    pieces = ngx_alloc(meta, NULL);

    if (pieces == NULL) {
        errors = ngx_media_hls_error(hls);
        ngx_log_error(NGX_LOG_ERR, hls->log, 0,
                      "media: hls could not allocate segment pieces; "
                      "%uL segment(s) dropped so far", errors);
        ngx_free(name.data);
        goto reset;
    }

    if (hls->jobs == NULL || hls->stopped) {
        ngx_free(pieces);
        ngx_free(name.data);
        goto reset;
    }

    (void) pthread_mutex_lock(&hls->mutex);

    if (hls->stop || hls->pending_jobs >= hls->jobs_capacity
        || hls->pending_bytes > hls->conf.max_pending_bytes
        || accounted > hls->conf.max_pending_bytes - hls->pending_bytes)
    {
        hls->jobs_dropped++;
        hls->bytes_dropped += hls->bytes;
        errors = ++hls->errors;

        (void) pthread_mutex_unlock(&hls->mutex);

        ngx_log_error(NGX_LOG_ERR, hls->log, 0,
                      "media: hls write queue full; %V into %V dropped; "
                      "%uL segment(s) dropped so far", &name, &hls->conf.path,
                      errors);

        ngx_free(pieces);
        ngx_free(name.data);
        goto reset;
    }

    job = &hls->jobs[hls->jobs_tail];

    ngx_memzero(job, sizeof(ngx_media_hls_job_t));

    for (i = 0; i < hls->npieces; i++) {
        pieces[i] = hls->pieces[i];
        hls->pieces[i].buf = NULL;
    }

    job->pieces = pieces;
    job->npieces = hls->npieces;
    job->name = name;
    job->bytes = hls->bytes;
    job->accounted_bytes = accounted;
    job->duration = NGX_MEDIA_HLS_MS(hls->last_dts - hls->first_dts);
    job->target_duration = hls->conf.target_duration;
    job->max_duration = hls->conf.max_duration;
    job->max_segments = hls->conf.max_segments > NGX_MEDIA_HLS_SEGMENTS_MAX
                        ? NGX_MEDIA_HLS_SEGMENTS_MAX
                        : hls->conf.max_segments;
    job->max_retained_bytes = hls->conf.max_retained_bytes;
    job->sequence = sequence;
    job->discontinuity = hls->discontinuity_next ? 1 : 0;

    hls->jobs_tail = (hls->jobs_tail + 1) % hls->jobs_capacity;
    hls->jobs_queued++;
    hls->pending_jobs++;
    hls->pending_bytes += accounted;
    hls->discontinuity_next = 0;

    (void) pthread_cond_signal(&hls->cond);
    (void) pthread_mutex_unlock(&hls->mutex);

reset:

    ngx_media_hls_reset_pieces(hls);

    return NGX_OK;
}

static ngx_int_t
ngx_media_hls_make_tmp(const ngx_str_t *path, ngx_str_t *tmp)
{
    tmp->len = path->len + sizeof(".tmp") - 1;
    tmp->data = ngx_alloc(tmp->len + 1, NULL);

    if (tmp->data == NULL) {
        return NGX_ERROR;
    }

    ngx_memcpy(tmp->data, path->data, path->len);
    ngx_memcpy(tmp->data + path->len, ".tmp", sizeof(".tmp") - 1);
    tmp->data[tmp->len] = '\0';

    return NGX_OK;
}

static ngx_int_t
ngx_media_hls_write_atomic(ngx_media_hls_t *hls, const ngx_str_t *name,
    const u_char *data, size_t len, int *err)
{
    ngx_str_t    path, tmp;
    const u_char *p;
    size_t       left;
    ngx_int_t    rc = NGX_ERROR;
    int          fd = -1;

    *err = 0;

    if (ngx_media_hls_path(hls, name, &path, NULL) != NGX_OK) {
        *err = ENOMEM;
        return NGX_ERROR;
    }

    if (ngx_media_hls_make_tmp(&path, &tmp) != NGX_OK) {
        ngx_free(path.data);
        *err = ENOMEM;
        return NGX_ERROR;
    }

    fd = open((const char *) tmp.data, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd == -1) {
        *err = errno;
        goto done;
    }

    p = data;
    left = len;

    while (left > 0) {
        ssize_t  n = write(fd, p, left);

        if (n <= 0) {
            if (n == -1 && errno == EINTR) {
                continue;
            }

            *err = (errno != 0) ? errno : EIO;
            goto done;
        }

        p += n;
        left -= (size_t) n;
    }

    if (close(fd) != 0) {
        *err = errno;
        fd = -1;
        goto done;
    }

    fd = -1;

    if (rename((const char *) tmp.data, (const char *) path.data) != 0) {
        *err = errno;
        goto done;
    }

    rc = NGX_OK;
    ngx_media_hls_push_sealed(&hls->conf.path, &path, hls->log);

done:

    if (fd != -1) {
        (void) close(fd);
    }

    if (rc != NGX_OK) {
        (void) unlink((const char *) tmp.data);
        if (*err == 0) {
            *err = errno;
        }
    }

    ngx_free(tmp.data);
    ngx_free(path.data);

    return rc;
}

static ngx_int_t
ngx_media_hls_write_segment_file(ngx_media_hls_t *hls,
    ngx_media_hls_job_t *job, int *err)
{
    ngx_str_t    path, tmp;
    ngx_int_t    rc = NGX_ERROR;
    ngx_uint_t   i;
    int          fd = -1;

    *err = 0;

    if (ngx_media_hls_path(hls, &job->name, &path, NULL) != NGX_OK) {
        *err = ENOMEM;
        return NGX_ERROR;
    }

    if (ngx_media_hls_make_tmp(&path, &tmp) != NGX_OK) {
        ngx_free(path.data);
        *err = ENOMEM;
        return NGX_ERROR;
    }

    /*
     * The file is written under a temporary name and renamed into place, the
     * way the playlist is.  A segment's final name is what a watcher reacts to
     * - an HLS push destination uploads the file it sees, and a viewer fetches
     * the name the playlist lists - and a reader that arrives while the file
     * is being written would otherwise get a truncated segment: the upload
     * would carry half a segment to the remote, and a player would fail on it.
     * rename() is atomic within a directory, so the name appears complete or
     * not at all.
     */
    fd = open((const char *) tmp.data, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd == -1) {
        *err = errno;
        goto done;
    }

    for (i = 0; i < job->npieces; i++) {
        const u_char  *p = ngx_media_buf_data(job->pieces[i].buf)
                           + job->pieces[i].offset;
        size_t         left = job->pieces[i].len;

        while (left > 0) {
            ssize_t  n = write(fd, p, left);

            if (n <= 0) {
                if (n == -1 && errno == EINTR) {
                    continue;
                }

                *err = (errno != 0) ? errno : EIO;
                goto done;
            }

            p += n;
            left -= (size_t) n;
        }
    }

    if (close(fd) != 0) {
        *err = errno;
        fd = -1;
        goto done;
    }

    fd = -1;

    if (rename((const char *) tmp.data, (const char *) path.data) != 0) {
        *err = errno;
        goto done;
    }

    rc = NGX_OK;
    ngx_media_hls_push_sealed(&hls->conf.path, &path, hls->log);

done:

    if (fd != -1) {
        (void) close(fd);
    }

    if (rc != NGX_OK) {
        /* a failed segment leaves nothing behind, not even its temporary */
        (void) unlink((const char *) tmp.data);
        if (*err == 0) {
            *err = errno;
        }
    }

    ngx_free(tmp.data);
    ngx_free(path.data);

    return rc;
}

static ngx_int_t
ngx_media_hls_build_playlist(ngx_media_hls_t *hls, ngx_media_hls_job_t *job,
    u_char **out, size_t *out_len)
{
    u_char       *buf, *p, *end;
    uint64_t      target;
    ngx_uint_t    i;
    size_t        len;

    len = 256 + (size_t) hls->nsegments * 128;

    buf = ngx_alloc(len, NULL);
    if (buf == NULL) {
        return NGX_ERROR;
    }

    p = buf;
    end = buf + len;

    /* EXT-X-TARGETDURATION is the maximum segment duration in seconds */
    target = (job->max_duration + 999) / 1000;

    if (target < (job->target_duration + 999) / 1000) {
        target = (job->target_duration + 999) / 1000;
    }

    p = ngx_media_hls_printf(p, end,
                             "#EXTM3U\n"
                             "#EXT-X-VERSION:3\n"
                             "#EXT-X-TARGETDURATION:%llu\n"
                             "#EXT-X-MEDIA-SEQUENCE:%llu\n"
                             "#EXT-X-DISCONTINUITY-SEQUENCE:%llu\n",
                             (unsigned long long) target,
                             (unsigned long long)
                                 (hls->nsegments ? hls->segments[0].sequence
                                                 : 0),
                             (unsigned long long) hls->discontinuity_sequence);

    for (i = 0; i < hls->nsegments; i++) {

        if (hls->segments[i].discontinuity) {
            p = ngx_media_hls_printf(p, end, "#EXT-X-DISCONTINUITY\n");
        }

        p = ngx_media_hls_printf(p, end, "#EXTINF:%llu.%03llu,\n%.*s\n",
                                 (unsigned long long)
                                     (hls->segments[i].duration / 1000),
                                 (unsigned long long)
                                     (hls->segments[i].duration % 1000),
                                 (int) hls->segments[i].name.len,
                                 (char *) hls->segments[i].name.data);
    }

    if (p >= end) {
        ngx_free(buf);
        return NGX_ERROR;
    }

    *out = buf;
    *out_len = (size_t) (p - buf);

    return NGX_OK;
}

static void
ngx_media_hls_unlink_name(ngx_media_hls_t *hls, ngx_str_t *name)
{
    ngx_str_t  path;

    if (name->data != NULL) {
        if (ngx_media_hls_path(hls, name, &path, NULL) == NGX_OK) {
            (void) unlink((const char *) path.data);
            ngx_free(path.data);
        }

        ngx_free(name->data);
        name->data = NULL;
        name->len = 0;
    }
}

static ngx_int_t
ngx_media_hls_flush_pending(ngx_media_hls_t *hls, ngx_media_hls_job_t *job,
    int *err)
{
    u_char     *playlist = NULL;
    size_t      playlist_len = 0;
    ngx_uint_t  i;

    if (hls->npending_unlink == 0) {
        return NGX_OK;
    }

    if (ngx_media_hls_build_playlist(hls, job, &playlist, &playlist_len)
        != NGX_OK)
    {
        *err = ENOMEM;
        return NGX_ERROR;
    }

    if (ngx_media_hls_write_atomic(hls, &hls->conf.playlist_name, playlist,
                                   playlist_len, err)
        != NGX_OK)
    {
        ngx_free(playlist);
        return NGX_ERROR;
    }

    ngx_free(playlist);

    for (i = 0; i < hls->npending_unlink; i++) {
        ngx_media_hls_unlink_name(hls, &hls->pending_unlink[i]);
    }

    hls->npending_unlink = 0;

    return NGX_OK;
}

static void
ngx_media_hls_write_job(ngx_media_hls_t *hls, ngx_media_hls_job_t *job)
{
    ngx_media_hls_segment_t  evicted[NGX_MEDIA_HLS_SEGMENTS_MAX + 1];
    ngx_media_hls_segment_t *segment;
    ngx_uint_t               nevic = 0, i;
    u_char                  *playlist = NULL;
    size_t                   playlist_len = 0;
    uint64_t                 errors;
    int                      err = 0;

    /*
     * A failed replacement leaves the old playlist naming evicted segments,
     * so their files cannot be unlinked until a later replacement succeeds.
     * Retry that replacement before writing another segment: success clears
     * the deferred names; failure drops this job without creating a file, so
     * a sustained playlist failure cannot grow disk usage or the pending list.
     */
    if (ngx_media_hls_flush_pending(hls, job, &err) != NGX_OK) {
        goto playlist_backpressure;
    }

    if (ngx_media_hls_write_segment_file(hls, job, &err) != NGX_OK) {
        (void) pthread_mutex_lock(&hls->mutex);
        hls->bytes_dropped += job->bytes;
        errors = ++hls->errors;
        (void) pthread_mutex_unlock(&hls->mutex);

        if (job->discontinuity) {
            hls->discontinuity_lost = 1;
        }

        ngx_log_error(NGX_LOG_ERR, hls->log, err,
                      "media: hls could not write %V into %V; %uL segment(s) "
                      "dropped so far", &job->name, &hls->conf.path, errors);
        return;
    }

    if (hls->discontinuity_lost) {
        job->discontinuity = 1;
        hls->discontinuity_lost = 0;
    }

    (void) pthread_mutex_lock(&hls->mutex);

    segment = &hls->segments[hls->nsegments];

    ngx_memzero(segment, sizeof(ngx_media_hls_segment_t));

    segment->sequence = job->sequence;
    segment->name = job->name;
    job->name.data = NULL;
    job->name.len = 0;
    segment->duration = job->duration;
    segment->bytes = job->bytes;
    segment->discontinuity = job->discontinuity ? 1 : 0;

    hls->nsegments++;
    hls->retained_bytes += segment->bytes;
    hls->segments_written++;
    hls->bytes_written += segment->bytes;

    while (hls->nsegments > job->max_segments
           || (job->max_retained_bytes != 0
               && hls->retained_bytes > job->max_retained_bytes))
    {
        ngx_media_hls_segment_t  *front = &hls->segments[0];

        if (front->discontinuity) {
            /* the tag leaves the playlist: the sequence must account for it */
            hls->discontinuity_sequence++;
        }

        hls->retained_bytes -= front->bytes;
        hls->segments_evicted++;
        evicted[nevic++] = *front;

        for (i = 1; i < hls->nsegments; i++) {
            hls->segments[i - 1] = hls->segments[i];
        }

        hls->nsegments--;

        ngx_memzero(&hls->segments[hls->nsegments],
                    sizeof(ngx_media_hls_segment_t));
    }

    (void) pthread_mutex_unlock(&hls->mutex);

    if (ngx_media_hls_build_playlist(hls, job, &playlist, &playlist_len)
        != NGX_OK)
    {
        err = ENOMEM;
        goto playlist_failed;
    }

    if (ngx_media_hls_write_atomic(hls, &hls->conf.playlist_name, playlist,
                                   playlist_len, &err)
        != NGX_OK)
    {
        goto playlist_failed;
    }

    ngx_free(playlist);

    /*
     * Only after the new playlist has replaced the old one are segments that
     * left the window unlinked: the playlist on disk no longer names them.
     * Names deferred by an earlier failed playlist replacement are safe now
     * for the same reason.
     */
    for (i = 0; i < hls->npending_unlink; i++) {
        ngx_media_hls_unlink_name(hls, &hls->pending_unlink[i]);
    }

    hls->npending_unlink = 0;

    for (i = 0; i < nevic; i++) {
        ngx_media_hls_unlink_name(hls, &evicted[i].name);
    }

    return;

playlist_failed:

    ngx_free(playlist);

    errors = ngx_media_hls_error(hls);

    ngx_log_error(NGX_LOG_ERR, hls->log, err,
                  "media: hls could not write playlist %V into %V; "
                  "%uL error(s) so far", &hls->conf.playlist_name,
                  &hls->conf.path, errors);

    /*
     * The old playlist still names the evicted segments, so their files stay
     * until a later replacement succeeds.  Any earlier deferred names were
     * flushed before this job evicted, and one job evicts at most the ring
     * capacity, so the bounded pending list always has room and no name is
     * discarded while its file remains.
     */
    for (i = 0; i < nevic; i++) {
        hls->pending_unlink[hls->npending_unlink++] = evicted[i].name;
        evicted[i].name.data = NULL;
        evicted[i].name.len = 0;
    }

    return;

playlist_backpressure:

    (void) pthread_mutex_lock(&hls->mutex);
    hls->jobs_dropped++;
    hls->bytes_dropped += job->bytes;
    errors = ++hls->errors;
    (void) pthread_mutex_unlock(&hls->mutex);

    if (job->discontinuity) {
        hls->discontinuity_lost = 1;
    }

    ngx_log_error(NGX_LOG_ERR, hls->log, err,
                  "media: hls could not replace playlist %V in %V; dropped "
                  "segment %V; %uL error(s) so far", &hls->conf.playlist_name,
                  &hls->conf.path, &job->name, errors);
}

static void *
ngx_media_hls_writer(void *data)
{
    ngx_media_hls_t     *hls = data;
    ngx_media_hls_job_t  job;
    size_t               accounted;

    for ( ;; ) {
        (void) pthread_mutex_lock(&hls->mutex);

        while (hls->jobs_queued == 0 && !hls->stop) {
            (void) pthread_cond_wait(&hls->cond, &hls->mutex);
        }

        if (hls->jobs_queued == 0 && hls->stop) {
            (void) pthread_mutex_unlock(&hls->mutex);
            break;
        }

        job = hls->jobs[hls->jobs_head];
        ngx_memzero(&hls->jobs[hls->jobs_head], sizeof(ngx_media_hls_job_t));

        hls->jobs_head = (hls->jobs_head + 1) % hls->jobs_capacity;
        hls->jobs_queued--;
        accounted = job.accounted_bytes;

        (void) pthread_mutex_unlock(&hls->mutex);

        ngx_media_hls_write_job(hls, &job);
        ngx_media_hls_free_job(&job);

        (void) pthread_mutex_lock(&hls->mutex);

        hls->pending_jobs--;
        hls->pending_bytes -= accounted;

        (void) pthread_cond_broadcast(&hls->cond);
        (void) pthread_mutex_unlock(&hls->mutex);
    }

    return NULL;
}
