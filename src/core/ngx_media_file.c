#include "ngx_media_file.h"
#include "ngx_media_health.h"
#include "ngx_media_runtime.h"
#include "ngx_media_stream.h"

#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>

#define NGX_MEDIA_FILE_CHUNK            65536
#define NGX_MEDIA_FILE_BUFFERS          2
#define NGX_MEDIA_FILE_EVENTS           8
#define NGX_MEDIA_FILE_TICK_MAX_CHUNKS  8

/*
 * The PCR and PES clocks are 33-bit 90 kHz counters.  A forward step larger
 * than this is a discontinuity (or an implausible chunk), not a pacing wait:
 * re-anchor instead of stalling the source for hours.  Ten seconds matches
 * the health failure timeout a source is allowed to go without media.
 */
#define NGX_MEDIA_FILE_PCR_MOD          ((uint64_t) 1 << 33)
#define NGX_MEDIA_FILE_PCR_MAX_GAP      ((uint64_t) 10 * 90000)

#define NGX_MEDIA_FILE_PACE_NONE        0
#define NGX_MEDIA_FILE_PACE_PCR         1
#define NGX_MEDIA_FILE_PACE_DTS         2

enum {
    NGX_MEDIA_FILE_EVENT_CHUNK = 1,
    NGX_MEDIA_FILE_EVENT_LOOP,
    NGX_MEDIA_FILE_EVENT_EOF,
    NGX_MEDIA_FILE_EVENT_ERROR
};

enum {
    NGX_MEDIA_FILE_STEP_IDLE = 0,
    NGX_MEDIA_FILE_STEP_CHUNK,
    NGX_MEDIA_FILE_STEP_LOOP,
    NGX_MEDIA_FILE_STEP_EOF,
    NGX_MEDIA_FILE_STEP_ERROR
};

typedef struct {
    ngx_uint_t  type;
    ngx_uint_t  buffer;
    size_t      len;
    int         err;
} ngx_media_file_event_t;

struct ngx_media_file_reader_s {
    pthread_t                  thread;
    ngx_uint_t                 thread_started;
    pthread_mutex_t            mutex;
    pthread_cond_t             cond;
    ngx_uint_t                 mutex_ready;
    ngx_uint_t                 cond_ready;

    ngx_atomic_t               stopping;

    u_char                    *buffers[NGX_MEDIA_FILE_BUFFERS];
    ngx_uint_t                 free_mask;

    ngx_media_file_event_t     events[NGX_MEDIA_FILE_EVENTS];
    uint64_t                   head;
    uint64_t                   tail;
};

static ngx_media_file_source_t  *ngx_media_file_all;
/* File sources, like the model, are owned exclusively by the worker loop. */

static void
ngx_media_file_sink_tracks(void *ctx, const ngx_media_trackset_t *tracks)
{
    ngx_media_file_source_t  *source = ctx;

    if (source == NULL || source->source == NULL || tracks == NULL
        || ngx_atomic_fetch_add(&source->source->pending_remove, 0))
    {
        return;
    }

    (void) ngx_media_source_tracks_set(source->source, tracks,
                                       source->file.log);
    (void) ngx_media_health_tracks(&source->source->health, 1);
}

static void
ngx_media_file_sink_frame(void *ctx, const ngx_media_frame_t *frame)
{
    ngx_media_file_source_t  *source = ctx;

    if (source == NULL || source->stream == NULL || source->source == NULL
        || ngx_atomic_fetch_add(&source->source->pending_remove, 0))
    {
        return;
    }

    if (!frame->config) {
        if (!source->chunk_dts_seen) {
            source->chunk_dts_first = frame->dts;
            source->chunk_dts_last = frame->dts;
            source->chunk_dts_seen = 1;

        } else if (frame->dts > source->chunk_dts_last) {
            source->chunk_dts_last = frame->dts;
        }
    }

    /*
     * A file is a source like any other: it goes through the same health
     * model and the same gate, so selection and compatibility need to know
     * nothing about where the bytes came from.
     */
    ngx_media_health_media(&source->source->health, frame->dts,
                           ngx_current_msec);

    ngx_media_runtime_iso_source(source->stream, source->source, frame);

    (void) ngx_media_stream_publish(source->stream, source->source, frame,
                                    ngx_current_msec);

    source->frames++;
}

/* --- reader thread ------------------------------------------------------- */

static ngx_uint_t
ngx_media_file_reader_stopped(ngx_media_file_reader_t *reader)
{
    return reader == NULL || ngx_atomic_fetch_add(&reader->stopping, 0);
}

static ngx_int_t
ngx_media_file_reader_acquire(ngx_media_file_reader_t *reader,
    ngx_uint_t *index)
{
    ngx_uint_t  i;

    (void) pthread_mutex_lock(&reader->mutex);

    while (reader->free_mask == 0 && !ngx_media_file_reader_stopped(reader)) {
        (void) pthread_cond_wait(&reader->cond, &reader->mutex);
    }

    if (ngx_media_file_reader_stopped(reader) || reader->free_mask == 0) {
        (void) pthread_mutex_unlock(&reader->mutex);
        return NGX_ERROR;
    }

    for (i = 0; i < NGX_MEDIA_FILE_BUFFERS; i++) {
        if (reader->free_mask & ((ngx_uint_t) 1 << i)) {
            reader->free_mask &= ~((ngx_uint_t) 1 << i);
            *index = i;
            (void) pthread_mutex_unlock(&reader->mutex);
            return NGX_OK;
        }
    }

    (void) pthread_mutex_unlock(&reader->mutex);
    return NGX_ERROR;
}

static void
ngx_media_file_reader_release(ngx_media_file_reader_t *reader,
    ngx_uint_t index)
{
    if (reader == NULL || index >= NGX_MEDIA_FILE_BUFFERS) {
        return;
    }

    (void) pthread_mutex_lock(&reader->mutex);
    reader->free_mask |= (ngx_uint_t) 1 << index;
    (void) pthread_cond_signal(&reader->cond);
    (void) pthread_mutex_unlock(&reader->mutex);
}

static ngx_int_t
ngx_media_file_reader_push(ngx_media_file_reader_t *reader,
    const ngx_media_file_event_t *event)
{
    ngx_media_file_event_t  *slot;

    (void) pthread_mutex_lock(&reader->mutex);

    while (reader->head - reader->tail >= NGX_MEDIA_FILE_EVENTS
           && !ngx_media_file_reader_stopped(reader))
    {
        (void) pthread_cond_wait(&reader->cond, &reader->mutex);
    }

    if (ngx_media_file_reader_stopped(reader)) {
        (void) pthread_mutex_unlock(&reader->mutex);
        return NGX_ERROR;
    }

    slot = &reader->events[reader->head % NGX_MEDIA_FILE_EVENTS];
    *slot = *event;
    reader->head++;

    (void) pthread_mutex_unlock(&reader->mutex);
    return NGX_OK;
}

static ngx_int_t
ngx_media_file_reader_peek(ngx_media_file_reader_t *reader,
    ngx_media_file_event_t *event)
{
    if (reader == NULL || event == NULL) {
        return NGX_ERROR;
    }

    (void) pthread_mutex_lock(&reader->mutex);

    if (reader->head == reader->tail) {
        (void) pthread_mutex_unlock(&reader->mutex);
        return NGX_DECLINED;
    }

    *event = reader->events[reader->tail % NGX_MEDIA_FILE_EVENTS];
    (void) pthread_mutex_unlock(&reader->mutex);
    return NGX_OK;
}

static ngx_int_t
ngx_media_file_reader_pop(ngx_media_file_reader_t *reader,
    ngx_media_file_event_t *event)
{
    ngx_media_file_event_t  *slot;

    if (reader == NULL || event == NULL) {
        return NGX_ERROR;
    }

    (void) pthread_mutex_lock(&reader->mutex);

    if (reader->head == reader->tail) {
        (void) pthread_mutex_unlock(&reader->mutex);
        return NGX_DECLINED;
    }

    slot = &reader->events[reader->tail % NGX_MEDIA_FILE_EVENTS];
    *event = *slot;
    ngx_memzero(slot, sizeof(*slot));
    reader->tail++;

    (void) pthread_cond_signal(&reader->cond);
    (void) pthread_mutex_unlock(&reader->mutex);
    return NGX_OK;
}

static void *
ngx_media_file_thread(void *data)
{
    ngx_media_file_source_t  *source = data;
    ngx_media_file_reader_t  *reader = source != NULL ? source->reader : NULL;
    ngx_media_file_event_t    event;
    ngx_uint_t                index;
    ssize_t                   n;
    int                       read_err;

    if (reader == NULL) {
        return NULL;
    }

    while (!ngx_media_file_reader_stopped(reader)) {

        if (ngx_media_file_reader_acquire(reader, &index) != NGX_OK) {
            break;
        }

        n = ngx_read_fd(source->file.fd, reader->buffers[index],
                        NGX_MEDIA_FILE_CHUNK);
        read_err = ngx_errno;

        ngx_memzero(&event, sizeof(event));

        if (n > 0) {
            event.type = NGX_MEDIA_FILE_EVENT_CHUNK;
            event.buffer = index;
            event.len = (size_t) n;

            if (ngx_media_file_reader_push(reader, &event) != NGX_OK) {
                ngx_media_file_reader_release(reader, index);
                break;
            }

            continue;
        }

        ngx_media_file_reader_release(reader, index);

        if (n == 0) {
            if (source->mode == NGX_MEDIA_FILE_LOOP) {

                if (lseek(source->file.fd, 0, SEEK_SET) == (off_t) -1) {
                    event.type = NGX_MEDIA_FILE_EVENT_ERROR;
                    event.err = ngx_errno;
                    (void) ngx_media_file_reader_push(reader, &event);
                    break;
                }

                event.type = NGX_MEDIA_FILE_EVENT_LOOP;
                if (ngx_media_file_reader_push(reader, &event) != NGX_OK) {
                    break;
                }

                continue;
            }

            event.type = NGX_MEDIA_FILE_EVENT_EOF;
            (void) ngx_media_file_reader_push(reader, &event);
            break;
        }

        if (read_err == NGX_EINTR) {
            continue;
        }

        event.type = NGX_MEDIA_FILE_EVENT_ERROR;
        event.err = read_err;
        (void) ngx_media_file_reader_push(reader, &event);
        break;
    }

    return NULL;
}

static void
ngx_media_file_reader_stop(ngx_media_file_reader_t *reader)
{
    if (reader == NULL) {
        return;
    }

    (void) ngx_atomic_fetch_add(&reader->stopping, 1);

    if (reader->mutex_ready) {
        (void) pthread_mutex_lock(&reader->mutex);
        if (reader->cond_ready) {
            (void) pthread_cond_broadcast(&reader->cond);
        }
        (void) pthread_mutex_unlock(&reader->mutex);
    }
}

/* --- pacing -------------------------------------------------------------- */

static ngx_uint_t
ngx_media_file_pace_due(ngx_media_file_source_t *source, ngx_msec_t now)
{
    uint64_t  elapsed_ticks;

    if (!source->pace_started) {
        return 1;
    }

    if (now <= source->pace_start_ms) {
        return 0;
    }

    elapsed_ticks = (uint64_t) (now - source->pace_start_ms) * 90;

    return source->pace_ticks <= elapsed_ticks;
}

enum {
    NGX_MEDIA_FILE_CLOCK_STEP_OK = 1,
    NGX_MEDIA_FILE_CLOCK_STEP_BACKWARD,
    NGX_MEDIA_FILE_CLOCK_STEP_JUMP
};

static void
ngx_media_file_pace_reset(ngx_media_file_source_t *source, ngx_msec_t now)
{
    source->pace_start_ms = now;
    source->pace_ticks = 0;
    source->pace_last = 0;
    source->pcr_anchor = 0;
    source->dts_anchor = 0;
    source->pace_started = 0;
    source->pace_mode = NGX_MEDIA_FILE_PACE_NONE;
    source->pcr_seen = 0;
    source->dts_seen = 0;
    source->dts_backward_chunks = 0;
    source->chunk_dts_first = 0;
    source->chunk_dts_last = 0;
    source->chunk_dts_seen = 0;
}

/*
 * Classifies a move between two 33-bit 90 kHz timestamps.  A small forward
 * step, including a wrap from near the ceiling back to zero, is ordinary
 * media time.  A huge backward move is interleaved/out-of-order audio/video
 * or a reset; a huge forward move is a discontinuity.  The caller decides
 * whether to ignore the first or re-anchor on the second.
 */
static ngx_uint_t
ngx_media_file_clock_step(int64_t prev_value, int64_t cur_value,
    uint64_t *delta)
{
    uint64_t  prev, cur;

    prev = (uint64_t) prev_value & (NGX_MEDIA_FILE_PCR_MOD - 1);
    cur = (uint64_t) cur_value & (NGX_MEDIA_FILE_PCR_MOD - 1);
    *delta = 0;

    if (cur == prev) {
        return NGX_MEDIA_FILE_CLOCK_STEP_OK;
    }

    if (cur > prev) {
        *delta = cur - prev;

    } else {
        *delta = NGX_MEDIA_FILE_PCR_MOD - prev + cur;
    }

    if (*delta <= NGX_MEDIA_FILE_PCR_MAX_GAP) {
        return NGX_MEDIA_FILE_CLOCK_STEP_OK;
    }

    if (cur < prev) {
        return NGX_MEDIA_FILE_CLOCK_STEP_BACKWARD;
    }

    return NGX_MEDIA_FILE_CLOCK_STEP_JUMP;
}

static void
ngx_media_file_ticks_add(ngx_media_file_source_t *source, uint64_t delta)
{
    if (UINT64_MAX - source->pace_ticks < delta) {
        source->pace_ticks = UINT64_MAX;

    } else {
        source->pace_ticks += delta;
    }
}

static uint64_t
ngx_media_file_backward_gap(int64_t prev_value, int64_t cur_value)
{
    uint64_t  prev, cur;

    prev = (uint64_t) prev_value & (NGX_MEDIA_FILE_PCR_MOD - 1);
    cur = (uint64_t) cur_value & (NGX_MEDIA_FILE_PCR_MOD - 1);

    return (cur < prev) ? prev - cur : 0;
}

static void
ngx_media_file_dts_observe(ngx_media_file_source_t *source, int64_t dts_max)
{
    uint64_t    delta;
    ngx_uint_t  step;

    if (!source->dts_seen) {
        source->dts_seen = 1;
        source->dts_anchor = dts_max;
        source->dts_backward_chunks = 0;
        return;
    }

    step = ngx_media_file_clock_step(source->dts_anchor, dts_max, &delta);

    if (step == NGX_MEDIA_FILE_CLOCK_STEP_OK
        || step == NGX_MEDIA_FILE_CLOCK_STEP_JUMP)
    {
        source->dts_anchor = dts_max;
        source->dts_backward_chunks = 0;

    } else if (ngx_media_file_backward_gap(source->dts_anchor, dts_max)
               > NGX_MEDIA_FILE_PCR_MAX_GAP
               || source->dts_backward_chunks > 0)
    {
        /*
         * A persistent backward DTS while PCR is active still needs its
         * fallback anchor updated for when PCR stops, without touching the
         * PCR-paced wall window.
         */
        source->dts_anchor = dts_max;
        source->dts_backward_chunks = 0;

    } else {
        source->dts_backward_chunks = 1;
    }
}

static void
ngx_media_file_dts_step(ngx_media_file_source_t *source, ngx_msec_t now,
    int64_t dts_max, uint64_t chunk_span, ngx_uint_t *progress)
{
    uint64_t    delta;
    ngx_uint_t  step;

    if (!source->dts_seen) {
        source->dts_seen = 1;
        source->dts_anchor = dts_max;
        source->dts_backward_chunks = 0;
        return;
    }

    step = ngx_media_file_clock_step(source->dts_anchor, dts_max, &delta);

    if (step == NGX_MEDIA_FILE_CLOCK_STEP_OK) {
        if (delta > 0) {
            ngx_media_file_ticks_add(source, delta);
            *progress = 1;
        }
        source->dts_anchor = dts_max;
        source->dts_backward_chunks = 0;

    } else if (step == NGX_MEDIA_FILE_CLOCK_STEP_BACKWARD) {
        if (ngx_media_file_backward_gap(source->dts_anchor, dts_max)
            > NGX_MEDIA_FILE_PCR_MAX_GAP
            || source->dts_backward_chunks > 0)
        {
            /*
             * A sustained backward DTS reset (or a jump larger than a single
             * interleave window) starts a new pacing window from this chunk.
             */
            source->dts_anchor = dts_max;
            source->dts_backward_chunks = 0;
            source->pace_start_ms = now;
            source->pace_ticks = 0;
            return;
        }

        /*
         * One interleaved chunk can have a maximum below the previous
         * anchor.  Count this chunk's own span and move the anchor by the
         * same span so the next advancing chunk does not pay it twice or
         * bypass the wait for it.  A second consecutive backward chunk is
         * treated as a real reset above.
         */
        source->dts_backward_chunks = 1;
        if (chunk_span > 0 && chunk_span <= NGX_MEDIA_FILE_PCR_MAX_GAP) {
            ngx_media_file_ticks_add(source, chunk_span);
            source->dts_anchor = (int64_t)
                (((uint64_t) source->dts_anchor + chunk_span)
                 & (NGX_MEDIA_FILE_PCR_MOD - 1));
            *progress = 1;
        }
        return;

    } else {
        /* forward jump: a discontinuity, not a wait */
        source->dts_anchor = dts_max;
        source->dts_backward_chunks = 0;
        source->pace_start_ms = now;
        source->pace_ticks = 0;
    }
}

static void
ngx_media_file_pcr_step(ngx_media_file_source_t *source, ngx_msec_t now,
    int64_t pcr_value, ngx_uint_t *progress)
{
    uint64_t    delta;
    ngx_uint_t  step;

    if (!source->pcr_seen) {
        source->pcr_seen = 1;
        source->pcr_anchor = pcr_value;
        return;
    }

    step = ngx_media_file_clock_step(source->pcr_anchor, pcr_value, &delta);

    if (step == NGX_MEDIA_FILE_CLOCK_STEP_OK) {
        if (delta > 0) {
            ngx_media_file_ticks_add(source, delta);
            *progress = 1;
        }
        source->pcr_anchor = pcr_value;

    } else {
        /*
         * A loop, source reset or encoder restart: start a fresh pacing
         * window from the new PCR instead of treating the jump as media
         * that has to elapse, or the source would wait hours for wraparound
         * arithmetic that does not apply.
         */
        source->pcr_anchor = pcr_value;
        source->pace_start_ms = now;
        source->pace_ticks = 0;
    }
}

/*
 * Advances the 90 kHz media timeline by the delta observed in the chunk just
 * demuxed.  PCR is the active clock only when this chunk actually carried a
 * new PCR; otherwise the current chunk's maximum frame DTS takes over so a
 * sparse or absent PCR neither stalls nor bursts.  Independent anchors are
 * maintained for both clocks, so switching clocks never counts a gap twice.
 */
static void
ngx_media_file_pace_update(ngx_media_file_source_t *source, ngx_msec_t now,
    ngx_uint_t new_pcr, int64_t pcr_value, ngx_uint_t has_dts,
    int64_t dts_max, uint64_t chunk_span, ngx_uint_t *progress)
{
    ngx_uint_t  old_mode;

    *progress = 0;
    old_mode = source->pace_mode;

    if (new_pcr) {

        if (old_mode == NGX_MEDIA_FILE_PACE_NONE) {
            if (chunk_span <= NGX_MEDIA_FILE_PCR_MAX_GAP) {
                source->pace_ticks = chunk_span;
            }
            source->pcr_seen = 1;
            source->pcr_anchor = pcr_value;
            source->pace_mode = NGX_MEDIA_FILE_PACE_PCR;
            source->pace_last = pcr_value;

            if (has_dts) {
                ngx_media_file_dts_observe(source, dts_max);
            }
            return;
        }

        if (old_mode == NGX_MEDIA_FILE_PACE_PCR) {
            ngx_media_file_pcr_step(source, now, pcr_value, progress);
            source->pace_mode = NGX_MEDIA_FILE_PACE_PCR;
            source->pace_last = pcr_value;

            if (has_dts) {
                ngx_media_file_dts_observe(source, dts_max);
            }
            return;
        }

        /*
         * PCR is returning after DTS-paced chunks.  Time this chunk from the
         * DTS anchor so the intervening gap is not counted twice, then make
         * the new PCR the anchor for subsequent chunks.
         */
        if (has_dts) {
            ngx_media_file_dts_step(source, now, dts_max, chunk_span,
                                    progress);
        }
        source->pcr_seen = 1;
        source->pcr_anchor = pcr_value;
        source->pace_mode = NGX_MEDIA_FILE_PACE_PCR;
        source->pace_last = pcr_value;
        return;
    }

    if (has_dts) {

        if (old_mode == NGX_MEDIA_FILE_PACE_NONE) {
            if (chunk_span <= NGX_MEDIA_FILE_PCR_MAX_GAP) {
                source->pace_ticks = chunk_span;
            }
            source->dts_seen = 1;
            source->dts_anchor = dts_max;
            source->dts_backward_chunks = 0;
            source->pace_mode = NGX_MEDIA_FILE_PACE_DTS;
            source->pace_last = dts_max;
            return;
        }

        ngx_media_file_dts_step(source, now, dts_max, chunk_span, progress);
        source->pace_mode = NGX_MEDIA_FILE_PACE_DTS;
        source->pace_last = dts_max;
        return;
    }
}

/* --- open / close -------------------------------------------------------- */

static ngx_int_t
ngx_media_file_reader_create(ngx_media_file_source_t *source, ngx_log_t *log)
{
    ngx_media_file_reader_t  *reader;
    ngx_uint_t                i;

    reader = ngx_alloc(sizeof(ngx_media_file_reader_t), log);
    if (reader == NULL) {
        return NGX_ERROR;
    }

    ngx_memzero(reader, sizeof(*reader));

    if (pthread_mutex_init(&reader->mutex, NULL) != 0) {
        ngx_free(reader);
        return NGX_ERROR;
    }
    reader->mutex_ready = 1;

    if (pthread_cond_init(&reader->cond, NULL) != 0) {
        (void) pthread_mutex_destroy(&reader->mutex);
        ngx_free(reader);
        return NGX_ERROR;
    }
    reader->cond_ready = 1;

    for (i = 0; i < NGX_MEDIA_FILE_BUFFERS; i++) {
        reader->buffers[i] = ngx_alloc(NGX_MEDIA_FILE_CHUNK, log);
        if (reader->buffers[i] == NULL) {
            ngx_uint_t  j;

            for (j = 0; j < i; j++) {
                ngx_free(reader->buffers[j]);
            }
            (void) pthread_cond_destroy(&reader->cond);
            (void) pthread_mutex_destroy(&reader->mutex);
            ngx_free(reader);
            return NGX_ERROR;
        }
    }

    reader->free_mask = ((ngx_uint_t) 1 << NGX_MEDIA_FILE_BUFFERS) - 1;
    source->reader = reader;

    return NGX_OK;
}

static void
ngx_media_file_reader_destroy(ngx_media_file_source_t *source)
{
    ngx_media_file_reader_t  *reader = source->reader;
    ngx_uint_t                i;

    if (reader == NULL) {
        return;
    }

    ngx_media_file_reader_stop(reader);

    if (reader->thread_started) {
        (void) pthread_join(reader->thread, NULL);
        reader->thread_started = 0;
    }

    if (reader->cond_ready) {
        (void) pthread_cond_destroy(&reader->cond);
        reader->cond_ready = 0;
    }

    if (reader->mutex_ready) {
        (void) pthread_mutex_destroy(&reader->mutex);
        reader->mutex_ready = 0;
    }

    for (i = 0; i < NGX_MEDIA_FILE_BUFFERS; i++) {
        ngx_free(reader->buffers[i]);
        reader->buffers[i] = NULL;
    }

    ngx_free(reader);
    source->reader = NULL;
}

ngx_media_file_source_t *
ngx_media_file_open(ngx_media_stream_t *stream, const ngx_str_t *id,
    const ngx_str_t *path, ngx_uint_t mode, ngx_log_t *log)
{
    ngx_media_file_source_t  *source;
    ngx_media_ts_sink_t       sink;

    if (stream == NULL || !stream->running || id == NULL || id->len == 0
        || path == NULL || path->len == 0
        || !ngx_media_model_available(NGX_MEDIA_MODEL_SOURCE))
    {
        return NULL;
    }

    source = ngx_alloc(sizeof(ngx_media_file_source_t), log);
    if (source == NULL) {
        return NULL;
    }
    ngx_memzero(source, sizeof(*source));
    source->file.fd = NGX_INVALID_FILE;
    if (ngx_media_string_set(&source->path, path, log) != NGX_OK) {
        ngx_free(source);
        return NULL;
    }
    source->stream = stream;
    source->mode = mode;

    /* the source exists before any media does, like a waiting publisher */
    source->source = ngx_media_stream_source_add(stream, id,
                                                 NGX_MEDIA_SOURCE_FILE, 0,
                                                 log);
    if (source->source == NULL) {
        ngx_media_file_close(source);
        return NULL;
    }
    ngx_media_source_retain(source->source);

    /*
     * Opened non-blocking, then checked: open(2) on a FIFO with no writer, or
     * a device that waits for its hardware, blocks the calling nginx worker -
     * every connection on it - until something happens on the other end.  The
     * file is read on the reader thread, so only a regular file is a source.
     */
    source->file.fd = ngx_open_file(source->path.data,
                                    NGX_FILE_RDONLY|NGX_FILE_NONBLOCK,
                                    NGX_FILE_OPEN, 0);
    if (source->file.fd == NGX_INVALID_FILE) {
        ngx_log_error(NGX_LOG_ERR, log, ngx_errno,
                      "media: could not open file source \"%V\"", &source->path);
        ngx_media_file_close(source);
        return NULL;
    }

    {
        ngx_file_info_t  fi;

        if (ngx_fd_info(source->file.fd, &fi) == NGX_FILE_ERROR
            || !ngx_is_file(&fi))
        {
            ngx_log_error(NGX_LOG_ERR, log, 0,
                          "media: file source \"%V\" is not a regular file",
                          &source->path);
            ngx_media_file_close(source);
            return NULL;
        }
    }

    source->file.log = log;
    source->file.name = source->path;

    sink.tracks = ngx_media_file_sink_tracks;
    sink.frame = ngx_media_file_sink_frame;

    if (ngx_media_ts_demux_init(&source->demux, NULL, &sink, source, log)
        != NGX_OK)
    {
        ngx_media_file_close(source);
        return NULL;
    }

    /*
     * Health has to be initialised before the first transport report.  A
     * zeroed health struct has required == 0 and recovery_timeout == 0, so
     * evaluate() marks the source healthy and eligible on its first pass and
     * a hard failure survives less than one tick - the selector would never
     * fail over away from a source that is plainly dead.
     */
    ngx_media_health_init(&source->source->health, &stream->selector,
                          ngx_current_msec);
    source->source->health.failure_timeout = NGX_MEDIA_BURSTY_FAILURE_TIMEOUT;
    ngx_media_health_transport(&source->source->health, 1, ngx_current_msec);
    ngx_media_source_touch(source->source);

    if (ngx_media_file_reader_create(source, log) != NGX_OK) {
        ngx_media_file_close(source);
        return NULL;
    }

    source->next = ngx_media_file_all;
    ngx_media_file_all = source;

    if (pthread_create(&source->reader->thread, NULL, ngx_media_file_thread,
                       source) != 0)
    {
        ngx_log_error(NGX_LOG_ERR, log, 0,
                      "media: file source %V could not start its reader", id);
        ngx_media_file_close(source);
        return NULL;
    }

    source->reader->thread_started = 1;

    ngx_log_error(NGX_LOG_NOTICE, log, 0,
                  "media: file source %V opened for %V/%V from %V", id,
                  &stream->application, &stream->name, &source->path);

    return source;
}

/* The reader holds a source reference until close releases the reader. */
static ngx_uint_t
ngx_media_file_removed(ngx_media_file_source_t *source)
{
    return (source->source == NULL
            || ngx_atomic_fetch_add(&source->source->pending_remove, 0));
}

/* Close consumes the reader pointer; callers must not reuse it. */
void
ngx_media_file_close(ngx_media_file_source_t *source)
{
    ngx_media_file_source_t **link;

    if (source == NULL) {
        return;
    }

    for (link = &ngx_media_file_all; *link != NULL; link = &(*link)->next) {

        if (*link == source) {
            *link = source->next;
            break;
        }
    }

    ngx_media_file_reader_destroy(source);

    if (source->file.fd != NGX_INVALID_FILE) {
        (void) ngx_close_file(source->file.fd);
        source->file.fd = NGX_INVALID_FILE;
    }

    ngx_media_ts_demux_destroy(&source->demux);

    if (source->stream != NULL && source->source != NULL) {
        ngx_media_stream_source_remove(source->stream, source->source);
        ngx_media_source_release(source->source);
        source->source = NULL;
    }

    ngx_free(source->path.data);
    ngx_free(source);
}

/* --- tick ---------------------------------------------------------------- */

static ngx_int_t
ngx_media_file_step(ngx_media_file_source_t *source, ngx_log_t *log,
    ngx_msec_t now, ngx_uint_t *action, ngx_uint_t *progress)
{
    ngx_media_file_reader_t  *reader;
    ngx_media_file_event_t    event;
    ngx_int_t                 rc;

    *action = NGX_MEDIA_FILE_STEP_IDLE;
    *progress = 0;

    if (source == NULL || source->reader == NULL) {
        return NGX_ERROR;
    }

    reader = source->reader;

    if (ngx_media_file_reader_peek(reader, &event) != NGX_OK) {
        return NGX_OK;
    }

    if (event.type == NGX_MEDIA_FILE_EVENT_CHUNK
        && !ngx_media_file_pace_due(source, now))
    {
        return NGX_OK;
    }

    if (ngx_media_file_reader_pop(reader, &event) != NGX_OK) {
        return NGX_OK;
    }

    switch (event.type) {

    case NGX_MEDIA_FILE_EVENT_CHUNK:
        if (event.buffer >= NGX_MEDIA_FILE_BUFFERS
            || reader->buffers[event.buffer] == NULL
            || event.len == 0 || event.len > NGX_MEDIA_FILE_CHUNK)
        {
            source->finished = 1;
            *action = NGX_MEDIA_FILE_STEP_ERROR;
            return NGX_ERROR;
        }

        if (!source->pace_started) {
            source->pace_started = 1;
            source->pace_start_ms = now;
            source->pace_ticks = 0;
        }

        source->bytes_read += (uint64_t) event.len;
        source->chunk_dts_seen = 0;
        source->chunk_dts_first = 0;
        source->chunk_dts_last = 0;

        {
            int64_t     pcr_before = source->demux.stats.last_pcr;
            ngx_uint_t  had_pcr = source->demux.stats.has_pcr;
            ngx_uint_t  new_pcr, has_dts;
            int64_t     pcr_value, dts_max;
            uint64_t    chunk_span = 0;

            rc = ngx_media_ts_demux_feed(&source->demux,
                                         reader->buffers[event.buffer],
                                         event.len);
            ngx_media_file_reader_release(reader, event.buffer);

            if (rc != NGX_OK) {
                source->finished = 1;
                *action = NGX_MEDIA_FILE_STEP_ERROR;
                return NGX_ERROR;
            }

            new_pcr = source->demux.stats.has_pcr
                      && (!had_pcr
                          || source->demux.stats.last_pcr != pcr_before);
            pcr_value = source->demux.stats.last_pcr;
            has_dts = source->chunk_dts_seen;
            dts_max = source->chunk_dts_last;

            if (has_dts && dts_max > source->chunk_dts_first) {
                chunk_span = (uint64_t) (dts_max - source->chunk_dts_first);
            }

            ngx_media_file_pace_update(source, now, new_pcr, pcr_value,
                                       has_dts, dts_max, chunk_span,
                                       progress);
        }

        *action = NGX_MEDIA_FILE_STEP_CHUNK;
        return NGX_OK;

    case NGX_MEDIA_FILE_EVENT_LOOP:
        ngx_media_file_pace_reset(source, now);
        ngx_log_error(NGX_LOG_INFO, log, 0,
                      "media: file source %V looping", &source->path);
        *action = NGX_MEDIA_FILE_STEP_LOOP;
        return NGX_OK;

    case NGX_MEDIA_FILE_EVENT_EOF:
        /* the tail may hold a partial access unit */
        ngx_media_ts_demux_flush(&source->demux);
        source->finished = 1;

        ngx_log_error(NGX_LOG_NOTICE, log, 0,
                      "media: file source %V finished (%uL frames)",
                      &source->path, source->frames);

        *action = NGX_MEDIA_FILE_STEP_EOF;
        return NGX_DONE;

    case NGX_MEDIA_FILE_EVENT_ERROR:
        ngx_log_error(NGX_LOG_ERR, log, event.err,
                      "media: file source %V read failed", &source->path);
        source->finished = 1;
        *action = NGX_MEDIA_FILE_STEP_ERROR;
        return NGX_ERROR;

    default:
        source->finished = 1;
        *action = NGX_MEDIA_FILE_STEP_ERROR;
        return NGX_ERROR;
    }
}

ngx_int_t
ngx_media_file_advance_at(ngx_media_file_source_t *source, ngx_log_t *log,
    ngx_msec_t now)
{
    ngx_uint_t  action, progress;

    if (source == NULL) {
        return NGX_ERROR;
    }

    if (source->finished) {
        return NGX_DONE;
    }

    if (log == NULL) {
        log = source->file.log;
    }

    return ngx_media_file_step(source, log, now, &action, &progress);
}

ngx_int_t
ngx_media_file_advance(ngx_media_file_source_t *source, ngx_log_t *log)
{
    return ngx_media_file_advance_at(source, log, ngx_current_msec);
}

void
ngx_media_file_close_stream(ngx_media_stream_t *stream)
{
    ngx_media_file_source_t  *source, *found;

    if (stream == NULL) {
        return;
    }

    for ( ;; ) {
        found = NULL;

        for (source = ngx_media_file_all; source != NULL;
             source = source->next)
        {
            if (source->stream == stream) {
                found = source;
                break;
            }
        }

        if (found == NULL) {
            return;
        }

        /*
         * close() unlinks the reader, so the next pass finds the rest rather
         * than the one just released.
         */
        ngx_log_error(NGX_LOG_NOTICE, found->file.log, 0,
                      "media: file source %V removed with its stream, "
                      "closing its reader", &found->path);

        ngx_media_file_close(found);
    }
}

void
ngx_media_file_advance_all(ngx_log_t *log)
{
    ngx_media_file_source_t *source, *next;
    ngx_msec_t               now;
    ngx_uint_t               chunks, action, progress;
    ngx_int_t                rc;

    now = ngx_current_msec;

    for (source = ngx_media_file_all; source != NULL; source = next) {
        next = source->next;

        if (ngx_media_file_removed(source)) {
            ngx_log_error(NGX_LOG_NOTICE, log, 0,
                          "media: file source %V removed, closing its reader",
                          &source->path);
            ngx_media_file_close(source);
            continue;
        }

        if (source->finished) {
            continue;
        }

        for (chunks = 0; chunks < NGX_MEDIA_FILE_TICK_MAX_CHUNKS;
             chunks++)
        {
            rc = ngx_media_file_step(source, log, now, &action, &progress);

            if (rc != NGX_OK) {
                break;
            }

            if (action != NGX_MEDIA_FILE_STEP_CHUNK) {
                /* no event yet, paced wait, or a loop marker */
                break;
            }

            /*
             * Only catch up while the PCR timeline is genuinely ahead of the
             * wall clock.  A chunk that made no clock progress (no PCR, a
             * discontinuity, or the first chunk before an anchor exists)
             * stays at one chunk per tick, preserving the old bound.
             */
            if (!progress) {
                break;
            }
        }
    }
}

void
ngx_media_file_stop_all(void)
{
    while (ngx_media_file_all != NULL) {
        ngx_media_file_close(ngx_media_file_all);
    }
}

ngx_uint_t
ngx_media_file_count(void)
{
    ngx_media_file_source_t  *source;
    ngx_uint_t                count = 0;

    for (source = ngx_media_file_all; source != NULL; source = source->next) {
        count++;
    }

    return count;
}
