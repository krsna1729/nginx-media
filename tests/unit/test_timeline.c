#include "ngx_media_test.h"
#include "ngx_media_timeline.h"

#define V  NGX_MEDIA_TYPE_VIDEO
#define A  NGX_MEDIA_TYPE_AUDIO

typedef struct {
    ngx_uint_t  type;
    int64_t     dts;
} tl_in_t;

/*
 * 29.97 fps video (3003 ticks) beside 48 kHz AAC (1024 samples, 1920 ticks),
 * interleaved by arrival rather than by DTS the way muxers emit them: each
 * track advances, the cross-track sequence does not.
 */
static const tl_in_t  interleaved[] = {
    { A, 88000 }, { V, 90000 }, { A, 89920 }, { A, 91840 }, { V, 93003 },
    { A, 93760 }, { V, 96006 }, { A, 95680 }, { A, 97600 }, { V, 99009 },
    { A, 99520 }, { V, 102012 }, { A, 101440 },
};

int
main(void)
{
    ngx_media_timeline_t  tl;
    int64_t               pts, dts;

    TEST_CASE("init and first frame anchoring");
    ngx_media_timeline_init(&tl);
    ngx_media_timeline_init(NULL);

    TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 900000, 900000, &pts, &dts),
                       NGX_OK);
    TEST_ASSERT_EQ_I64(dts, 0);
    TEST_ASSERT_EQ_I64(pts, 0);
    TEST_ASSERT_EQ_I64(tl.offset, -900000);
    TEST_ASSERT_EQ_U64(tl.switches, 0);
    TEST_ASSERT_EQ_U64(tl.resyncs, 0);

    TEST_CASE("monotonic mapping within a generation");
    TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 903600, 903600, &pts, &dts),
                       NGX_OK);
    TEST_ASSERT_EQ_I64(dts, 3600);
    TEST_ASSERT_EQ_I64(pts, 3600);
    TEST_ASSERT_EQ_U64(tl.resyncs, 0);

    TEST_CASE("composition offset is preserved, including negative offsets");
    /* B-frame style: pts < dts */
    TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 905000, 907200, &pts, &dts),
                       NGX_OK);
    TEST_ASSERT_EQ_I64(dts, 7200);
    TEST_ASSERT_EQ_I64(pts - dts, -2200);

    TEST_CASE("a switch anchors the next source after the last program DTS");
    ngx_media_timeline_discontinuity(&tl);
    TEST_ASSERT_EQ_U64(tl.switches, 1);

    /* the new source starts its own clock anywhere */
    TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 1000, 1000, &pts, &dts),
                       NGX_OK);
    TEST_ASSERT_EQ_I64(dts, 7201);
    TEST_ASSERT_EQ_I64(pts, 7201);
    TEST_ASSERT_EQ_I64(tl.offset, 7201 - 1000);

    TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 4000, 4000, &pts, &dts),
                       NGX_OK);
    TEST_ASSERT_EQ_I64(dts, 10201);

    TEST_CASE("a source clock regression re-anchors instead of going back");
    TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 10, 10, &pts, &dts), NGX_OK);
    TEST_ASSERT_EQ_I64(dts, 10202);
    TEST_ASSERT_EQ_U64(tl.resyncs, 1);
    TEST_ASSERT_EQ_I64(pts - dts, 0);

    TEST_CASE("a forward clock jump is followed; a wrap re-anchors");
    {
        int64_t  after_jump;

        /* 2^33 - 1 is the largest PES timestamp value */
        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 8589934591LL,
                                                  8589934591LL, &pts, &dts),
                           NGX_OK);
        TEST_ASSERT(dts > 10202);
        after_jump = dts;

        /* the next frame wraps to a small value: re-anchor, never regress */
        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 100, 100, &pts, &dts),
                           NGX_OK);
        TEST_ASSERT_EQ_I64(dts, after_jump + 1);
        TEST_ASSERT_EQ_U64(tl.resyncs, 2);
    }

    TEST_CASE("interleaved audio and video pass through unchanged");
    {
        ngx_uint_t  i;

        ngx_media_timeline_init(&tl);

        for (i = 0; i < sizeof(interleaved) / sizeof(interleaved[0]); i++) {
            TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, interleaved[i].type,
                                                      interleaved[i].dts + 3003,
                                                      interleaved[i].dts,
                                                      &pts, &dts),
                               NGX_OK);
            /* the first frame defines t = 0 and nothing is ever shifted */
            TEST_ASSERT_EQ_I64(dts, interleaved[i].dts - 88000);
            TEST_ASSERT_EQ_I64(pts - dts, 3003);
        }

        TEST_ASSERT_EQ_U64(tl.resyncs, 0);
        TEST_ASSERT_EQ_I64(tl.last_program_dts, 102012 - 88000);
    }

    TEST_CASE("a track that starts before t = 0 is shifted once, not per frame");
    {
        ngx_uint_t  i;
        int64_t     shift;

        ngx_media_timeline_init(&tl);

        /* video first: the audio beside it would map before 0 */
        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 90000, 90000, &pts,
                                                  &dts),
                           NGX_OK);
        TEST_ASSERT_EQ_I64(dts, 0);
        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, A, 89920, 89920, &pts,
                                                  &dts),
                           NGX_OK);
        TEST_ASSERT_EQ_I64(dts, 1);
        TEST_ASSERT_EQ_U64(tl.resyncs, 1);

        shift = tl.offset + 90000;

        /* interleaved[1] and [2] are the two frames just mapped */
        for (i = 3; i < sizeof(interleaved) / sizeof(interleaved[0]); i++) {
            TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, interleaved[i].type,
                                                      interleaved[i].dts,
                                                      interleaved[i].dts,
                                                      &pts, &dts),
                               NGX_OK);
            TEST_ASSERT_EQ_I64(dts, interleaved[i].dts - 90000 + shift);
        }

        TEST_ASSERT_EQ_U64(tl.resyncs, 1);
    }

    TEST_CASE("a regression within one track is still corrected");
    {
        int64_t  video_last, audio_last;

        /* audio's clock steps back by a second while video carries on */
        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 105015, 105015, &pts,
                                                  &dts),
                           NGX_OK);
        video_last = dts;
        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, A, 103360, 103360, &pts,
                                                  &dts),
                           NGX_OK);
        audio_last = dts;
        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, A, 13360, 13360, &pts,
                                                  &dts),
                           NGX_OK);
        TEST_ASSERT_EQ_U64(tl.resyncs, 2);
        TEST_ASSERT(dts > audio_last);

        /* re-anchored after every lane, so video does not regress either */
        TEST_ASSERT_EQ_I64(dts, video_last + 1);
        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 15015, 15015, &pts,
                                                  &dts),
                           NGX_OK);
        TEST_ASSERT(dts > video_last);
        TEST_ASSERT_EQ_U64(tl.resyncs, 2);
    }

    TEST_CASE("a switch anchors after the highest DTS of any track");
    ngx_media_timeline_discontinuity(&tl);
    {
        int64_t  highest = tl.last_program_dts;

        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, A, 500, 500, &pts,
                                                  &dts),
                           NGX_OK);
        TEST_ASSERT_EQ_I64(dts, highest + 1);
    }

    TEST_CASE("an unknown media type has a lane of its own");
    {
        int64_t  before = tl.resyncs;

        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, 99, 400, 400, &pts,
                                                  &dts),
                           NGX_OK);
        TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, 99, 300, 300, &pts,
                                                  &dts),
                           NGX_OK);
        TEST_ASSERT_EQ_U64(tl.resyncs, (uint64_t) before + 1);
    }

    TEST_CASE("NULL tolerance");
    TEST_ASSERT_EQ_INT(ngx_media_timeline_map(NULL, V, 0, 0, &pts, &dts),
                       NGX_ERROR);
    TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 0, 0, NULL, &dts),
                       NGX_ERROR);
    TEST_ASSERT_EQ_INT(ngx_media_timeline_map(&tl, V, 0, 0, &pts, NULL),
                       NGX_ERROR);
    ngx_media_timeline_discontinuity(NULL);

    TEST_LEAKS();

    TEST_MAIN_END();
}
