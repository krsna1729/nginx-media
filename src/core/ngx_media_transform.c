#include "ngx_media_transform.h"

ngx_int_t
ngx_media_prepared_feed_init(ngx_media_prepared_feed_t *feed, uint64_t id,
    uint64_t epoch, const ngx_media_feed_conf_t *conf, ngx_log_t *log)
{
    if (feed == NULL || conf == NULL || id == 0 || epoch == 0) {
        return NGX_ERROR;
    }

    ngx_memzero(feed, sizeof(*feed));

    if (ngx_media_feed_init(&feed->feed, conf, log) != NGX_OK) {
        return NGX_ERROR;
    }

    feed->id = id;
    feed->epoch = epoch;
    feed->active = 1;

    return NGX_OK;
}

void
ngx_media_prepared_feed_destroy(ngx_media_prepared_feed_t *feed)
{
    if (feed == NULL) {
        return;
    }

    ngx_media_feed_destroy(&feed->feed);
    ngx_memzero(feed, sizeof(*feed));
}

ngx_int_t
ngx_media_prepared_feed_publish(ngx_media_prepared_feed_t *feed,
    const ngx_media_frame_t *frame, ngx_msec_t now)
{
    if (feed == NULL || !feed->active || frame == NULL) {
        return NGX_ERROR;
    }

    return ngx_media_feed_publish(&feed->feed, frame, now);
}
