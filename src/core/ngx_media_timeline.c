#include "ngx_media_timeline.h"

void
ngx_media_timeline_init(ngx_media_timeline_t *timeline)
{
    if (timeline == NULL) {
        return;
    }

    ngx_memzero(timeline, sizeof(ngx_media_timeline_t));
}

void
ngx_media_timeline_discontinuity(ngx_media_timeline_t *timeline)
{
    if (timeline == NULL) {
        return;
    }

    timeline->switches++;
    timeline->anchored = 0;
}

ngx_int_t
ngx_media_timeline_map(ngx_media_timeline_t *timeline, ngx_uint_t media_type,
    int64_t source_pts, int64_t source_dts, int64_t *program_pts,
    int64_t *program_dts)
{
    int64_t     dts, floor;
    ngx_uint_t  lane;

    if (timeline == NULL || program_pts == NULL || program_dts == NULL) {
        return NGX_ERROR;
    }

    lane = (media_type < NGX_MEDIA_TIMELINE_LANES) ? media_type : 0;

    if (!timeline->anchored) {
        if (timeline->switches == 0) {
            /* the first frame of the program defines t = 0 */
            timeline->offset = -source_dts;

        } else {
            timeline->offset = timeline->last_program_dts + 1 - source_dts;
        }

        timeline->anchored = 1;
    }

    dts = source_dts + timeline->offset;

    /*
     * A lane never goes backwards and nothing maps before t = 0.  Another
     * lane's DTS is not a floor: interleaved tracks do not advance together.
     */
    floor = (timeline->lanes & (1u << lane)) ? timeline->lane_dts[lane] + 1
                                             : 0;

    if (dts < floor) {
        /*
         * Source clock discontinuity or drift: re-anchor after every lane so
         * the tracks, which share the clock that jumped, do not regress either.
         */
        timeline->offset = timeline->last_program_dts + 1 - source_dts;
        timeline->resyncs++;

        dts = source_dts + timeline->offset;
    }

    timeline->lane_dts[lane] = dts;
    timeline->lanes |= 1u << lane;

    if (dts > timeline->last_program_dts) {
        timeline->last_program_dts = dts;
    }

    *program_pts = source_pts + timeline->offset;
    *program_dts = dts;

    return NGX_OK;
}
