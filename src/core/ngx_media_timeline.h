#ifndef NGX_MEDIA_TIMELINE_H
#define NGX_MEDIA_TIMELINE_H

#include "ngx_media.h"

/*
 * Timeline normalization (goal doc 7).
 *
 * Program time must remain monotonic across source switches:
 *
 *   offset = last_program_dts + 1 - first_new_source_dts
 *   program_dts = source_dts + offset
 *
 * where last_program_dts is the highest program DTS of any track, and the
 * composition offset must be preserved:
 *
 *   program_pts - program_dts == source_pts - source_dts
 *
 * One offset serves every track, so the tracks stay aligned.  The first
 * frame of a program maps to 0.  Monotonicity is checked per track lane
 * (media_type): interleaved audio and video carry DTS values that need not
 * advance across tracks, and they pass through unchanged.  A source clock
 * discontinuity inside one generation (a mapped DTS that would not advance
 * past its own lane's last, or that falls before 0) causes a re-anchor after
 * every lane instead of a regression: no track's program time goes
 * backwards, and the counter records the re-anchor.
 *
 * Timestamps are the raw 33-bit PES values; unwrapping and PCR-based pacing
 * belong to the caller, not here.
 */

void ngx_media_timeline_init(ngx_media_timeline_t *timeline);

/* a source switch or another explicit discontinuity: re-anchor on the next frame */
void ngx_media_timeline_discontinuity(ngx_media_timeline_t *timeline);

ngx_int_t ngx_media_timeline_map(ngx_media_timeline_t *timeline,
    ngx_uint_t media_type, int64_t source_pts, int64_t source_dts,
    int64_t *program_pts, int64_t *program_dts);

#endif /* NGX_MEDIA_TIMELINE_H */
