/*
 * The MPEG-TS file source: the reader thread fills a bounded chunk queue and
 * the runtime tick demuxes, paces by PCR/DTS and publishes through the source
 * gate.
 *
 * The suite scripts the tick clock explicitly so pacing, loop boundaries,
 * discontinuities and PCR wraparound are deterministic rather than timing
 * dependent, while still waiting for the real reader thread to hand over a
 * chunk.  It also exercises the open error paths and removal/shutdown drains.
 */

#define _DEFAULT_SOURCE 1

#include "ngx_media_test.h"

#include "ngx_media_file.h"
#include "ngx_media_stream.h"
#include "ngx_media_ts_mux.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define ROOT_DIR   ".build/file"
#define TICK_MS    100
#define PCR_MOD    ((int64_t) 1 << 33)

#define S(lit) (&(ngx_str_t) { .len = sizeof(lit) - 1, \
                               .data = (u_char *) (lit) })

void
ngx_media_runtime_iso_source(ngx_media_stream_t *stream,
    ngx_media_source_t *source, const ngx_media_frame_t *frame)
{
    (void) stream;
    (void) source;
    (void) frame;
}

/*
 * One read failure is enough to prove the reader turns a syscall error into
 * the worker's NGX_ERROR path; the flag is only set around that case.
 */
static ngx_atomic_t  test_fail_read;
static ngx_atomic_t  test_intr_read;

ssize_t __real_read(int fd, void *buf, size_t count);

ssize_t
__wrap_read(int fd, void *buf, size_t count)
{
    if (ngx_atomic_fetch_add(&test_fail_read, 0)) {
        errno = EIO;
        return -1;
    }

    if (ngx_atomic_fetch_add(&test_intr_read, 0) > 0) {
        (void) ngx_atomic_fetch_add(&test_intr_read, -1);
        errno = EINTR;
        return -1;
    }

    return __real_read(fd, buf, count);
}

static void
sleep_ms(unsigned ms)
{
    (void) nanosleep(&(struct timespec) { 0, (long) ms * 1000000L }, NULL);
}

static ngx_str_t
path_str(const char *s)
{
    ngx_str_t  v;

    v.data = (u_char *) s;
    v.len = strlen(s);

    return v;
}

static void
make_video_frame(ngx_media_frame_t *frame, int64_t dts, unsigned keyframe,
    size_t payload_len)
{
    static const u_char  key_au[] = {
        0x00, 0x00, 0x00, 0x01, 0x09, 0xF0,
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1E,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xCE, 0x38, 0x80,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x21
    };
    static const u_char  p_au[] = {
        0x00, 0x00, 0x00, 0x01, 0x09, 0xF0,
        0x00, 0x00, 0x00, 0x01, 0x41, 0x9A, 0x22
    };
    ngx_media_buf_t  *payload;
    u_char           *p;
    const u_char     *au;
    size_t            au_len;

    ngx_media_frame_init(frame);

    payload = ngx_media_buf_alloc(payload_len);
    TEST_ASSERT_NOT_NULL(payload);
    if (payload == NULL) {
        return;
    }

    p = ngx_media_buf_data(payload);
    if (keyframe) {
        au = key_au;
        au_len = sizeof(key_au);
    } else {
        au = p_au;
        au_len = sizeof(p_au);
    }

    if (au_len > payload_len) {
        au_len = payload_len;
    }

    ngx_memcpy(p, au, au_len);
    if (payload_len > au_len) {
        memset(p + au_len, 0x55, payload_len - au_len);
    }

    (void) ngx_media_buf_freeze(payload, payload_len);

    frame->media_type = NGX_MEDIA_TYPE_VIDEO;
    frame->codec = NGX_MEDIA_CODEC_H264;
    frame->payload_format = NGX_MEDIA_PAYLOAD_ANNEXB;
    frame->pts = dts;
    frame->dts = dts;
    frame->keyframe = keyframe ? 1 : 0;
    frame->payload = payload;
}

static size_t
build_adts(u_char *out, size_t payload_len)
{
    size_t  frame_len = 7 + payload_len;

    out[0] = 0xFF;
    out[1] = 0xF1;
    out[2] = (u_char) ((1 << 6) | (3 << 2) | ((2 >> 2) & 0x01));
    out[3] = (u_char) (((2 & 0x03) << 6) | ((frame_len >> 11) & 0x03));
    out[4] = (u_char) ((frame_len >> 3) & 0xFF);
    out[5] = (u_char) (((frame_len & 0x07) << 5) | 0x1F);
    out[6] = 0xFC;
    memset(out + 7, 0xAA, payload_len);

    return frame_len;
}

static void
make_audio_frame(ngx_media_frame_t *frame, int64_t dts)
{
    ngx_media_buf_t  *payload;
    u_char           *p;
    size_t            len;

    ngx_media_frame_init(frame);

    payload = ngx_media_buf_alloc(64);
    TEST_ASSERT_NOT_NULL(payload);
    if (payload == NULL) {
        return;
    }

    p = ngx_media_buf_data(payload);
    len = build_adts(p, 10);
    (void) ngx_media_buf_freeze(payload, len);

    frame->media_type = NGX_MEDIA_TYPE_AUDIO;
    frame->codec = NGX_MEDIA_CODEC_AAC;
    frame->payload_format = NGX_MEDIA_PAYLOAD_ADTS;
    frame->pts = dts;
    frame->dts = dts;
    frame->keyframe = 1;
    frame->payload = payload;
}

/*
 * Writes a video-only MPEG-TS file with up to pcr_frames leading PCRs.
 * jump_at inserts jump_ticks from that frame until jump_end (or the end
 * when jump_end is zero), which is how the fixture lays down a
 * discontinuity or a bounded interleaved dip without a second writer.
 */
static int
write_fixture_ex(const char *path, int64_t first_dts, int64_t step,
    unsigned frames, size_t payload_len, unsigned pcr_frames,
    unsigned jump_at, unsigned jump_end, int64_t jump_ticks)
{
    ngx_media_ts_mux_t     mux;
    ngx_media_ts_burst_t   burst;
    ngx_media_trackset_t   tracks;
    ngx_media_track_t      track;
    ngx_media_frame_t      frame;
    FILE                  *fp;
    unsigned               i;
    int64_t                dts;

    ngx_memzero(&mux, sizeof(mux));
    ngx_memzero(&tracks, sizeof(tracks));

    if (ngx_media_ts_mux_init(&mux, NULL, NULL) != NGX_OK
        || ngx_media_trackset_init(&tracks, 1, NULL) != NGX_OK)
    {
        return -1;
    }

    ngx_memzero(&track, sizeof(track));
    track.media_type = NGX_MEDIA_TYPE_VIDEO;
    track.codec = NGX_MEDIA_CODEC_H264;
    track.payload_format = NGX_MEDIA_PAYLOAD_ANNEXB;
    (void) ngx_media_trackset_add(&tracks, &track);

    if (ngx_media_ts_mux_set_tracks(&mux, &tracks) != NGX_OK
        || ngx_media_ts_mux_burst_init(&mux, &burst, 512 * 1024) != NGX_OK)
    {
        ngx_media_trackset_destroy(&tracks);
        return -1;
    }

    for (i = 0; i < frames; i++) {
        dts = first_dts + (int64_t) i * step;

        if (jump_at != 0 && i >= jump_at
            && (jump_end == 0 || i < jump_end))
        {
            dts += jump_ticks;
        }

        make_video_frame(&frame, dts, (i % 25) == 0, payload_len);

        if (ngx_media_ts_mux_write_frame(&mux, &burst, &frame,
                                         (i < pcr_frames) ? 1u : 0u) != NGX_OK)
        {
            ngx_media_frame_release(&frame);
            ngx_media_ts_mux_burst_destroy(&burst);
            ngx_media_trackset_destroy(&tracks);
            return -1;
        }

        ngx_media_frame_release(&frame);
    }

    if (ngx_media_ts_mux_burst_end(&mux, &burst) != NGX_OK) {
        ngx_media_ts_mux_burst_destroy(&burst);
        ngx_media_trackset_destroy(&tracks);
        return -1;
    }

    fp = fopen(path, "wb");
    if (fp == NULL) {
        ngx_media_ts_mux_burst_destroy(&burst);
        ngx_media_trackset_destroy(&tracks);
        return -1;
    }

    if (fwrite(ngx_media_buf_data(burst.backing), 1,
               ngx_media_ts_burst_size(&burst), fp)
        != ngx_media_ts_burst_size(&burst))
    {
        fclose(fp);
        ngx_media_ts_mux_burst_destroy(&burst);
        ngx_media_trackset_destroy(&tracks);
        return -1;
    }

    fclose(fp);
    ngx_media_ts_mux_burst_destroy(&burst);
    ngx_media_trackset_destroy(&tracks);
    ngx_media_ts_mux_destroy(&mux);

    return 0;
}

static int
write_fixture(const char *path, int64_t first_dts, int64_t step,
    unsigned frames, size_t payload_len, unsigned with_pcr,
    unsigned jump_at, int64_t jump_ticks)
{
    return write_fixture_ex(path, first_dts, step, frames, payload_len,
                            with_pcr ? frames : 0, jump_at, 0, jump_ticks);
}

static int
write_av_fixture(const char *path, unsigned pairs, size_t payload_len)
{
    ngx_media_ts_mux_t     mux;
    ngx_media_ts_burst_t   burst;
    ngx_media_trackset_t   tracks;
    ngx_media_track_t      track;
    ngx_media_frame_t      video, audio;
    FILE                  *fp;
    unsigned               i;
    int64_t                video_dts = 900000;
    int64_t                audio_dts = 860000;

    ngx_memzero(&mux, sizeof(mux));
    ngx_memzero(&tracks, sizeof(tracks));

    if (ngx_media_ts_mux_init(&mux, NULL, NULL) != NGX_OK
        || ngx_media_trackset_init(&tracks, 2, NULL) != NGX_OK)
    {
        return -1;
    }

    ngx_memzero(&track, sizeof(track));
    track.media_type = NGX_MEDIA_TYPE_VIDEO;
    track.codec = NGX_MEDIA_CODEC_H264;
    track.payload_format = NGX_MEDIA_PAYLOAD_ANNEXB;
    (void) ngx_media_trackset_add(&tracks, &track);

    ngx_memzero(&track, sizeof(track));
    track.media_type = NGX_MEDIA_TYPE_AUDIO;
    track.codec = NGX_MEDIA_CODEC_AAC;
    track.payload_format = NGX_MEDIA_PAYLOAD_ADTS;
    track.sample_rate = 48000;
    track.channels = 2;
    (void) ngx_media_trackset_add(&tracks, &track);

    if (ngx_media_ts_mux_set_tracks(&mux, &tracks) != NGX_OK
        || ngx_media_ts_mux_burst_init(&mux, &burst, 512 * 1024) != NGX_OK)
    {
        ngx_media_trackset_destroy(&tracks);
        return -1;
    }

    for (i = 0; i < pairs; i++) {
        make_video_frame(&video, video_dts + (int64_t) i * 3600,
                         (i % 25) == 0, payload_len);
        if (ngx_media_ts_mux_write_frame(&mux, &burst, &video, 0) != NGX_OK) {
            ngx_media_frame_release(&video);
            ngx_media_ts_mux_burst_destroy(&burst);
            ngx_media_trackset_destroy(&tracks);
            return -1;
        }
        ngx_media_frame_release(&video);

        make_audio_frame(&audio, audio_dts);
        if (ngx_media_ts_mux_write_frame(&mux, &burst, &audio, 0) != NGX_OK) {
            ngx_media_frame_release(&audio);
            ngx_media_ts_mux_burst_destroy(&burst);
            ngx_media_trackset_destroy(&tracks);
            return -1;
        }
        ngx_media_frame_release(&audio);
    }

    if (ngx_media_ts_mux_burst_end(&mux, &burst) != NGX_OK) {
        ngx_media_ts_mux_burst_destroy(&burst);
        ngx_media_trackset_destroy(&tracks);
        return -1;
    }

    fp = fopen(path, "wb");
    if (fp == NULL) {
        ngx_media_ts_mux_burst_destroy(&burst);
        ngx_media_trackset_destroy(&tracks);
        return -1;
    }

    if (fwrite(ngx_media_buf_data(burst.backing), 1,
               ngx_media_ts_burst_size(&burst), fp)
        != ngx_media_ts_burst_size(&burst))
    {
        fclose(fp);
        ngx_media_ts_mux_burst_destroy(&burst);
        ngx_media_trackset_destroy(&tracks);
        return -1;
    }

    fclose(fp);
    ngx_media_ts_mux_burst_destroy(&burst);
    ngx_media_trackset_destroy(&tracks);
    ngx_media_ts_mux_destroy(&mux);

    return 0;
}

static void
init_stream(ngx_media_stream_t *stream, ngx_pool_t *pool,
    const char *name)
{
    ngx_media_feed_conf_t  feed_conf;
    ngx_str_t              stream_name = path_str(name);

    feed_conf.max_units = 1024;
    feed_conf.max_bytes = 32 * 1024 * 1024;
    feed_conf.max_age = 0;

    TEST_ASSERT_EQ_INT(ngx_media_stream_init(stream, pool, NULL,
                                             S("live"), &stream_name,
                                             &feed_conf), NGX_OK);
}

/* waits for the reader thread to make one chunk available at a fixed tick */
static ngx_uint_t
pump_chunk(ngx_media_file_source_t *source, ngx_msec_t now,
    uint64_t want_bytes, unsigned tries)
{
    unsigned  i;

    for (i = 0; i < tries; i++) {
        if (source->bytes_read >= want_bytes || source->finished) {
            return 1;
        }

        (void) ngx_media_file_advance_at(source, NULL, now);

        if (source->bytes_read >= want_bytes || source->finished) {
            return 1;
        }

        sleep_ms(1);
    }

    return source->bytes_read >= want_bytes || source->finished;
}

static ngx_msec_t
pace_wait_ms(ngx_media_file_source_t *source)
{
    return (ngx_msec_t) ((source->pace_ticks + 89) / 90);
}

/* the tick must not consume a chunk while the PCR clock says it is early */
static ngx_uint_t
stays_paced(ngx_media_file_source_t *source, ngx_msec_t now,
    uint64_t bytes, unsigned tries)
{
    unsigned  i;

    for (i = 0; i < tries; i++) {
        (void) ngx_media_file_advance_at(source, NULL, now);
        if (source->bytes_read != bytes || source->finished) {
            return 0;
        }
        sleep_ms(1);
    }

    return 1;
}

/* drives fake 100 ms ticks until an ONCE source finishes */
static ngx_msec_t
drive_finish(ngx_media_file_source_t *source, ngx_msec_t start,
    ngx_msec_t max_ticks)
{
    ngx_msec_t  tick;
    ngx_msec_t  now;
    unsigned    retry;
    uint64_t    before;
    ngx_int_t   rc;

    for (tick = 0; tick < max_ticks; tick++) {
        now = start + tick * TICK_MS;

        for (retry = 0; retry < 4; retry++) {
            before = source->bytes_read;
            rc = ngx_media_file_advance_at(source, NULL, now);

            if (source->finished || rc == NGX_DONE) {
                return tick + 1;
            }

            if (rc == NGX_ERROR || source->bytes_read != before) {
                break;
            }

            sleep_ms(1);
        }
    }

    return max_ticks;
}

static void
test_open_errors(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_str_t                 missing = path_str(ROOT_DIR "/missing.ts");
    ngx_str_t                 directory = path_str(ROOT_DIR);
    ngx_str_t                 fifo = path_str(ROOT_DIR "/blocker.fifo");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    ngx_uint_t                models;

    TEST_CASE("a missing file, a directory and a FIFO are refused");

    init_stream(&stream, pool, "open-errors");
    models = ngx_media_model_count(NGX_MEDIA_MODEL_SOURCE);

    (void) unlink(ROOT_DIR "/blocker.fifo");
    TEST_ASSERT_EQ_INT(mkfifo(ROOT_DIR "/blocker.fifo", 0600), 0);

    TEST_ASSERT_NULL(ngx_media_file_open(&stream, &id, &missing,
                                         NGX_MEDIA_FILE_ONCE, NULL));
    TEST_ASSERT_NULL(ngx_media_file_open(&stream, &id, &directory,
                                         NGX_MEDIA_FILE_ONCE, NULL));
    TEST_ASSERT_NULL(ngx_media_file_open(&stream, &id, &fifo,
                                         NGX_MEDIA_FILE_ONCE, NULL));
    TEST_ASSERT_EQ_U64(ngx_media_file_count(), 0);
    TEST_ASSERT_EQ_U64(ngx_media_model_count(NGX_MEDIA_MODEL_SOURCE), models);
    TEST_ASSERT_NULL(ngx_media_stream_source_find(&stream, &id));

    (void) unlink(ROOT_DIR "/blocker.fifo");

    /* an allocation failure during open leaves nothing behind either */
    ngx_media_test_fail_alloc = 1;
    source = ngx_media_file_open(&stream, &id, &missing,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    ngx_media_test_fail_alloc = 0;
    TEST_ASSERT_NULL(source);
    TEST_ASSERT_EQ_U64(ngx_media_file_count(), 0);

    ngx_media_file_close(NULL);
    ngx_media_file_close_stream(NULL);
    ngx_media_file_close_stream(&stream);
    TEST_ASSERT_EQ_INT(ngx_media_file_advance_at(NULL, NULL, 1000),
                       NGX_ERROR);

    ngx_media_stream_destroy(&stream);
}

static void
test_async_read_and_eof(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_media_source_t       *entry;
    ngx_media_file_source_t  *opened;
    ngx_str_t                 file = path_str(ROOT_DIR "/once.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    ngx_msec_t                ticks;
    ngx_int_t                 rc;
    struct stat               st;

    TEST_CASE("the reader thread feeds the tick and EOF flushes once");

    TEST_ASSERT_EQ_INT(write_fixture(ROOT_DIR "/once.ts", 900000, 3600,
                                     24, 1000, 1, 0, 0), 0);

    init_stream(&stream, pool, "once");
    opened = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(opened);
    source = opened;

    entry = ngx_media_stream_source_find(&stream, &id);
    TEST_ASSERT_NOT_NULL(entry);
    TEST_ASSERT_EQ_INT(ngx_media_stream_promote(&stream, entry), NGX_OK);

    TEST_ASSERT_EQ_U64(ngx_media_file_count(), 1);

    ticks = drive_finish(source, 1000, 20);
    TEST_ASSERT(source->finished);
    TEST_ASSERT_EQ_INT(stat(ROOT_DIR "/once.ts", &st), 0);
    TEST_ASSERT_EQ_U64(source->bytes_read, (uint64_t) st.st_size);
    TEST_ASSERT(source->frames > 0);
    TEST_ASSERT(stream.program_frames > 0);
    TEST_ASSERT(ticks <= 20);

    rc = ngx_media_file_advance_at(source, NULL, 5000);
    TEST_ASSERT_EQ_INT(rc, NGX_DONE);

    ngx_media_file_close_stream(&stream);
    TEST_ASSERT_EQ_U64(ngx_media_file_count(), 0);
    TEST_ASSERT_NULL(ngx_media_stream_source_find(&stream, &id));
    ngx_media_stream_destroy(&stream);
}

static void
test_pcr_pacing(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_media_source_t       *entry;
    ngx_str_t                 file = path_str(ROOT_DIR "/pace.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    uint64_t                  b1, b2, b3;
    ngx_msec_t                wait_ms, wait2, probe, probe2, due, due2;

    TEST_CASE("chunks are paced by the demuxed PCR timeline");

    TEST_ASSERT_EQ_INT(write_fixture(ROOT_DIR "/pace.ts", 900000, 3600,
                                     180, 1000, 1, 0, 0), 0);

    init_stream(&stream, pool, "pace");
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);
    entry = ngx_media_stream_source_find(&stream, &id);
    TEST_ASSERT_NOT_NULL(entry);
    TEST_ASSERT_EQ_INT(ngx_media_stream_promote(&stream, entry), NGX_OK);

    TEST_ASSERT(pump_chunk(source, 1000, 1, 1000));
    b1 = source->bytes_read;
    TEST_ASSERT(b1 > 0);
    TEST_ASSERT(source->frames > 0);
    TEST_ASSERT_EQ_U64(source->pace_mode, 1);   /* PCR */
    TEST_ASSERT(source->pace_ticks > 0);

    wait_ms = pace_wait_ms(source);
    TEST_ASSERT(wait_ms > TICK_MS * 2);

    /* the same tick, and a tick before the PCR timeline is due, wait */
    TEST_ASSERT(stays_paced(source, 1000, b1, 30));
    probe = 1000 + wait_ms - TICK_MS;
    TEST_ASSERT(stays_paced(source, probe, b1, 30));

    /* the due tick publishes one chunk and advances the PCR timeline */
    due = 1000 + wait_ms + TICK_MS;
    TEST_ASSERT(pump_chunk(source, due, b1 + 1, 1000));
    b2 = source->bytes_read;
    TEST_ASSERT(b2 > b1);

    wait2 = pace_wait_ms(source);
    TEST_ASSERT(wait2 > wait_ms);

    probe2 = 1000 + wait2 - TICK_MS;
    TEST_ASSERT(stays_paced(source, probe2, b2, 30));

    due2 = 1000 + wait2 + TICK_MS;
    TEST_ASSERT(pump_chunk(source, due2, b2 + 1, 1000));
    b3 = source->bytes_read;
    TEST_ASSERT(b3 > b2);

    /* the rest still finishes in bounded PCR time, not wall time */
    TEST_ASSERT(drive_finish(source, due2 + TICK_MS, 150) < 150);
    TEST_ASSERT(source->finished);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

static void
test_sparse_pcr_falls_back_to_dts(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_str_t                 file = path_str(ROOT_DIR "/pcr-first.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    uint64_t                  b1, old_ticks;
    ngx_msec_t                wait_ms, probe, due;

    TEST_CASE("a PCR that stops after the first chunk falls back to DTS");

    TEST_ASSERT_EQ_INT(write_fixture_ex(ROOT_DIR "/pcr-first.ts", 900000,
                                        3600, 180, 1000, 1, 0, 0, 0), 0);

    init_stream(&stream, pool, "pcr-first");
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);

    TEST_ASSERT(pump_chunk(source, 1000, 1, 1000));
    b1 = source->bytes_read;
    TEST_ASSERT(b1 > 0);
    TEST_ASSERT_EQ_U64(source->pace_mode, 1);   /* PCR */
    old_ticks = source->pace_ticks;
    TEST_ASSERT(old_ticks > 0);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, 1000);

    wait_ms = pace_wait_ms(source);
    TEST_ASSERT(wait_ms > TICK_MS * 2);
    probe = 1000 + wait_ms - TICK_MS;
    TEST_ASSERT(stays_paced(source, probe, b1, 30));

    due = 1000 + wait_ms + TICK_MS;
    TEST_ASSERT(pump_chunk(source, due, b1 + 1, 1000));
    TEST_ASSERT(source->bytes_read > b1);
    TEST_ASSERT_EQ_U64(source->pace_mode, 2);   /* DTS fallback */
    TEST_ASSERT_EQ_U64(source->pace_start_ms, 1000);
    TEST_ASSERT(source->pace_ticks > old_ticks);

    TEST_ASSERT(drive_finish(source, due + TICK_MS, 150) < 150);
    TEST_ASSERT(source->finished);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

static void
test_interleaved_av_dts_pacing(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_media_source_t       *entry;
    ngx_str_t                 file = path_str(ROOT_DIR "/av.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    uint64_t                  b1, old_ticks;
    ngx_msec_t                wait_ms, due;

    TEST_CASE("interleaved audio/video max DTS paces without resets");

    TEST_ASSERT_EQ_INT(write_av_fixture(ROOT_DIR "/av.ts", 120, 1000), 0);

    init_stream(&stream, pool, "av");
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);
    entry = ngx_media_stream_source_find(&stream, &id);
    TEST_ASSERT_NOT_NULL(entry);
    TEST_ASSERT_EQ_INT(ngx_media_stream_promote(&stream, entry), NGX_OK);

    TEST_ASSERT(pump_chunk(source, 1000, 1, 1000));
    b1 = source->bytes_read;
    TEST_ASSERT(b1 > 0);
    TEST_ASSERT_EQ_U64(source->demux.stats.has_pcr, 0);
    TEST_ASSERT_EQ_U64(source->pace_mode, 2);   /* DTS */
    old_ticks = source->pace_ticks;
    TEST_ASSERT(old_ticks > 0);
    TEST_ASSERT(source->chunk_dts_last >= 900000);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, 1000);

    wait_ms = pace_wait_ms(source);
    due = 1000 + wait_ms + TICK_MS;
    TEST_ASSERT(pump_chunk(source, due, b1 + 1, 1000));
    TEST_ASSERT(source->bytes_read > b1);
    TEST_ASSERT_EQ_U64(source->pace_mode, 2);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, 1000);
    TEST_ASSERT(source->pace_ticks > old_ticks);

    TEST_ASSERT(drive_finish(source, due + TICK_MS, 150) < 150);
    TEST_ASSERT(source->finished);
    TEST_ASSERT(stream.program_frames > 0);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

static void
test_dts_sustained_backward_reset(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_str_t                 file = path_str(ROOT_DIR "/reset-small.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    uint64_t                  b1, b2, old_ticks, first_ticks;
    ngx_msec_t                due1, c3_now, c4_now;

    TEST_CASE("a sustained backward DTS reset re-anchors pacing");

    TEST_ASSERT_EQ_INT(write_fixture_ex(ROOT_DIR "/reset-small.ts",
                                        900000, 3600, 240, 1000, 0,
                                        57, 0, -605200), 0);

    init_stream(&stream, pool, "reset-small");
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);

    TEST_ASSERT(pump_chunk(source, 1000, 1, 1000));
    b1 = source->bytes_read;
    old_ticks = source->pace_ticks;
    TEST_ASSERT_EQ_U64(source->pace_mode, 2);
    TEST_ASSERT(old_ticks > 0);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, 1000);

    due1 = 1000 + pace_wait_ms(source) + TICK_MS;
    TEST_ASSERT(pump_chunk(source, due1, b1 + 1, 1000));
    b2 = source->bytes_read;
    first_ticks = source->pace_ticks;
    TEST_ASSERT(b2 > b1);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, 1000);
    TEST_ASSERT(first_ticks > old_ticks);

    c3_now = 1000 + pace_wait_ms(source) + TICK_MS;
    TEST_ASSERT(pump_chunk(source, c3_now, b2 + 1, 1000));
    TEST_ASSERT(source->bytes_read > b2);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, c3_now);
    TEST_ASSERT_EQ_U64(source->pace_ticks, 0);

    c4_now = c3_now + TICK_MS;
    TEST_ASSERT(pump_chunk(source, c4_now, source->bytes_read + 1, 1000));
    TEST_ASSERT_EQ_U64(source->pace_start_ms, c3_now);
    TEST_ASSERT(source->pace_ticks > 0);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

static void
test_dts_isolated_backward_dip(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_str_t                 file = path_str(ROOT_DIR "/dip.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    uint64_t                  b1, old_ticks, dip_ticks, due_ticks;
    ngx_msec_t                due1, probe, due2;

    TEST_CASE("one interleaved DTS dip pays its span without resetting");

    TEST_ASSERT_EQ_INT(write_fixture_ex(ROOT_DIR "/dip.ts", 900000, 3600,
                                        180, 1000, 0, 57, 115, -250000), 0);

    init_stream(&stream, pool, "dip");
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);

    TEST_ASSERT(pump_chunk(source, 1000, 1, 1000));
    b1 = source->bytes_read;
    old_ticks = source->pace_ticks;
    TEST_ASSERT_EQ_U64(source->pace_mode, 2);
    TEST_ASSERT(old_ticks > 0);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, 1000);

    due1 = 1000 + pace_wait_ms(source) + TICK_MS;
    TEST_ASSERT(pump_chunk(source, due1, b1 + 1, 1000));
    dip_ticks = source->pace_ticks;
    TEST_ASSERT(dip_ticks > old_ticks);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, 1000);
    TEST_ASSERT_EQ_U64(source->dts_backward_chunks, 1);

    due_ticks = 1000 + pace_wait_ms(source) + TICK_MS;
    probe = due_ticks - 2 * TICK_MS;
    TEST_ASSERT(stays_paced(source, probe, source->bytes_read, 30));

    due2 = due_ticks;
    TEST_ASSERT(pump_chunk(source, due2, source->bytes_read + 1, 1000));
    TEST_ASSERT(source->pace_ticks > dip_ticks);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, 1000);
    TEST_ASSERT_EQ_U64(source->pace_mode, 2);
    TEST_ASSERT_EQ_U64(source->dts_backward_chunks, 0);

    TEST_ASSERT(drive_finish(source, due2 + TICK_MS, 150) < 150);
    TEST_ASSERT(source->finished);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

static void
test_dts_large_backward_reset(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_str_t                 file = path_str(ROOT_DIR "/reset-large.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    uint64_t                  b1, b2, old_ticks;
    ngx_msec_t                due1, c3_now;

    TEST_CASE("a backward DTS reset over 10 seconds re-anchors at once");

    TEST_ASSERT_EQ_INT(write_fixture_ex(ROOT_DIR "/reset-large.ts",
                                        3000000, 3600, 180, 1000, 0,
                                        57, 0, -3205200), 0);

    init_stream(&stream, pool, "reset-large");
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);

    TEST_ASSERT(pump_chunk(source, 1000, 1, 1000));
    b1 = source->bytes_read;
    old_ticks = source->pace_ticks;
    TEST_ASSERT_EQ_U64(source->pace_mode, 2);
    TEST_ASSERT(old_ticks > 0);

    due1 = 1000 + pace_wait_ms(source) + TICK_MS;
    TEST_ASSERT(pump_chunk(source, due1, b1 + 1, 1000));
    b2 = source->bytes_read;
    TEST_ASSERT(b2 > b1);
    TEST_ASSERT_EQ_U64(source->pace_start_ms, due1);
    TEST_ASSERT_EQ_U64(source->pace_ticks, 0);

    c3_now = due1 + TICK_MS;
    TEST_ASSERT(pump_chunk(source, c3_now, b2 + 1, 1000));
    TEST_ASSERT_EQ_U64(source->pace_start_ms, due1);
    TEST_ASSERT(source->pace_ticks > 0);

    TEST_ASSERT(drive_finish(source, c3_now + TICK_MS, 150) < 150);
    TEST_ASSERT(source->finished);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

static void
test_loop_mode(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_media_source_t       *entry;
    ngx_str_t                 file = path_str(ROOT_DIR "/loop.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    struct stat               st;
    uint64_t                  want;
    ngx_msec_t                now, i;
    uint64_t                  before;

    TEST_CASE("loop mode seeks back and keeps publishing");

    TEST_ASSERT_EQ_INT(write_fixture(ROOT_DIR "/loop.ts", 900000, 3600,
                                     12, 1000, 1, 0, 0), 0);
    TEST_ASSERT_EQ_INT(stat(ROOT_DIR "/loop.ts", &st), 0);
    TEST_ASSERT(st.st_size > 0 && st.st_size < 65536);

    init_stream(&stream, pool, "loop");
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_LOOP, NULL);
    TEST_ASSERT_NOT_NULL(source);
    entry = ngx_media_stream_source_find(&stream, &id);
    TEST_ASSERT_NOT_NULL(entry);
    TEST_ASSERT_EQ_INT(ngx_media_stream_promote(&stream, entry), NGX_OK);

    want = (uint64_t) st.st_size * 2 + 1;

    for (now = 1000, i = 0; i < 300 && source->bytes_read < want; i++) {
        before = source->bytes_read;
        (void) ngx_media_file_advance_at(source, NULL, now);
        if (source->bytes_read == before) {
            sleep_ms(1);
        }
        now += TICK_MS;
    }

    TEST_ASSERT(source->bytes_read >= want);
    TEST_ASSERT(!source->finished);
    TEST_ASSERT(source->frames >= 24);
    TEST_ASSERT(stream.program_frames > 0);

    ngx_media_file_close_stream(&stream);
    TEST_ASSERT_EQ_U64(ngx_media_file_count(), 0);
    ngx_media_stream_destroy(&stream);
}

static void
test_discontinuity_and_wrap(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_str_t                 disc = path_str(ROOT_DIR "/disc.ts");
    ngx_str_t                 wrap = path_str(ROOT_DIR "/wrap.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    uint64_t                  b1, b2;

    TEST_CASE("a PCR discontinuity re-anchors instead of stalling");

    TEST_ASSERT_EQ_INT(write_fixture(ROOT_DIR "/disc.ts", 900000, 3600,
                                     180, 1000, 1, 120, 40 * 90000), 0);

    init_stream(&stream, pool, "disc");
    source = ngx_media_file_open(&stream, &id, &disc,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);

    TEST_ASSERT(drive_finish(source, 1000, 150) < 150);
    TEST_ASSERT(source->finished);
    TEST_ASSERT(source->frames > 0);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);

    TEST_CASE("a 33-bit PCR wrap is a small forward step");

    TEST_ASSERT_EQ_INT(write_fixture(ROOT_DIR "/wrap.ts",
                                     PCR_MOD - 100 * 3600, 3600,
                                     180, 1000, 1, 0, 0), 0);

    init_stream(&stream, pool, "wrap");
    source = ngx_media_file_open(&stream, &id, &wrap,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);

    TEST_ASSERT(pump_chunk(source, 1000, 1, 1000));
    b1 = source->bytes_read;
    TEST_ASSERT(b1 > 0);
    TEST_ASSERT(source->pace_ticks > 0);

    {
        ngx_msec_t  due = 1000 + pace_wait_ms(source) + TICK_MS;

        TEST_ASSERT(pump_chunk(source, due, b1 + 1, 1000));
        b2 = source->bytes_read;
        TEST_ASSERT(b2 > b1);

        /* the second chunk crossed the wrap and still advanced the timeline */
        TEST_ASSERT(source->pace_last >= 0 && source->pace_last < 900000);
        TEST_ASSERT(source->pace_ticks > 0);
        TEST_ASSERT(source->pace_ticks < (uint64_t) 10 * 90000);

        TEST_ASSERT(drive_finish(source, due + TICK_MS, 150) < 150);
    }
    TEST_ASSERT(source->finished);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

static void
test_pcr_absence(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_str_t                 file = path_str(ROOT_DIR "/nopcr.ts");
    ngx_str_t                 junk = path_str(ROOT_DIR "/junk.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    uint64_t                  b1;
    ngx_msec_t                due;
    FILE                     *fp;

    TEST_CASE("without PCR the frame DTS paces, and junk still reaches EOF");

    TEST_ASSERT_EQ_INT(write_fixture(ROOT_DIR "/nopcr.ts", 900000, 3600,
                                     180, 1000, 0, 0, 0), 0);

    init_stream(&stream, pool, "nopcr");
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);
    TEST_ASSERT_EQ_U64(source->demux.stats.has_pcr, 0);

    TEST_ASSERT(pump_chunk(source, 1000, 1, 1000));
    b1 = source->bytes_read;
    TEST_ASSERT(b1 > 0);
    TEST_ASSERT(source->pace_mode == 2);        /* DTS fallback */
    TEST_ASSERT(source->pace_ticks > 0);

    due = 1000 + pace_wait_ms(source) + TICK_MS;
    TEST_ASSERT(pump_chunk(source, due, b1 + 1, 1000));
    TEST_ASSERT(source->bytes_read > b1);
    TEST_ASSERT(source->pace_ticks > 0);

    TEST_ASSERT(drive_finish(source, due + TICK_MS, 150) < 150);
    TEST_ASSERT(source->finished);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);

    fp = fopen(ROOT_DIR "/junk.ts", "wb");
    TEST_ASSERT_NOT_NULL(fp);
    if (fp != NULL) {
        char  junk_bytes[256];
        memset(junk_bytes, 0x00, sizeof(junk_bytes));
        TEST_ASSERT_EQ_U64(fwrite(junk_bytes, 1, sizeof(junk_bytes), fp),
                           sizeof(junk_bytes));
        fclose(fp);
    }

    init_stream(&stream, pool, "junk");
    source = ngx_media_file_open(&stream, &id, &junk,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    TEST_ASSERT_NOT_NULL(source);

    TEST_ASSERT(drive_finish(source, 1000, 10) < 10);
    TEST_ASSERT(source->finished);
    TEST_ASSERT_EQ_U64(source->frames, 0);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

static void
test_read_error(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_str_t                 file = path_str(ROOT_DIR "/once.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    ngx_msec_t                now;
    unsigned                  i;
    ngx_int_t                 rc, saw_error;

    TEST_CASE("a read failure is reported and finishes without leaking");

    init_stream(&stream, pool, "read-error");

    ngx_atomic_fetch_add(&test_fail_read, 1);
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    if (source == NULL) {
        ngx_atomic_fetch_add(&test_fail_read, -1);
        TEST_ASSERT_NOT_NULL(source);
        ngx_media_stream_destroy(&stream);
        return;
    }

    saw_error = 0;
    for (now = 1000, i = 0; i < 100 && !source->finished; i++) {
        rc = ngx_media_file_advance_at(source, NULL, now);
        if (rc == NGX_ERROR) {
            saw_error = 1;
        }
        now += TICK_MS;
        sleep_ms(1);
    }

    ngx_atomic_fetch_add(&test_fail_read, -1);

    TEST_ASSERT(source->finished);
    TEST_ASSERT(saw_error);
    TEST_ASSERT_EQ_U64(source->bytes_read, 0);
    TEST_ASSERT_EQ_INT(ngx_media_file_advance_at(source, NULL, now),
                       NGX_DONE);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);

    TEST_CASE("EINTR retries the read instead of ending the source");

    init_stream(&stream, pool, "intr");
    ngx_atomic_fetch_add(&test_intr_read, 1);
    source = ngx_media_file_open(&stream, &id, &file,
                                 NGX_MEDIA_FILE_ONCE, NULL);
    if (source == NULL) {
        __atomic_store_n(&test_intr_read, 0, __ATOMIC_SEQ_CST);
        TEST_ASSERT_NOT_NULL(source);
        ngx_media_stream_destroy(&stream);
        return;
    }

    TEST_ASSERT(pump_chunk(source, 1000, 1, 1000));
    TEST_ASSERT(source->bytes_read > 0);
    TEST_ASSERT(!source->finished);
    TEST_ASSERT_EQ_U64(ngx_atomic_fetch_add(&test_intr_read, 0), 0);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

static void
test_removal_and_shutdown(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *a, *b;
    ngx_media_source_t       *entry;
    ngx_str_t                 file = path_str(ROOT_DIR "/pace.ts");
    ngx_str_t                 id_a = { 1, (u_char *) "a" };
    ngx_str_t                 id_b = { 1, (u_char *) "b" };
    ngx_uint_t                i, cycle;
    size_t                    outstanding;

    TEST_CASE("source removal and stream delete close and join readers");

    init_stream(&stream, pool, "removal");
    a = ngx_media_file_open(&stream, &id_a, &file, NGX_MEDIA_FILE_ONCE,
                            NULL);
    b = ngx_media_file_open(&stream, &id_b, &file, NGX_MEDIA_FILE_ONCE,
                            NULL);
    TEST_ASSERT_NOT_NULL(a);
    TEST_ASSERT_NOT_NULL(b);
    TEST_ASSERT_EQ_U64(ngx_media_file_count(), 2);

    /* let both readers reach the queue, then remove one through the API */
    TEST_ASSERT(pump_chunk(a, 1000, 1, 1000));
    TEST_ASSERT(pump_chunk(b, 1000, 1, 1000));

    entry = ngx_media_stream_source_find(&stream, &id_a);
    TEST_ASSERT_NOT_NULL(entry);
    ngx_media_stream_source_remove(&stream, entry);

    ngx_media_file_advance_all(NULL);
    TEST_ASSERT_EQ_U64(ngx_media_file_count(), 1);
    TEST_ASSERT_NULL(ngx_media_stream_source_find(&stream, &id_a));
    TEST_ASSERT_NOT_NULL(ngx_media_stream_source_find(&stream, &id_b));

    ngx_media_file_close_stream(&stream);
    TEST_ASSERT_EQ_U64(ngx_media_file_count(), 0);
    TEST_ASSERT_NULL(ngx_media_stream_source_find(&stream, &id_b));
    ngx_media_file_close_stream(&stream);
    TEST_ASSERT_EQ_U64(ngx_media_file_count(), 0);

    /* shutdown drains every live reader and is safe to repeat */
    a = ngx_media_file_open(&stream, &id_a, &file, NGX_MEDIA_FILE_ONCE,
                            NULL);
    b = ngx_media_file_open(&stream, &id_b, &file, NGX_MEDIA_FILE_ONCE,
                            NULL);
    /* stream->running is still set; the sources are back */
    if (a == NULL || b == NULL) {
        TEST_FAIL("could not reopen file sources");
    } else {
        TEST_ASSERT_EQ_U64(ngx_media_file_count(), 2);
        ngx_media_file_stop_all();
        TEST_ASSERT_EQ_U64(ngx_media_file_count(), 0);
        ngx_media_file_stop_all();
        TEST_ASSERT_EQ_U64(ngx_media_file_count(), 0);
    }

    /* repeated open/close cycles return every allocation */
    outstanding = ngx_media_test_allocs - ngx_media_test_frees;
    for (cycle = 0; cycle < 8; cycle++) {
        a = ngx_media_file_open(&stream, &id_a, &file, NGX_MEDIA_FILE_ONCE,
                                NULL);
        TEST_ASSERT_NOT_NULL(a);
        ngx_media_file_close(a);
        TEST_ASSERT_EQ_U64(ngx_media_file_count(), 0);
        TEST_ASSERT_EQ_U64(ngx_media_test_allocs - ngx_media_test_frees,
                           outstanding);
    }

    for (i = 0; i < 4; i++) {
        ngx_media_file_advance_all(NULL);
    }

    ngx_media_stream_destroy(&stream);
}

static void
test_advance_all(ngx_pool_t *pool)
{
    ngx_media_stream_t        stream;
    ngx_media_file_source_t  *source;
    ngx_media_source_t       *entry;
    ngx_str_t                 file = path_str(ROOT_DIR "/once.ts");
    ngx_str_t                 id = { 4, (u_char *) "file" };
    unsigned                  i;

    TEST_CASE("the runtime tick advances the source through advance_all");

    init_stream(&stream, pool, "tick");
    source = ngx_media_file_open(&stream, &id, &file, NGX_MEDIA_FILE_ONCE,
                                 NULL);
    TEST_ASSERT_NOT_NULL(source);
    entry = ngx_media_stream_source_find(&stream, &id);
    TEST_ASSERT_NOT_NULL(entry);
    TEST_ASSERT_EQ_INT(ngx_media_stream_promote(&stream, entry), NGX_OK);

    for (i = 0; i < 200 && !source->finished; i++) {
        ngx_media_file_advance_all(NULL);
        sleep_ms(1);
    }

    TEST_ASSERT(source->finished);
    TEST_ASSERT(source->bytes_read > 0);
    TEST_ASSERT(source->frames > 0);

    ngx_media_file_close_stream(&stream);
    ngx_media_stream_destroy(&stream);
}

int
main(void)
{
    ngx_pool_t  *pool;

    (void) mkdir(ROOT_DIR, 0755);

    pool = ngx_create_pool(64 * 1024, NULL);
    TEST_ASSERT_NOT_NULL(pool);

    test_open_errors(pool);
    test_async_read_and_eof(pool);
    test_pcr_pacing(pool);
    test_sparse_pcr_falls_back_to_dts(pool);
    test_interleaved_av_dts_pacing(pool);
    test_dts_sustained_backward_reset(pool);
    test_dts_isolated_backward_dip(pool);
    test_dts_large_backward_reset(pool);
    test_loop_mode(pool);
    test_discontinuity_and_wrap(pool);
    test_pcr_absence(pool);
    test_read_error(pool);
    test_removal_and_shutdown(pool);
    test_advance_all(pool);

    ngx_destroy_pool(pool);

    TEST_LEAKS();
    TEST_MAIN_END();
}
