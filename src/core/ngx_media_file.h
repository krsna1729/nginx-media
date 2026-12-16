#ifndef NGX_MEDIA_FILE_H
#define NGX_MEDIA_FILE_H

#include "ngx_media.h"
#include "ngx_media_ts_demux.h"

/*
 * File input (goal doc 21): a first-class source that reads an MPEG-TS file,
 * demuxes it and publishes the frames through the normal source gate, so
 * selection, health and compatibility treat it exactly like a publisher.
 *
 *   file read (reader thread) -> bounded queue -> TS demux -> media frames
 *     -> PCR/DTS pacing -> source gate
 *
 * Blocking file reads happen on one bounded reader thread per source, into a
 * fixed two-chunk queue; the worker event loop only demuxes and publishes.
 * Pacing is driven by the runtime tick and the demuxed PCR (falling back to
 * frame DTS, then to one chunk per tick when neither is available); it never
 * sleeps on the event loop.
 */

#define NGX_MEDIA_FILE_ONCE    0
#define NGX_MEDIA_FILE_LOOP    1

typedef struct ngx_media_file_reader_s ngx_media_file_reader_t;

typedef struct ngx_media_file_source_s {
    ngx_media_stream_t      *stream;
    ngx_media_source_t      *source;
    ngx_media_ts_demux_t     demux;

    ngx_file_t               file;
    ngx_str_t                path;
    ngx_uint_t               mode;          /* NGX_MEDIA_FILE_* */

    uint64_t                 bytes_read;
    uint64_t                 frames;
    ngx_uint_t               finished;

    /*
     * Read-ahead buffers and the bounded queue are owned entirely by the
     * reader; the worker never holds a mutable alias to them.  Allocated once
     * for the life of the source, so reading a large file does not allocate
     * from the worker pool per tick.
     */
    ngx_media_file_reader_t *reader;

    /*
     * Worker-owned PCR/DTS pacing.  pace_ticks is accumulated media time in
     * 90 kHz ticks from pace_start_ms; a chunk is due when the tick clock has
     * caught up with it.  PCR and per-chunk maximum DTS keep independent
     * anchors so a sparse PCR falls back to DTS without losing or repeating
     * media time, and a loop or discontinuity re-anchors the timeline.
     */
    ngx_msec_t               pace_start_ms;
    uint64_t                 pace_ticks;
    int64_t                  pace_last;
    int64_t                  pcr_anchor;
    int64_t                  dts_anchor;
    int64_t                  chunk_dts_first;
    int64_t                  chunk_dts_last;
    ngx_uint_t               pace_started;
    ngx_uint_t               pace_mode;
    ngx_uint_t               pcr_seen;
    ngx_uint_t               dts_seen;
    ngx_uint_t               dts_backward_chunks;
    ngx_uint_t               chunk_dts_seen;

    /* the runtime tick advances every open file source */
    struct ngx_media_file_source_s  *next;
} ngx_media_file_source_t;

/*
 * Opens path and attaches it to stream as a source with the given identity.
 * The source is registered immediately, so it appears in the control API and
 * in health before any media arrives, which is what makes a file slate a
 * normal source rather than a special case.
 *
 * log is kept by the source and used by every read it performs, so it has to
 * outlive the request: pass the worker's log, never a connection's.
 * The reader thread only touches the descriptor and its bounded chunk queue;
 * demux, pacing, health and publication all stay on the owning worker.
 */
ngx_media_file_source_t *ngx_media_file_open(ngx_media_stream_t *stream,
    const ngx_str_t *id, const ngx_str_t *path, ngx_uint_t mode,
    ngx_log_t *log);

/*
 * Advances one source by at most one bounded chunk (or loop/EOF/error event),
 * demuxing and publishing it when the PCR pacing clock allows.  Returns NGX_OK
 * while there is more to read (including when the next chunk is not due yet),
 * NGX_DONE when the file is finished (in ONCE mode) and NGX_ERROR when it
 * could not be read.
 */
ngx_int_t ngx_media_file_advance(ngx_media_file_source_t *source,
    ngx_log_t *log);

/* As ngx_media_file_advance(), with the pacing tick supplied explicitly. */
ngx_int_t ngx_media_file_advance_at(ngx_media_file_source_t *source,
    ngx_log_t *log, ngx_msec_t now);

/* Consumes the reader pointer, joins its reader and releases its source. */
void ngx_media_file_close(ngx_media_file_source_t *source);

/*
 * Closes every file reader reading this stream: stops and joins each reader,
 * unlinks it, releases its descriptor and removes its source, which is what
 * has to happen before the stream's memory goes away.
 */
void ngx_media_file_close_stream(ngx_media_stream_t *stream);

/*
 * Advances every open file source, bounded in chunks and events per tick.
 * Called from the runtime tick: pacing is the tick, never a sleep, so a slow
 * or large file cannot stall a worker.
 *
 * A source removed through the control API is found here, because this is
 * where the reader runs: it is taken off the registry and closed, so a delete
 * stops the file instead of leaving it advanced by every later tick.
 */
void ngx_media_file_advance_all(ngx_log_t *log);

/* Stops and joins every live file reader; called at runtime shutdown. */
void ngx_media_file_stop_all(void);

/* open file sources, for diagnostics */
ngx_uint_t ngx_media_file_count(void);

#endif /* NGX_MEDIA_FILE_H */
