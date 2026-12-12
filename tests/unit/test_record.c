#include "ngx_media_test.h"
#include "ngx_media_record.h"

#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define REC_DIR  ".build/record-test"
#define JOBS     2000
#define JOB_LEN  1024

static size_t
file_size(const char *path)
{
    struct stat  st;

    if (stat(path, &st) != 0) {
        return 0;
    }

    return (size_t) st.st_size;
}

static ngx_uint_t
read_file(const char *path, u_char *out, size_t cap)
{
    FILE      *fp;
    size_t     n;

    fp = fopen(path, "rb");

    if (fp == NULL) {
        return 0;
    }

    n = fread(out, 1, cap, fp);
    fclose(fp);

    return (ngx_uint_t) n;
}

static ngx_media_buf_t *
payload(ngx_uint_t index)
{
    ngx_media_buf_t  *buf;
    u_char           *p;
    ngx_uint_t        i;

    buf = ngx_media_buf_alloc(JOB_LEN);
    if (buf == NULL) {
        return NULL;
    }

    p = ngx_media_buf_data(buf);

    /* the first four bytes carry the job index so the written stream can be
     * verified block by block without assuming which jobs were accepted */
    p[0] = (u_char) (index & 0xFF);
    p[1] = (u_char) ((index >> 8) & 0xFF);
    p[2] = (u_char) ((index >> 16) & 0xFF);
    p[3] = (u_char) ((index >> 24) & 0xFF);

    for (i = 4; i < JOB_LEN; i++) {
        p[i] = (u_char) ((index + i) & 0xFF);
    }

    (void) ngx_media_buf_freeze(buf, JOB_LEN);

    return buf;
}

int
main(void)
{
    ngx_media_record_t         rec;
    ngx_media_record_conf_t    conf;
    ngx_media_record_stats_t   stats;
    ngx_media_buf_t           *buf;
    u_char                    *expected, *actual;
    ngx_uint_t                 i, part, off;
    char                       path[256];
    size_t                     size;
    uint64_t                   accepted, dropped;

    (void) mkdir(".build", 0755);
    (void) mkdir(REC_DIR, 0755);

    expected = malloc((size_t) JOBS * JOB_LEN);
    actual = malloc((size_t) JOBS * JOB_LEN);
    TEST_ASSERT_NOT_NULL(expected);
    TEST_ASSERT_NOT_NULL(actual);

    snprintf(path, sizeof(path), "%s/program.ts", REC_DIR);
    (void) unlink(path);
    for (i = 2; i < 512; i++) {
        char  part_path[256];
        snprintf(part_path, sizeof(part_path), "%s/program-%04lu.ts", REC_DIR,
                 (unsigned long) i);
        (void) unlink(part_path);
    }

    TEST_CASE("configuration defaults and validation");
    ngx_media_record_conf_default(&conf);
    TEST_ASSERT_EQ_U64(conf.tap, NGX_MEDIA_RECORD_PROGRAM);
    TEST_ASSERT(conf.max_part_bytes > 0);
    TEST_ASSERT_EQ_INT(ngx_media_record_init(NULL, NULL, NULL), NGX_ERROR);

    conf.path.data = (u_char *) path;
    conf.path.len = strlen(path);
    conf.tap = NGX_MEDIA_RECORD_PROGRAM;
    conf.max_part_bytes = 8 * JOB_LEN;         /* roll every 8 jobs */
    conf.max_pending_bytes = 256 * JOB_LEN;    /* bounded queue */
    conf.max_jobs = 256;

    TEST_CASE("init and append");
    TEST_ASSERT_EQ_INT(ngx_media_record_init(&rec, &conf, NULL), NGX_OK);

    for (i = 0; i < JOBS; i++) {
        int  rc;

        buf = payload(i);
        TEST_ASSERT_NOT_NULL(buf);

        rc = ngx_media_record_append(&rec, buf, 0, JOB_LEN);

        /* the queue is bounded: full means drop-and-count, never blocking */
        TEST_ASSERT(rc == NGX_OK || rc == NGX_AGAIN);

        /* a range that does not fit the buffer is always rejected */
        TEST_ASSERT_EQ_INT(ngx_media_record_append(&rec, buf, JOB_LEN, 1),
                           NGX_ERROR);

        ngx_media_buf_unref(buf);
    }

    TEST_CASE("stop drains the writer");
    ngx_media_record_stop(&rec);

    ngx_media_record_stats(&rec, &stats);

    accepted = stats.jobs;
    dropped = stats.jobs_dropped;

    printf("  record: jobs=%llu dropped=%llu bytes=%llu parts=%llu\n",
           (unsigned long long) stats.jobs,
           (unsigned long long) stats.jobs_dropped,
           (unsigned long long) stats.bytes_written,
           (unsigned long long) stats.parts);

    TEST_CASE("accounting is conserved and bounded");
    TEST_ASSERT_EQ_U64(accepted + dropped, JOBS);
    TEST_ASSERT_EQ_U64(stats.bytes_written, accepted * JOB_LEN);
    TEST_ASSERT_EQ_U64(stats.bytes_dropped, dropped * JOB_LEN);
    TEST_ASSERT_EQ_U64(stats.write_errors, 0);
    TEST_ASSERT_EQ_U64(stats.pending_jobs, 0);
    TEST_ASSERT(accepted > 0);
    TEST_ASSERT(stats.parts >= 2);             /* the ceiling rolled parts */

    TEST_CASE("the written stream is the accepted jobs in order");
    {
        ngx_uint_t  nparts = 0;
        uint32_t    previous = 0;
        int64_t     last_index = -1;

        off = 0;

        for (part = 1; part <= stats.parts; part++) {

            if (part == 1) {
                snprintf(path, sizeof(path), "%s/program.ts", REC_DIR);

            } else {
                snprintf(path, sizeof(path), "%s/program-%04lu.ts", REC_DIR,
                         (unsigned long) part);
            }

            size = file_size(path);

            if (size == 0) {
                continue;                      /* never written to */
            }

            TEST_ASSERT(size <= conf.max_part_bytes);
            TEST_ASSERT_EQ_U64(size % JOB_LEN, 0);
            TEST_ASSERT_EQ_U64(read_file(path, actual + off, size), size);

            off += size;
            nparts++;
        }

        TEST_ASSERT_EQ_U64(off, stats.bytes_written);
        TEST_ASSERT(nparts >= 2);

        /* every 1 KiB block is a complete job and the indices increase */
        for (i = 0; i < off / JOB_LEN; i++) {
            const u_char  *block = actual + (size_t) i * JOB_LEN;
            uint32_t       index;
            ngx_uint_t     j;

            index = (uint32_t) block[0]
                    | ((uint32_t) block[1] << 8)
                    | ((uint32_t) block[2] << 16)
                    | ((uint32_t) block[3] << 24);

            TEST_ASSERT((int64_t) index > last_index);
            last_index = (int64_t) index;

            for (j = 4; j < JOB_LEN; j++) {
                if (block[j] != (u_char) ((index + j) & 0xFF)) {
                    TEST_FAIL("job %u corrupted at byte %lu",
                              (unsigned) index, (unsigned long) j);
                    break;
                }
            }

            previous = index;
            (void) previous;
        }
    }

    TEST_CASE("each program records to a path of its own");
    {
        ngx_pool_t  *pool = ngx_create_pool(4096, NULL);
        ngx_str_t    file = ngx_string(REC_DIR "/per-program/program.ts");
        ngx_str_t    bare = ngx_string("program.ts");
        ngx_str_t    no_name = ngx_string(REC_DIR "/");
        ngx_str_t    live = ngx_string("live");
        ngx_str_t    news = ngx_string("news");
        ngx_str_t    sport = ngx_string("sport");
        ngx_str_t    slashed = ngx_string("news/x");
        ngx_str_t   *a, *b, *c, *d;
        ngx_media_record_t  prog;

        TEST_ASSERT_NOT_NULL(pool);

        a = ngx_media_record_program_path(pool, &file, &live, &news);
        b = ngx_media_record_program_path(pool, &file, &live, &sport);
        TEST_ASSERT_NOT_NULL(a);
        TEST_ASSERT_NOT_NULL(b);
        TEST_ASSERT(strcmp((char *) a->data,
                           REC_DIR "/per-program/live/news/program.ts") == 0);
        TEST_ASSERT_EQ_U64(a->len, strlen((char *) a->data));

        /* two programs carrying media at once no longer share one file */
        TEST_ASSERT(strcmp((char *) b->data,
                           REC_DIR "/per-program/live/sport/program.ts") == 0);

        /* a name that is not a plain component cannot climb or collide */
        c = ngx_media_record_program_path(pool, &file, &live, &slashed);
        TEST_ASSERT_NOT_NULL(c);
        TEST_ASSERT(strstr((char *) c->data, "news/x") == NULL);
        TEST_ASSERT(strcmp((char *) c->data, (char *) a->data) != 0);

        d = ngx_media_record_program_path(pool, &bare, &live, &news);
        TEST_ASSERT_NOT_NULL(d);
        TEST_ASSERT(strcmp((char *) d->data, "./live/news/program.ts") == 0);

        TEST_ASSERT_NULL(ngx_media_record_program_path(pool, &no_name, &live,
                                                       &news));
        TEST_ASSERT_NULL(ngx_media_record_program_path(NULL, &file, &live,
                                                       &news));

        /* the writer creates the program's directories on the first part */
        (void) unlink((char *) a->data);
        (void) rmdir(REC_DIR "/per-program/live/news");
        (void) rmdir(REC_DIR "/per-program/live");
        (void) rmdir(REC_DIR "/per-program");

        ngx_media_record_conf_default(&conf);
        conf.path = *a;
        TEST_ASSERT_EQ_INT(ngx_media_record_init(&prog, &conf, NULL), NGX_OK);

        buf = payload(0);
        TEST_ASSERT_NOT_NULL(buf);
        TEST_ASSERT_EQ_INT(ngx_media_record_append(&prog, buf, 0, JOB_LEN),
                           NGX_OK);
        ngx_media_buf_unref(buf);
        ngx_media_record_stop(&prog);

        ngx_media_record_stats(&prog, &stats);
        TEST_ASSERT_EQ_U64(stats.write_errors, 0);
        TEST_ASSERT_EQ_U64(file_size((char *) a->data), JOB_LEN);

        ngx_destroy_pool(pool);
    }

    TEST_CASE("each worker records RAW to a path of its own");
    {
        ngx_pool_t  *pool = ngx_create_pool(4096, NULL);
        ngx_str_t    file = ngx_string(REC_DIR "/raw.ts");
        ngx_str_t    bare = ngx_string("raw.ts");
        ngx_str_t    root = ngx_string("/raw.ts");
        ngx_str_t    no_name = ngx_string(REC_DIR "/");
        ngx_str_t   *a, *b, *c, *d;

        TEST_ASSERT_NOT_NULL(pool);

        a = ngx_media_record_worker_path(pool, &file, 0);
        b = ngx_media_record_worker_path(pool, &file, 3);
        c = ngx_media_record_worker_path(pool, &bare, 1);
        d = ngx_media_record_worker_path(pool, &root, 2);
        TEST_ASSERT_NOT_NULL(a);
        TEST_ASSERT_NOT_NULL(b);
        TEST_ASSERT_NOT_NULL(c);
        TEST_ASSERT_NOT_NULL(d);

        if (a != NULL && b != NULL && c != NULL && d != NULL) {
            TEST_ASSERT(strcmp((char *) a->data,
                               REC_DIR "/worker-0/raw.ts") == 0);
            TEST_ASSERT_EQ_U64(a->len, strlen((char *) a->data));
            TEST_ASSERT(strcmp((char *) b->data,
                               REC_DIR "/worker-3/raw.ts") == 0);
            TEST_ASSERT(strcmp((char *) c->data, "./worker-1/raw.ts") == 0);
            TEST_ASSERT(strcmp((char *) d->data, "/worker-2/raw.ts") == 0);
        }

        TEST_ASSERT_NULL(ngx_media_record_worker_path(pool, &no_name, 0));
        TEST_ASSERT_NULL(ngx_media_record_worker_path(NULL, &file, 0));

        ngx_destroy_pool(pool);
    }

    TEST_CASE("an existing part is never reopened: the writer takes the next");
    {
        ngx_media_record_t  excl;
        FILE               *fp;
        const char         *first = REC_DIR "/excl.ts";
        const char         *second = REC_DIR "/excl-0002.ts";
        const char         *third = REC_DIR "/excl-0003.ts";

        (void) unlink(third);

        /* the old generation's part 1 and 2, or an earlier recording */
        fp = fopen(first, "w");
        TEST_ASSERT_NOT_NULL(fp);
        if (fp != NULL) {
            fputs("old", fp);
            fclose(fp);
        }
        fp = fopen(second, "w");
        TEST_ASSERT_NOT_NULL(fp);
        if (fp != NULL) {
            fputs("older", fp);
            fclose(fp);
        }

        ngx_media_record_conf_default(&conf);
        conf.path.data = (u_char *) first;
        conf.path.len = strlen(first);
        TEST_ASSERT_EQ_INT(ngx_media_record_init(&excl, &conf, NULL), NGX_OK);

        buf = payload(0);
        TEST_ASSERT_NOT_NULL(buf);
        TEST_ASSERT_EQ_INT(ngx_media_record_append(&excl, buf, 0, JOB_LEN),
                           NGX_OK);
        ngx_media_buf_unref(buf);
        ngx_media_record_stop(&excl);

        ngx_media_record_stats(&excl, &stats);
        TEST_ASSERT_EQ_U64(stats.write_errors, 0);
        TEST_ASSERT_EQ_U64(stats.parts, 3);
        TEST_ASSERT_EQ_U64(file_size(first), 3);
        TEST_ASSERT_EQ_U64(file_size(second), 5);
        TEST_ASSERT_EQ_U64(file_size(third), JOB_LEN);

        (void) unlink(first);
        (void) unlink(second);
        (void) unlink(third);
    }

    TEST_CASE("a restarted writer continues after the highest part, not in a gap");
    {
        ngx_media_record_t  gap;
        FILE               *fp;
        const char         *first = REC_DIR "/gap.ts";
        const char         *third = REC_DIR "/gap-0003.ts";
        const char         *fourth = REC_DIR "/gap-0004.ts";

        /* a retention job removed parts 1 and 2; part 3 is the newest */
        (void) unlink(first);
        (void) unlink(REC_DIR "/gap-0002.ts");
        (void) unlink(fourth);

        fp = fopen(third, "w");
        TEST_ASSERT_NOT_NULL(fp);
        if (fp != NULL) {
            fputs("old", fp);
            fclose(fp);
        }

        ngx_media_record_conf_default(&conf);
        conf.path.data = (u_char *) first;
        conf.path.len = strlen(first);
        TEST_ASSERT_EQ_INT(ngx_media_record_init(&gap, &conf, NULL), NGX_OK);

        buf = payload(0);
        TEST_ASSERT_NOT_NULL(buf);
        TEST_ASSERT_EQ_INT(ngx_media_record_append(&gap, buf, 0, JOB_LEN),
                           NGX_OK);
        ngx_media_buf_unref(buf);
        ngx_media_record_stop(&gap);

        ngx_media_record_stats(&gap, &stats);
        TEST_ASSERT_EQ_U64(stats.write_errors, 0);
        TEST_ASSERT_EQ_U64(stats.parts, 4);
        TEST_ASSERT_EQ_U64(file_size(first), 0);
        TEST_ASSERT_EQ_U64(file_size(third), 3);
        TEST_ASSERT_EQ_U64(file_size(fourth), JOB_LEN);

        (void) unlink(third);
        (void) unlink(fourth);
    }

    TEST_CASE("the same file is the same however the path spells it");
    {
        ngx_str_t  x = ngx_string("x.ts");
        ngx_str_t  dot_x = ngx_string("./x.ts");
        ngx_str_t  root_x = ngx_string("/x.ts");
        ngx_str_t  root2_x = ngx_string("//x.ts");
        ngx_str_t  rec_x = ngx_string("/rec/x.ts");
        ngx_str_t  rec2_x = ngx_string("/rec//x.ts");
        ngx_str_t  rec_y = ngx_string("/rec/y.ts");
        ngx_str_t  other_x = ngx_string("/other/x.ts");
        ngx_str_t  none = ngx_null_string;

        TEST_ASSERT(ngx_media_record_same_file(&x, &dot_x));
        TEST_ASSERT(ngx_media_record_same_file(&root_x, &root2_x));
        TEST_ASSERT(ngx_media_record_same_file(&rec_x, &rec2_x));
        TEST_ASSERT(ngx_media_record_same_file(&rec_x, &rec_x));
        TEST_ASSERT(!ngx_media_record_same_file(&rec_x, &rec_y));
        TEST_ASSERT(!ngx_media_record_same_file(&rec_x, &other_x));
        TEST_ASSERT(!ngx_media_record_same_file(&x, &root_x));
        TEST_ASSERT(!ngx_media_record_same_file(&rec_x, &none));
    }

    TEST_CASE("the same file is the same with '.' components anywhere");
    {
        ngx_str_t  rel = ngx_string("rec/x.ts");
        ngx_str_t  dot_rel = ngx_string("./rec/x.ts");
        ngx_str_t  dots_rel = ngx_string(".//rec/x.ts");
        ngx_str_t  dot_dot_rel = ngx_string("././rec/./x.ts");
        ngx_str_t  abs = ngx_string("/rec/x.ts");
        ngx_str_t  abs_dot = ngx_string("/rec/./x.ts");
        ngx_str_t  abs_mixed = ngx_string("/./rec//./x.ts");
        ngx_str_t  abs_deep = ngx_string("/rec/a/x.ts");
        ngx_str_t  abs_deep_dot = ngx_string("/rec/./a/./x.ts");
        ngx_str_t  dotdir = ngx_string("/rec/.a/x.ts");
        ngx_str_t  parent = ngx_string("/rec/a/../x.ts");

        TEST_ASSERT(ngx_media_record_same_file(&rel, &dot_rel));
        TEST_ASSERT(ngx_media_record_same_file(&rel, &dots_rel));
        TEST_ASSERT(ngx_media_record_same_file(&dot_rel, &dot_dot_rel));
        TEST_ASSERT(ngx_media_record_same_file(&abs, &abs_dot));
        TEST_ASSERT(ngx_media_record_same_file(&abs, &abs_mixed));
        TEST_ASSERT(ngx_media_record_same_file(&abs_deep, &abs_deep_dot));

        /* what text alone cannot tell is not claimed either way */
        TEST_ASSERT(!ngx_media_record_same_file(&rel, &abs));
        TEST_ASSERT(!ngx_media_record_same_file(&abs, &dotdir));
        TEST_ASSERT(!ngx_media_record_same_file(&abs, &parent));
        TEST_ASSERT(!ngx_media_record_same_file(&abs, &abs_deep));
    }

    TEST_CASE("validation and NULL tolerance");
    ngx_media_record_stats(NULL, &stats);
    TEST_ASSERT_EQ_U64(stats.bytes_written, 0);
    ngx_media_record_stats(&rec, NULL);
    ngx_media_record_stop(NULL);
    ngx_media_record_conf_default(NULL);

    /* stopping twice is harmless: no descriptor or buffer leaks */
    ngx_media_record_stop(&rec);

    free(expected);
    free(actual);

    TEST_LEAKS();

    TEST_MAIN_END();
}
