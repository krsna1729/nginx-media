#ifndef NGX_MEDIA_DNS_H
#define NGX_MEDIA_DNS_H

#include "ngx_media_platform.h"

#include <ares.h>
#include <poll.h>
#include <sys/socket.h>

#define NGX_MEDIA_DNS_HOST_MAX 253
#define NGX_MEDIA_DNS_SOCKETS 16

typedef struct {
    ares_channel   channel;
    struct pollfd  sockets[NGX_MEDIA_DNS_SOCKETS];
    int            failed;
} ngx_media_dns_t;

typedef struct {
    struct sockaddr_storage  addr;
    socklen_t                len;
} ngx_media_dns_address_t;

typedef struct ngx_media_dns_query_s ngx_media_dns_query_t;

int ngx_media_dns_open(ngx_media_dns_t *dns, int egress);
int ngx_media_dns_poll(ngx_media_dns_t *dns, int max_wait_ms, int wake_fd);
void ngx_media_dns_lookup(ngx_media_dns_t *dns, const char *host,
    ngx_uint_t port, int family, int socktype, ares_addrinfo_callback cb,
    void *data);

/* Numeric destinations bypass DNS. NGX_DECLINED means a hostname. */
ngx_int_t ngx_media_dns_literal(const ngx_str_t *host, ngx_uint_t port,
    ngx_media_dns_address_t *out);

/* One resolver thread per worker; no c-ares calls on either egress owner. */
ngx_int_t ngx_media_dns_start(void);
void ngx_media_dns_stop(void);
ngx_media_dns_query_t *ngx_media_dns_submit(const ngx_str_t *host,
    ngx_uint_t port, int family, int socktype);
ngx_int_t ngx_media_dns_result(ngx_media_dns_query_t *q, ngx_uint_t choice,
    ngx_media_dns_address_t *out, int *status);
void ngx_media_dns_release(ngx_media_dns_query_t *q);

#endif
