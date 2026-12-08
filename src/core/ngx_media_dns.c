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

struct ngx_media_dns_query_s {
    ngx_media_dns_query_t  *next;
    struct ares_addrinfo   *result;
    atomic_uint             refs;
    atomic_int              done;
    int                     status;
    int                     family;
    int                     socktype;
    ngx_uint_t              port;
    char                    host[NGX_MEDIA_DNS_HOST_MAX + 1];
};

static pthread_once_t ngx_media_dns_once = PTHREAD_ONCE_INIT;
static int ngx_media_dns_init_status;
static pthread_mutex_t ngx_media_dns_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t ngx_media_dns_thread;
static ngx_media_dns_query_t *ngx_media_dns_head, *ngx_media_dns_tail;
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

int
ngx_media_dns_poll(ngx_media_dns_t *dns, int max_wait_ms, int wake_fd)
{
    struct pollfd ready[NGX_MEDIA_DNS_SOCKETS + 1];
    struct timeval limit, tv, *wait;
    size_t i;
    int ms, rc;
    uint64_t signal;

    if (dns->failed) {
        return NGX_ERROR;
    }
    limit.tv_sec = max_wait_ms / 1000;
    limit.tv_usec = (max_wait_ms % 1000) * 1000;
    wait = ares_timeout(dns->channel, max_wait_ms >= 0 ? &limit : NULL, &tv);
    ms = wait != NULL ? wait->tv_sec * 1000 + (wait->tv_usec + 999) / 1000 : -1;
    ngx_memcpy(ready, dns->sockets, sizeof(dns->sockets));
    ready[NGX_MEDIA_DNS_SOCKETS] = (struct pollfd) { .fd = wake_fd, .events = POLLIN };
    rc = poll(ready, NGX_MEDIA_DNS_SOCKETS + 1, ms);
    if (rc < 0) {
        return errno == EINTR ? NGX_OK : NGX_ERROR;
    }
    if (ready[NGX_MEDIA_DNS_SOCKETS].revents & POLLIN) {
        do {
            rc = read(wake_fd, &signal, sizeof(signal));
        } while (rc < 0 && errno == EINTR);
    }
    for (i = 0; i < NGX_MEDIA_DNS_SOCKETS; i++) {
        if (ready[i].revents != 0 && dns->sockets[i].fd == ready[i].fd) {
            ares_process_fd(dns->channel,
                (ready[i].revents & (POLLIN | POLLERR | POLLHUP | POLLNVAL))
                    ? ready[i].fd : ARES_SOCKET_BAD,
                (ready[i].revents & POLLOUT) ? ready[i].fd : ARES_SOCKET_BAD);
        }
    }
    ares_process_fd(dns->channel, ARES_SOCKET_BAD, ARES_SOCKET_BAD);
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

void
ngx_media_dns_release(ngx_media_dns_query_t *q)
{
    if (q != NULL && atomic_fetch_sub(&q->refs, 1) == 1) {
        if (q->result != NULL) {
            ares_freeaddrinfo(q->result);
        }
        free(q);
    }
}

static void
ngx_media_dns_complete(void *data, int status, int timeouts,
    struct ares_addrinfo *result)
{
    ngx_media_dns_query_t *q = data;

    (void) timeouts;
    q->status = status;
    q->result = result;
    atomic_store(&q->done, 1);
    atomic_fetch_sub(&ngx_media_dns_pending, 1);
    ngx_media_dns_release(q);
}

static void *
ngx_media_dns_run(void *data)
{
    ngx_media_dns_t dns;
    ngx_media_dns_query_t *q, *next;
    int status, stopped, fd;

    (void) data;
    status = ngx_media_dns_open(&dns, 1);
    for ( ;; ) {
        (void) pthread_mutex_lock(&ngx_media_dns_lock);
        q = ngx_media_dns_head;
        ngx_media_dns_head = ngx_media_dns_tail = NULL;
        stopped = ngx_media_dns_stopping;
        fd = ngx_media_dns_fd;
        (void) pthread_mutex_unlock(&ngx_media_dns_lock);

        while (q != NULL) {
            next = q->next;
            if (status != ARES_SUCCESS || stopped || atomic_load(&q->refs) == 1) {
                ngx_media_dns_complete(q, status != ARES_SUCCESS
                                          ? status : ARES_ECANCELLED, 0, NULL);
            } else {
                ngx_media_dns_lookup(&dns, q->host, q->port, q->family,
                                     q->socktype, ngx_media_dns_complete, q);
            }
            q = next;
        }
        if (stopped) {
            break;
        }
        if (status == ARES_SUCCESS) {
            if (ngx_media_dns_poll(&dns, -1, fd) == NGX_OK) {
                continue;
            }
            ares_destroy(dns.channel);
            status = ngx_media_dns_open(&dns, 1);
        } else {
            /* Retry initialization on the next submission, not in a loop. */
            struct pollfd wake = { .fd = fd, .events = POLLIN };
            uint64_t signal;
            ssize_t n;

            if (poll(&wake, 1, -1) > 0) {
                do {
                    n = read(fd, &signal, sizeof(signal));
                } while (n < 0 && errno == EINTR);
                status = ngx_media_dns_open(&dns, 1);
            }
        }
    }
    if (status == ARES_SUCCESS) {
        ares_destroy(dns.channel);
    }
    return NULL;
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

ngx_int_t
ngx_media_dns_start(void)
{
    ngx_media_dns_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ngx_media_dns_fd < 0) {
        return NGX_ERROR;
    }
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
    ngx_media_dns_query_t *q = calloc(1, sizeof(*q));

    if (q == NULL) {
        return NULL;
    }
    ngx_memcpy(q->host, host->data, host->len);
    q->port = port;
    q->family = family;
    q->socktype = socktype;
    atomic_init(&q->refs, 2);
    atomic_init(&q->done, 0);
    (void) pthread_mutex_lock(&ngx_media_dns_lock);
    if (ngx_media_dns_fd < 0 || ngx_media_dns_stopping
        || atomic_load(&ngx_media_dns_pending) >= NGX_MEDIA_DNS_MAX_PENDING)
    {
        (void) pthread_mutex_unlock(&ngx_media_dns_lock);
        free(q);
        return NULL;
    }
    atomic_fetch_add(&ngx_media_dns_pending, 1);
    if (ngx_media_dns_tail != NULL) {
        ngx_media_dns_tail->next = q;
    } else {
        ngx_media_dns_head = q;
        ngx_media_dns_wake();
    }
    ngx_media_dns_tail = q;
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
