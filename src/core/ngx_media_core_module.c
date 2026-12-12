/*
 * nginx-media core module registration and platform policy.
 *
 * The module owns the selection policy that every worker inherits:
 *
 *   media_failover_failure_timeout 1s;
 *   media_failover_recovery_timeout 10s;
 *   media_failover_switch_keyframe on;
 *   media_failover_switchback auto|manual|never;
 *
 * The protocol modules, the selector and the control API are added in later
 * phases; this file is the single place where the module is registered with
 * the NGINX module system.
 */

#include "ngx_media_platform.h"
#include "ngx_media.h"
#include "ngx_media_owner_dir.h"
#include "ngx_media_route.h"
#include "ngx_media_policy.h"
#include "ngx_media_egress_manager.h"
#include "ngx_media_key.h"
#include "ngx_media_dns.h"
#include <ngx_process_cycle.h>

#include <openssl/crypto.h>
#include <openssl/rand.h>

static void *ngx_media_core_create_conf(ngx_cycle_t *cycle);
static char *ngx_media_core_init_conf(ngx_cycle_t *cycle, void *conf);
static ngx_int_t ngx_media_core_init_module(ngx_cycle_t *cycle);
static ngx_int_t ngx_media_core_init_process(ngx_cycle_t *cycle);
static void ngx_media_core_exit_process(ngx_cycle_t *cycle);

/*
 * The deployment secret every ingest key is derived under.  It lives in the
 * process, not in the graph: the graph is replicated to every worker and
 * written to the shared directory, and a secret there would be a secret in
 * every dump of it.  Loaded once before the workers fork, so they inherit it
 * and no worker reads the file itself.
 */
static u_char   ngx_media_key_master[NGX_MEDIA_KEY_MASTER_LEN];
static size_t   ngx_media_key_master_len;

const u_char *
ngx_media_ingest_secret(size_t *len)
{
    if (len != NULL) {
        *len = ngx_media_key_master_len;
    }

    return ngx_media_key_master_len == 0 ? NULL : ngx_media_key_master;
}

ngx_int_t
ngx_media_ingest_secret_load(const ngx_str_t *path, ngx_log_t *log)
{
    u_char    buf[NGX_MEDIA_KEY_MASTER_LEN];
    ngx_fd_t  fd;
    ssize_t   n;
    size_t    nread, nwritten;
    ngx_err_t err;
    ngx_int_t rc;

    if (path == NULL || path->len == 0) {
        return NGX_ERROR;
    }

    ngx_memzero(ngx_media_key_master, sizeof(ngx_media_key_master));
    ngx_media_key_master_len = 0;
    fd = ngx_open_file(path->data, NGX_FILE_RDONLY, NGX_FILE_OPEN, 0);

    if (fd == NGX_INVALID_FILE) {
        err = ngx_errno;

        if (err != NGX_ENOENT) {
            ngx_log_error(NGX_LOG_ERR, log, err,
                          "media: could not open the ingest secret at %V",
                          path);
            return NGX_ERROR;
        }

        /*
         * First start: make one.  Exclusive creation preserves an existing
         * secret if another process wins the race after our read-open.
         */
        if (RAND_bytes(ngx_media_key_master, NGX_MEDIA_KEY_MASTER_LEN) != 1) {
            ngx_log_error(NGX_LOG_ERR, log, 0,
                          "media: could not generate the ingest secret");
            ngx_memzero(ngx_media_key_master,
                        sizeof(ngx_media_key_master));
            return NGX_ERROR;
        }

        fd = ngx_open_file(path->data, NGX_FILE_WRONLY,
                           NGX_FILE_CREATE_OR_OPEN | O_EXCL, 0600);

        if (fd == NGX_INVALID_FILE) {
            err = ngx_errno;

            if (err != NGX_EEXIST) {
                ngx_log_error(NGX_LOG_ERR, log, err,
                              "media: could not create the ingest secret at %V",
                              path);
                ngx_memzero(ngx_media_key_master,
                            sizeof(ngx_media_key_master));
                return NGX_ERROR;
            }

            fd = ngx_open_file(path->data, NGX_FILE_RDONLY, NGX_FILE_OPEN, 0);

            if (fd == NGX_INVALID_FILE) {
                err = ngx_errno;
                ngx_log_error(NGX_LOG_ERR, log, err,
                              "media: could not open the ingest secret at %V",
                              path);
                ngx_memzero(ngx_media_key_master,
                            sizeof(ngx_media_key_master));
                return NGX_ERROR;
            }

        } else {
            nwritten = 0;

            while (nwritten < sizeof(ngx_media_key_master)) {
                n = ngx_write_fd(fd, ngx_media_key_master + nwritten,
                                 sizeof(ngx_media_key_master) - nwritten);

                if (n == NGX_ERROR) {
                    err = ngx_errno;
                    if (err == NGX_EINTR) {
                        continue;
                    }
                    break;
                }

                if (n == 0) {
                    break;
                }

                nwritten += (size_t) n;
            }

            rc = ngx_close_file(fd);

            if (nwritten != sizeof(ngx_media_key_master)
                || rc == NGX_FILE_ERROR)
            {
                err = ngx_errno;
                ngx_memzero(ngx_media_key_master,
                            sizeof(ngx_media_key_master));

                if (ngx_delete_file(path->data) == NGX_FILE_ERROR) {
                    ngx_log_error(NGX_LOG_ERR, log, ngx_errno,
                                  "media: could not remove the incomplete "
                                  "ingest secret at %V", path);
                }

                ngx_log_error(NGX_LOG_ERR, log, err,
                              "media: could not write the ingest secret at %V",
                              path);
                return NGX_ERROR;
            }

            ngx_media_key_master_len = NGX_MEDIA_KEY_MASTER_LEN;

            ngx_log_error(NGX_LOG_NOTICE, log, 0,
                          "media: generated the ingest secret at %V", path);
            return NGX_OK;
        }
    }

    nread = 0;

    while (nread < sizeof(buf)) {
        n = ngx_read_fd(fd, buf + nread, sizeof(buf) - nread);

        if (n == NGX_ERROR) {
            err = ngx_errno;
            if (err == NGX_EINTR) {
                continue;
            }

            ngx_close_file(fd);
            ngx_log_error(NGX_LOG_ERR, log, err,
                          "media: could not read the ingest secret at %V",
                          path);
            ngx_memzero(buf, sizeof(buf));
            ngx_memzero(ngx_media_key_master,
                        sizeof(ngx_media_key_master));
            return NGX_ERROR;
        }

        if (n == 0) {
            break;
        }

        nread += (size_t) n;
    }

    ngx_close_file(fd);

    if (nread < sizeof(buf)) {
        ngx_log_error(NGX_LOG_ERR, log, 0,
                      "media: the ingest secret at %V must contain at least "
                      "%uz bytes", path, sizeof(buf));
        ngx_memzero(buf, sizeof(buf));
        ngx_memzero(ngx_media_key_master,
                    sizeof(ngx_media_key_master));
        return NGX_ERROR;
    }

    ngx_memcpy(ngx_media_key_master, buf, sizeof(buf));
    ngx_memzero(buf, sizeof(buf));
    ngx_media_key_master_len = NGX_MEDIA_KEY_MASTER_LEN;

    ngx_log_error(NGX_LOG_NOTICE, log, 0,
                  "media: loaded the ingest secret from %V", path);

    return NGX_OK;
}

static char *ngx_media_failure_timeout_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static char *ngx_media_recovery_timeout_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static char *ngx_media_switchback_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static char *ngx_media_hls_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static char *ngx_media_record_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static char *ngx_media_record_iso_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static char *ngx_media_transform_ffmpeg_cmd(ngx_conf_t *cf,
    ngx_command_t *cmd, void *conf);
static char *ngx_media_transform_profile_cmd(ngx_conf_t *cf,
    ngx_command_t *cmd, void *conf);
static ngx_int_t ngx_media_parse_msec(const ngx_str_t *value,
    ngx_msec_t *out);
static char *ngx_media_egress_workers_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);
static char *ngx_media_object_limit_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf);

/*
 * Failover timeouts are sub-second quantities, so unlike nginx's own time
 * parser a bare number means milliseconds; the usual unit suffixes are also
 * accepted ("700" and "700ms" are the same, "2s" is 2000).
 */
static ngx_int_t
ngx_media_parse_msec(const ngx_str_t *value, ngx_msec_t *out)
{
    ngx_int_t  n;
    time_t     t;

    if (value->len == 0) {
        return NGX_ERROR;
    }

    if (value->len > 2 && value->data[value->len - 2] == 'm'
        && value->data[value->len - 1] == 's')
    {
        n = ngx_atoi(value->data, value->len - 2);

        if (n == NGX_ERROR || n < 0) {
            return NGX_ERROR;
        }

        *out = (ngx_msec_t) n;

        return NGX_OK;
    }

    if (value->data[value->len - 1] < '0' || value->data[value->len - 1] > '9')
    {
        t = ngx_parse_time((ngx_str_t *) value, 0);

        if (t == NGX_ERROR || t < 0) {
            return NGX_ERROR;
        }

        *out = (ngx_msec_t) t;

        return NGX_OK;
    }

    n = ngx_atoi(value->data, value->len);

    if (n == NGX_ERROR || n < 0) {
        return NGX_ERROR;
    }

    *out = (ngx_msec_t) n;

    return NGX_OK;
}

static ngx_command_t ngx_media_core_commands[] = {

    { ngx_string("media_owner_directory_limit"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_conf_set_num_slot, 0,
      offsetof(ngx_media_policy_t, owner_directory_limit), NULL },
    { ngx_string("media_stream_limit"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_object_limit_cmd, 0,
      offsetof(ngx_media_policy_t, stream_limit), NULL },
    { ngx_string("media_source_limit"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_object_limit_cmd, 0,
      offsetof(ngx_media_policy_t, source_limit), NULL },
    { ngx_string("media_destination_limit"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_object_limit_cmd, 0,
      offsetof(ngx_media_policy_t, destination_limit), NULL },

    { ngx_string("media_failover_failure_timeout"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_failure_timeout_cmd,
      0,
      0,
      NULL },

    { ngx_string("media_failover_recovery_timeout"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_recovery_timeout_cmd,
      0,
      0,
      NULL },

    { ngx_string("media_failover_switch_keyframe"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_FLAG,
      ngx_conf_set_flag_slot,
      0,
      offsetof(ngx_media_policy_t, switch_keyframe),
      NULL },

    { ngx_string("media_failover_switchback"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_switchback_cmd,
      0,
      0,
      NULL },

    { ngx_string("media_ingest_secret"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_conf_set_str_slot,
      0,
      offsetof(ngx_media_policy_t, ingest_secret_path),
      NULL },

    { ngx_string("media_hls"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_hls_cmd,
      0,
      0,
      NULL },

    { ngx_string("media_record"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_record_cmd,
      offsetof(ngx_media_policy_t, record_program_path),
      0,
      NULL },

    { ngx_string("media_record_raw"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_record_cmd,
      offsetof(ngx_media_policy_t, record_raw_path),
      0,
      NULL },

    { ngx_string("media_record_iso"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE2,
      ngx_media_record_iso_cmd,
      0,
      0,
      NULL },

    { ngx_string("media_transform_ffmpeg"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE1,
      ngx_media_transform_ffmpeg_cmd,
      0,
      0,
      NULL },

    { ngx_string("media_transform_profile"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE4,
      ngx_media_transform_profile_cmd,
      0,
      0,
      NULL },


    { ngx_string("media_egress_workers"),
      NGX_MAIN_CONF|NGX_DIRECT_CONF|NGX_CONF_TAKE2,
      ngx_media_egress_workers_cmd,
      0,
      0,
      NULL },
      ngx_null_command
};

static ngx_core_module_t ngx_media_core_module_ctx = {
    ngx_string("media"),
    ngx_media_core_create_conf,
    ngx_media_core_init_conf
};

ngx_module_t ngx_media_core_module = {
    NGX_MODULE_V1,
    &ngx_media_core_module_ctx,  /* module context */
    ngx_media_core_commands,     /* module directives */
    NGX_CORE_MODULE,             /* module type */
    NULL,                        /* init master */
    ngx_media_core_init_module,  /* init module: master, before forking */
    ngx_media_core_init_process, /* init process */
    NULL,                        /* init thread */
    NULL,                        /* exit thread */
    ngx_media_core_exit_process, /* exit process */
    NULL,                        /* exit master */
    NGX_MODULE_V1_PADDING
};

static ngx_int_t
ngx_media_core_init_process(ngx_cycle_t *cycle)
{
    if (ngx_process != NGX_PROCESS_HELPER && ngx_media_dns_start() != NGX_OK) {
        ngx_log_error(NGX_LOG_WARN, cycle->log, 0,
                      "media: could not start egress DNS resolver");
    }
    return NGX_OK;
}

static void
ngx_media_core_exit_process(ngx_cycle_t *cycle)
{
    (void) cycle;
    ngx_media_dns_stop();
}

static void *
ngx_media_core_create_conf(ngx_cycle_t *cycle)
{
    ngx_media_policy_t  *policy;

    policy = ngx_pcalloc(cycle->pool, sizeof(ngx_media_policy_t));
    if (policy == NULL) {
        return NULL;
    }

    ngx_media_policy_init(policy);
    policy->owner_directory_limit = NGX_CONF_UNSET;
    return policy;
}

static char *
ngx_media_core_init_conf(ngx_cycle_t *cycle, void *conf)
{
    ngx_media_policy_t *policy = conf;
    ngx_media_policy_t *previous = cycle->old_cycle->conf_ctx == NULL ? NULL
        : (ngx_media_policy_t *) cycle->old_cycle->conf_ctx[ngx_media_core_module.index];

    ngx_conf_init_value(policy->owner_directory_limit, NGX_MEDIA_OWNER_DIR_SLOTS);
    if (policy->owner_directory_limit < 1
        || policy->owner_directory_limit > NGX_MEDIA_OWNER_DIR_SLOTS)
    {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0,
                      "media_owner_directory_limit must be between 1 and %d",
                      NGX_MEDIA_OWNER_DIR_SLOTS);
        return NGX_CONF_ERROR;
    }

    if (previous != NULL
        && policy->owner_directory_limit != previous->owner_directory_limit)
    {
        ngx_log_error(NGX_LOG_EMERG, cycle->log, 0,
                      "changing media_owner_directory_limit requires a restart");
        return NGX_CONF_ERROR;
    }

    /*
     * init_module failures terminate the master; configuration failures keep
     * its active cycle.  Allocate the new routing matrix here so descriptor
     * exhaustion rejects a reload without retiring the old generation.
     */
    if (ngx_media_route_master_init(cycle, cycle->log) != NGX_OK) {
        return NGX_CONF_ERROR;
    }

    return NGX_CONF_OK;
}

static char *
ngx_media_object_limit_cmd(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_str_t  *value = cf->args->elts;
    ngx_uint_t *slot = (ngx_uint_t *) ((u_char *) conf + cmd->offset);
    uint32_t    n = 0;
    size_t      i;
    uint32_t    digit;

    if (value[1].len == 0) {
        return "must be a finite uint32 integer";
    }
    for (i = 0; i < value[1].len; i++) {
        if (value[1].data[i] < '0' || value[1].data[i] > '9') {
            return "must be a finite uint32 integer";
        }
        digit = value[1].data[i] - '0';
        if (n > (UINT32_MAX - digit) / 10) {
            return "must be a finite uint32 integer";
        }
        n = n * 10 + digit;
    }
    if (cmd->offset == offsetof(ngx_media_policy_t, stream_limit)
        && n > NGX_MEDIA_STREAM_LIMIT_DEFAULT)
    {
        return "must not exceed 256 streams per worker";
    }
    *slot = n;
    return NGX_CONF_OK;
}

static char *
ngx_media_failure_timeout_cmd(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_media_policy_t  *policy = conf;
    ngx_str_t           *value;
    ngx_msec_t           duration;

    (void) cmd;

    value = cf->args->elts;

    if (ngx_media_parse_msec(&value[1], &duration) != NGX_OK) {
        return "invalid duration";
    }

    policy->failure_timeout = duration;

    return NGX_CONF_OK;
}

static char *
ngx_media_recovery_timeout_cmd(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_media_policy_t  *policy = conf;
    ngx_str_t           *value;
    ngx_msec_t           duration;

    (void) cmd;

    value = cf->args->elts;

    if (ngx_media_parse_msec(&value[1], &duration) != NGX_OK) {
        return "invalid duration";
    }

    policy->recovery_timeout = duration;

    return NGX_CONF_OK;
}

static char *
ngx_media_switchback_cmd(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_media_policy_t  *policy = conf;
    ngx_str_t           *value;

    (void) cmd;

    value = cf->args->elts;

    if (value[1].len == sizeof("auto") - 1
        && ngx_memcmp(value[1].data, "auto", sizeof("auto") - 1) == 0)
    {
        policy->switchback = NGX_MEDIA_SWITCHBACK_AUTO;

    } else if (value[1].len == sizeof("manual") - 1
               && ngx_memcmp(value[1].data, "manual", sizeof("manual") - 1)
                  == 0)
    {
        policy->switchback = NGX_MEDIA_SWITCHBACK_MANUAL;

    } else if (value[1].len == sizeof("never") - 1
               && ngx_memcmp(value[1].data, "never", sizeof("never") - 1) == 0)
    {
        policy->switchback = NGX_MEDIA_SWITCHBACK_NEVER;

    } else {
        return "must be auto, manual or never";
    }

    return NGX_CONF_OK;
}

/*
 * Output paths point into the configuration pool, which outlives every worker:
 * the policy struct is created in that pool and inherited across the fork.
 */
static char *
ngx_media_hls_cmd(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_media_policy_t  *policy = conf;
    ngx_str_t           *value = cf->args->elts;

    (void) cmd;

    if (value[1].len == 0) {
        return "must not be empty";
    }

    policy->hls_path = value[1];

    return NGX_CONF_OK;
}

static ngx_uint_t
ngx_media_record_same_file(const ngx_str_t *a, const ngx_str_t *b)
{
    return a->len == b->len && b->len > 0
           && ngx_memcmp(a->data, b->data, a->len) == 0;
}

static char *
ngx_media_record_cmd(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_str_t  *value = cf->args->elts;
    ngx_str_t  *slot = (ngx_str_t *) ((char *) conf + cmd->conf);

    if (value[1].len == 0) {
        return "must not be empty";
    }

    /*
     * A recording names a file; a directory leaves no file name to record
     * into, and every program would fail its output setup on each visit.
     */
    if (value[1].data[value[1].len - 1] == '/') {
        return "must name a file, not a directory";
    }

    if (cmd->conf == offsetof(ngx_media_policy_t, record_program_path)
        && ngx_media_record_same_file(&value[1],
               &((ngx_media_policy_t *) conf)->record_iso_path))
    {
        return "names the media_record_iso file: both record each program "
               "to <dir>/<application>/<name>/<file>";
    }

    *slot = value[1];

    return NGX_CONF_OK;
}

static char *
ngx_media_record_iso_cmd(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_media_policy_t  *policy = conf;
    ngx_str_t           *value = cf->args->elts;

    (void) cmd;

    if (value[1].len == 0 || value[2].len == 0) {
        return "must not be empty";
    }

    if (value[2].data[value[2].len - 1] == '/') {
        return "must name a file, not a directory";
    }

    if (ngx_media_record_same_file(&value[2], &policy->record_program_path)) {
        return "names the media_record file: both record each program to "
               "<dir>/<application>/<name>/<file>";
    }

    policy->record_iso_source = value[1];
    policy->record_iso_path = value[2];

    return NGX_CONF_OK;
}

static char *
ngx_media_transform_ffmpeg_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_media_policy_t  *policy = conf;
    ngx_str_t           *value = cf->args->elts;

    (void) cmd;

    if (value[1].len == 0
        || value[1].len >= NGX_MEDIA_EXECUTOR_MAX_EXECUTABLE)
    {
        return "must be a non-empty executable path shorter than 4096 bytes";
    }

    policy->transform_executor.executable = value[1];

    return NGX_CONF_OK;
}

static char *
ngx_media_transform_profile_cmd(ngx_conf_t *cf, ngx_command_t *cmd,
    void *conf)
{
    ngx_media_policy_t  *policy = conf;
    ngx_str_t           *value = cf->args->elts;
    ngx_int_t            n[4];
    ngx_uint_t           i;

    (void) cmd;

    for (i = 0; i < 4; i++) {
        n[i] = ngx_atoi(value[i + 1].data, value[i + 1].len);

        if (n[i] <= 0) {
            return "profile values must be positive integers";
        }
    }

    if (n[0] > 8192 || n[1] > 8192
        || n[2] > 100000000 || n[3] > 10000000)
    {
        return "profile exceeds transform bounds";
    }

    policy->transform_executor.width = (ngx_uint_t) n[0];
    policy->transform_executor.height = (ngx_uint_t) n[1];
    policy->transform_executor.video_bitrate = (ngx_uint_t) n[2];
    policy->transform_executor.audio_bitrate = (ngx_uint_t) n[3];

    return NGX_CONF_OK;
}

static char *
ngx_media_egress_workers_cmd(ngx_conf_t *cf, ngx_command_t *cmd, void *conf)
{
    ngx_media_policy_t  *policy = conf;
    ngx_str_t           *value = cf->args->elts;
    ngx_uint_t          *slot, maximum;
    ngx_int_t            workers;

    (void) cmd;

    if (value[1].len == sizeof("srt") - 1
        && ngx_memcmp(value[1].data, "srt", sizeof("srt") - 1) == 0)
    {
        slot = &policy->srt_egress_workers;
        maximum = 16;

    } else if (value[1].len == sizeof("hls_push") - 1
               && ngx_memcmp(value[1].data, "hls_push",
                             sizeof("hls_push") - 1) == 0)
    {
        slot = &policy->hls_push_egress_workers;
        maximum = 4;

    } else {
        return "engine must be srt or hls_push";
    }

    if (*slot != NGX_MEDIA_EGRESS_WORKERS_UNSET) {
        return "is duplicate";
    }

    if (value[2].len == sizeof("adaptive") - 1
        && ngx_memcmp(value[2].data, "adaptive",
                      sizeof("adaptive") - 1) == 0)
    {
        *slot = 0;
        return NGX_CONF_OK;
    }

    workers = ngx_atoi(value[2].data, value[2].len);
    if (workers < 1 || workers > (ngx_int_t) maximum) {
        return "worker count must be within the engine's fixed pool";
    }

    *slot = (ngx_uint_t) workers;

    return NGX_CONF_OK;
}

static ngx_int_t
ngx_media_core_init_module(ngx_cycle_t *cycle)
{
    {
        /*
         * Before the workers fork: the secret is loaded once and inherited,
         * so every worker derives the same key for the same source and no
         * worker reads the file itself.
         */
        ngx_media_policy_t  *policy;

        policy = ngx_media_policy_get(cycle);

        if (policy != NULL && policy->ingest_secret_path.len != 0
            && ngx_media_ingest_secret_load(&policy->ingest_secret_path,
                                            cycle->log)
                != NGX_OK)
        {
            return NGX_ERROR;
        }
    }

    /*
     * A dynamic build uses the host's libssl, so the build cannot promise
     * post-quantum TLS: report what this process actually runs with.
     */
    if (OpenSSL_version_num() < 0x30500000L) {
        ngx_log_error(NGX_LOG_WARN, cycle->log, 0,
                      "media: %s in use; TLS key exchange is not "
                      "post-quantum (hybrid ML-KEM needs OpenSSL 3.5 or "
                      "newer)", OpenSSL_version(OPENSSL_VERSION));

    } else {
        ngx_log_error(NGX_LOG_NOTICE, cycle->log, 0,
                      "media: %s in use; TLS 1.3 offers hybrid ML-KEM key "
                      "exchange", OpenSSL_version(OPENSSL_VERSION));
    }

    ngx_media_policy_t  *policy;

    policy = ngx_media_policy_get(cycle);
    if (policy == NULL) {
        return NGX_ERROR;
    }

    ngx_media_egress_manager_fixed_workers_set(
        NGX_MEDIA_EGRESS_ENGINE_SRT_SHARD,
        policy->srt_egress_workers == NGX_MEDIA_EGRESS_WORKERS_UNSET
            ? 0 : policy->srt_egress_workers);
    ngx_media_egress_manager_fixed_workers_set(
        NGX_MEDIA_EGRESS_ENGINE_HLS_UPLOAD_POOL,
        policy->hls_push_egress_workers == NGX_MEDIA_EGRESS_WORKERS_UNSET
            ? 0 : policy->hls_push_egress_workers);

    /*
     * The shared owner directory is allocated in the master before workers are
     * forked, so every worker inherits the same pages (goal doc 22).  It holds
     * small bookkeeping only: owner slot and pid, generation, heartbeat.
     */
    if (ngx_media_owner_dir_shm_create(cycle, policy->owner_directory_limit,
                                       cycle->log) != NGX_OK) {
        return NGX_ERROR;
    }

    return NGX_OK;
}
