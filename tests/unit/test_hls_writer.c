/*
 * The HLS segmenter's off-loop writer: ordering, failure cleanup, bounded
 * queue drops and lifecycle drain.
 */

#define _GNU_SOURCE 1

#include "ngx_media_test.h"

#include "ngx_media_hls_segmenter.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SEG_MS  90000
#define BIG_LEN (4 * 1024 * 1024)

static void
ensure_dir(const char *path)
{
    char   tmp[512];
    char  *p;

    if (snprintf(tmp, sizeof(tmp), "%s", path) >= (int) sizeof(tmp)) {
        return;
    }

    for (p = tmp + 1; *p != '\0'; p++) {
        if (*p == '/') {
            *p = '\0';
            (void) mkdir(tmp, 0755);
            *p = '/';
        }
    }

    (void) mkdir(tmp, 0755);
}

static void
clear_dir(const char *path)
{
    DIR           *d;
    struct dirent *e;
    char           p[512];
    struct stat    st;

    ensure_dir(path);

    d = opendir(path);
    if (d == NULL) {
        return;
    }

    while ((e = readdir(d)) != NULL) {
        if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) {
            continue;
        }

        snprintf(p, sizeof(p), "%s/%s", path, e->d_name);

        if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) {
            (void) rmdir(p);

        } else {
            (void) unlink(p);
        }
    }

    (void) closedir(d);
}

static void
path_join(char *out, size_t cap, const char *dir, const char *name)
{
    (void) snprintf(out, cap, "%s/%s", dir, name);
}

static int
exists(const char *path)
{
    struct stat  st;

    return stat(path, &st) == 0;
}

static void
pattern_fill(u_char *p, size_t len, unsigned seed)
{
    size_t  i;

    for (i = 0; i < len; i++) {
        p[i] = (u_char) (seed + (i & 0xff));
    }
}

static int
file_matches_pattern(const char *path, size_t len, unsigned seed)
{
    struct stat  st;
    FILE        *fp;
    u_char       buf[4096];
    size_t       off = 0, i, n;

    if (stat(path, &st) != 0 || (size_t) st.st_size != len) {
        return 0;
    }

    fp = fopen(path, "rb");
    if (fp == NULL) {
        return 0;
    }

    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) {
        if (off + n > len) {
            (void) fclose(fp);
            return 0;
        }

        for (i = 0; i < n; i++) {
            if (buf[i] != (u_char) (seed + ((off + i) & 0xff))) {
                (void) fclose(fp);
                return 0;
            }
        }

        off += n;
    }

    (void) fclose(fp);

    return off == len;
}

static ngx_uint_t
count_regular_suffix(const char *path, const char *suffix)
{
    DIR           *d;
    struct dirent *e;
    char           p[512];
    struct stat    st;
    size_t         slen = strlen(suffix);
    ngx_uint_t     count = 0;

    d = opendir(path);
    if (d == NULL) {
        return 0;
    }

    while ((e = readdir(d)) != NULL) {
        size_t  len = strlen(e->d_name);

        if (len < slen || strcmp(e->d_name + len - slen, suffix) != 0) {
            continue;
        }

        (void) snprintf(p, sizeof(p), "%s/%s", path, e->d_name);

        if (lstat(p, &st) == 0 && S_ISREG(st.st_mode)) {
            count++;
        }
    }

    (void) closedir(d);

    return count;
}

static int
file_contains(const char *path, const char *needle)
{
    char    buf[8192];
    FILE   *fp;
    size_t  n, len = strlen(needle);

    fp = fopen(path, "rb");
    if (fp == NULL) {
        return 0;
    }

    n = fread(buf, 1, sizeof(buf) - 1, fp);
    (void) fclose(fp);
    buf[n] = '\0';

    return (n >= len && strstr(buf, needle) != NULL);
}

static void
conf_set(ngx_media_hls_conf_t *conf, const char *dir)
{
    ngx_media_hls_conf_default(conf);

    conf->path.data = (u_char *) dir;
    conf->path.len = strlen(dir);
    conf->playlist_name.data = (u_char *) "index.m3u8";
    conf->playlist_name.len = sizeof("index.m3u8") - 1;
    conf->segment_prefix.data = (u_char *) "seg-";
    conf->segment_prefix.len = sizeof("seg-") - 1;
    conf->target_duration = 1000;
    conf->min_duration = 200;
    conf->max_duration = 10000;
    conf->max_segment_bytes = 8 * 1024 * 1024;
    conf->max_segments = 2;
    conf->max_retained_bytes = 64 * 1024 * 1024;
    conf->max_jobs = 64;
    conf->max_pending_bytes = 32 * 1024 * 1024;
}

static ngx_int_t
add_pattern_video(ngx_media_hls_t *hls, int64_t dts, unsigned seed,
    size_t len)
{
    ngx_media_buf_t      *backing;
    ngx_media_ts_burst_t  burst;
    ngx_int_t             rc;
    u_char               *data;

    data = malloc(len);
    if (data == NULL) {
        return NGX_ERROR;
    }

    pattern_fill(data, len, seed);

    backing = ngx_media_buf_alloc(len);
    if (backing == NULL) {
        free(data);
        return NGX_ERROR;
    }

    ngx_memcpy(ngx_media_buf_data(backing), data, len);
    (void) ngx_media_buf_freeze(backing, len);
    free(data);

    ngx_memzero(&burst, sizeof(burst));
    burst.backing = backing;
    burst.nslices = 1;
    burst.slices[0].offset = 0;
    burst.slices[0].len = len;
    burst.slices[0].media_type = NGX_MEDIA_TYPE_VIDEO;
    burst.slices[0].codec = NGX_MEDIA_CODEC_H264;
    burst.slices[0].keyframe = 1;
    burst.slices[0].dts = dts;
    burst.slices[0].pts = dts;

    rc = ngx_media_hls_add_burst(hls, &burst);

    ngx_media_buf_unref(backing);

    return rc;
}

static void
test_ordering_and_eviction(void)
{
    const char             *dir = ".build/hls-writer-order";
    ngx_media_hls_conf_t    conf;
    ngx_media_hls_t         hls;
    char                    path[512];
    DIR                    *d;
    struct dirent          *e;
    ngx_uint_t              temporaries = 0;

    TEST_CASE("hls writer: segment before playlist, ordered playlists, "
              "evict after replacement");

    clear_dir(dir);
    conf_set(&conf, dir);
    conf.max_segments = 2;

    TEST_ASSERT_EQ_INT(ngx_media_hls_init(&hls, &conf, NULL), NGX_OK);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 0, 1, 1000), NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 1 * SEG_MS, 2, 1200), NGX_OK);
    ngx_media_hls_drain(&hls);

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    TEST_ASSERT(file_matches_pattern(path, 1000, 1));

    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(file_contains(path, "seg-000000.ts"));
    TEST_ASSERT_EQ_U64(hls.nsegments, 1);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 2 * SEG_MS, 3, 1400), NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 3 * SEG_MS, 4, 1600), NGX_OK);
    ngx_media_hls_drain(&hls);

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    TEST_ASSERT(!exists(path));
    path_join(path, sizeof(path), dir, "seg-000001.ts");
    TEST_ASSERT(file_matches_pattern(path, 1200, 2));
    path_join(path, sizeof(path), dir, "seg-000002.ts");
    TEST_ASSERT(file_matches_pattern(path, 1400, 3));
    path_join(path, sizeof(path), dir, "seg-000003.ts");
    TEST_ASSERT(!exists(path));

    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(file_contains(path, "seg-000001.ts"));
    TEST_ASSERT(file_contains(path, "seg-000002.ts"));
    TEST_ASSERT(!file_contains(path, "seg-000000.ts"));
    TEST_ASSERT_EQ_U64(hls.nsegments, 2);
    TEST_ASSERT_EQ_U64(hls.segments_written, 3);
    TEST_ASSERT_EQ_U64(hls.segments_evicted, 1);

    d = opendir(dir);
    TEST_ASSERT_NOT_NULL(d);

    while (d != NULL && (e = readdir(d)) != NULL) {
        size_t  len = strlen(e->d_name);

        if (len > 4 && strcmp(e->d_name + len - 4, ".tmp") == 0) {
            temporaries++;
        }
    }

    if (d != NULL) {
        (void) closedir(d);
    }

    TEST_ASSERT_EQ_U64(temporaries, 0);

    ngx_media_hls_destroy(&hls);
}

static void
test_failure_cleanup(void)
{
    const char             *dir = ".build/hls-writer-fail";
    ngx_media_hls_conf_t    conf;
    ngx_media_hls_t         hls;
    char                    path[512], tmp[512];

    TEST_CASE("hls writer: failed segment write removes its temporary and "
              "is not listed");

    clear_dir(dir);
    conf_set(&conf, dir);
    conf.max_segments = 4;

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    TEST_ASSERT_EQ_INT(mkdir(path, 0755), 0);

    TEST_ASSERT_EQ_INT(ngx_media_hls_init(&hls, &conf, NULL), NGX_OK);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 0, 1, 400), NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 1 * SEG_MS, 2, 400), NGX_OK);
    ngx_media_hls_drain(&hls);

    path_join(tmp, sizeof(tmp), dir, "seg-000000.ts.tmp");
    TEST_ASSERT(!exists(tmp));
    TEST_ASSERT_EQ_U64(hls.errors, 1);
    TEST_ASSERT_EQ_U64(hls.bytes_dropped, 400);
    TEST_ASSERT_EQ_U64(hls.segments_written, 0);
    TEST_ASSERT_EQ_U64(hls.nsegments, 0);
    TEST_ASSERT_EQ_U64(hls.pending_jobs, 0);
    TEST_ASSERT_EQ_U64(hls.pending_bytes, 0);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 2 * SEG_MS, 3, 400), NGX_OK);
    ngx_media_hls_drain(&hls);

    path_join(path, sizeof(path), dir, "seg-000001.ts");
    TEST_ASSERT(file_matches_pattern(path, 400, 2));

    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(file_contains(path, "seg-000001.ts"));
    TEST_ASSERT(!file_contains(path, "seg-000000.ts"));
    TEST_ASSERT_EQ_U64(hls.errors, 1);
    TEST_ASSERT_EQ_U64(hls.bytes_dropped, 400);
    TEST_ASSERT_EQ_U64(hls.segments_written, 1);
    TEST_ASSERT_EQ_U64(hls.nsegments, 1);

    ngx_media_hls_destroy(&hls);

    TEST_CASE("hls writer: failed playlist replacement keeps evicted files "
              "until the next successful playlist");

    clear_dir(dir);
    conf_set(&conf, dir);
    conf.max_segments = 2;

    TEST_ASSERT_EQ_INT(ngx_media_hls_init(&hls, &conf, NULL), NGX_OK);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 0, 11, 500), NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 1 * SEG_MS, 12, 500), NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 2 * SEG_MS, 13, 500), NGX_OK);
    ngx_media_hls_drain(&hls);

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    TEST_ASSERT(file_matches_pattern(path, 500, 11));
    path_join(path, sizeof(path), dir, "seg-000001.ts");
    TEST_ASSERT(file_matches_pattern(path, 500, 12));
    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(file_contains(path, "seg-000000.ts"));
    TEST_ASSERT(file_contains(path, "seg-000001.ts"));

    path_join(tmp, sizeof(tmp), dir, "index.m3u8.tmp");
    TEST_ASSERT_EQ_INT(mkdir(tmp, 0755), 0);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 3 * SEG_MS, 14, 500), NGX_OK);
    ngx_media_hls_drain(&hls);

    path_join(path, sizeof(path), dir, "seg-000002.ts");
    TEST_ASSERT(file_matches_pattern(path, 500, 13));

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    TEST_ASSERT(file_matches_pattern(path, 500, 11));

    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(file_contains(path, "seg-000000.ts"));
    TEST_ASSERT(!file_contains(path, "seg-000002.ts"));
    TEST_ASSERT_EQ_U64(hls.segments_evicted, 1);
    TEST_ASSERT_EQ_U64(hls.npending_unlink, 1);
    TEST_ASSERT_EQ_U64(hls.errors, 1);

    TEST_ASSERT_EQ_INT(rmdir(tmp), 0);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 4 * SEG_MS, 15, 500), NGX_OK);
    ngx_media_hls_drain(&hls);

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    TEST_ASSERT(!exists(path));
    path_join(path, sizeof(path), dir, "seg-000001.ts");
    TEST_ASSERT(!exists(path));
    path_join(path, sizeof(path), dir, "seg-000002.ts");
    TEST_ASSERT(file_matches_pattern(path, 500, 13));
    path_join(path, sizeof(path), dir, "seg-000003.ts");
    TEST_ASSERT(file_matches_pattern(path, 500, 14));

    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(file_contains(path, "seg-000002.ts"));
    TEST_ASSERT(file_contains(path, "seg-000003.ts"));
    TEST_ASSERT(!file_contains(path, "seg-000000.ts"));
    TEST_ASSERT(!file_contains(path, "seg-000001.ts"));
    TEST_ASSERT_EQ_U64(hls.npending_unlink, 0);
    TEST_ASSERT_EQ_U64(hls.errors, 1);

    ngx_media_hls_destroy(&hls);
}

static void
test_sustained_playlist_failure(void)
{
    const char             *dir = ".build/hls-writer-sustained";
    ngx_media_hls_conf_t    conf;
    ngx_media_hls_t         hls;
    char                    path[512], tmp[512], latest[64];
    const ngx_uint_t        total = NGX_MEDIA_HLS_UNLINK_MAX + 16;
    ngx_uint_t              i;
    uint64_t                errors;

    TEST_CASE("hls writer: sustained playlist failure bounds segment files "
              "and recovers when replacement succeeds");

    clear_dir(dir);
    conf_set(&conf, dir);
    conf.max_segments = 2;

    TEST_ASSERT_EQ_INT(ngx_media_hls_init(&hls, &conf, NULL), NGX_OK);

    path_join(tmp, sizeof(tmp), dir, "index.m3u8.tmp");
    TEST_ASSERT_EQ_INT(mkdir(tmp, 0755), 0);

    for (i = 0; i < total; i++) {
        TEST_ASSERT_EQ_INT(add_pattern_video(&hls, (int64_t) i * SEG_MS,
                                             100 + i, 400), NGX_OK);
        ngx_media_hls_drain(&hls);
    }

    /* First two segments fill the window, the third evicts one, and every
     * later job is dropped before it can create another segment file. */
    TEST_ASSERT_EQ_U64(hls.segments_written, 3);
    TEST_ASSERT_EQ_U64(hls.segments_evicted, 1);
    TEST_ASSERT_EQ_U64(hls.npending_unlink, 1);
    TEST_ASSERT_EQ_U64(hls.errors, total - 1);
    TEST_ASSERT_EQ_U64(hls.jobs_dropped, total - 4);
    TEST_ASSERT_EQ_U64(hls.bytes_dropped, (uint64_t) (total - 4) * 400);
    TEST_ASSERT_EQ_U64(count_regular_suffix(dir, ".ts"), 3);
    TEST_ASSERT_EQ_U64(count_regular_suffix(dir, ".tmp"), 0);

    TEST_ASSERT_EQ_INT(rmdir(tmp), 0);

    errors = hls.errors;
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, (int64_t) total * SEG_MS,
                                         230, 400), NGX_OK);
    ngx_media_hls_drain(&hls);

    TEST_ASSERT_EQ_U64(hls.errors, errors);
    TEST_ASSERT_EQ_U64(hls.npending_unlink, 0);
    TEST_ASSERT_EQ_U64(hls.nsegments, 2);
    TEST_ASSERT_EQ_U64(count_regular_suffix(dir, ".ts"), 2);
    TEST_ASSERT_EQ_U64(count_regular_suffix(dir, ".tmp"), 0);

    path_join(path, sizeof(path), dir, "seg-000002.ts");
    TEST_ASSERT(file_matches_pattern(path, 400, 102));

    (void) snprintf(path, sizeof(path), "%s/seg-%06u.ts", dir,
                    (unsigned) (total - 1));
    TEST_ASSERT(file_matches_pattern(path, 400, 100 + total - 1));

    (void) snprintf(latest, sizeof(latest), "seg-%06u.ts",
                    (unsigned) (total - 1));

    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(file_contains(path, "seg-000002.ts"));
    TEST_ASSERT(file_contains(path, latest));
    TEST_ASSERT(!file_contains(path, "seg-000000.ts"));
    TEST_ASSERT(!file_contains(path, "seg-000001.ts"));

    ngx_media_hls_destroy(&hls);
}

static void
test_queue_drops(void)
{
    const char             *dir = ".build/hls-writer-drop";
    ngx_media_hls_conf_t    conf;
    ngx_media_hls_t         hls;
    char                    path[512];

    TEST_CASE("hls writer: a segment over the pending-byte ceiling drops and "
              "counts without writing");

    clear_dir(dir);
    conf_set(&conf, dir);
    conf.max_pending_bytes = 64;

    TEST_ASSERT_EQ_INT(ngx_media_hls_init(&hls, &conf, NULL), NGX_OK);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 0, 21, 400), NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 1 * SEG_MS, 22, 400), NGX_OK);
    ngx_media_hls_drain(&hls);

    TEST_ASSERT_EQ_U64(hls.jobs_dropped, 1);
    TEST_ASSERT_EQ_U64(hls.bytes_dropped, 400);
    TEST_ASSERT_EQ_U64(hls.errors, 1);
    TEST_ASSERT_EQ_U64(hls.segments_written, 0);
    TEST_ASSERT_EQ_U64(hls.pending_jobs, 0);
    TEST_ASSERT_EQ_U64(hls.pending_bytes, 0);

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    TEST_ASSERT(!exists(path));
    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(!exists(path));

    ngx_media_hls_destroy(&hls);
}

static void
test_queue_jobs_saturation(void)
{
    const char             *dir = ".build/hls-writer-sat";
    ngx_media_hls_conf_t    conf;
    ngx_media_hls_t         hls;
    char                    path[512], tmp[512];
    int                     rfd;
    long                    pipe_size;
    int                     avail = 0;
    ngx_uint_t              i;
    u_char                  buf[8192];
    size_t                  total = 0, j, n;
    ssize_t                 r;
    int                     match = 1;

    TEST_CASE("hls writer: the job ceiling drops new cuts while the writer "
              "is busy");

    clear_dir(dir);
    conf_set(&conf, dir);
    conf.max_jobs = 2;
    conf.max_pending_bytes = 16 * 1024 * 1024;
    conf.max_segments = 4;

    path_join(tmp, sizeof(tmp), dir, "seg-000000.ts.tmp");
    TEST_ASSERT_EQ_INT(mkfifo(tmp, 0600), 0);

    rfd = open(tmp, O_RDONLY | O_NONBLOCK);
    TEST_ASSERT(rfd >= 0);

    pipe_size = fcntl(rfd, F_GETPIPE_SZ);
    if (pipe_size <= 0) {
        pipe_size = 65536;
    }

    TEST_ASSERT_EQ_INT(ngx_media_hls_init(&hls, &conf, NULL), NGX_OK);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 0, 0x11, BIG_LEN), NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 1 * SEG_MS, 0x22, 512),
                       NGX_OK);

    for (i = 0; i < 5000; i++) {
        int  ready = 0;

        if (ioctl(rfd, FIONREAD, &ready) == 0 && ready >= pipe_size) {
            avail = ready;
            break;
        }

        (void) nanosleep(&(struct timespec) { 0, 1000000 }, NULL);
    }

    TEST_ASSERT(avail >= pipe_size);

    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 2 * SEG_MS, 0x33, 512),
                       NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 3 * SEG_MS, 0x44, 512),
                       NGX_OK);

    (void) pthread_mutex_lock(&hls.mutex);
    TEST_ASSERT_EQ_U64(hls.pending_jobs, 2);
    TEST_ASSERT_EQ_U64(hls.jobs_queued, 1);
    TEST_ASSERT_EQ_U64(hls.jobs_dropped, 1);
    TEST_ASSERT_EQ_U64(hls.bytes_dropped, 512);
    (void) pthread_mutex_unlock(&hls.mutex);

    /* Drain the filled FIFO so the blocked segment write finishes. */
    {
        int  flags = fcntl(rfd, F_GETFL);

        TEST_ASSERT(flags >= 0);
        if (flags >= 0) {
            (void) fcntl(rfd, F_SETFL, flags & ~O_NONBLOCK);
        }
    }

    while ((r = read(rfd, buf, sizeof(buf))) > 0) {
        n = (size_t) r;

        for (j = 0; j < n; j++) {
            if (buf[j] != (u_char) (0x11 + ((total + j) & 0xff))) {
                match = 0;
            }
        }

        total += n;
    }

    (void) close(rfd);
    ngx_media_hls_drain(&hls);

    TEST_ASSERT_EQ_U64(total, BIG_LEN);
    TEST_ASSERT(match);

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    TEST_ASSERT(exists(path));
    path_join(path, sizeof(path), dir, "seg-000001.ts");
    TEST_ASSERT(file_matches_pattern(path, 512, 0x22));
    path_join(path, sizeof(path), dir, "seg-000002.ts");
    TEST_ASSERT(!exists(path));

    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(file_contains(path, "seg-000000.ts"));
    TEST_ASSERT(file_contains(path, "seg-000001.ts"));
    TEST_ASSERT_EQ_U64(hls.segments_written, 2);
    TEST_ASSERT_EQ_U64(hls.pending_jobs, 0);
    TEST_ASSERT_EQ_U64(hls.pending_bytes, 0);
    TEST_ASSERT_EQ_U64(hls.errors, 1);

    ngx_media_hls_destroy(&hls);

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    (void) unlink(path);
}

static void
test_lifecycle(void)
{
    const char             *dir = ".build/hls-writer-life";
    ngx_media_hls_conf_t    conf;
    ngx_media_hls_t         hls;
    char                    path[512];

    TEST_CASE("hls writer: defaults and invalid init");

    ngx_media_hls_conf_default(&conf);
    TEST_ASSERT(conf.max_jobs > 0);
    TEST_ASSERT(conf.max_pending_bytes > 0);
    TEST_ASSERT_EQ_INT(ngx_media_hls_init(NULL, &conf, NULL), NGX_ERROR);

    TEST_CASE("hls writer: destroy drains queued segment and playlist work");

    clear_dir(dir);
    conf_set(&conf, dir);

    TEST_ASSERT_EQ_INT(ngx_media_hls_init(&hls, &conf, NULL), NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 0, 31, 600), NGX_OK);
    TEST_ASSERT_EQ_INT(add_pattern_video(&hls, 1 * SEG_MS, 32, 600), NGX_OK);

    ngx_media_hls_destroy(&hls);

    path_join(path, sizeof(path), dir, "seg-000000.ts");
    TEST_ASSERT(file_matches_pattern(path, 600, 31));
    path_join(path, sizeof(path), dir, "index.m3u8");
    TEST_ASSERT(file_contains(path, "seg-000000.ts"));
}

int
main(void)
{
    printf("test_hls_writer\n");

    test_ordering_and_eviction();
    test_failure_cleanup();
    test_sustained_playlist_failure();
    test_queue_drops();
    test_queue_jobs_saturation();
    test_lifecycle();

    TEST_LEAKS();

    TEST_MAIN_END();
}
