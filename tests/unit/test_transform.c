#include "ngx_media_test.h"
#include "ngx_media_transform.h"

static ngx_media_frame_t
make_frame(void)
{
    ngx_media_frame_t frame;

    ngx_media_frame_init(&frame);
    frame.media_type = NGX_MEDIA_TYPE_VIDEO;
    frame.codec = NGX_MEDIA_CODEC_H264;
    frame.track_index = 0;
    frame.keyframe = 1;
    frame.payload = ngx_media_buf_alloc(4);
    TEST_ASSERT_NOT_NULL(frame.payload);
    (void) ngx_media_buf_freeze(frame.payload, 4);

    return frame;
}

int
main(void)
{
    ngx_media_prepared_feed_t prepared;
    ngx_media_feed_conf_t     conf;
    ngx_media_frame_t         frame, out;
    ngx_media_cursor_t        cursor;
    ngx_uint_t                count;

    TEST_CASE("prepared feed validates required lifecycle fields");
    conf.max_units = 4;
    conf.max_bytes = 1024;
    conf.max_age = 1000;

    TEST_ASSERT_EQ_INT(ngx_media_prepared_feed_init(NULL, 1, 1, &conf, NULL),
                       NGX_ERROR);
    TEST_ASSERT_EQ_INT(ngx_media_prepared_feed_init(&prepared, 0, 1, &conf,
                                                    NULL),
                       NGX_ERROR);
    TEST_ASSERT_EQ_INT(ngx_media_prepared_feed_init(&prepared, 1, 0, &conf,
                                                    NULL),
                       NGX_ERROR);
    TEST_ASSERT_EQ_INT(ngx_media_prepared_feed_init(&prepared, 1, 1, NULL,
                                                    NULL),
                       NGX_ERROR);

    TEST_CASE("prepared feed publishes and reads bounded frames");
    TEST_ASSERT_EQ_INT(ngx_media_prepared_feed_init(&prepared, 7, 3, &conf,
                                                    NULL),
                       NGX_OK);
    TEST_ASSERT_EQ_U64(prepared.id, 7);
    TEST_ASSERT_EQ_U64(prepared.epoch, 3);
    TEST_ASSERT_EQ_U64(prepared.active, 1);

    frame = make_frame();
    TEST_ASSERT_EQ_INT(ngx_media_prepared_feed_publish(NULL, &frame, 10),
                       NGX_ERROR);
    TEST_ASSERT_EQ_INT(ngx_media_prepared_feed_publish(&prepared, NULL, 10),
                       NGX_ERROR);
    TEST_ASSERT_EQ_INT(ngx_media_prepared_feed_publish(&prepared, &frame, 10),
                       NGX_OK);

    ngx_media_feed_cursor_init(&prepared.feed, &cursor);
    cursor.next_sequence = ngx_media_feed_tail(&prepared.feed);
    TEST_ASSERT_EQ_INT(ngx_media_feed_read(&prepared.feed, &cursor, 1, 0, 11,
                                           &out, &count),
                       NGX_MEDIA_FEED_BATCH);
    TEST_ASSERT_EQ_U64(count, 1);
    ngx_media_feed_release(&out, count);

    TEST_CASE("destroyed prepared feed rejects further publishing");
    ngx_media_prepared_feed_destroy(&prepared);
    ngx_media_prepared_feed_destroy(&prepared);
    ngx_media_prepared_feed_destroy(NULL);
    TEST_ASSERT_EQ_INT(ngx_media_prepared_feed_publish(&prepared, &frame, 12),
                       NGX_ERROR);

    ngx_media_frame_release(&frame);
    TEST_LEAKS();
    TEST_MAIN_END();
}
