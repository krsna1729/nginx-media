#ifndef NGX_MEDIA_ROUND_ROBIN_H
#define NGX_MEDIA_ROUND_ROBIN_H

#include "ngx_media.h"

/*
 * A budgeted round-robin walk over an ngx_queue_t.
 *
 * A walk that stops early - its budget ran out - resumes at the first entry it
 * did not serve, so under a budget smaller than the list every entry is served
 * in turn instead of the head being served on every walk and the tail never.
 *
 * The list must not change under a walk.  An entry leaving the list between
 * walks goes through ngx_media_rr_unlink() first, so the walk never resumes at
 * a removed link.
 */

typedef struct {
    ngx_queue_t  *next;    /* where the next walk starts; NULL is the head */
} ngx_media_rr_t;

/* what a visit returns */
#define NGX_MEDIA_RR_NEXT         0  /* served (or skipped); go on */
#define NGX_MEDIA_RR_STOP_BEFORE  1  /* not served, budget gone: resume here */
#define NGX_MEDIA_RR_STOP_AFTER   2  /* served, budget gone: resume after */

typedef ngx_uint_t (*ngx_media_rr_visit_pt)(ngx_queue_t *q, void *data);

static ngx_inline void
ngx_media_rr_walk(ngx_media_rr_t *rr, ngx_queue_t *list,
    ngx_media_rr_visit_pt visit, void *data)
{
    ngx_queue_t  *start, *q;
    ngx_uint_t    rc;

    if (ngx_queue_empty(list)) {
        rr->next = NULL;
        return;
    }

    start = (rr->next != NULL) ? rr->next : ngx_queue_head(list);
    q = start;

    do {
        rc = visit(q, data);

        if (rc == NGX_MEDIA_RR_STOP_BEFORE) {
            rr->next = q;
            return;
        }

        q = q->next;

        if (q == list) {
            q = ngx_queue_head(list);
        }

        if (rc == NGX_MEDIA_RR_STOP_AFTER) {
            rr->next = q;
            return;
        }

    } while (q != start);
}

static ngx_inline void
ngx_media_rr_unlink(ngx_media_rr_t *rr, ngx_queue_t *list, ngx_queue_t *q)
{
    if (rr->next == q) {
        rr->next = (q->next != list) ? q->next : NULL;
    }
}

#endif /* NGX_MEDIA_ROUND_ROBIN_H */
