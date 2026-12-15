#include "ngx_media_dns.h"

#include <arpa/inet.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <unistd.h>

#define NGX_MEDIA_DNS_MAX_PENDING 4096
#define NGX_MEDIA_DNS_MAX_ACTIVE  64

struct ngx_media_dns_query_s {
    ngx_queue_t             queue;
    struct ares_addrinfo   *result;
    atomic_uint             refs;
    atomic_int              done;
    atomic_int              abandoned;
    unsigned                queued:1; /* under ngx_media_dns_lock */
    int                     status;
    int                     family;
    int                     socktype;
    ngx_uint_t              port;
    char                    host[NGX_MEDIA_DNS_HOST_MAX + 1];
};

typedef struct {
    ngx_media_dns_t         dns;
    ngx_media_dns_query_t  *query;
} ngx_media_dns_slot_t;

static pthread_once_t ngx_media_dns_once = PTHREAD_ONCE_INIT;
static int ngx_media_dns_init_status;
static pthread_mutex_t ngx_media_dns_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t ngx_media_dns_thread;
static ngx_queue_t ngx_media_dns_queue;
static atomic_uint ngx_media_dns_pending;
static int ngx_media_dns_fd = -1;
static int ngx_media_dns_stopping;

static void
ngx_media_dns_init(void)
{
    ngx_media_dns_init_status = ares_library_init(ARES_LIB_INIT_ALL);
}

static void
ngx_media_dns_socket(void *data, ares_socket_t fd, int rd, int wr)
{
    ngx_media_dns_t *dns = data;
    size_t i, slot = NGX_MEDIA_DNS_SOCKETS;

    for (i = 0; i < NGX_MEDIA_DNS_SOCKETS; i++) {
        if (dns->sockets[i].fd == fd) {
            slot = i;
            break;
        }
        if (dns->sockets[i].fd == -1) {
            slot = i;
        }
    }
    if (slot == NGX_MEDIA_DNS_SOCKETS) {
        dns->failed = 1;
        return;
    }
    dns->sockets[slot].fd = (rd || wr) ? fd : -1;
    dns->sockets[slot].events = (rd ? POLLIN : 0) | (wr ? POLLOUT : 0);
}

int
ngx_media_dns_open(ngx_media_dns_t *dns, int egress)
{
    struct ares_options options;
    int mask = ARES_OPT_SOCK_STATE_CB;
    size_t i;

    (void) pthread_once(&ngx_media_dns_once, ngx_media_dns_init);
    if (ngx_media_dns_init_status != ARES_SUCCESS) {
        return ngx_media_dns_init_status;
    }
    ngx_memzero(dns, sizeof(*dns));
    for (i = 0; i < NGX_MEDIA_DNS_SOCKETS; i++) {
        dns->sockets[i].fd = -1;
    }
    ngx_memzero(&options, sizeof(options));
    options.sock_state_cb = ngx_media_dns_socket;
    options.sock_state_cb_data = dns;
    if (egress) {
        options.timeout = 1000;
        options.tries = 2;
        mask |= ARES_OPT_TIMEOUTMS | ARES_OPT_TRIES;
#ifdef ARES_OPT_QUERY_CACHE
        /* Resolve again on each connect; an upstream DNS cache still applies. */
        options.qcache_max_ttl = 0;
        mask |= ARES_OPT_QUERY_CACHE;
#endif
    }
    return ares_init_options(&dns->channel, &options, mask);
}

void
ngx_media_dns_lookup(ngx_media_dns_t *dns, const char *host, ngx_uint_t port,
    int family, int socktype, ares_addrinfo_callback cb, void *data)
{
    struct ares_addrinfo_hints hints;
    char port_z[8];

    (void) snprintf(port_z, sizeof(port_z), "%u", (unsigned) port);
    ngx_memzero(&hints, sizeof(hints));
    hints.ai_family = family;
    hints.ai_socktype = socktype;
    hints.ai_flags = ARES_AI_NUMERICSERV | ARES_AI_NOSORT;
    ares_getaddrinfo(dns->channel, host, port_z, &hints, cb, data);
}

static int
ngx_media_dns_timeout(ngx_media_dns_t *dns, int max_wait_ms)
{
    struct timeval limit, tv, *wait;

    limit.tv_sec = max_wait_ms / 1000;
    limit.tv_usec = (max_wait_ms % 1000) * 1000;
    wait = ares_timeout(dns->channel, max_wait_ms >= 0 ? &limit : NULL, &tv);
    return wait != NULL ? wait->tv_sec * 1000 + (wait->tv_usec + 999) / 1000 : -1;
}

static void
ngx_media_dns_ready(ngx_media_dns_t *dns, int fd, short events)
{
    ares_process_fd(dns->channel,
        (events & (POLLIN | POLLERR | POLLHUP | POLLNVAL))
            ? fd : ARES_SOCKET_BAD,
        (events & POLLOUT) ? fd : ARES_SOCKET_BAD);
}

int
ngx_media_dns_poll(ngx_media_dns_t *dns, int max_wait_ms)
{
    struct pollfd ready[NGX_MEDIA_DNS_SOCKETS];
    size_t i;

    if (dns->failed) {
        return NGX_ERROR;
    }
    ngx_memcpy(ready, dns->sockets, sizeof(ready));
    if (poll(ready, NGX_MEDIA_DNS_SOCKETS,
             ngx_media_dns_timeout(dns, max_wait_ms)) < 0)
    {
        return errno == EINTR ? NGX_OK : NGX_ERROR;
    }
    for (i = 0; i < NGX_MEDIA_DNS_SOCKETS; i++) {
        if (ready[i].revents != 0 && dns->sockets[i].fd == ready[i].fd) {
            ngx_media_dns_ready(dns, ready[i].fd, ready[i].revents);
        }
    }
    ngx_media_dns_ready(dns, ARES_SOCKET_BAD, 0);
    return dns->failed ? NGX_ERROR : NGX_OK;
}

ngx_int_t
ngx_media_dns_literal(const ngx_str_t *host, ngx_uint_t port,
    ngx_media_dns_address_t *out)
{
    struct sockaddr_in *v4 = (struct sockaddr_in *) &out->addr;
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *) &out->addr;
    char text[INET6_ADDRSTRLEN];
    size_t len = host->len;
    const u_char *p = host->data;

    if (len == 0 || len > NGX_MEDIA_DNS_HOST_MAX || port == 0 || port > 65535
        || memchr(p, '\0', len) != NULL)
    {
        return NGX_ERROR;
    }
    if (p[0] == '[' && p[len - 1] == ']') {
        p++;
        len -= 2;
    }
    if (len < sizeof(text)) {
        ngx_memcpy(text, p, len);
        text[len] = '\0';
        ngx_memzero(out, sizeof(*out));
        if (p == host->data && inet_pton(AF_INET, text, &v4->sin_addr) == 1) {
            v4->sin_family = AF_INET;
            v4->sin_port = htons((in_port_t) port);
            out->len = sizeof(*v4);
            return NGX_OK;
        }
        if (inet_pton(AF_INET6, text, &v6->sin6_addr) == 1) {
            v6->sin6_family = AF_INET6;
            v6->sin6_port = htons((in_port_t) port);
            out->len = sizeof(*v6);
            return NGX_OK;
        }
    }
    return (p != host->data || memchr(p, ':', len) != NULL)
           ? NGX_ERROR : NGX_DECLINED;
}

/* The queue lock never covers allocation, resolver I/O, or a thread join. */
static void
ngx_media_dns_wake(void)
{
    uint64_t signal = 1;
    ssize_t n;

    do {
        n = write(ngx_media_dns_fd, &signal, sizeof(signal));
    } while (n < 0 && errno == EINTR);
}

static void
ngx_media_dns_unref(ngx_media_dns_query_t *q)
{
    if (atomic_fetch_sub(&q->refs, 1) == 1) {
        if (q->result != NULL) {
            ares_freeaddrinfo(q->result);
        }
        free(q);
    }
}

static void
ngx_media_dns_unqueue(ngx_media_dns_query_t *q)
{
    ngx_queue_remove(&q->queue);
    q->queued = 0;
}

void
ngx_media_dns_release(ngx_media_dns_query_t *q)
{
    if (q == NULL) {
        return;
    }
    if (!atomic_load(&q->done)) {
        (void) pthread_mutex_lock(&ngx_media_dns_lock);
        if (q->queued) {
            ngx_media_dns_unqueue(q);
            atomic_fetch_sub(&ngx_media_dns_pending, 1);
            (void) pthread_mutex_unlock(&ngx_media_dns_lock);
            /* The worker never took the request; both refs are ours now. */
            free(q);
            return;
        }
        if (ngx_media_dns_fd >= 0 && !ngx_media_dns_stopping) {
            atomic_store(&q->abandoned, 1);
            ngx_media_dns_wake();
        }
        (void) pthread_mutex_unlock(&ngx_media_dns_lock);
    }
    ngx_media_dns_unref(q);
}

/* Order by address bytes, not response order or sockaddr padding. Both
 * families in an addrinfo answer are returned with their matching types. */
static int
ngx_media_dns_compare(const struct ares_addrinfo_node *a,
    const struct ares_addrinfo_node *b)
{
    if (a->ai_family != b->ai_family) {
        return a->ai_family == AF_INET ? -1 : 1;
    }
    if (a->ai_family == AF_INET) {
        return memcmp(&((const struct sockaddr_in *) a->ai_addr)->sin_addr,
                      &((const struct sockaddr_in *) b->ai_addr)->sin_addr, 4);
    }
    return memcmp(&((const struct sockaddr_in6 *) a->ai_addr)->sin6_addr,
                  &((const struct sockaddr_in6 *) b->ai_addr)->sin6_addr, 16);
}

static struct ares_addrinfo_node *
ngx_media_dns_sort(struct ares_addrinfo_node *left)
{
    struct ares_addrinfo_node *middle, *right, *fast, *head, **tail = &head;

    if (left == NULL || left->ai_next == NULL) {
        return left;
    }
    middle = left;
    fast = left->ai_next;
    while (fast != NULL && fast->ai_next != NULL) {
        middle = middle->ai_next;
        fast = fast->ai_next->ai_next;
    }
    right = middle->ai_next;
    middle->ai_next = NULL;
    left = ngx_media_dns_sort(left);
    right = ngx_media_dns_sort(right);
    while (left != NULL && right != NULL) {
        if (ngx_media_dns_compare(left, right) <= 0) {
            *tail = left;
            left = left->ai_next;
        } else {
            *tail = right;
            right = right->ai_next;
        }
        tail = &(*tail)->ai_next;
    }
    *tail = left != NULL ? left : right;
    return head;
}

static void
ngx_media_dns_complete(ngx_media_dns_query_t *q, int status,
    struct ares_addrinfo *result)
{
    if (result != NULL) {
        result->nodes = ngx_media_dns_sort(result->nodes);
    }
    q->status = status;
    q->result = result;
    atomic_fetch_sub(&ngx_media_dns_pending, 1);
    atomic_store(&q->done, 1);
    ngx_media_dns_unref(q);
}

static void
ngx_media_dns_answer(void *data, int status, int timeouts,
    struct ares_addrinfo *result)
{
    ngx_media_dns_slot_t *slot = data;
    ngx_media_dns_query_t *q = slot->query;

    (void) timeouts;
    slot->query = NULL;
    ngx_media_dns_complete(q, status, result);
}

static ngx_media_dns_query_t *
ngx_media_dns_take(int *stopping)
{
    ngx_media_dns_query_t *q = NULL;

    (void) pthread_mutex_lock(&ngx_media_dns_lock);
    *stopping = ngx_media_dns_stopping;
    if (!ngx_queue_empty(&ngx_media_dns_queue)) {
        q = ngx_queue_data(ngx_queue_head(&ngx_media_dns_queue),
                           ngx_media_dns_query_t, queue);
        ngx_media_dns_unqueue(q);
    }
    (void) pthread_mutex_unlock(&ngx_media_dns_lock);
    return q;
}

/* A channel has only one addrinfo operation. c-ares cancellation is per
 * channel, so abandoning one destination cannot cancel another's queries. */
static int
ngx_media_dns_fill(ngx_media_dns_slot_t *slot)
{
    ngx_media_dns_query_t *q;
    int stopping, status;

    if (slot->query != NULL && atomic_load(&slot->query->abandoned)) {
        ares_cancel(slot->dns.channel);
    }
    if (slot->dns.failed) {
        ares_destroy(slot->dns.channel);
        slot->dns.channel = NULL;
        slot->dns.failed = 0;
    }
    if (slot->query != NULL) {
        return 0;
    }
    for ( ;; ) {
        q = ngx_media_dns_take(&stopping);
        if (stopping || q == NULL) {
            if (q != NULL) {
                ngx_media_dns_complete(q, ARES_ECANCELLED, NULL);
            }
            return stopping;
        }

        status = slot->dns.channel != NULL
                 ? ARES_SUCCESS : ngx_media_dns_open(&slot->dns, 1);
        if (status != ARES_SUCCESS) {
            ngx_media_dns_complete(q, status, NULL);
            continue;
        }
        if (atomic_load(&q->abandoned)) {
            ngx_media_dns_complete(q, ARES_ECANCELLED, NULL);
            continue;
        }
        slot->query = q;
        ngx_media_dns_lookup(&slot->dns, q->host, q->port, q->family,
                             q->socktype, ngx_media_dns_answer, slot);
        return 0;
    }
}

static void
ngx_media_dns_wait(ngx_media_dns_slot_t *slots)
{
    struct pollfd ready[1 + NGX_MEDIA_DNS_MAX_ACTIVE * NGX_MEDIA_DNS_SOCKETS];
    ngx_media_dns_slot_t *owner[sizeof(ready) / sizeof(ready[0])];
    ngx_media_dns_t *dns;
    uint64_t signal;
    size_t i, j, count = 1;
    int delay = -1;
    ssize_t n;

    ready[0] = (struct pollfd) { .fd = ngx_media_dns_fd, .events = POLLIN };
    for (i = 0; i < NGX_MEDIA_DNS_MAX_ACTIVE; i++) {
        if (slots[i].query == NULL) {
            continue;
        }
        dns = &slots[i].dns;
        delay = dns->failed ? 0 : ngx_media_dns_timeout(dns, delay);
        for (j = 0; j < NGX_MEDIA_DNS_SOCKETS; j++) {
            if (dns->sockets[j].fd >= 0) {
                ready[count] = dns->sockets[j];
                owner[count++] = &slots[i];
            }
        }
    }
    if (poll(ready, count, delay) < 0) {
        if (errno != EINTR) {
            for (i = 0; i < NGX_MEDIA_DNS_MAX_ACTIVE; i++) {
                if (slots[i].query != NULL) {
                    slots[i].dns.failed = 1;
                }
            }
        }
        return;
    }
    if (ready[0].revents & POLLIN) {
        do {
            n = read(ready[0].fd, &signal, sizeof(signal));
        } while (n < 0 && errno == EINTR);
    }
    for (i = 1; i < count; i++) {
        if (ready[i].revents != 0 && owner[i]->query != NULL) {
            ngx_media_dns_ready(&owner[i]->dns, ready[i].fd, ready[i].revents);
        }
    }
    for (i = 0; i < NGX_MEDIA_DNS_MAX_ACTIVE; i++) {
        if (slots[i].query != NULL) {
            ngx_media_dns_ready(&slots[i].dns, ARES_SOCKET_BAD, 0);
        }
    }
}

static void *
ngx_media_dns_run(void *data)
{
    ngx_media_dns_slot_t slots[NGX_MEDIA_DNS_MAX_ACTIVE] = { 0 };
    ngx_media_dns_query_t *q;
    size_t i;
    int stopping;

    (void) data;
    for ( ;; ) {
        for (i = 0; i < NGX_MEDIA_DNS_MAX_ACTIVE; i++) {
            if (ngx_media_dns_fill(&slots[i])) {
                goto stop;
            }
        }
        /* No idle slot may remain asleep while the queue has work. A hosts
         * file hit can finish inline without a socket or timer to wake us. */
        (void) pthread_mutex_lock(&ngx_media_dns_lock);
        stopping = ngx_media_dns_stopping;
        int queued = !ngx_queue_empty(&ngx_media_dns_queue);
        (void) pthread_mutex_unlock(&ngx_media_dns_lock);
        if (stopping) {
            break;
        }
        if (queued) {
            for (i = 0; i < NGX_MEDIA_DNS_MAX_ACTIVE; i++) {
                if (slots[i].query == NULL) {
                    break;
                }
            }
            if (i != NGX_MEDIA_DNS_MAX_ACTIVE) {
                continue;
            }
        }
        ngx_media_dns_wait(slots);
    }

stop:
    for (i = 0; i < NGX_MEDIA_DNS_MAX_ACTIVE; i++) {
        if (slots[i].dns.channel != NULL) {
            ares_destroy(slots[i].dns.channel);
        }
    }
    while ((q = ngx_media_dns_take(&stopping)) != NULL) {
        ngx_media_dns_complete(q, ARES_ECANCELLED, NULL);
    }
    return NULL;
}

ngx_int_t
ngx_media_dns_start(void)
{
    ngx_media_dns_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ngx_media_dns_fd < 0) {
        return NGX_ERROR;
    }
    ngx_queue_init(&ngx_media_dns_queue);
    ngx_media_dns_stopping = 0;
    if (pthread_create(&ngx_media_dns_thread, NULL, ngx_media_dns_run, NULL) != 0) {
        (void) close(ngx_media_dns_fd);
        ngx_media_dns_fd = -1;
        return NGX_ERROR;
    }
    return NGX_OK;
}

void
ngx_media_dns_stop(void)
{
    if (ngx_media_dns_fd < 0) {
        return;
    }
    (void) pthread_mutex_lock(&ngx_media_dns_lock);
    ngx_media_dns_stopping = 1;
    ngx_media_dns_wake();
    (void) pthread_mutex_unlock(&ngx_media_dns_lock);
    (void) pthread_join(ngx_media_dns_thread, NULL);
    (void) pthread_mutex_lock(&ngx_media_dns_lock);
    (void) close(ngx_media_dns_fd);
    ngx_media_dns_fd = -1;
    (void) pthread_mutex_unlock(&ngx_media_dns_lock);
}

ngx_media_dns_query_t *
ngx_media_dns_submit(const ngx_str_t *host, ngx_uint_t port, int family,
    int socktype)
{
    ngx_media_dns_query_t *q;

    if (host->len > NGX_MEDIA_DNS_HOST_MAX) {
        return NULL;
    }
    q = calloc(1, sizeof(*q));

    if (q == NULL) {
        return NULL;
    }
    ngx_memcpy(q->host, host->data, host->len);
    q->port = port;
    q->family = family;
    q->socktype = socktype;
    atomic_init(&q->refs, 2);
    atomic_init(&q->done, 0);
    atomic_init(&q->abandoned, 0);
    (void) pthread_mutex_lock(&ngx_media_dns_lock);
    if (ngx_media_dns_fd < 0 || ngx_media_dns_stopping
        || atomic_load(&ngx_media_dns_pending) >= NGX_MEDIA_DNS_MAX_PENDING)
    {
        (void) pthread_mutex_unlock(&ngx_media_dns_lock);
        free(q);
        return NULL;
    }
    atomic_fetch_add(&ngx_media_dns_pending, 1);
    q->queued = 1;
    if (ngx_queue_empty(&ngx_media_dns_queue)) {
        ngx_media_dns_wake();
    }
    ngx_queue_insert_tail(&ngx_media_dns_queue, &q->queue);
    (void) pthread_mutex_unlock(&ngx_media_dns_lock);
    return q;
}

ngx_int_t
ngx_media_dns_result(ngx_media_dns_query_t *q, ngx_uint_t choice,
    ngx_media_dns_address_t *out, int *status)
{
    struct ares_addrinfo_node *node;
    ngx_uint_t count = 0;

    if (!atomic_load(&q->done)) {
        return NGX_AGAIN;
    }
    *status = q->status;
    if (q->status == ARES_SUCCESS && q->result != NULL) {
        for (node = q->result->nodes; node != NULL; node = node->ai_next) {
            count++;
        }
        if (count != 0) {
            node = q->result->nodes;
            for (choice %= count; choice != 0; choice--) {
                node = node->ai_next;
            }
            if (node->ai_addrlen <= sizeof(out->addr)) {
                ngx_memcpy(&out->addr, node->ai_addr, node->ai_addrlen);
                out->len = node->ai_addrlen;
                return NGX_OK;
            }
        }
        *status = ARES_ENODATA;
    }
    return NGX_ERROR;
}
