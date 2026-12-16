#ifndef NGX_MEDIA_TRANSFORM_H
#define NGX_MEDIA_TRANSFORM_H

#include "ngx_media.h"

/*
 * Prepared output feed.  Decoded media stays inside the worker; the prepared
 * feed is the bounded handoff from the runtime output pass to the egress
 * reader and the external executor.
 */

typedef struct {
    uint64_t              id;
    uint64_t              epoch;
    ngx_media_feed_t      feed;
    unsigned               active:1;
} ngx_media_prepared_feed_t;

ngx_int_t ngx_media_prepared_feed_init(ngx_media_prepared_feed_t *feed,
    uint64_t id, uint64_t epoch, const ngx_media_feed_conf_t *conf,
    ngx_log_t *log);
void ngx_media_prepared_feed_destroy(ngx_media_prepared_feed_t *feed);
ngx_int_t ngx_media_prepared_feed_publish(ngx_media_prepared_feed_t *feed,
    const ngx_media_frame_t *frame, ngx_msec_t now);

#endif /* NGX_MEDIA_TRANSFORM_H */
