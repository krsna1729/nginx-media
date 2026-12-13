/*
 * Haivision libsrt backend for the SRT transport adapter (goal doc 11.1).
 *
 * Everything that is specific to libsrt lives here.  The adapter's callers
 * see only ngx_media_srt_* and never an SRTSOCKET.
 */

#include "ngx_media_srt_streamid.h"
#include "ngx_media_srt_transport.h"

#include <stdio.h>

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sys/socket.h>
#include <unistd.h>
#include <srt/srt.h>

/*
 * How many local addresses one listener can cover.  Two is what a bonded
 * listener needs: the listen address and the second address the other leg of
 * a group caller arrives on (goal doc 11.4).
 */
#define NGX_MEDIA_SRT_MAX_LISTEN_ADDRS  2

struct ngx_media_srt_listener_s {
    /*
     * The sockets this listener accepts on.  A plain listener has one; a
     * bonded listener has one per local address, and they are always passed
     * to srt_accept_bond() together, so a group caller is accepted as one
     * socket no matter which leg is seen first.
     */
    SRTSOCKET                 socks[NGX_MEDIA_SRT_MAX_LISTEN_ADDRS];
    ngx_uint_t                nsocks;
    ngx_media_srt_session_t  *sessions;
    ngx_media_srt_listener_t *next;
};

struct ngx_media_srt_session_s {
    SRTSOCKET                 sock;

    /*
     * Whether the socket has already been released.  Both shutdown and close
     * release it and either can be the first: a stopping thread shuts down
     * the session a sender is parked in, and that sender closes the same
     * session itself when the woken send reports the socket broken.  The flag
     * is atomic because those two really do run concurrently, and only one of
     * them may call srt_close: libsrt is free to hand a released socket id to
     * a new socket, and a second srt_close on the number would close
     * something that is not this session's any more.
     */
    ngx_atomic_t              closed;

    ngx_media_srt_listener_t *listener;
    ngx_media_srt_session_t  *next;
    ngx_log_t                *log;

    /* the multiplexer group slot + 1 this caller holds a reference on */
    ngx_uint_t                mux_group;
};

struct ngx_media_srt_poll_s {
    int                       eid;
};

static ngx_media_srt_listener_t *ngx_media_srt_listeners;
static ngx_media_srt_session_t  *ngx_media_srt_callers;

/*
 * Caller sessions are created and closed by the SRT output's sender threads,
 * several of which can connect at once, so the list they share is locked.
 */
static pthread_mutex_t  ngx_media_srt_callers_lock = PTHREAD_MUTEX_INITIALIZER;

static void ngx_media_srt_haivision_mux_release(ngx_uint_t group);
static pthread_mutex_t           ngx_media_srt_start_lock = PTHREAD_MUTEX_INITIALIZER;
static ngx_uint_t                ngx_media_srt_started;

/* the last failure, for the caller's own diagnostics */
static _Thread_local char ngx_media_srt_error[256];

static void
ngx_media_srt_note_error(const char *detail)
{
    size_t  len;

    if (detail == NULL) {
        detail = "unknown error";
    }

    len = strlen(detail);

    if (len >= sizeof(ngx_media_srt_error)) {
        len = sizeof(ngx_media_srt_error) - 1;
    }

    memcpy(ngx_media_srt_error, detail, len);
    ngx_media_srt_error[len] = '\0';
}

/*
 * srt_getversion() returns the library version as 0xMMmmpp.  Either
 * Haivision/srt or robotweax/srt answers this call, which is exactly how a
 * deployment can tell which of the two it linked.
 */
static const char *
ngx_media_srt_haivision_library_version(void)
{
    static char  version[32];
    int          v;

    if (version[0] != '\0') {
        return version;
    }

    v = srt_getversion();

    (void) snprintf(version, sizeof(version), "libsrt %d.%d.%d",
                    (v >> 16) & 0xff, (v >> 8) & 0xff, v & 0xff);

    return version;
}

static const char *
ngx_media_srt_haivision_last_error(void)
{
    return ngx_media_srt_error;
}

static ngx_media_srt_listener_t *ngx_media_srt_haivision_listen(
    const u_char *host, ngx_uint_t port,
    const ngx_media_srt_params_t *params, ngx_log_t *log);
static ngx_media_srt_listener_t *ngx_media_srt_haivision_listen_bond(
    const u_char *host, ngx_uint_t port, const u_char *bond_host,
    const ngx_media_srt_params_t *params, ngx_log_t *log);
static ngx_media_srt_listener_t *ngx_media_srt_haivision_listener_alloc(
    const SRTSOCKET *socks, ngx_uint_t nsocks, ngx_log_t *log);
static ngx_media_srt_listener_t *ngx_media_srt_haivision_listen_shared(
    const u_char *host, ngx_uint_t port,
    const ngx_media_srt_params_t *params, ngx_log_t *log);
static SRTSOCKET ngx_media_srt_haivision_bind(const u_char *host,
    ngx_uint_t port, ngx_uint_t group,
    const ngx_media_srt_params_t *params);
static void ngx_media_srt_haivision_listen_close(
    ngx_media_srt_listener_t *listener);
static void ngx_media_srt_haivision_listen_stop(
    ngx_media_srt_listener_t *listener);
static ngx_media_srt_session_t *ngx_media_srt_haivision_accept(
    ngx_media_srt_listener_t *listener, ngx_msec_t timeout_ms,
    ngx_log_t *log);
static ngx_media_srt_session_t *ngx_media_srt_haivision_accept_ready(
    ngx_media_srt_listener_t *listener, ngx_log_t *log);
static ngx_media_srt_session_t *ngx_media_srt_session_wrap(
    ngx_media_srt_listener_t *listener, SRTSOCKET sock, ngx_log_t *log);
static ngx_int_t ngx_media_srt_haivision_streamid(
    ngx_media_srt_session_t *session, u_char *buf, size_t cap);
static ngx_int_t ngx_media_srt_haivision_cryptomode(
    ngx_media_srt_session_t *session);
static ngx_int_t ngx_media_srt_haivision_recv(
    ngx_media_srt_session_t *session, u_char *buf, size_t cap,
    ngx_msec_t timeout_ms);
static ngx_media_srt_session_t *ngx_media_srt_haivision_connect(
    const u_char *host, ngx_uint_t port, const u_char *streamid,
    size_t streamid_len, ngx_msec_t timeout_ms,
    const ngx_media_srt_params_t *params, ngx_log_t *log);
static ngx_media_srt_session_t *ngx_media_srt_haivision_connect_shared(
    const u_char *host, ngx_uint_t port, const u_char *streamid,
    size_t streamid_len, ngx_msec_t timeout_ms,
    const ngx_media_srt_params_t *params, ngx_uint_t group, ngx_log_t *log);
static ngx_int_t ngx_media_srt_haivision_send(
    ngx_media_srt_session_t *session, const u_char *buf, size_t len,
    ngx_msec_t timeout_ms);
static void ngx_media_srt_haivision_stats(ngx_media_srt_session_t *session,
    ngx_media_srt_stats_t *out);
static void ngx_media_srt_haivision_session_shutdown(
    ngx_media_srt_session_t *session);
static void ngx_media_srt_haivision_session_close(
    ngx_media_srt_session_t *session);
static void ngx_media_srt_haivision_shutdown(void);
static ngx_int_t ngx_media_srt_haivision_connect_state(
    ngx_media_srt_session_t *session);

static ngx_media_srt_poll_t *ngx_media_srt_haivision_poll_create(
    ngx_log_t *log);
static void ngx_media_srt_haivision_poll_destroy(ngx_media_srt_poll_t *poll);
static ngx_int_t ngx_media_srt_haivision_poll_add_listener(
    ngx_media_srt_poll_t *poll, ngx_media_srt_listener_t *listener);
static void ngx_media_srt_haivision_poll_remove_listener(
    ngx_media_srt_poll_t *poll, ngx_media_srt_listener_t *listener);
static ngx_int_t ngx_media_srt_haivision_poll_add_session(
    ngx_media_srt_poll_t *poll, ngx_media_srt_session_t *session);
static void ngx_media_srt_haivision_poll_remove_session(
    ngx_media_srt_poll_t *poll, ngx_media_srt_session_t *session);
static ngx_int_t ngx_media_srt_haivision_poll_wait(
    ngx_media_srt_poll_t *poll, ngx_msec_t timeout_ms,
    ngx_media_srt_poll_event_t *events, ngx_uint_t max, ngx_uint_t *count);
static ngx_media_srt_session_t *ngx_media_srt_session_by_socket(
    SRTSOCKET sock);

ngx_media_srt_ops_t ngx_media_srt_haivision_ops = {
    "srt",
    ngx_media_srt_haivision_listen,
    ngx_media_srt_haivision_listen_close,
    ngx_media_srt_haivision_listen_stop,
    ngx_media_srt_haivision_accept,
    ngx_media_srt_haivision_accept_ready,
    ngx_media_srt_haivision_streamid,
    ngx_media_srt_haivision_recv,
    ngx_media_srt_haivision_connect,
    ngx_media_srt_haivision_send,
    ngx_media_srt_haivision_stats,
    ngx_media_srt_haivision_session_shutdown,
    ngx_media_srt_haivision_session_close,
    ngx_media_srt_haivision_poll_create,
    ngx_media_srt_haivision_poll_destroy,
    ngx_media_srt_haivision_poll_add_listener,
    ngx_media_srt_haivision_poll_remove_listener,
    ngx_media_srt_haivision_poll_add_session,
    ngx_media_srt_haivision_poll_remove_session,
    ngx_media_srt_haivision_poll_wait,
    ngx_media_srt_haivision_library_version,
    ngx_media_srt_haivision_last_error,
    ngx_media_srt_haivision_shutdown,
    ngx_media_srt_haivision_listen_bond,
    ngx_media_srt_haivision_listen_shared,
    ngx_media_srt_haivision_connect_shared,
    ngx_media_srt_haivision_cryptomode,
    ngx_media_srt_haivision_connect_state,
    1
};

/*
 * SRTO_CRYPTOMODE is declared in srt.h only when the library was built with
 * the AEAD API preview.  The option number is stable, so it is used directly
 * when the header hides it; a library that does not implement the option
 * rejects the call, and that is reported instead of silently downgrading to
 * AES-CTR.
 */
#ifdef ENABLE_AEAD_API_PREVIEW
#define NGX_MEDIA_SRT_OPT_CRYPTOMODE  SRTO_CRYPTOMODE
#else
#define NGX_MEDIA_SRT_OPT_CRYPTOMODE  62
#endif

/*
 * Encryption (goal doc 11).  The parameters are library options, not module
 * logic: SRTO_PASSPHRASE enables encryption, SRTO_PBKEYLEN picks AES-128/192/
 * 256, SRTO_CRYPTOMODE picks CTR or GCM, and SRTO_ENFORCEDENCRYPTION decides
 * whether a peer with a different secret is rejected or tolerated.  Both
 * Haivision/srt and robotweax/srt implement all four.
 */
static ngx_int_t
ngx_media_srt_haivision_apply_crypto(SRTSOCKET sock,
    const ngx_media_srt_params_t *params)
{
    int  keylen, mode, enforced;

    if (params == NULL || params->passphrase == NULL
        || params->passphrase_len == 0)
    {
        return NGX_OK;
    }

    if (srt_setsockopt(sock, 0, SRTO_PASSPHRASE, params->passphrase,
                       (int) params->passphrase_len) == SRT_ERROR)
    {
        ngx_media_srt_note_error("SRT rejected the passphrase");
        return NGX_ERROR;
    }

    if (params->pbkeylen != 0) {
        keylen = (int) params->pbkeylen;

        if (srt_setsockopt(sock, 0, SRTO_PBKEYLEN, &keylen,
                           sizeof(keylen)) == SRT_ERROR)
        {
            ngx_media_srt_note_error("SRT rejected the key length");
            return NGX_ERROR;
        }
    }

    if (params->cryptomode == NGX_MEDIA_SRT_CRYPTO_GCM) {
        /*
         * SRT_CM_AES_GCM: SRTO_CRYPTOMODE takes 0 auto, 1 AES-CTR,
         * 2 AES-GCM.  The constant is not in the public header, so the
         * value is spelled out here; a peer that does not request GCM is
         * rejected at the handshake rather than downgraded to AES-CTR.
         */
        mode = 2;

        if (srt_setsockopt(sock, 0, NGX_MEDIA_SRT_OPT_CRYPTOMODE, &mode,
                           sizeof(mode)) == SRT_ERROR)
        {
            /*
             * The library was built without the AEAD API preview, so it has
             * no AES-GCM at all.  Say so: "listener failed" alone would send
             * an operator looking at addresses and firewalls.
             */
            ngx_media_srt_note_error("AES-GCM is not available in this SRT "
                                     "library build (SRTO_CRYPTOMODE "
                                     "rejected); use ctr");
            return NGX_ERROR;
        }
    }

    enforced = params->enforced ? 1 : 0;

    if (srt_setsockopt(sock, 0, SRTO_ENFORCEDENCRYPTION, &enforced,
                       sizeof(enforced)) == SRT_ERROR)
    {
        return NGX_ERROR;
    }

    return NGX_OK;
}

/*
 * The local address a listener binds, as the library's own srt_bind() wants
 * it.  Both bind paths need it, and the address of the shared one is also the
 * address the application-owned socket is bound to, so it is built once here.
 */
static ngx_int_t
ngx_media_srt_haivision_addr(const u_char *host, ngx_uint_t port,
    struct sockaddr_in *addr)
{
    if (host == NULL || host[0] == '\0' || port == 0 || port > 65535) {
        ngx_media_srt_note_error("invalid listen address");
        return NGX_ERROR;
    }

    ngx_memzero(addr, sizeof(*addr));
    addr->sin_family = AF_INET;
    addr->sin_port = htons((uint16_t) port);

    if (inet_pton(AF_INET, (const char *) host, &addr->sin_addr) != 1) {
        ngx_media_srt_note_error("unparsable listen address");
        return NGX_ERROR;
    }

    return NGX_OK;
}

/*
 * The library starts once per process, and this is the only place a socket is
 * created, so the startup belongs to this pair rather than to each caller.
 * A failure is reported here, once, the way the callers used to report it
 * themselves.
 */
static SRTSOCKET
ngx_media_srt_haivision_socket(void)
{
    SRTSOCKET  sock;

    (void) pthread_mutex_lock(&ngx_media_srt_start_lock);
    if (!ngx_media_srt_started) {
        if (srt_startup() == SRT_ERROR) {
            ngx_media_srt_note_error(srt_getlasterror_str());
            (void) pthread_mutex_unlock(&ngx_media_srt_start_lock);
            return SRT_INVALID_SOCK;
        }

        ngx_media_srt_started = 1;
    }
    (void) pthread_mutex_unlock(&ngx_media_srt_start_lock);

    sock = srt_create_socket();

    if (sock == SRT_INVALID_SOCK) {
        ngx_media_srt_note_error(srt_getlasterror_str());
    }

    return sock;
}

/*
 * The listen options, applied to a socket that is not bound yet.  `group`
 * enables group acceptance, which the library only allows before the socket
 * starts listening, so it is set here and not by the caller.
 */
static ngx_int_t
ngx_media_srt_haivision_configure(SRTSOCKET sock, ngx_uint_t group,
    const ngx_media_srt_params_t *params)
{
    int  transtype, yes, timeout, allow;

    transtype = SRTT_LIVE;
    yes = 1;
    timeout = 1000;

    if (srt_setsockopt(sock, 0, SRTO_TRANSTYPE, &transtype,
                       sizeof(transtype)) == SRT_ERROR
        || srt_setsockopt(sock, 0, SRTO_REUSEADDR, &yes, sizeof(yes))
           == SRT_ERROR
        || srt_setsockopt(sock, 0, SRTO_RCVTIMEO, &timeout,
                          sizeof(timeout)) == SRT_ERROR
        || ngx_media_srt_haivision_apply_crypto(sock, params) != NGX_OK)
    {
        if (ngx_media_srt_last_error()[0] == '\0') {
            ngx_media_srt_note_error(srt_getlasterror_str());
        }

        return NGX_ERROR;
    }

    if (group) {
        allow = 1;

        if (srt_setsockopt(sock, 0, SRTO_GROUPCONNECT, &allow,
                           sizeof(allow)) == SRT_ERROR)
        {
            /*
             * A distribution libsrt is routinely built with bonding
             * compiled out: the header declares SRTO_GROUPCONNECT and the
             * symbol exists, but the option is unknown to the library.  Say
             * which one it is, so the operator does not go looking at
             * addresses and firewalls.
             */
            ngx_media_srt_note_error("this SRT library was built without "
                                     "bonding (SRTO_GROUPCONNECT rejected), "
                                     "so it cannot accept group callers");

            return NGX_ERROR;
        }
    }

    return NGX_OK;
}

/*
 * Creates one socket, bound and listening on one local address.
 */
static SRTSOCKET
ngx_media_srt_haivision_bind(const u_char *host, ngx_uint_t port,
    ngx_uint_t group, const ngx_media_srt_params_t *params)
{
    struct sockaddr_in  addr;
    SRTSOCKET           sock;

    if (ngx_media_srt_haivision_addr(host, port, &addr) != NGX_OK) {
        return SRT_INVALID_SOCK;
    }

    sock = ngx_media_srt_haivision_socket();

    if (sock == SRT_INVALID_SOCK) {
        ngx_media_srt_note_error(srt_getlasterror_str());
        return SRT_INVALID_SOCK;
    }

    if (ngx_media_srt_haivision_configure(sock, group, params) != NGX_OK) {
        (void) srt_close(sock);
        return SRT_INVALID_SOCK;
    }

    if (srt_bind(sock, (struct sockaddr *) &addr, sizeof(addr)) == SRT_ERROR
        || srt_listen(sock, 8) == SRT_ERROR)
    {
        ngx_media_srt_note_error(srt_getlasterror_str());
        (void) srt_close(sock);
        return SRT_INVALID_SOCK;
    }

    return sock;
}

/*
 * The shared listener: one endpoint that every worker binds.
 *
 * libsrt's SRTSOCKET is a handle rather than a descriptor - getsockopt() and
 * fcntl() on it fail with EBADF - and its option list has no SO_REUSEPORT
 * passthrough, so the only moment at which the socket the library will
 * receive on can be given SO_REUSEPORT is before that socket exists.  So it is
 * created here, bound here, and handed over with srt_bind_acquire(), the
 * public API for exactly that: the library then attaches it to the listener
 * instead of creating one of its own (CChannel::attach(), which never calls
 * ::bind()).  Every worker of the instance does the same on the same address,
 * the kernel spreads incoming flows across those sockets by 4-tuple, and each
 * session stays on the one it landed on for its whole life.
 *
 * The descriptor is the library's from the moment srt_bind_acquire() returns:
 * srt_close() on the socket releases it, and closing it here as well would
 * release whatever the process opened under that number next.  See
 * docs/operations.md for what sharing a port costs when the set of processes
 * bound to it changes.
 */
static SRTSOCKET
ngx_media_srt_haivision_bind_shared(const u_char *host, ngx_uint_t port,
    const ngx_media_srt_params_t *params)
{
#if !defined(SO_REUSEPORT)

    /*
     * A platform without SO_REUSEPORT cannot share one port between
     * processes at all, so the mode is refused rather than approximated by
     * binding one endpoint per worker, which is a different directive.  The
     * interface is kept whole so the caller needs no #if of its own; the
     * parameters are unused because there is nothing to bind.
     */
    (void) host;
    (void) port;
    (void) params;

    ngx_media_srt_note_error("this platform has no SO_REUSEPORT, which the "
                             "shared listener is built on; give each worker "
                             "its own media_srt_listen endpoint instead");

    return SRT_INVALID_SOCK;

#else

    struct sockaddr_in  addr;
    SRTSOCKET           sock;
    char                detail[192];
    int                 fd, yes;

    if (ngx_media_srt_haivision_addr(host, port, &addr) != NGX_OK) {
        return SRT_INVALID_SOCK;
    }

    sock = ngx_media_srt_haivision_socket();

    if (sock == SRT_INVALID_SOCK) {
        ngx_media_srt_note_error(srt_getlasterror_str());
        return SRT_INVALID_SOCK;
    }

    /* the shared mode never accepts group callers: the two do not combine */
    if (ngx_media_srt_haivision_configure(sock, 0, params) != NGX_OK) {
        (void) srt_close(sock);
        return SRT_INVALID_SOCK;
    }

    fd = socket(AF_INET, SOCK_DGRAM, 0);

    if (fd < 0) {
        (void) snprintf(detail, sizeof(detail),
                        "could not create the UDP socket a shared listener "
                        "needs: %s", strerror(errno));
        ngx_media_srt_note_error(detail);
        (void) srt_close(sock);
        return SRT_INVALID_SOCK;
    }

    yes = 1;

    if (setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &yes, sizeof(yes)) < 0) {
        (void) snprintf(detail, sizeof(detail),
                        "SO_REUSEPORT was refused on the shared listener "
                        "socket: %s; this process cannot share the port with "
                        "the other workers", strerror(errno));
        ngx_media_srt_note_error(detail);
        (void) close(fd);
        (void) srt_close(sock);
        return SRT_INVALID_SOCK;
    }

    /*
     * Bound here rather than by the library, because the library would bind
     * its own socket.  The one way this still fails with an address in use is
     * a process holding the port without SO_REUSEPORT - the generation a
     * reload is replacing when the directive changes, or a foreign process -
     * and that is what the ingest thread retries.
     */
    if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) < 0) {
        (void) snprintf(detail, sizeof(detail),
                        "the shared listener could not bind %s:%lu: %s (the "
                        "port is held by something without SO_REUSEPORT)",
                        (const char *) host, (unsigned long) port,
                        strerror(errno));
        ngx_media_srt_note_error(detail);
        (void) close(fd);
        (void) srt_close(sock);
        return SRT_INVALID_SOCK;
    }

    if (srt_bind_acquire(sock, fd) == SRT_ERROR) {
        ngx_media_srt_note_error(srt_getlasterror_str());

        /*
         * Whether the library took the descriptor is not something its
         * return value says: it attaches the socket part way through and
         * closes it again if it fails after that, so it is closed here only
         * while it is still open, which is what "not taken" looks like.
         */
        if (fcntl(fd, F_GETFD) != -1) {
            (void) close(fd);
        }

        (void) srt_close(sock);
        return SRT_INVALID_SOCK;
    }

    if (srt_listen(sock, 8) == SRT_ERROR) {
        ngx_media_srt_note_error(srt_getlasterror_str());
        (void) srt_close(sock);
        return SRT_INVALID_SOCK;
    }

    return sock;

#endif /* SO_REUSEPORT */
}

static ngx_media_srt_listener_t *
ngx_media_srt_haivision_listener_alloc(const SRTSOCKET *socks,
    ngx_uint_t nsocks, ngx_log_t *log)
{
    ngx_media_srt_listener_t  *listener;
    ngx_uint_t                 i;

    listener = ngx_alloc(sizeof(ngx_media_srt_listener_t), log);
    if (listener == NULL) {
        for (i = 0; i < nsocks; i++) {
            (void) srt_close(socks[i]);
        }

        ngx_media_srt_note_error("out of memory");
        return NULL;
    }

    ngx_memzero(listener, sizeof(ngx_media_srt_listener_t));

    for (i = 0; i < nsocks; i++) {
        listener->socks[i] = socks[i];
    }

    listener->nsocks = nsocks;
    listener->next = ngx_media_srt_listeners;
    ngx_media_srt_listeners = listener;

    return listener;
}

static ngx_media_srt_listener_t *
ngx_media_srt_haivision_listen(const u_char *host, ngx_uint_t port,
    const ngx_media_srt_params_t *params, ngx_log_t *log)
{
    SRTSOCKET  sock;

    sock = ngx_media_srt_haivision_bind(host, port, 0, params);
    if (sock == SRT_INVALID_SOCK) {
        return NULL;
    }

    return ngx_media_srt_haivision_listener_alloc(&sock, 1, log);
}

/*
 * The bonded listener (goal doc 11.4).  Both local addresses are bound with
 * group acceptance enabled, and both sockets are handed to srt_accept_bond()
 * together, so the library returns one socket for the whole group.  That
 * socket is an ordinary session to everything above this file: the core
 * registers one source for the bonded publisher and the selector has one
 * candidate, never one per leg.
 */
static ngx_media_srt_listener_t *
ngx_media_srt_haivision_listen_bond(const u_char *host, ngx_uint_t port,
    const u_char *bond_host, const ngx_media_srt_params_t *params,
    ngx_log_t *log)
{
    SRTSOCKET  socks[NGX_MEDIA_SRT_MAX_LISTEN_ADDRS];

    if (bond_host == NULL || bond_host[0] == '\0') {
        ngx_media_srt_note_error("bonded listener without a second address");
        return NULL;
    }

    socks[0] = ngx_media_srt_haivision_bind(host, port, 1, params);

    if (socks[0] == SRT_INVALID_SOCK) {
        return NULL;
    }

    socks[1] = ngx_media_srt_haivision_bind(bond_host, port, 1, params);

    if (socks[1] == SRT_INVALID_SOCK) {
        (void) srt_close(socks[0]);
        return NULL;
    }

    return ngx_media_srt_haivision_listener_alloc(socks, 2, log);
}

/*
 * The shared listener, as the transport adapter names it: the socket creation
 * above, plus the listener object every other listen path builds.  The
 * endpoint is one address for the whole instance, so this is what a worker
 * binds when the configuration asks for one shared port.
 */
static ngx_media_srt_listener_t *
ngx_media_srt_haivision_listen_shared(const u_char *host, ngx_uint_t port,
    const ngx_media_srt_params_t *params, ngx_log_t *log)
{
    SRTSOCKET  sock;

    sock = ngx_media_srt_haivision_bind_shared(host, port, params);
    if (sock == SRT_INVALID_SOCK) {
        return NULL;
    }

    return ngx_media_srt_haivision_listener_alloc(&sock, 1, log);
}

/*
 * Releases the listening sockets and nothing else.  An accepted SRT session
 * has its own socket, bound to the same local port and connected to its
 * peer, so closing the listener's sockets leaves the sessions running; that
 * is what lets a worker that is shutting down free the port immediately
 * without disturbing the publishers it is still draining.
 *
 * The listener stays in the global list: its sessions are found through it,
 * and the entry with no sockets left is what listen_close() finally frees.
 */
static void
ngx_media_srt_haivision_listen_stop(ngx_media_srt_listener_t *listener)
{
    ngx_uint_t  i;

    if (listener == NULL) {
        return;
    }

    for (i = 0; i < listener->nsocks; i++) {

        if (listener->socks[i] == SRT_INVALID_SOCK) {
            continue;
        }

        /*
         * A released socket id must never be matched again by a socket that
         * reuses the number, so it is forgotten as it is closed.
         */
        (void) srt_close(listener->socks[i]);
        listener->socks[i] = SRT_INVALID_SOCK;
    }
}

static void
ngx_media_srt_haivision_listen_close(ngx_media_srt_listener_t *listener)
{
    ngx_media_srt_session_t   *session, *next;
    ngx_media_srt_listener_t **pp;
    ngx_uint_t                 i;

    if (listener == NULL) {
        return;
    }

    /* closing a listener closes every session it accepted */
    for (session = listener->sessions; session != NULL; session = next) {
        next = session->next;

        /* a session already shut down must not be released a second time */
        if (ngx_atomic_fetch_add(&session->closed, 1) == 0) {
            (void) srt_close(session->sock);
        }

        ngx_free(session);
    }

    listener->sessions = NULL;

    for (i = 0; i < listener->nsocks; i++) {

        if (listener->socks[i] == SRT_INVALID_SOCK) {
            continue;
        }

        (void) srt_close(listener->socks[i]);
        listener->socks[i] = SRT_INVALID_SOCK;
    }

    for (pp = &ngx_media_srt_listeners; *pp != NULL; pp = &(*pp)->next) {
        if (*pp == listener) {
            *pp = listener->next;
            break;
        }
    }

    ngx_free(listener);
}

static ngx_media_srt_session_t *
ngx_media_srt_haivision_accept(ngx_media_srt_listener_t *listener,
    ngx_msec_t timeout_ms, ngx_log_t *log)
{
    SRTSOCKET  sock;

    if (listener == NULL || timeout_ms > (ngx_msec_t) INT_MAX) {
        return NULL;
    }

    /*
     * srt_accept() ignores SRTO_RCVTIMEO and blocks forever, which would pin
     * the helper thread (and the worker shutdown that joins it);
     * srt_accept_bond() accepts with a real timeout.  Every address of the
     * listener is passed, so whichever leg of a group caller arrives first
     * yields the same single socket for the whole group.
     */
    sock = srt_accept_bond(listener->socks, (int) listener->nsocks,
                           (int64_t) timeout_ms);
    if (sock == SRT_INVALID_SOCK) {
        return NULL;
    }

    return ngx_media_srt_session_wrap(listener, sock, log);
}

static ngx_media_srt_session_t *
ngx_media_srt_haivision_accept_ready(ngx_media_srt_listener_t *listener,
    ngx_log_t *log)
{
    SRTSOCKET  sock;
    ngx_uint_t i;
    int        zero = 0, one = 1;

    if (listener == NULL) {
        return NULL;
    }

    /*
     * A listener that is driven by a poll must be non-blocking: accept is
     * only called after the poll reported a pending connection, and it may
     * never block the shared scheduler.
     */
    for (i = 0; i < listener->nsocks; i++) {
        if (srt_setsockopt(listener->socks[i], 0, SRTO_RCVSYN, &zero,
                           sizeof(zero)) == SRT_ERROR)
        {
            return NULL;
        }
    }

    /*
     * The poll reports whichever address of a bonded listener the first leg
     * arrived on, and srt_accept() returns the group socket when a group
     * caller is behind a pending connection, so both legs become this one
     * session.  It is taken per socket rather than through
     * srt_accept_bond(), which subscribes a fresh poll of its own and so
     * cannot see a connection that is already queued and did not arrive
     * while it was watching.
     */
    sock = SRT_INVALID_SOCK;

    for (i = 0; i < listener->nsocks && sock == SRT_INVALID_SOCK; i++) {
        sock = srt_accept(listener->socks[i], NULL, NULL);
    }

    if (sock == SRT_INVALID_SOCK) {
        return NULL;
    }

    /* the session itself blocks with an explicit receive timeout */
    if (srt_setsockopt(sock, 0, SRTO_RCVSYN, &one, sizeof(one)) == SRT_ERROR) {
        (void) srt_close(sock);
        return NULL;
    }

    return ngx_media_srt_session_wrap(listener, sock, log);
}

static ngx_media_srt_session_t *
ngx_media_srt_session_wrap(ngx_media_srt_listener_t *listener, SRTSOCKET sock,
    ngx_log_t *log)
{
    ngx_media_srt_session_t  *session;

    session = ngx_alloc(sizeof(ngx_media_srt_session_t), log);
    if (session == NULL) {
        (void) srt_close(sock);
        return NULL;
    }

    ngx_memzero(session, sizeof(ngx_media_srt_session_t));

    session->sock = sock;
    session->listener = listener;
    session->log = log;

    /* a caller session belongs to no listener and lives on its own list */
    if (listener != NULL) {
        session->next = listener->sessions;
        listener->sessions = session;

    } else {
        (void) pthread_mutex_lock(&ngx_media_srt_callers_lock);
        session->next = ngx_media_srt_callers;
        ngx_media_srt_callers = session;
        (void) pthread_mutex_unlock(&ngx_media_srt_callers_lock);
    }

    return session;
}

static ngx_int_t
ngx_media_srt_haivision_streamid(ngx_media_srt_session_t *session, u_char *buf,
    size_t cap)
{
    int  len;

    if (session == NULL || buf == NULL || cap == 0 || cap > (size_t) INT_MAX) {
        return -1;
    }

    len = (int) cap;

    if (srt_getsockopt(session->sock, 0, SRTO_STREAMID, buf, &len)
        == SRT_ERROR)
    {
        return -1;
    }

    return (ngx_int_t) len;
}

/*
 * The negotiated cipher, or 0 when the session is not encrypted: with
 * enforcement off, a caller without the passphrase is accepted, and the
 * mode read back is then only the listener's configured value.  A library
 * without the AEAD API rejects the mode read (-1).
 */
static ngx_int_t
ngx_media_srt_haivision_cryptomode(ngx_media_srt_session_t *session)
{
    int  mode, state, len = sizeof(state);

    if (srt_getsockopt(session->sock, 0, SRTO_RCVKMSTATE, &state, &len)
        == SRT_ERROR || state != SRT_KM_S_SECURED)
    {
        return 0;
    }

    len = sizeof(mode);

    if (srt_getsockopt(session->sock, 0, NGX_MEDIA_SRT_OPT_CRYPTOMODE, &mode,
                       &len) == SRT_ERROR)
    {
        return -1;
    }

    return mode;
}

/*
 * Caller side: connect to a destination and announce an optional stream id.
 * The session is a normal session (sending instead of receiving), so the
 * caller's lifecycle code is the same as for an accepted publisher.
 */
static ngx_media_srt_session_t *
ngx_media_srt_haivision_connect(const u_char *host, ngx_uint_t port,
    const u_char *streamid, size_t streamid_len, ngx_msec_t timeout_ms,
    const ngx_media_srt_params_t *params, ngx_log_t *log)
{
    return ngx_media_srt_haivision_connect_shared(host, port, streamid,
                                                  streamid_len, timeout_ms,
                                                  params, 0, log);
}

/*
 * Multiplexer groups.  libsrt gives every caller socket that is not bound
 * its own multiplexer: a UDP socket plus a send thread and a receive thread.
 * A worker with hundreds of destinations then runs hundreds of pacing
 * threads, each waking for one stream, and that wakeup traffic - not the
 * packets - is what a large fanout spends its CPU on.  Callers bound to the
 * same local endpoint share one multiplexer instead, so a group costs one
 * thread pair however many destinations it has.
 *
 * A group remembers the local port its first caller was given, and only for
 * as long as one of this process's sessions still holds that endpoint open.
 * While one does, libsrt resolves a bind to the port to its own existing
 * multiplexer and no second UDP socket is created.  Once the last one closes,
 * the kernel may hand the port to anyone - another nginx worker included - and
 * binding it again with address reuse would split its datagrams between two
 * sockets, so the group forgets it and its next caller takes a fresh port.
 * A failed bind falls back to a private endpoint: sharing never stands
 * between a destination and its connection.
 */
#define NGX_MEDIA_SRT_MUX_GROUPS  64

static pthread_mutex_t  ngx_media_srt_mux_lock = PTHREAD_MUTEX_INITIALIZER;
static uint16_t         ngx_media_srt_mux_port[2 * NGX_MEDIA_SRT_MUX_GROUPS];
static ngx_uint_t       ngx_media_srt_mux_sessions[2 * NGX_MEDIA_SRT_MUX_GROUPS];

/* a connected caller takes a reference on its group's endpoint */
static void
ngx_media_srt_haivision_mux_hold(ngx_media_srt_session_t *session,
    ngx_uint_t slot, uint16_t port)
{
    (void) pthread_mutex_lock(&ngx_media_srt_mux_lock);
    if (ngx_media_srt_mux_sessions[slot] == 0) {
        ngx_media_srt_mux_port[slot] = port;
    }
    if (ngx_media_srt_mux_port[slot] == port) {
        ngx_media_srt_mux_sessions[slot]++;
        session->mux_group = slot + 1;
    }
    (void) pthread_mutex_unlock(&ngx_media_srt_mux_lock);
}

static void
ngx_media_srt_haivision_mux_release(ngx_uint_t group)
{
    ngx_uint_t  slot;

    if (group == 0) {
        return;
    }

    slot = group - 1;
    (void) pthread_mutex_lock(&ngx_media_srt_mux_lock);
    if (ngx_media_srt_mux_sessions[slot] > 0
        && --ngx_media_srt_mux_sessions[slot] == 0)
    {
        ngx_media_srt_mux_port[slot] = 0;
    }
    (void) pthread_mutex_unlock(&ngx_media_srt_mux_lock);
}

typedef union {
    struct sockaddr     sockaddr;
    struct sockaddr_in  v4;
    struct sockaddr_in6 v6;
} ngx_media_srt_sockaddr_t;

/* binds a caller into its group; *bound is the local port it got */
static ngx_int_t
ngx_media_srt_haivision_bind_group(SRTSOCKET sock, ngx_uint_t slot,
    int family, uint16_t *bound)
{
    ngx_media_srt_sockaddr_t local;
    in_port_t          *wire_port;
    socklen_t           addrlen;
    int                 yes = 1, len;
    uint16_t            port;

    if (srt_setsockopt(sock, 0, SRTO_REUSEADDR, &yes, sizeof(yes))
        == SRT_ERROR)
    {
        return NGX_ERROR;
    }

    /* a port no live session of ours holds is not ours to reuse */
    (void) pthread_mutex_lock(&ngx_media_srt_mux_lock);
    port = (ngx_media_srt_mux_sessions[slot] != 0)
           ? ngx_media_srt_mux_port[slot] : 0;
    (void) pthread_mutex_unlock(&ngx_media_srt_mux_lock);

    ngx_memzero(&local, sizeof(local));
    local.sockaddr.sa_family = family;
    if (family == AF_INET) {
        addrlen = sizeof(local.v4);
        wire_port = &local.v4.sin_port;
    } else {
        addrlen = sizeof(local.v6);
        wire_port = &local.v6.sin6_port;
    }
    *wire_port = htons(port);

    if (srt_bind(sock, &local.sockaddr, addrlen)
        == SRT_ERROR)
    {
        if (port == 0) {
            return NGX_ERROR;
        }

        /* the group's endpoint is gone and its port was taken: start over */
        *wire_port = 0;
        if (srt_bind(sock, &local.sockaddr, addrlen)
            == SRT_ERROR)
        {
            return NGX_ERROR;
        }
        port = 0;
    }

    if (port != 0) {
        *bound = port;
        return NGX_OK;
    }

    len = addrlen;
    if (srt_getsockname(sock, &local.sockaddr, &len)
        == SRT_ERROR)
    {
        *bound = 0;
        return NGX_OK;
    }

    *bound = ntohs(*wire_port);
    return NGX_OK;
}

static ngx_media_srt_session_t *
ngx_media_srt_haivision_connect_shared(const u_char *host, ngx_uint_t port,
    const u_char *streamid, size_t streamid_len, ngx_msec_t timeout_ms,
    const ngx_media_srt_params_t *params, ngx_uint_t group, ngx_log_t *log)
{
    ngx_uint_t                slot;
    uint16_t                  bound;
    ngx_media_srt_session_t  *session;
    ngx_media_srt_sockaddr_t  addr;
    int                       addrlen;
    SRTSOCKET                 sock;
    int                       transtype, timeout, sndsyn, rcvsyn;

    ngx_media_srt_error[0] = '\0';

    if (host == NULL || host[0] == '\0' || port == 0 || port > 65535) {
        ngx_media_srt_note_error("invalid destination");
        return NULL;
    }

    ngx_memzero(&addr, sizeof(addr));
    if (inet_pton(AF_INET, (const char *) host,
                  &addr.v4.sin_addr) == 1)
    {
        addr.sockaddr.sa_family = AF_INET;
        addr.v4.sin_port = htons(port);
        addrlen = sizeof(addr.v4);
    } else if (inet_pton(AF_INET6, (const char *) host,
                         &addr.v6.sin6_addr) == 1)
    {
        addr.sockaddr.sa_family = AF_INET6;
        addr.v6.sin6_port = htons(port);
        addrlen = sizeof(addr.v6);
    } else {
        ngx_media_srt_note_error("bad address");
        return NULL;
    }

    sock = ngx_media_srt_haivision_socket();
    if (sock == SRT_INVALID_SOCK) {
        return NULL;
    }

    transtype = SRTT_LIVE;
    timeout = (timeout_ms > (ngx_msec_t) INT_MAX) ? INT_MAX
                                                  : (int) timeout_ms;
    sndsyn = 0;

    /*
     * Asynchronous connect: srt_connect only starts the handshake and the
     * library completes it on its receive thread, where connect_state()
     * reads the result.  A blocking connect here waited out SRTO_CONNTIMEO
     * on a dead destination inside the egress lane that every other
     * destination of the lane is sent from.
     */
    rcvsyn = 0;

    if (srt_setsockopt(sock, 0, SRTO_TRANSTYPE, &transtype,
                       sizeof(transtype)) == SRT_ERROR
        || srt_setsockopt(sock, 0, SRTO_CONNTIMEO, &timeout,
                          sizeof(timeout)) == SRT_ERROR
        || srt_setsockopt(sock, 0, SRTO_SNDTIMEO, &timeout,
                          sizeof(timeout)) == SRT_ERROR
        || srt_setsockopt(sock, 0, SRTO_SNDSYN, &sndsyn,
                          sizeof(sndsyn)) == SRT_ERROR
        || srt_setsockopt(sock, 0, SRTO_RCVSYN, &rcvsyn,
                          sizeof(rcvsyn)) == SRT_ERROR
        || ngx_media_srt_haivision_apply_crypto(sock, params) != NGX_OK)
    {
        ngx_media_srt_note_error(srt_getlasterror_str());
        (void) srt_close(sock);
        return NULL;
    }

    {
        int  sndbuf = 4 * 1024 * 1024;

        (void) srt_setsockopt(sock, 0, SRTO_SNDBUF, &sndbuf, sizeof(sndbuf));
    }

    if (streamid != NULL && streamid_len > 0) {
        u_char  id[NGX_MEDIA_SRT_STREAMID_MAX + 1];

        if (streamid_len > NGX_MEDIA_SRT_STREAMID_MAX) {
            ngx_media_srt_note_error("stream ID too long");
            (void) srt_close(sock);
            return NULL;
        }

        ngx_memcpy(id, streamid, streamid_len);
        id[streamid_len] = '\0';

        if (srt_setsockopt(sock, 0, SRTO_STREAMID, id,
                           (int) streamid_len + 1) == SRT_ERROR)
        {
            ngx_media_srt_note_error(srt_getlasterror_str());
            (void) srt_close(sock);
            return NULL;
        }
    }

    /* a group that cannot be joined is a private endpoint, not a failure */
    slot = group % NGX_MEDIA_SRT_MUX_GROUPS;
    if (addr.sockaddr.sa_family == AF_INET6) {
        slot += NGX_MEDIA_SRT_MUX_GROUPS;
    }
    bound = 0;
    if (group != 0
        && ngx_media_srt_haivision_bind_group(sock, slot,
                addr.sockaddr.sa_family, &bound) != NGX_OK)
    {
        (void) srt_close(sock);
        return ngx_media_srt_haivision_connect_shared(host, port, streamid,
                                                      streamid_len,
                                                      timeout_ms, params, 0,
                                                      log);
    }

    /* Allocate the wrapper before any asynchronous operation can start. */
    session = ngx_media_srt_session_wrap(NULL, sock, log);
    if (session == NULL) {
        ngx_media_srt_note_error("could not allocate SRT session");
        return NULL;
    }

    if (srt_connect(sock, &addr.sockaddr, addrlen) == SRT_ERROR) {
        ngx_media_srt_note_error(srt_getlasterror_str());
        ngx_media_srt_haivision_session_close(session);
        return NULL;
    }

    if (group != 0 && bound != 0) {
        ngx_media_srt_haivision_mux_hold(session, slot, bound);
    }

    return session;
}

/*
 * The caller socket is asynchronous, so the handshake runs on the library's
 * receive thread and its socket state is the result, read without waiting.
 * A failed attempt leaves the library's reason (rejected by the peer, timed
 * out, unreachable) as the last error for the caller's diagnostics.
 */
static ngx_int_t
ngx_media_srt_haivision_connect_state(ngx_media_srt_session_t *session)
{
    SRT_SOCKSTATUS  state;
    int             reason;
    char            detail[128];

    state = srt_getsockstate(session->sock);
    switch (state) {

    case SRTS_CONNECTED:
        return NGX_OK;

    case SRTS_INIT:
    case SRTS_OPENED:
    case SRTS_CONNECTING:
        return NGX_AGAIN;

    default:
        reason = srt_getrejectreason(session->sock);
        /*
         * libsrt clears its connecting flag before publishing connected.
         * BROKEN without a reject reason can be that intermediate state.
         * Keep polling the same socket within the caller's existing deadline.
         */
        if (state == SRTS_BROKEN && reason == SRT_REJ_UNKNOWN) {
            return NGX_AGAIN;
        }

        (void) snprintf(detail, sizeof(detail),
                        "libsrt state=%d reject=%d (%s)", (int) state,
                        reason, srt_rejectreason_str(reason));
        ngx_media_srt_note_error(detail);
        return NGX_ERROR;
    }
}

static ngx_int_t
ngx_media_srt_haivision_send(ngx_media_srt_session_t *session,
    const u_char *buf, size_t len, ngx_msec_t timeout_ms)
{
    int  sent;
    int  err;

    if (session == NULL || buf == NULL || len == 0) {
        return NGX_ERROR;
    }

    sent = srt_sendmsg(session->sock, (const char *) buf, (int) len, -1,
                       (timeout_ms > 0) ? 1 : 0);

    if (sent != SRT_ERROR) {
        return sent;
    }

    /*
     * A live sender that outruns the link gets a timeout or a full send
     * queue: that is backpressure, not a broken session, so the caller keeps
     * the buffer and tries again.
     */
    err = srt_getlasterror(NULL);

    if (err == SRT_ETIMEOUT || err == SRT_EASYNCSND
        || err == SRT_ESECFAIL)
    {
        return 0;
    }

    ngx_media_srt_note_error(srt_getlasterror_str());

    return NGX_ERROR;
}

static ngx_int_t
ngx_media_srt_haivision_recv(ngx_media_srt_session_t *session, u_char *buf,
    size_t cap, ngx_msec_t timeout_ms)
{
    int  n, timeout;

    if (session == NULL || buf == NULL || cap == 0 || cap > (size_t) INT_MAX
        || timeout_ms > (ngx_msec_t) INT_MAX)
    {
        return -1;
    }

    timeout = (int) timeout_ms;

    if (srt_setsockopt(session->sock, 0, SRTO_RCVTIMEO, &timeout,
                       sizeof(timeout)) == SRT_ERROR)
    {
        return -1;
    }

    n = srt_recvmsg(session->sock, (char *) buf, (int) cap);

    if (n >= 0) {
        return (ngx_int_t) n;
    }

    if (srt_getlasterror(NULL) == SRT_ETIMEOUT) {
        return 0;
    }

    return -1;
}

static void
ngx_media_srt_haivision_stats(ngx_media_srt_session_t *session,
    ngx_media_srt_stats_t *out)
{
    SRT_TRACEBSTATS  stats;

    if (session == NULL || out == NULL) {
        return;
    }

    ngx_memzero(&stats, sizeof(stats));

    if (srt_bstats(session->sock, &stats, 0) == SRT_ERROR) {
        return;
    }

    out->bytes_received = stats.byteRecvTotal;
    out->packets_received = stats.pktRecvTotal;
    out->packets_lost = stats.pktRcvLossTotal;
    out->packets_retransmitted = stats.pktRetransTotal;
    out->packets_dropped_too_late = stats.pktRcvDropTotal;
    out->ms_rtt = stats.msRTT;
    out->mbps_recv_rate = stats.mbpsRecvRate;
}

/*
 * libsrt has no shutdown of its own.  A send already in progress returns
 * either because it hits its own SRTO_SNDTIMEO - the caller session sets one,
 * see ngx_media_srt_haivision_connect - or because srt_close tears the socket
 * down, and only srt_close does that: it is what this backend has always used
 * to release a sender when the pool stops, and it can itself wait for the send
 * buffer to drain, which is the behaviour this backend had before shutdown and
 * close were separate steps.  The contract only asks for that release to be
 * separate from releasing the session, so the caller can join the threads that
 * use the session while it is still valid.  libsrt keeps a connection alive for
 * an operation already inside it and finishes the socket off in its own
 * garbage-collection thread once srt_close returns, so nothing a parked sender
 * is in the middle of is freed underneath it.
 */
static void
ngx_media_srt_haivision_session_shutdown(ngx_media_srt_session_t *session)
{
    if (session == NULL
        || ngx_atomic_fetch_add(&session->closed, 1) != 0)
    {
        return;
    }

    (void) srt_close(session->sock);
    ngx_media_srt_haivision_mux_release(session->mux_group);
}

static void
ngx_media_srt_haivision_session_close(ngx_media_srt_session_t *session)
{
    ngx_media_srt_session_t **pp;

    if (session == NULL) {
        return;
    }

    /*
     * The socket is released once, by the shutdown above or here, whichever
     * runs first; a session that was shut down still has to be unlinked and
     * freed, and that is all this does for it.
     */
    if (ngx_atomic_fetch_add(&session->closed, 1) == 0) {
        (void) srt_close(session->sock);
        ngx_media_srt_haivision_mux_release(session->mux_group);
    }

    if (session->listener == NULL) {
        (void) pthread_mutex_lock(&ngx_media_srt_callers_lock);
    }

    for (pp = (session->listener != NULL) ? &session->listener->sessions
                                          : &ngx_media_srt_callers;
         *pp != NULL; pp = &(*pp)->next)
    {
        if (*pp == session) {
            *pp = session->next;
            break;
        }
    }

    if (session->listener == NULL) {
        (void) pthread_mutex_unlock(&ngx_media_srt_callers_lock);
    }

    ngx_free(session);
}

static void
ngx_media_srt_haivision_shutdown(void)
{
    while (ngx_media_srt_listeners != NULL) {
        ngx_media_srt_haivision_listen_close(ngx_media_srt_listeners);
    }

    while (ngx_media_srt_callers != NULL) {
        ngx_media_srt_haivision_session_close(ngx_media_srt_callers);
    }

    if (ngx_media_srt_started) {
        (void) srt_cleanup();
        ngx_media_srt_started = 0;
    }
}

static ngx_uint_t
ngx_media_srt_listener_is_socket(ngx_media_srt_listener_t *listener,
    SRTSOCKET sock)
{
    ngx_uint_t  i;

    for (i = 0; i < listener->nsocks; i++) {
        if (listener->socks[i] == sock) {
            return 1;
        }
    }

    return 0;
}

static ngx_media_srt_session_t *
ngx_media_srt_session_by_socket(SRTSOCKET sock)
{
    ngx_media_srt_listener_t  *listener;
    ngx_media_srt_session_t   *session;

    for (listener = ngx_media_srt_listeners; listener != NULL;
         listener = listener->next)
    {
        if (ngx_media_srt_listener_is_socket(listener, sock)) {
            return NULL;
        }

        for (session = listener->sessions; session != NULL;
             session = session->next)
        {
            if (session->sock == sock) {
                return session;
            }
        }
    }

    (void) pthread_mutex_lock(&ngx_media_srt_callers_lock);
    for (session = ngx_media_srt_callers; session != NULL;
         session = session->next)
    {
        if (session->sock == sock) {
            break;
        }
    }
    (void) pthread_mutex_unlock(&ngx_media_srt_callers_lock);

    return session;
}

static ngx_media_srt_listener_t *
ngx_media_srt_listener_by_socket(SRTSOCKET sock)
{
    ngx_media_srt_listener_t  *listener;

    for (listener = ngx_media_srt_listeners; listener != NULL;
         listener = listener->next)
    {
        if (ngx_media_srt_listener_is_socket(listener, sock)) {
            return listener;
        }
    }

    return NULL;
}

static ngx_media_srt_poll_t *
ngx_media_srt_haivision_poll_create(ngx_log_t *log)
{
    ngx_media_srt_poll_t  *poll;
    int                    eid;

    eid = srt_epoll_create();
    if (eid == SRT_ERROR) {
        return NULL;
    }

    poll = ngx_alloc(sizeof(ngx_media_srt_poll_t), log);
    if (poll == NULL) {
        (void) srt_epoll_release(eid);
        return NULL;
    }

    poll->eid = eid;

    return poll;
}

static void
ngx_media_srt_haivision_poll_destroy(ngx_media_srt_poll_t *poll)
{
    if (poll == NULL) {
        return;
    }

    (void) srt_epoll_release(poll->eid);

    ngx_free(poll);
}

static ngx_int_t
ngx_media_srt_poll_register(ngx_media_srt_poll_t *poll, SRTSOCKET sock)
{
    int  events = SRT_EPOLL_IN | SRT_EPOLL_ERR;

    if (poll == NULL || sock == SRT_INVALID_SOCK) {
        return NGX_ERROR;
    }

    if (srt_epoll_add_usock(poll->eid, sock, &events) == SRT_ERROR) {
        return NGX_ERROR;
    }

    return NGX_OK;
}

static ngx_int_t
ngx_media_srt_haivision_poll_add_listener(ngx_media_srt_poll_t *poll,
    ngx_media_srt_listener_t *listener)
{
    ngx_uint_t  i;

    /*
     * Every address of the listener is polled: a group caller's first leg can
     * arrive on either one, and the accept that follows is taken over the
     * whole set.
     */
    for (i = 0; i < listener->nsocks; i++) {
        if (ngx_media_srt_poll_register(poll, listener->socks[i]) != NGX_OK) {
            return NGX_ERROR;
        }
    }

    return NGX_OK;
}

static void
ngx_media_srt_haivision_poll_remove_listener(ngx_media_srt_poll_t *poll,
    ngx_media_srt_listener_t *listener)
{
    ngx_uint_t  i;

    if (poll == NULL || listener == NULL) {
        return;
    }

    for (i = 0; i < listener->nsocks; i++) {

        if (listener->socks[i] == SRT_INVALID_SOCK) {
            continue;
        }

        (void) srt_epoll_remove_usock(poll->eid, listener->socks[i]);
    }
}

static ngx_int_t
ngx_media_srt_haivision_poll_add_session(ngx_media_srt_poll_t *poll,
    ngx_media_srt_session_t *session)
{
    return ngx_media_srt_poll_register(poll, session->sock);
}

static void
ngx_media_srt_haivision_poll_remove_session(ngx_media_srt_poll_t *poll,
    ngx_media_srt_session_t *session)
{
    if (poll == NULL || session == NULL) {
        return;
    }

    (void) srt_epoll_remove_usock(poll->eid, session->sock);
}

static ngx_int_t
ngx_media_srt_haivision_poll_wait(ngx_media_srt_poll_t *poll,
    ngx_msec_t timeout_ms, ngx_media_srt_poll_event_t *events, ngx_uint_t max,
    ngx_uint_t *count)
{
    SRT_EPOLL_EVENT           fds[NGX_MEDIA_SRT_POLL_MAX];
    ngx_media_srt_listener_t *listener;
    ngx_media_srt_session_t  *session;
    int                       n, i;

    if (poll == NULL || events == NULL || count == NULL) {
        return NGX_ERROR;
    }

    if (max > NGX_MEDIA_SRT_POLL_MAX) {
        max = NGX_MEDIA_SRT_POLL_MAX;
    }

    n = srt_epoll_uwait(poll->eid, fds, (int) max, (int64_t) timeout_ms);

    if (n == SRT_ERROR) {
        return NGX_ERROR;
    }

    *count = 0;

    for (i = 0; i < n; i++) {

        listener = ngx_media_srt_listener_by_socket(fds[i].fd);

        if (listener != NULL) {
            events[*count].listener = listener;
            events[*count].session = NULL;
            (*count)++;
            continue;
        }

        session = ngx_media_srt_session_by_socket(fds[i].fd);

        if (session == NULL) {
            continue;
        }

        events[*count].listener = NULL;
        events[*count].session = session;
        (*count)++;
    }

    return NGX_OK;
}
