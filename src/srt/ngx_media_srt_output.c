#include "ngx_media_srt_output.h"
#include "ngx_media_egress_manager.h"
#include "ngx_media_dns.h"

#include <arpa/inet.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

/*
 * A destination owns one bounded subscriber queue and one caller session.
 * Egress shards are assigned by slot index modulo NGX_MEDIA_SRT_EGRESS_SHARDS.
 */
#define NGX_MEDIA_SRT_SEND_CHUNK          1316
#define NGX_MEDIA_SRT_FEED_MAX_UNITS      64
#define NGX_MEDIA_SRT_FEED_MAX_BYTES      (8 * 1024 * 1024)

#define NGX_MEDIA_SRT_DEST_RETRY          1000
#define NGX_MEDIA_SRT_DNS_TIMEOUT        5000
typedef struct {
    ngx_media_buf_t  *burst;
    size_t            len;
    uint64_t          route;
    unsigned          keyframe:1;
} ngx_media_srt_feed_unit_t;

typedef struct {
    ngx_media_srt_feed_unit_t  units[NGX_MEDIA_SRT_FEED_MAX_UNITS];
    uint64_t                   head;
    uint64_t                   tail;
    size_t                     bytes;
    uint64_t                   dropped;
    unsigned                   resync:1;
    pthread_mutex_t            mutex;
} ngx_media_srt_feed_queue_t;

typedef struct {
    uintptr_t    program;
    uint64_t     incarnation;
    uint64_t     token;
    ngx_uint_t   destinations;
    ngx_uint_t   per_shard[NGX_MEDIA_SRT_EGRESS_SHARDS];
    unsigned     used:1;
    unsigned     static_bound:1;
} ngx_media_srt_program_route_t;

typedef struct {
    ngx_media_srt_output_conf_t  conf;
    u_char                     *strings; /* immutable until connect/send drains */
    ngx_media_srt_queue_t        queue;
    ngx_media_srt_session_t     *session;
    ngx_media_srt_session_t     *pending;  /* a connect still in progress */
    ngx_media_srt_session_t     *closing;  /* pending close owned by reaper */
    ngx_media_dns_query_t       *dns;
    ngx_media_buf_t             *inflight_burst;
    pthread_mutex_t              mutex;
    ngx_uint_t                   shard;
    ngx_uint_t                   running;
    ngx_uint_t                   used;
    ngx_uint_t                   sending;
    ngx_uint_t                   connecting;
    uint64_t                     route;
    uint64_t                     epoch;
    uint64_t                     cursor;
    uint64_t                     inflight_sequence;
    size_t                       inflight_len;
    size_t                       inflight_offset;
    uint64_t                     sent_bytes;
    uint64_t                     sent_bursts;
    uint64_t                     blocked_sends;
    uint64_t                     retransmitted_packets;
    uint64_t                     reconnects;
    uint64_t                     transport_errors;
    uint64_t                     reported_bytes;
    uint64_t                     reported_dropped;
    uint64_t                     reported_errors;
    uint64_t                     reported_blocked;
    uint64_t                     reported_reconnects;
    ngx_msec_t                   retry_at;
    ngx_msec_t                   connect_deadline;
    ngx_msec_t                   stats_at;
    ngx_msec_t                   egress_at;
} ngx_media_srt_output_t;
typedef struct {
    ngx_media_srt_outputs_t     *outs;
    ngx_media_srt_feed_queue_t   feed;
    pthread_t                    thread;
    ngx_uint_t                   id;
    uint64_t                     last_cpu_ns;
    pthread_mutex_t              lane_mutex;
    pthread_mutex_t              wake_mutex;
    pthread_cond_t               wake_cond;
    uint64_t                     wake_generation;
    ngx_uint_t                   active_slots[NGX_MEDIA_SRT_MAX_OUTPUTS / NGX_MEDIA_SRT_EGRESS_SHARDS + 1];
    ngx_uint_t                   nactive;
} ngx_media_srt_sender_t;

struct ngx_media_srt_outputs_s {
    ngx_media_srt_output_t         *destinations;
    ngx_media_srt_program_route_t   routes[NGX_MEDIA_SRT_MAX_OUTPUTS];
    ngx_uint_t                      count;
    ngx_uint_t                      static_slots[NGX_MEDIA_SRT_MAX_OUTPUTS];
    ngx_uint_t                      static_count;
    uint64_t                        route_next_token;
    pthread_rwlock_t                destinations_lock;
    ngx_media_srt_sender_t          shards[NGX_MEDIA_SRT_EGRESS_SHARDS];
    ngx_uint_t                      nthreads;
    pthread_t                      reaper;
    pthread_mutex_t                close_mutex;
    pthread_cond_t                 close_cond;
    ngx_media_srt_output_t         *close_queue[NGX_MEDIA_SRT_MAX_OUTPUTS];
    ngx_uint_t                     close_head, close_count;
    ngx_uint_t                     close_started;
    ngx_uint_t                     close_stopping;
    ngx_atomic_t                  active_senders;
    uint64_t                        last_adapt_ns;
    ngx_uint_t                      cpu_sampled;
    ngx_uint_t                      mux_groups;

    ngx_media_srt_out_event_t      *events;
    ngx_uint_t                      events_capacity;
    ngx_atomic_t                    stopping;
    uint64_t                        events_head;
    uint64_t                        events_tail;
    pthread_mutex_t                 events_mutex;

    int                             notify_fd;
    ngx_log_t                      *log;
};

static u_char *
ngx_media_srt_output_strings(const ngx_media_srt_output_conf_t *src,
    ngx_media_srt_output_conf_t *dst, ngx_log_t *log)
{
    const ngx_str_t *values[4];
    ngx_str_t *copies[4];
    size_t total = 0, i;
    u_char *storage, *p;

    *dst = *src;
    values[0] = &src->application; copies[0] = &dst->application;
    values[1] = &src->stream; copies[1] = &dst->stream;
    values[2] = &src->host; copies[2] = &dst->host;
    values[3] = &src->streamid; copies[3] = &dst->streamid;
    for (i = 0; i < 4; i++) {
        if ((values[i]->len && values[i]->data == NULL)
            || values[i]->len == SIZE_MAX
            || total > SIZE_MAX - values[i]->len - 1)
        {
            return NULL;
        }
        total += values[i]->len + 1;
    }
    storage = ngx_alloc(total, log);
    if (storage == NULL) {
        return NULL;
    }
    p = storage;
    for (i = 0; i < 4; i++) {
        copies[i]->data = p;
        copies[i]->len = values[i]->len;
        if (values[i]->len) {
            ngx_memcpy(p, values[i]->data, values[i]->len);
        }
        p[values[i]->len] = '\0';
        p += values[i]->len + 1;
    }
    return storage;
}
static void
ngx_media_srt_lane_add_slot(ngx_media_srt_sender_t *sender, ngx_uint_t slot)
{
    ngx_uint_t  i;

    for (i = 0; i < sender->nactive; i++) {
        if (sender->active_slots[i] == slot) {
            return;
        }
    }
    if (sender->nactive < NGX_MEDIA_SRT_MAX_OUTPUTS / NGX_MEDIA_SRT_EGRESS_SHARDS + 1) {
        sender->active_slots[sender->nactive++] = slot;
    }
}

static void
ngx_media_srt_lane_remove_slot(ngx_media_srt_sender_t *sender, ngx_uint_t slot)
{
    ngx_uint_t  i;

    for (i = 0; i < sender->nactive; i++) {
        if (sender->active_slots[i] == slot) {
            sender->active_slots[i] = sender->active_slots[sender->nactive - 1];
            sender->nactive--;
            return;
        }
    }
}

static uint64_t ngx_media_srt_now_ns(void);

static void
ngx_media_srt_out_notify(ngx_media_srt_outputs_t *outs)
{
    uint64_t  one = 1;
    ssize_t   n;

    if (outs->notify_fd < 0) {
        return;
    }

    /*
     * A wakeup for the event loop.  A full pipe means the loop has not run
     * yet and is about to see the event anyway, so EAGAIN is success here -
     * but the result has to be read: glibc marks write() as warn_unused_result
     * and a build with -Werror rejects discarding it, which is how this was
     * found (GCC 13 on Ubuntu 24.04, the same toolchain CI uses).
     */
    n = write(outs->notify_fd, &one, sizeof(one));

    if (n < 0 && errno != EAGAIN && errno != EINTR && outs->log != NULL) {
        ngx_log_error(NGX_LOG_WARN, outs->log, ngx_errno,
                      "media: srt output wakeup failed");
    }
}

static void
ngx_media_srt_out_event_push(ngx_media_srt_outputs_t *outs,
    const ngx_media_srt_out_event_t *event)
{
    ngx_media_srt_out_event_t  *slot;

    (void) pthread_mutex_lock(&outs->events_mutex);

    if (outs->events_head - outs->events_tail < outs->events_capacity) {
        slot = &outs->events[outs->events_head % outs->events_capacity];
        *slot = *event;
        outs->events_head++;
    }

    (void) pthread_mutex_unlock(&outs->events_mutex);

    ngx_media_srt_out_notify(outs);
}

ngx_uint_t
ngx_media_srt_outputs_event_read(ngx_media_srt_outputs_t *outs,
    ngx_media_srt_out_event_t *out, ngx_uint_t max)
{
    ngx_uint_t  count = 0;

    if (outs == NULL || out == NULL || max == 0) {
        return 0;
    }

    (void) pthread_mutex_lock(&outs->events_mutex);

    while (count < max && outs->events_tail < outs->events_head) {
        out[count++] = outs->events[outs->events_tail % outs->events_capacity];
        outs->events_tail++;
    }

    (void) pthread_mutex_unlock(&outs->events_mutex);

    return count;
}

int
ngx_media_srt_outputs_notify_fd(ngx_media_srt_outputs_t *outs)
{
    return (outs != NULL) ? outs->notify_fd : -1;
}

/* reports a status change to the worker */
static void
ngx_media_srt_out_report(ngx_media_srt_outputs_t *outs, ngx_uint_t index,
    ngx_uint_t type)
{
    ngx_media_srt_out_event_t  event;

    memset(&event, 0, sizeof(event));

    event.type = type;
    event.index = index;

    (void) pthread_mutex_lock(&outs->destinations[index].mutex);

    event.sent_bytes = outs->destinations[index].sent_bytes;
    event.sent_bursts = outs->destinations[index].sent_bursts;
    event.reconnects = outs->destinations[index].reconnects;
    event.dropped = outs->destinations[index].queue.dropped;

    (void) pthread_mutex_unlock(&outs->destinations[index].mutex);

    ngx_media_srt_out_event_push(outs, &event);
}


static ngx_media_srt_program_route_t *
ngx_media_srt_route_find(ngx_media_srt_outputs_t *outs, uintptr_t program,
    uint64_t incarnation)
{
    ngx_uint_t  i;

    for (i = 0; i < NGX_MEDIA_SRT_MAX_OUTPUTS; i++) {
        if (outs->routes[i].used
            && outs->routes[i].program == program
            && outs->routes[i].incarnation == incarnation)
        {
            return &outs->routes[i];
        }
    }

    return NULL;
}

static ngx_media_srt_program_route_t *
ngx_media_srt_route_token(ngx_media_srt_outputs_t *outs, uint64_t token)
{
    ngx_uint_t  i;

    if (token == 0) {
        return NULL;
    }

    for (i = 0; i < NGX_MEDIA_SRT_MAX_OUTPUTS; i++) {
        if (outs->routes[i].used && outs->routes[i].token == token) {
            return &outs->routes[i];
        }
    }

    return NULL;
}

static ngx_media_srt_program_route_t *
ngx_media_srt_route_create(ngx_media_srt_outputs_t *outs, uintptr_t program,
    uint64_t incarnation)
{
    ngx_media_srt_program_route_t  *route;
    ngx_uint_t                      i;

    for (i = 0; i < NGX_MEDIA_SRT_MAX_OUTPUTS; i++) {
        route = &outs->routes[i];

        if (!route->used
            || (route->destinations == 0 && !route->static_bound))
        {
            ngx_memzero(route, sizeof(*route));

            outs->route_next_token++;
            if (outs->route_next_token == 0) {
                outs->route_next_token++;
            }

            route->program = program;
            route->incarnation = incarnation;
            route->token = outs->route_next_token;
            route->used = 1;

            return route;
        }
    }

    return NULL;
}

static void
ngx_media_srt_route_add_destination(ngx_media_srt_outputs_t *outs,
    ngx_media_srt_output_t *dest)
{
    ngx_media_srt_program_route_t  *route;

    route = ngx_media_srt_route_token(outs, dest->route);
    if (route == NULL) {
        return;
    }

    route->destinations++;
    route->per_shard[dest->shard]++;
}

static void
ngx_media_srt_route_remove_destination(ngx_media_srt_outputs_t *outs,
    ngx_media_srt_output_t *dest)
{
    ngx_media_srt_program_route_t  *route;

    route = ngx_media_srt_route_token(outs, dest->route);
    if (route == NULL) {
        return;
    }

    if (route->destinations > 0) {
        route->destinations--;
    }
    if (route->per_shard[dest->shard] > 0) {
        route->per_shard[dest->shard]--;
    }
    if (route->destinations == 0) {
        ngx_memzero(route, sizeof(*route));
    }

    dest->route = 0;
}

static void
ngx_media_srt_feed_drop_all(ngx_media_srt_feed_queue_t *queue)
{
    ngx_media_srt_feed_unit_t  *unit;

    while (queue->tail < queue->head) {
        unit = &queue->units[queue->tail % NGX_MEDIA_SRT_FEED_MAX_UNITS];

        if (unit->burst != NULL) {
            queue->bytes -= unit->len;
            ngx_media_buf_unref(unit->burst);
            unit->burst = NULL;
            unit->len = 0;
        }

        queue->tail++;
        queue->dropped++;
    }
}

static ngx_int_t
ngx_media_srt_feed_push(ngx_media_srt_sender_t *sender, uint64_t route,
    ngx_media_buf_t *burst, size_t len, ngx_uint_t keyframe)
{
    ngx_media_srt_feed_queue_t  *queue = &sender->feed;
    ngx_media_srt_feed_unit_t  *unit;
    ngx_uint_t                  index;

    (void) pthread_mutex_lock(&queue->mutex);

    if (len > NGX_MEDIA_SRT_FEED_MAX_BYTES) {
        ngx_media_srt_feed_drop_all(queue);
        queue->dropped++;
        queue->resync = 1;
        (void) pthread_mutex_unlock(&queue->mutex);
        return NGX_OK;
    }

    if (queue->resync && !keyframe) {
        queue->dropped++;
        (void) pthread_mutex_unlock(&queue->mutex);
        return NGX_OK;
    }

    if (queue->head - queue->tail >= NGX_MEDIA_SRT_FEED_MAX_UNITS
        || queue->bytes > NGX_MEDIA_SRT_FEED_MAX_BYTES - len)
    {
        ngx_media_srt_feed_drop_all(queue);
        queue->resync = 1;

        if (!keyframe) {
            queue->dropped++;
            (void) pthread_mutex_unlock(&queue->mutex);
            return NGX_OK;
        }
    }

    queue->resync = 0;
    index = (ngx_uint_t) (queue->head % NGX_MEDIA_SRT_FEED_MAX_UNITS);
    unit = &queue->units[index];

    if (unit->burst != NULL) {
        ngx_media_srt_feed_drop_all(queue);
        queue->resync = 0;
        index = (ngx_uint_t) (queue->head % NGX_MEDIA_SRT_FEED_MAX_UNITS);
        unit = &queue->units[index];
    }

    unit->burst = ngx_media_buf_ref(burst);
    unit->len = len;
    unit->route = route;
    unit->keyframe = keyframe ? 1 : 0;
    queue->bytes += len;
    queue->head++;

    (void) pthread_mutex_unlock(&queue->mutex);

    return NGX_OK;
}

static ngx_uint_t
ngx_media_srt_feed_pop(ngx_media_srt_sender_t *sender,
    ngx_media_srt_feed_unit_t *out)
{
    ngx_media_srt_feed_queue_t  *queue = &sender->feed;
    ngx_media_srt_feed_unit_t  *unit;

    (void) pthread_mutex_lock(&queue->mutex);

    if (queue->tail == queue->head) {
        (void) pthread_mutex_unlock(&queue->mutex);
        return 0;
    }

    unit = &queue->units[queue->tail % NGX_MEDIA_SRT_FEED_MAX_UNITS];
    *out = *unit;
    ngx_memzero(unit, sizeof(*unit));
    queue->tail++;
    queue->bytes -= out->len;

    (void) pthread_mutex_unlock(&queue->mutex);

    return 1;
}

static void
ngx_media_srt_feed_destroy(ngx_media_srt_feed_queue_t *queue)
{
    (void) pthread_mutex_lock(&queue->mutex);
    ngx_media_srt_feed_drop_all(queue);
    (void) pthread_mutex_unlock(&queue->mutex);
    (void) pthread_mutex_destroy(&queue->mutex);
}

static void
ngx_media_srt_sender_wake(ngx_media_srt_sender_t *sender)
{
    (void) pthread_mutex_lock(&sender->wake_mutex);
    sender->wake_generation++;
    (void) pthread_cond_signal(&sender->wake_cond);
    (void) pthread_mutex_unlock(&sender->wake_mutex);
}

static ngx_uint_t
ngx_media_srt_outputs_active_senders(ngx_media_srt_outputs_t *outs)
{
    return (outs != NULL)
           ? (ngx_uint_t) ngx_atomic_fetch_add(&outs->active_senders, 0) : 0;
}

static void
ngx_media_srt_out_wake_lane(ngx_media_srt_outputs_t *outs, ngx_uint_t lane)
{
    ngx_uint_t  active;

    active = ngx_media_srt_outputs_active_senders(outs);
    if (active == 0) {
        active = 1;
    }

    ngx_media_srt_sender_wake(&outs->shards[lane % active]);
}

static ngx_msec_t
ngx_media_srt_now(void)
{
    struct timespec  ts;

    (void) clock_gettime(CLOCK_MONOTONIC, &ts);

    return (ngx_msec_t) ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void
ngx_media_srt_out_egress_report(ngx_media_srt_output_t *dest,
    ngx_msec_t now)
{
    ngx_media_egress_report_t   report;
    const ngx_media_srt_unit_t *unit;
    uint64_t                    cursor, sequence;

    if (dest->conf.egress_token == 0 || now - dest->egress_at < 1000) {
        return;
    }
    ngx_memzero(&report, sizeof(report));
    report.delivered_bytes = dest->sent_bytes - dest->reported_bytes;
    report.dropped_units = dest->queue.dropped - dest->reported_dropped;
    report.transport_errors = dest->transport_errors - dest->reported_errors;
    report.backpressure_events =
        dest->blocked_sends - dest->reported_blocked;
    report.reconnects = dest->reconnects - dest->reported_reconnects;
    report.placement = dest->shard;
    cursor = dest->cursor;
    unit = ngx_media_srt_queue_next(&dest->queue, &cursor);
    if (unit != NULL) {
        if (now >= unit->enqueue_msec) {
            report.queue_lag_msec = now - unit->enqueue_msec;
        }

        for (sequence = unit->sequence; sequence < dest->queue.head;
             sequence++)
        {
            unit = &dest->queue.units[
                       sequence % dest->queue.capacity];
            if (unit->burst == NULL || unit->sequence != sequence) {
                continue;
            }

            if (dest->inflight_burst != NULL
                && sequence == dest->inflight_sequence)
            {
                report.queue_bytes +=
                    (unit->len > dest->inflight_offset)
                        ? unit->len - dest->inflight_offset : 0;
            } else {
                report.queue_bytes += unit->len;
            }
        }
    }

    dest->reported_bytes = dest->sent_bytes;
    dest->reported_dropped = dest->queue.dropped;
    dest->reported_errors = dest->transport_errors;
    dest->reported_blocked = dest->blocked_sends;
    dest->reported_reconnects = dest->reconnects;
    dest->egress_at = now;
    ngx_media_egress_manager_report(dest->conf.egress_token, &report);
}

static ngx_uint_t
ngx_media_srt_out_slot_matches(const ngx_media_srt_output_t *dest,
    const ngx_str_t *application, const ngx_str_t *stream)
{
    return dest->conf.application.len == application->len
           && dest->conf.stream.len == stream->len
           && ngx_memcmp(dest->conf.application.data, application->data,
                         application->len) == 0
           && ngx_memcmp(dest->conf.stream.data, stream->data,
                         stream->len) == 0;
}

static ngx_int_t
ngx_media_srt_out_resolve(const ngx_media_srt_output_conf_t *conf,
    ngx_media_dns_query_t **dns, ngx_uint_t choice, ngx_msec_t now,
    ngx_msec_t *deadline, ngx_media_dns_address_t *address, ngx_log_t *log)
{
    ngx_int_t rc;
    int status;

    if (*dns == NULL) {
        rc = ngx_media_dns_literal(&conf->host, conf->port, address);
        if (rc != NGX_DECLINED) {
            return rc;
        }

        *dns = ngx_media_dns_submit(&conf->host, conf->port,
            ngx_media_srt_backend()->ipv6_caller ? AF_UNSPEC : AF_INET,
            SOCK_DGRAM);
        *deadline = now + NGX_MEDIA_SRT_DNS_TIMEOUT;
        if (*dns == NULL) {
            return NGX_ERROR;
        }
        return NGX_AGAIN;
    }

    rc = ngx_media_dns_result(*dns, choice, address, &status);
    if (rc == NGX_AGAIN && now < *deadline) {
        return NGX_AGAIN;
    }
    ngx_media_dns_release(*dns);
    *dns = NULL;

    if (rc != NGX_OK) {
        ngx_log_error(NGX_LOG_WARN, log, 0,
                      "media: srt output DNS lookup failed for %V: %s",
                      &conf->host, ares_strerror(rc == NGX_AGAIN
                                                 ? ARES_ETIMEOUT : status));
        return NGX_ERROR;
    }
    return NGX_OK;
}

static ngx_media_srt_session_t *
ngx_media_srt_out_dial(ngx_media_srt_outputs_t *outs,
    const ngx_media_srt_output_conf_t *conf,
    const ngx_media_dns_address_t *address, ngx_uint_t shard,
    const char **failure)
{
    ngx_media_srt_session_t *session;
    char host[INET6_ADDRSTRLEN];
    const void *ip;
    int family = address->addr.ss_family;

    ip = family == AF_INET
         ? (const void *) &((const struct sockaddr_in *) &address->addr)->sin_addr
         : (const void *) &((const struct sockaddr_in6 *) &address->addr)->sin6_addr;
    if (inet_ntop(family, ip, host, sizeof(host)) == NULL) {
        *failure = "could not format destination address";
        return NULL;
    }

    /* The stable logical lane is also the transport's multiplexer group. */
    session = ngx_media_srt_connect_shared((u_char *) host, conf->port,
        conf->streamid.len ? conf->streamid.data : NULL, conf->streamid.len,
        conf->connect_timeout, conf->params, (shard % outs->mux_groups) + 1,
        outs->log);
    if (session == NULL) {
        *failure = ngx_media_srt_last_error();
        if (**failure == '\0') {
            *failure = "could not start SRT connect";
        }
    }
    return session;
}

/* The destination keeps its slot until its abandoned handshake is closed.
 * There is at most one pending/closing session per slot, so the queue cannot
 * overflow even if the transport scheduler is stalled. */
static void
ngx_media_srt_out_defer_close(ngx_media_srt_outputs_t *outs,
    ngx_media_srt_output_t *dest, ngx_media_srt_session_t *session)
{
    if (session == NULL) {
        return;
    }
    dest->closing = session;
    (void) pthread_mutex_lock(&outs->close_mutex);
    outs->close_queue[(outs->close_head + outs->close_count)
                      % NGX_MEDIA_SRT_MAX_OUTPUTS] = dest;
    outs->close_count++;
    (void) pthread_cond_signal(&outs->close_cond);
    (void) pthread_mutex_unlock(&outs->close_mutex);
}

static void *
ngx_media_srt_out_reap(void *data)
{
    ngx_media_srt_outputs_t *outs = data;
    ngx_media_srt_output_t *dest;

    (void) prctl(PR_SET_NAME, "srt-reaper", 0, 0, 0);
    (void) pthread_mutex_lock(&outs->close_mutex);
    for ( ;; ) {
        while (outs->close_count == 0 && !outs->close_stopping) {
            (void) pthread_cond_wait(&outs->close_cond, &outs->close_mutex);
        }
        if (outs->close_count == 0) {
            break;
        }
        dest = outs->close_queue[outs->close_head];
        outs->close_head = (outs->close_head + 1) % NGX_MEDIA_SRT_MAX_OUTPUTS;
        outs->close_count--;
        (void) pthread_mutex_unlock(&outs->close_mutex);

        ngx_media_srt_session_close(dest->closing);
        (void) pthread_mutex_lock(&dest->mutex);
        dest->closing = NULL;
        (void) pthread_mutex_unlock(&dest->mutex);
        ngx_media_srt_out_wake_lane(outs, dest->shard);

        (void) pthread_mutex_lock(&outs->close_mutex);
    }
    (void) pthread_mutex_unlock(&outs->close_mutex);
    return NULL;
}

/*
 * Advances the destination's connection by one nonblocking step.  Entered
 * with dest->mutex held and no session; returns with it released, and
 * nonzero when the step did work.
 *
 * A lane serves many destinations from one thread, so nothing here may wait:
 * DNS runs on the resolver thread and each later pass polls the result or
 * the transport handshake. The lane owns the attempt while connecting is
 * set; otherwise whoever holds dest->mutex may cancel it.
 */
static ngx_uint_t
ngx_media_srt_out_connect(ngx_media_srt_outputs_t *outs,
    ngx_media_srt_output_t *dest, ngx_uint_t index, ngx_msec_t now)
{
    ngx_media_srt_output_conf_t  conf;
    ngx_media_srt_session_t     *pending;
    ngx_media_dns_query_t       *dns;
    ngx_media_dns_address_t      address;
    ngx_msec_t                   deadline;
    ngx_media_destination_t     *model;
    u_char                      *strings;
    uint64_t                     epoch;
    ngx_uint_t                   started, choice;
    ngx_int_t                    rc;
    const char                  *connect_failure = NULL;

    if (dest->closing != NULL || dest->retry_at > now) {
        (void) pthread_mutex_unlock(&dest->mutex);
        return 0;
    }

    dest->connecting = 1;
    conf = dest->conf;
    epoch = dest->epoch;
    pending = dest->pending;
    dns = dest->dns;
    deadline = dest->connect_deadline;
    choice = dest->reconnects;
    started = (pending == NULL && dns == NULL);
    (void) pthread_mutex_unlock(&dest->mutex);

    rc = NGX_OK;
    if (pending == NULL) {
        rc = ngx_media_srt_out_resolve(&conf, &dns, choice, now, &deadline,
                                       &address, outs->log);
        if (rc == NGX_OK) {
            pending = ngx_media_srt_out_dial(outs, &conf, &address, dest->shard,
                                             &connect_failure);
            deadline = now + conf.connect_timeout;
        }
    }

    if (rc == NGX_OK) {
        rc = (pending != NULL) ? ngx_media_srt_session_connect_state(pending)
                               : NGX_ERROR;
        if (rc == NGX_AGAIN && now >= deadline) {
            connect_failure = "local connect deadline expired";
            rc = NGX_ERROR;
        } else if (rc == NGX_ERROR && pending != NULL) {
            connect_failure = ngx_media_srt_last_error();
        }
    }

    (void) pthread_mutex_lock(&dest->mutex);
    dest->connecting = 0;

    if (dest->epoch != epoch || !dest->used || !dest->running) {
        strings = dest->strings;
        model = dest->conf.model;
        dest->strings = NULL;
        dest->conf.model = NULL;
        dest->pending = NULL;
        dest->dns = NULL;
        ngx_media_srt_out_defer_close(outs, dest, pending);
        (void) pthread_mutex_unlock(&dest->mutex);
        ngx_media_dns_release(dns);
        ngx_free(strings);
        ngx_media_destination_release(model);
        return 1;
    }

    if (rc == NGX_AGAIN) {
        dest->dns = dns;
        dest->pending = pending;
        dest->connect_deadline = deadline;
        (void) pthread_mutex_unlock(&dest->mutex);
        return started;
    }

    dest->pending = NULL;
    dest->dns = NULL;
    dest->reconnects++;

    if (rc != NGX_OK) {
        dest->transport_errors++;
        dest->retry_at = now + NGX_MEDIA_SRT_DEST_RETRY;
        ngx_media_srt_out_defer_close(outs, dest, pending);
        (void) pthread_mutex_unlock(&dest->mutex);
        if (connect_failure != NULL) {
            const char *stage = (pending == NULL) ? "dial" : "handshake";

            ngx_log_error(NGX_LOG_WARN, outs->log, 0,
                          "media: srt output %ui %s failed: %s",
                          index, stage, connect_failure);
        }
        ngx_media_dns_release(dns);
        ngx_media_srt_out_report(outs, index, NGX_MEDIA_SRT_OUT_EVENT_FAILED);
        return 1;
    }

    dest->session = pending;
    dest->retry_at = 0;
    dest->cursor = 0;
    dest->stats_at = 0;
    ngx_media_srt_queue_resync(&dest->queue);
    (void) pthread_mutex_unlock(&dest->mutex);

    ngx_media_srt_out_report(outs, index, NGX_MEDIA_SRT_OUT_EVENT_CONNECTED);
    return 1;
}

static ngx_uint_t
ngx_media_srt_out_service(ngx_media_srt_outputs_t *outs,
    ngx_media_srt_output_t *dest, ngx_uint_t index, ngx_msec_t now)
{
    ngx_media_srt_session_t     *session;
    ngx_media_srt_stats_t        transport_stats;
    ngx_media_buf_t             *burst;
    ngx_media_destination_t     *model;
    u_char                     *strings;
    const ngx_media_srt_unit_t  *unit;
    uint64_t                     epoch;
    size_t                       take, offset, remaining;
    ngx_int_t                    rc;

    (void) pthread_mutex_lock(&dest->mutex);

    if (!dest->used || !dest->running || dest->sending || dest->connecting) {
        (void) pthread_mutex_unlock(&dest->mutex);
        return 0;
    }

    ngx_media_srt_out_egress_report(dest, now);

    if (dest->session == NULL) {
        return ngx_media_srt_out_connect(outs, dest, index, now);
    }

    if (now - dest->stats_at >= 1000) {
        ngx_memzero(&transport_stats, sizeof(transport_stats));
        ngx_media_srt_session_stats(dest->session, &transport_stats);
        dest->retransmitted_packets =
            (transport_stats.packets_retransmitted > 0)
                ? (uint64_t) transport_stats.packets_retransmitted : 0;
        dest->stats_at = now;
    }

    if (dest->inflight_burst == NULL) {
        unit = ngx_media_srt_queue_next(&dest->queue, &dest->cursor);
        if (unit == NULL) {
            (void) pthread_mutex_unlock(&dest->mutex);
            return 0;
        }

        dest->inflight_burst = ngx_media_buf_ref(unit->burst);
        dest->inflight_sequence = unit->sequence;
        dest->inflight_len = unit->len;
        dest->inflight_offset = 0;
    }

    offset = dest->inflight_offset;
    remaining = dest->inflight_len - offset;
    take = (remaining > NGX_MEDIA_SRT_SEND_CHUNK)
               ? NGX_MEDIA_SRT_SEND_CHUNK : remaining;
    burst = dest->inflight_burst;
    session = dest->session;
    epoch = dest->epoch;
    dest->sending = 1;

    (void) pthread_mutex_unlock(&dest->mutex);

    rc = ngx_media_srt_session_send(session,
                                    ngx_media_buf_data(burst) + offset,
                                    take, 0);

    (void) pthread_mutex_lock(&dest->mutex);
    dest->sending = 0;

    if (dest->epoch != epoch) {
        if (dest->session == session) {
            ngx_media_srt_session_close(dest->session);
            dest->session = NULL;
        }
        if (dest->inflight_burst != NULL) {
            ngx_media_buf_unref(dest->inflight_burst);
            dest->inflight_burst = NULL;
        }
        dest->inflight_len = 0;
        dest->inflight_offset = 0;
        strings = dest->strings;
        model = dest->conf.model;
        dest->strings = NULL;
        dest->conf.model = NULL;
        (void) pthread_mutex_unlock(&dest->mutex);
        ngx_free(strings);
        ngx_media_destination_release(model);
        return 1;
    }

    if (rc == 0) {
        dest->blocked_sends++;
        (void) pthread_mutex_unlock(&dest->mutex);
        return 0;
    }

    if (rc < 0 || (size_t) rc > take) {
        dest->transport_errors++;
        if (dest->session != NULL) {
            ngx_media_srt_session_close(dest->session);
            dest->session = NULL;
        }
        ngx_media_srt_queue_resync(&dest->queue);
        if (dest->inflight_burst != NULL) {
            ngx_media_buf_unref(dest->inflight_burst);
            dest->inflight_burst = NULL;
        }
        dest->inflight_len = 0;
        dest->inflight_offset = 0;
        (void) pthread_mutex_unlock(&dest->mutex);
        ngx_media_srt_out_report(outs, index, NGX_MEDIA_SRT_OUT_EVENT_FAILED);
        return 1;
    }

    dest->sent_bytes += (uint64_t) rc;
    dest->inflight_offset += (size_t) rc;

    if (dest->inflight_offset == dest->inflight_len) {
        ngx_media_srt_queue_advance(&dest->queue, &dest->cursor,
                                    dest->inflight_sequence);
        dest->sent_bursts++;
        ngx_media_buf_unref(dest->inflight_burst);
        dest->inflight_burst = NULL;
        dest->inflight_len = 0;
        dest->inflight_offset = 0;
    }

    (void) pthread_mutex_unlock(&dest->mutex);
    return 1;
}

static void
ngx_media_srt_out_dispatch(ngx_media_srt_sender_t *sender,
    ngx_media_srt_feed_unit_t *unit)
{
    ngx_media_srt_outputs_t  *outs = sender->outs;
    ngx_media_srt_output_t   *dest;
    ngx_uint_t                j, i;

    (void) pthread_rwlock_rdlock(&outs->destinations_lock);

    for (j = 0; j < sender->nactive; j++) {
        i = sender->active_slots[j];
        dest = &outs->destinations[i];
        (void) pthread_mutex_lock(&dest->mutex);

        if (dest->used && dest->running && dest->route == unit->route) {
            (void) ngx_media_srt_queue_push(&dest->queue, unit->burst,
                                             unit->len, unit->keyframe,
                                             ngx_media_srt_now());
        }

        (void) pthread_mutex_unlock(&dest->mutex);
    }

    (void) pthread_rwlock_unlock(&outs->destinations_lock);
}

static void *
ngx_media_srt_out_thread(void *data)
{
    ngx_media_srt_sender_t      *sender = data;
    ngx_media_srt_outputs_t     *outs = sender->outs;
    ngx_media_srt_sender_t      *lane_sender;
    ngx_media_srt_feed_unit_t    unit;
    ngx_media_srt_output_t      *dest;
    ngx_msec_t                   now;
    uint64_t                     observed;
    ngx_uint_t                   active, lane, i, j, worked, nslots;
    ngx_uint_t                   slots[NGX_MEDIA_SRT_MAX_OUTPUTS / NGX_MEDIA_SRT_EGRESS_SHARDS + 1];
    char                         name[16];

    (void) snprintf(name, sizeof(name), "srt-egress-%02lu",
                    (unsigned long) sender->id);
    (void) prctl(PR_SET_NAME, name, 0, 0, 0);

    for ( ;; ) {
        (void) pthread_mutex_lock(&sender->wake_mutex);
        observed = sender->wake_generation;
        (void) pthread_mutex_unlock(&sender->wake_mutex);

        if (ngx_atomic_fetch_add(&outs->stopping, 0) != 0) {
            return NULL;
        }

        worked = 0;
        active = ngx_media_srt_outputs_active_senders(outs);

        if (sender->id < active) {
            for (lane = sender->id; lane < NGX_MEDIA_SRT_EGRESS_SHARDS;
                 lane += active)
            {
                lane_sender = &outs->shards[lane];

                if (pthread_mutex_trylock(&lane_sender->lane_mutex) != 0) {
                    continue;
                }

                active = ngx_media_srt_outputs_active_senders(outs);
                if (active == 0 || lane % active != sender->id) {
                    (void) pthread_mutex_unlock(&lane_sender->lane_mutex);
                    continue;
                }

                while (ngx_media_srt_feed_pop(lane_sender, &unit)) {
                    ngx_media_srt_out_dispatch(lane_sender, &unit);
                    ngx_media_buf_unref(unit.burst);
                    worked = 1;
                }

                now = ngx_media_srt_now();

                (void) pthread_rwlock_rdlock(&outs->destinations_lock);
                nslots = lane_sender->nactive;
                for (j = 0; j < nslots; j++) {
                    slots[j] = lane_sender->active_slots[j];
                }
                (void) pthread_rwlock_unlock(&outs->destinations_lock);

                for (j = 0; j < nslots; j++) {
                    i = slots[j];
                    dest = &outs->destinations[i];
                    if (ngx_media_srt_out_service(outs, dest, i, now)) {
                        worked = 1;
                    }
                }
                (void) pthread_mutex_unlock(&lane_sender->lane_mutex);
            }
        }

        if (worked) {
            continue;
        }

        (void) pthread_mutex_lock(&sender->wake_mutex);
        if (sender->wake_generation == observed
            && ngx_atomic_fetch_add(&outs->stopping, 0) == 0)
        {
            struct timespec  ts;

            (void) clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_nsec += 10 * 1000 * 1000;
            if (ts.tv_nsec >= 1000000000L) {
                ts.tv_sec++;
                ts.tv_nsec -= 1000000000L;
            }

            (void) pthread_cond_timedwait(&sender->wake_cond,
                                          &sender->wake_mutex, &ts);
        }
        (void) pthread_mutex_unlock(&sender->wake_mutex);
    }
}

ngx_int_t
ngx_media_srt_outputs_start(ngx_media_srt_outputs_t **out,
    const ngx_media_srt_output_conf_t *confs, ngx_uint_t count,
    ngx_uint_t max_events, ngx_uint_t mux_groups, ngx_log_t *log)
{
    ngx_media_srt_outputs_t  *outs;
    ngx_media_srt_sender_t   *sender;
    ngx_media_srt_output_t   *dest;
    ngx_uint_t                i;

    if (out == NULL || (count != 0 && confs == NULL)
        || count > NGX_MEDIA_SRT_MAX_OUTPUTS)
    {
        return NGX_ERROR;
    }

    *out = NULL;
    outs = ngx_alloc(sizeof(ngx_media_srt_outputs_t), log);
    if (outs == NULL) {
        return NGX_ERROR;
    }

    ngx_memzero(outs, sizeof(ngx_media_srt_outputs_t));
    outs->log = log;
    outs->notify_fd = -1;
    outs->count = count;
    outs->mux_groups = mux_groups ? mux_groups : NGX_MEDIA_SRT_EGRESS_SHARDS;
    outs->events_capacity = max_events ? max_events
                                       : NGX_MEDIA_SRT_OUT_MAX_EVENTS;

    if (outs->events_capacity > SIZE_MAX / sizeof(ngx_media_srt_out_event_t)) {
        ngx_free(outs);
        return NGX_ERROR;
    }

    outs->events = ngx_alloc(outs->events_capacity
                             * sizeof(ngx_media_srt_out_event_t), log);
    outs->destinations = ngx_alloc(NGX_MEDIA_SRT_MAX_OUTPUTS
                                   * sizeof(ngx_media_srt_output_t), log);

    if (outs->events == NULL || outs->destinations == NULL) {
        if (outs->events != NULL) {
            ngx_free(outs->events);
        }
        if (outs->destinations != NULL) {
            ngx_free(outs->destinations);
        }
        ngx_free(outs);
        return NGX_ERROR;
    }

    ngx_memzero(outs->events,
                outs->events_capacity * sizeof(ngx_media_srt_out_event_t));
    ngx_memzero(outs->destinations,
                NGX_MEDIA_SRT_MAX_OUTPUTS * sizeof(ngx_media_srt_output_t));

    (void) pthread_mutex_init(&outs->events_mutex, NULL);
    (void) pthread_rwlock_init(&outs->destinations_lock, NULL);
    (void) pthread_mutex_init(&outs->close_mutex, NULL);
    (void) pthread_cond_init(&outs->close_cond, NULL);
    outs->active_senders = ngx_media_egress_manager_fixed_workers(
                               NGX_MEDIA_EGRESS_ENGINE_SRT_SHARD);
    if (outs->active_senders == 0) {
        outs->active_senders = 1;
    }

    for (i = 0; i < NGX_MEDIA_SRT_EGRESS_SHARDS; i++) {
        sender = &outs->shards[i];
        sender->outs = outs;
        sender->id = i;
        (void) pthread_mutex_init(&sender->feed.mutex, NULL);
        (void) pthread_mutex_init(&sender->wake_mutex, NULL);
        (void) pthread_mutex_init(&sender->lane_mutex, NULL);
        (void) pthread_cond_init(&sender->wake_cond, NULL);
    }

    for (i = 0; i < NGX_MEDIA_SRT_MAX_OUTPUTS; i++) {
        dest = &outs->destinations[i];
        dest->shard = i % NGX_MEDIA_SRT_EGRESS_SHARDS;
        (void) pthread_mutex_init(&dest->mutex, NULL);
    }
    for (i = 0; i < count; i++) {
        dest = &outs->destinations[i];
        dest->strings = ngx_media_srt_output_strings(&confs[i],
                                                     &dest->conf, log);
        if (dest->strings == NULL) {
            dest->conf.model = NULL;
            goto failed;
        }
        ngx_media_destination_retain(dest->conf.model);
        dest->running = 1;
        dest->used = 1;
        ngx_media_srt_queue_init(&dest->queue, dest->conf.max_units,
                                 dest->conf.max_bytes);
        ngx_media_srt_lane_add_slot(&outs->shards[dest->shard], i);
        if (dest->conf.program_identity == 0) {
            outs->static_slots[outs->static_count++] = i;
        }
    }

    outs->notify_fd = eventfd(0, EFD_NONBLOCK);
    if (outs->notify_fd < 0) {
        goto failed;
    }
    if (pthread_create(&outs->reaper, NULL, ngx_media_srt_out_reap, outs) != 0) {
        goto failed;
    }
    outs->close_started = 1;

    for (i = 0; i < NGX_MEDIA_SRT_EGRESS_SHARDS; i++) {
        sender = &outs->shards[i];
        if (pthread_create(&sender->thread, NULL, ngx_media_srt_out_thread,
                           sender) != 0)
        {
            goto failed;
        }
        outs->nthreads++;
    }
    ngx_media_egress_manager_engine_load(
        NGX_MEDIA_EGRESS_ENGINE_SRT_SHARD, 0,
        ngx_media_srt_outputs_active_senders(outs));

    *out = outs;
    return NGX_OK;

failed:
    ngx_media_srt_outputs_stop(outs);
    return NGX_ERROR;
}

ngx_int_t
ngx_media_srt_outputs_set_concurrency(ngx_media_srt_outputs_t *outs,
    ngx_uint_t active_senders)
{
    ngx_uint_t  current, i;

    if (outs == NULL || active_senders == 0
        || active_senders > NGX_MEDIA_SRT_EGRESS_SHARDS
        || ngx_atomic_fetch_add(&outs->stopping, 0) != 0)
    {
        return NGX_ERROR;
    }

    for ( ;; ) {
        current = ngx_media_srt_outputs_active_senders(outs);
        if (current == active_senders
            || ngx_atomic_cmp_set(&outs->active_senders, current,
                                  active_senders))
        {
            break;
        }
    }

    for (i = 0; i < NGX_MEDIA_SRT_EGRESS_SHARDS; i++) {
        ngx_media_srt_sender_wake(&outs->shards[i]);
    }

    return NGX_OK;
}

ngx_uint_t
ngx_media_srt_outputs_concurrency(ngx_media_srt_outputs_t *outs)
{
    return ngx_media_srt_outputs_active_senders(outs);
}

void
ngx_media_srt_outputs_adapt(ngx_media_srt_outputs_t *outs)
{
    ngx_media_srt_sender_t  *sender;
    struct timespec          cpu_time;
    clockid_t                cpu_clock;
    uint64_t                 wall_ns, wall_delta, cpu_ns, cpu_delta, busy;
    ngx_uint_t               active, peak_busy, i, desired, fixed;

    if (outs == NULL || ngx_atomic_fetch_add(&outs->stopping, 0) != 0) {
        return;
    }

    wall_ns = ngx_media_srt_now_ns();
    if (wall_ns == 0
        || (outs->last_adapt_ns != 0
            && wall_ns - outs->last_adapt_ns < UINT64_C(1000000000)))
    {
        return;
    }

    wall_delta = (outs->last_adapt_ns != 0)
                     ? wall_ns - outs->last_adapt_ns : 0;
    active = ngx_media_srt_outputs_active_senders(outs);
    peak_busy = 0;

    for (i = 0; i < NGX_MEDIA_SRT_EGRESS_SHARDS; i++) {
        sender = &outs->shards[i];

        if (pthread_getcpuclockid(sender->thread, &cpu_clock) != 0
            || clock_gettime(cpu_clock, &cpu_time) != 0)
        {
            sender->last_cpu_ns = 0;
            continue;
        }

        cpu_ns = (uint64_t) cpu_time.tv_sec * UINT64_C(1000000000)
                 + (uint64_t) cpu_time.tv_nsec;

        if (i < active && outs->cpu_sampled && sender->last_cpu_ns != 0
            && cpu_ns >= sender->last_cpu_ns && wall_delta != 0)
        {
            cpu_delta = cpu_ns - sender->last_cpu_ns;
            busy = cpu_delta * 1000 / wall_delta;
            if (busy > peak_busy) {
                peak_busy = (busy > 1000) ? 1000 : (ngx_uint_t) busy;
            }
        }

        sender->last_cpu_ns = cpu_ns;
    }

    outs->last_adapt_ns = wall_ns;
    if (!outs->cpu_sampled) {
        outs->cpu_sampled = 1;
        return;
    }

    ngx_media_egress_manager_engine_load(
        NGX_MEDIA_EGRESS_ENGINE_SRT_SHARD, peak_busy, active);
    fixed = ngx_media_egress_manager_fixed_workers(
                NGX_MEDIA_EGRESS_ENGINE_SRT_SHARD);
    desired = (fixed != 0)
                  ? fixed
                  : ngx_media_egress_manager_recommend_workers(
                        NGX_MEDIA_EGRESS_ENGINE_SRT_SHARD, active, 1,
                        NGX_MEDIA_SRT_EGRESS_SHARDS);

    if (desired != active
        && ngx_media_srt_outputs_set_concurrency(outs, desired) == NGX_OK)
    {
        ngx_media_egress_manager_engine_load(
            NGX_MEDIA_EGRESS_ENGINE_SRT_SHARD, peak_busy, desired);
    }
}

static uint64_t
ngx_media_srt_now_ns(void)
{
    struct timespec  ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }

    return (uint64_t) ts.tv_sec * UINT64_C(1000000000)
           + (uint64_t) ts.tv_nsec;
}
ngx_int_t
ngx_media_srt_outputs_add(ngx_media_srt_outputs_t *outs,
    const ngx_media_srt_output_conf_t *conf, ngx_uint_t *index, ngx_log_t *log)
{
    ngx_media_srt_program_route_t  *route = NULL;
    ngx_media_srt_output_t         *dest = NULL;
    ngx_uint_t                      i;
    ngx_media_srt_output_conf_t      owned;
    u_char                         *strings;

    if (outs == NULL || conf == NULL || conf->host.data == NULL
        || conf->port == 0 || conf->application.data == NULL
        || conf->stream.data == NULL
        || (conf->program_identity != 0 && conf->incarnation == 0)
        || ngx_atomic_fetch_add(&outs->stopping, 0) != 0)
    {
        return NGX_ERROR;
    }

    strings = ngx_media_srt_output_strings(conf, &owned, log);
    if (strings == NULL) {
        return NGX_ERROR;
    }

    (void) pthread_rwlock_wrlock(&outs->destinations_lock);

    if (outs->count >= NGX_MEDIA_SRT_MAX_OUTPUTS) {
        (void) pthread_rwlock_unlock(&outs->destinations_lock);
        ngx_free(strings);
        ngx_log_error(NGX_LOG_WARN, log, 0,
                      "media: no free srt destination slot");
        return NGX_ERROR;
    }

    for (i = 0; i < NGX_MEDIA_SRT_MAX_OUTPUTS; i++) {
        dest = &outs->destinations[i];
        (void) pthread_mutex_lock(&dest->mutex);
        if (!dest->used && !dest->sending && !dest->connecting
            && dest->session == NULL && dest->pending == NULL
            && dest->closing == NULL
            && dest->inflight_burst == NULL)
        {
            break;
        }
        (void) pthread_mutex_unlock(&dest->mutex);
    }

    if (i == NGX_MEDIA_SRT_MAX_OUTPUTS) {
        (void) pthread_rwlock_unlock(&outs->destinations_lock);
        ngx_free(strings);
        ngx_log_error(NGX_LOG_WARN, log, 0,
                      "media: no reusable srt destination slot");
        return NGX_ERROR;
    }

    if (conf->program_identity != 0) {
        route = ngx_media_srt_route_find(outs, conf->program_identity,
                                         conf->incarnation);
        if (route == NULL) {
            route = ngx_media_srt_route_create(outs, conf->program_identity,
                                               conf->incarnation);
        }
        if (route == NULL) {
            (void) pthread_mutex_unlock(&dest->mutex);
            (void) pthread_rwlock_unlock(&outs->destinations_lock);
            ngx_free(strings);
            ngx_log_error(NGX_LOG_WARN, log, 0,
                          "media: no free srt program route");
            return NGX_ERROR;
        }
    }

    ngx_media_srt_queue_destroy(&dest->queue);
    ngx_media_srt_queue_init(&dest->queue, conf->max_units, conf->max_bytes);
    dest->conf = owned;
    dest->strings = strings;
    ngx_media_destination_retain(dest->conf.model);
    dest->route = (route != NULL) ? route->token : 0;
    dest->running = 1;
    dest->used = 1;
    dest->cursor = 0;
    dest->inflight_sequence = 0;
    dest->inflight_len = 0;
    dest->inflight_offset = 0;
    dest->sent_bytes = 0;
    dest->sent_bursts = 0;
    dest->blocked_sends = 0;
    ngx_media_srt_lane_add_slot(&outs->shards[dest->shard], i);
    dest->retransmitted_packets = 0;
    dest->reconnects = 0;
    dest->transport_errors = 0;
    dest->reported_bytes = 0;
    dest->reported_dropped = 0;
    dest->reported_errors = 0;
    dest->reported_blocked = 0;
    dest->reported_reconnects = 0;
    dest->egress_at = 0;
    dest->retry_at = 0;
    dest->connect_deadline = 0;
    dest->stats_at = 0;
    dest->connecting = 0;
    dest->epoch++;
    if (route != NULL) {
        ngx_media_srt_route_add_destination(outs, dest);
    }
    if (conf->program_identity == 0) {
        outs->static_slots[outs->static_count++] = i;
    }

    (void) pthread_mutex_unlock(&dest->mutex);
    outs->count++;
    (void) pthread_rwlock_unlock(&outs->destinations_lock);

    ngx_media_srt_out_wake_lane(outs, dest->shard);

    if (index != NULL) {
        *index = i;
    }

    return NGX_OK;
}
void
ngx_media_srt_outputs_remove(ngx_media_srt_outputs_t *outs, ngx_uint_t index)
{
    ngx_media_srt_output_t  *dest;
    ngx_uint_t              j;
    ngx_media_dns_query_t   *dns = NULL;
    ngx_media_destination_t *model = NULL;
    u_char                 *strings = NULL;

    if (outs == NULL || index >= NGX_MEDIA_SRT_MAX_OUTPUTS) {
        return;
    }

    (void) pthread_rwlock_wrlock(&outs->destinations_lock);
    dest = &outs->destinations[index];
    (void) pthread_mutex_lock(&dest->mutex);

    if (!dest->used) {
        (void) pthread_mutex_unlock(&dest->mutex);
        (void) pthread_rwlock_unlock(&outs->destinations_lock);
        return;
    }

    dest->running = 0;
    dest->used = 0;
    dest->epoch++;
    ngx_media_srt_lane_remove_slot(&outs->shards[dest->shard], index);
    if (dest->conf.program_identity == 0) {
        for (j = 0; j < outs->static_count; j++) {
            if (outs->static_slots[j] == index) {
                outs->static_slots[j] =
                    outs->static_slots[--outs->static_count];
                break;
            }
        }
    }
    ngx_media_srt_route_remove_destination(outs, dest);

    if (dest->session != NULL && !dest->sending) {
        ngx_media_srt_session_close(dest->session);
        dest->session = NULL;
    }

    if (!dest->connecting) {
        ngx_media_srt_out_defer_close(outs, dest, dest->pending);
        dest->pending = NULL;
        dns = dest->dns;
        dest->dns = NULL;
    }

    if (!dest->sending && dest->inflight_burst != NULL) {
        ngx_media_buf_unref(dest->inflight_burst);
        dest->inflight_burst = NULL;
        dest->inflight_len = 0;
        dest->inflight_offset = 0;
    }
    if (!dest->sending && !dest->connecting) {
        strings = dest->strings;
        model = dest->conf.model;
        dest->strings = NULL;
        dest->conf.model = NULL;
    }

    ngx_media_srt_queue_destroy(&dest->queue);
    if (outs->count > 0) {
        outs->count--;
    }

    (void) pthread_mutex_unlock(&dest->mutex);
    (void) pthread_rwlock_unlock(&outs->destinations_lock);
    ngx_media_dns_release(dns);
    ngx_free(strings);
    ngx_media_destination_release(model);

    ngx_media_srt_out_wake_lane(outs, dest->shard);
}
void
ngx_media_srt_outputs_stop(ngx_media_srt_outputs_t *outs)
{
    ngx_media_srt_output_t  *dest;
    ngx_uint_t               i;

    if (outs == NULL) {
        return;
    }

    (void) ngx_atomic_fetch_add(&outs->stopping, 1);

    for (i = 0; i < NGX_MEDIA_SRT_EGRESS_SHARDS; i++) {
        ngx_media_srt_sender_wake(&outs->shards[i]);
    }

    (void) pthread_rwlock_wrlock(&outs->destinations_lock);
    for (i = 0; i < NGX_MEDIA_SRT_MAX_OUTPUTS; i++) {
        dest = &outs->destinations[i];
        (void) pthread_mutex_lock(&dest->mutex);
        dest->running = 0;
        dest->used = 0;
        dest->epoch++;
        ngx_media_srt_lane_remove_slot(&outs->shards[dest->shard], i);
        if (!dest->connecting) {
            ngx_media_srt_out_defer_close(outs, dest, dest->pending);
            dest->pending = NULL;
        }
        if (dest->session != NULL) {
            ngx_media_srt_session_shutdown(dest->session);
        }
        (void) pthread_mutex_unlock(&dest->mutex);
    }
    (void) pthread_rwlock_unlock(&outs->destinations_lock);

    for (i = 0; i < NGX_MEDIA_SRT_EGRESS_SHARDS; i++) {
        ngx_media_srt_sender_wake(&outs->shards[i]);
    }
    for (i = 0; i < outs->nthreads; i++) {
        (void) pthread_join(outs->shards[i].thread, NULL);
    }
    outs->nthreads = 0;
    if (outs->close_started) {
        (void) pthread_mutex_lock(&outs->close_mutex);
        outs->close_stopping = 1;
        (void) pthread_cond_signal(&outs->close_cond);
        (void) pthread_mutex_unlock(&outs->close_mutex);
        (void) pthread_join(outs->reaper, NULL);
    }
    ngx_media_egress_manager_engine_load(
        NGX_MEDIA_EGRESS_ENGINE_SRT_SHARD, 0, 0);
    for (i = 0; i < NGX_MEDIA_SRT_MAX_OUTPUTS; i++) {
        dest = &outs->destinations[i];
        if (dest->conf.program_identity == 0
            && dest->conf.egress_token != 0)
        {
            ngx_media_egress_manager_release(dest->conf.egress_token);
            dest->conf.egress_token = 0;
        }
    }


    for (i = 0; i < NGX_MEDIA_SRT_MAX_OUTPUTS; i++) {
        dest = &outs->destinations[i];
        if (dest->session != NULL) {
            ngx_media_srt_session_close(dest->session);
            dest->session = NULL;
        }
        ngx_media_dns_release(dest->dns);
        if (dest->inflight_burst != NULL) {
            ngx_media_buf_unref(dest->inflight_burst);
            dest->inflight_burst = NULL;
        }
        ngx_media_srt_queue_destroy(&dest->queue);
        ngx_free(dest->strings);
        ngx_media_destination_release(dest->conf.model);
        (void) pthread_mutex_destroy(&dest->mutex);
    }

    for (i = 0; i < NGX_MEDIA_SRT_EGRESS_SHARDS; i++) {
        ngx_media_srt_feed_destroy(&outs->shards[i].feed);
        (void) pthread_cond_destroy(&outs->shards[i].wake_cond);
        (void) pthread_mutex_destroy(&outs->shards[i].wake_mutex);
        (void) pthread_mutex_destroy(&outs->shards[i].lane_mutex);
    }

    (void) pthread_rwlock_destroy(&outs->destinations_lock);
    (void) pthread_cond_destroy(&outs->close_cond);
    (void) pthread_mutex_destroy(&outs->close_mutex);

    if (outs->notify_fd >= 0) {
        (void) close(outs->notify_fd);
        outs->notify_fd = -1;
    }
    ngx_free(outs->destinations);
    ngx_free(outs->events);
    (void) pthread_mutex_destroy(&outs->events_mutex);
    ngx_free(outs);
}


static ngx_int_t
ngx_media_srt_route_publish(ngx_media_srt_outputs_t *outs,
    ngx_media_srt_program_route_t *route, ngx_media_buf_t *burst, size_t len,
    ngx_uint_t keyframe)
{
    ngx_uint_t  i, matched = 0;

    for (i = 0; i < NGX_MEDIA_SRT_EGRESS_SHARDS; i++) {
        if (route->per_shard[i] == 0) {
            continue;
        }

        (void) ngx_media_srt_feed_push(&outs->shards[i], route->token, burst,
                                        len, keyframe);
        ngx_media_srt_out_wake_lane(outs, i);
        matched++;
    }

    return matched ? NGX_OK : NGX_DECLINED;
}

ngx_int_t
ngx_media_srt_outputs_push(ngx_media_srt_outputs_t *outs,
    const ngx_str_t *application, const ngx_str_t *stream,
    uintptr_t program_identity, uint64_t incarnation, ngx_media_buf_t *burst,
    size_t len, ngx_uint_t keyframe)
{
    ngx_media_srt_program_route_t  *route;
    ngx_media_srt_output_t         *dest;
    ngx_uint_t                      i, slot, matched, deferred;
    ngx_int_t                       rc;

    if (outs == NULL || application == NULL || stream == NULL
        || program_identity == 0 || incarnation == 0 || burst == NULL
        || len == 0)
    {
        return NGX_ERROR;
    }

    if (ngx_atomic_fetch_add(&outs->stopping, 0) != 0) {
        return NGX_ERROR;
    }

    (void) pthread_rwlock_rdlock(&outs->destinations_lock);
    route = ngx_media_srt_route_find(outs, program_identity, incarnation);
    if (route != NULL && route->static_bound) {
        rc = ngx_media_srt_route_publish(outs, route, burst, len, keyframe);
        (void) pthread_rwlock_unlock(&outs->destinations_lock);
        return rc;
    }

    if (route == NULL && outs->static_count == 0) {
        (void) pthread_rwlock_unlock(&outs->destinations_lock);
        return NGX_DECLINED;
    }
    (void) pthread_rwlock_unlock(&outs->destinations_lock);

    (void) pthread_rwlock_wrlock(&outs->destinations_lock);
    if (ngx_atomic_fetch_add(&outs->stopping, 0) != 0) {
        (void) pthread_rwlock_unlock(&outs->destinations_lock);
        return NGX_ERROR;
    }

    route = ngx_media_srt_route_find(outs, program_identity, incarnation);
    if (route == NULL) {
        matched = 0;

        for (i = 0; i < outs->static_count; i++) {
            slot = outs->static_slots[i];
            dest = &outs->destinations[slot];
            if (dest->used && dest->conf.program_identity == 0
                && dest->conf.incarnation == 0
                && ngx_media_srt_out_slot_matches(dest, application, stream))
            {
                matched = 1;
                break;
            }
        }

        if (!matched) {
            (void) pthread_rwlock_unlock(&outs->destinations_lock);
            return NGX_DECLINED;
        }

        route = ngx_media_srt_route_create(outs, program_identity,
                                           incarnation);
        if (route == NULL) {
            (void) pthread_rwlock_unlock(&outs->destinations_lock);
            return NGX_ERROR;
        }
    }

    if (!route->static_bound) {
        deferred = 0;

        for (i = 0; i < outs->static_count; i++) {
            slot = outs->static_slots[i];
            dest = &outs->destinations[slot];

            if (!dest->used || dest->conf.program_identity != 0
                || dest->conf.incarnation != 0
                || !ngx_media_srt_out_slot_matches(dest, application, stream))
            {
                continue;
            }

            (void) pthread_mutex_lock(&dest->mutex);
            if (!dest->used) {
                (void) pthread_mutex_unlock(&dest->mutex);
                continue;
            }

            if (dest->route != route->token) {
                if (dest->sending) {
                    deferred = 1;
                    (void) pthread_mutex_unlock(&dest->mutex);
                    continue;
                }

                ngx_media_srt_route_remove_destination(outs, dest);
                if (dest->inflight_burst != NULL) {
                    ngx_media_buf_unref(dest->inflight_burst);
                    dest->inflight_burst = NULL;
                    dest->inflight_len = 0;
                    dest->inflight_offset = 0;
                }
                ngx_media_srt_queue_destroy(&dest->queue);
                ngx_media_srt_queue_init(&dest->queue, dest->conf.max_units,
                                         dest->conf.max_bytes);
                dest->cursor = 0;
                dest->route = route->token;
                ngx_media_srt_route_add_destination(outs, dest);
            }

            (void) pthread_mutex_unlock(&dest->mutex);
        }

        if (!deferred) {
            route->static_bound = 1;
        }
    }

    rc = ngx_media_srt_route_publish(outs, route, burst, len, keyframe);
    (void) pthread_rwlock_unlock(&outs->destinations_lock);
    return rc;
}

ngx_uint_t
ngx_media_srt_outputs_stats_get(ngx_media_srt_outputs_t *outs,
    ngx_media_srt_egress_stats_t *stats, ngx_uint_t max)
{
    ngx_media_srt_egress_stats_t  *row;
    ngx_media_srt_output_t         *dest;
    ngx_uint_t                      count, i, slot;

    if (outs == NULL || stats == NULL || max == 0) {
        return 0;
    }

    count = (max < NGX_MEDIA_SRT_EGRESS_SHARDS)
                ? max : NGX_MEDIA_SRT_EGRESS_SHARDS;
    ngx_memzero(stats, count * sizeof(ngx_media_srt_egress_stats_t));

    (void) pthread_rwlock_rdlock(&outs->destinations_lock);
    for (i = 0; i < count; i++) {
        ngx_media_srt_sender_t  *sender = &outs->shards[i];

        row = &stats[i];
        row->shard = i;

        (void) pthread_mutex_lock(&sender->feed.mutex);
        row->feed_queue_units =
            (ngx_uint_t) (sender->feed.head - sender->feed.tail);
        row->feed_queue_bytes = sender->feed.bytes;
        row->feed_queue_dropped = sender->feed.dropped;
        (void) pthread_mutex_unlock(&sender->feed.mutex);

        for (slot = i; slot < NGX_MEDIA_SRT_MAX_OUTPUTS;
             slot += NGX_MEDIA_SRT_EGRESS_SHARDS)
        {
            dest = &outs->destinations[slot];
            (void) pthread_mutex_lock(&dest->mutex);

            if (dest->used) {
                row->destinations++;
                row->output_queue_units +=
                    (ngx_uint_t) (dest->queue.head - dest->queue.tail);
                row->output_queue_bytes += dest->queue.bytes;
                row->output_queue_dropped += dest->queue.dropped;
                row->sent_bytes += dest->sent_bytes;
                row->sent_bursts += dest->sent_bursts;
                row->blocked_sends += dest->blocked_sends;
                row->retransmitted_packets += dest->retransmitted_packets;
            }

            (void) pthread_mutex_unlock(&dest->mutex);
        }
    }
    (void) pthread_rwlock_unlock(&outs->destinations_lock);

    return count;
}
