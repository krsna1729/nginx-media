#ifndef NGX_MEDIA_POLICY_H
#define NGX_MEDIA_POLICY_H

#include "ngx_media_platform.h"
#include "ngx_media.h"
#include "ngx_media_executor.h"

/*
 * Selection policy (goal doc 8).
 *
 * These are platform defaults: they are set from configuration once, in the
 * master, and inherited by every worker through the cycle pool.
 *
 *   failure_timeout   a connected-but-silent or frozen source is failed after
 *                     this long without media progress
 *   recovery_timeout  a failed source must show good evidence for this long
 *                     before it becomes eligible again (hysteresis)
 *   switch_keyframe   require a decodable boundary for switches
 *   switchback        auto | manual | never
 */

typedef struct {
    ngx_msec_t   failure_timeout;
    ngx_msec_t   recovery_timeout;
    ngx_flag_t   switch_keyframe;
    ngx_uint_t   switchback;
    ngx_uint_t   srt_egress_workers;
    ngx_uint_t   hls_push_egress_workers;
    ngx_int_t    owner_directory_limit;
    ngx_uint_t   stream_limit;
    ngx_uint_t   source_limit;
    ngx_uint_t   destination_limit;

    /* static outputs applied to every stream (per-stream configuration
     * arrives with the stream database) */
    ngx_str_t    hls_path;
    ngx_str_t    ingest_secret_path;   /* media_ingest_secret */
    ngx_str_t    record_program_path;
    ngx_str_t    record_raw_path;
    ngx_str_t    record_iso_path;
    ngx_str_t    record_iso_source;   /* publisher identity for the ISO tap */
    ngx_media_executor_conf_t transform_executor;
} ngx_media_policy_t;

#define NGX_MEDIA_POLICY_FAILURE_TIMEOUT_DEFAULT 1500
#define NGX_MEDIA_POLICY_RECOVERY_TIMEOUT_DEFAULT 10000

#define NGX_MEDIA_STREAM_LIMIT_DEFAULT       256
#define NGX_MEDIA_SOURCE_LIMIT_DEFAULT       4096
#define NGX_MEDIA_DESTINATION_LIMIT_DEFAULT  4096
#define NGX_MEDIA_MODEL_STREAM               0
#define NGX_MEDIA_MODEL_SOURCE               1
#define NGX_MEDIA_MODEL_DESTINATION          2

/* Worker-local live allocation counts, including retired retained objects. */
ngx_uint_t ngx_media_model_available(ngx_uint_t kind);
ngx_uint_t ngx_media_model_room(ngx_uint_t kind);
ngx_int_t ngx_media_model_admit(ngx_uint_t kind);
void ngx_media_model_release(ngx_uint_t kind);
ngx_uint_t ngx_media_model_count(ngx_uint_t kind);

#define NGX_MEDIA_EGRESS_WORKERS_UNSET ((ngx_uint_t) -1)
/* configured core policy, with a default fallback for unit/runtime callers */
ngx_media_policy_t *ngx_media_policy_get(ngx_cycle_t *cycle);
ngx_media_policy_t *ngx_media_policy_init(ngx_media_policy_t *policy);

#endif /* NGX_MEDIA_POLICY_H */
