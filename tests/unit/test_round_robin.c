#include "ngx_media_test.h"
#include "ngx_media_round_robin.h"

#define RR_ENTRIES  5

typedef struct {
    ngx_queue_t  link;
    ngx_uint_t   served;
} rr_entry_t;

/* a visit budget counted in entries served, the way the runtime's runs out */
typedef struct {
    ngx_uint_t  left;
    ngx_uint_t  stop_after;   /* report exhaustion on the visit that spends it */
} rr_budget_t;

static ngx_uint_t
rr_visit(ngx_queue_t *q, void *data)
{
    rr_budget_t  *budget = data;
    rr_entry_t   *entry = ngx_queue_data(q, rr_entry_t, link);

    if (budget->left == 0) {
        return NGX_MEDIA_RR_STOP_BEFORE;
    }

    entry->served++;
    budget->left--;

    if (budget->stop_after && budget->left == 0) {
        return NGX_MEDIA_RR_STOP_AFTER;
    }

    return NGX_MEDIA_RR_NEXT;
}

static void
rr_setup(ngx_queue_t *list, rr_entry_t *entries, ngx_media_rr_t *rr)
{
    ngx_uint_t  i;

    ngx_queue_init(list);

    for (i = 0; i < RR_ENTRIES; i++) {
        entries[i].served = 0;
        ngx_queue_insert_tail(list, &entries[i].link);
    }

    rr->next = NULL;
}

static void
rr_walks(ngx_queue_t *list, ngx_media_rr_t *rr, ngx_uint_t walks,
    ngx_uint_t budget_per_walk, ngx_uint_t stop_after)
{
    rr_budget_t  budget;
    ngx_uint_t   i;

    for (i = 0; i < walks; i++) {
        budget.left = budget_per_walk;
        budget.stop_after = stop_after;
        ngx_media_rr_walk(rr, list, rr_visit, &budget);
    }
}

int
main(void)
{
    ngx_queue_t     list;
    ngx_media_rr_t  rr;
    rr_entry_t      entries[RR_ENTRIES];
    ngx_uint_t      i, stop_after;

    for (stop_after = 0; stop_after <= 1; stop_after++) {
        TEST_CASE(stop_after
                  ? "a budget below the list serves every entry in turn "
                    "(exhaustion reported after serving)"
                  : "a budget below the list serves every entry in turn "
                    "(exhaustion found before serving)");

        rr_setup(&list, entries, &rr);

        /* 2 per walk over 5 entries: 10 walks are 20 visits, 4 each */
        rr_walks(&list, &rr, 10, 2, stop_after);

        for (i = 0; i < RR_ENTRIES; i++) {
            TEST_ASSERT_EQ_U64(entries[i].served, 4);
        }
    }

    TEST_CASE("a budget that covers the list serves each entry once a walk");
    rr_setup(&list, entries, &rr);
    rr_walks(&list, &rr, 3, RR_ENTRIES + 2, 0);

    for (i = 0; i < RR_ENTRIES; i++) {
        TEST_ASSERT_EQ_U64(entries[i].served, 3);
    }

    TEST_CASE("an entry removed where the walk would resume is skipped");
    rr_setup(&list, entries, &rr);
    rr_walks(&list, &rr, 1, 2, 1);
    TEST_ASSERT(rr.next == &entries[2].link);

    ngx_media_rr_unlink(&rr, &list, &entries[2].link);
    ngx_queue_remove(&entries[2].link);
    TEST_ASSERT(rr.next == &entries[3].link);

    rr_walks(&list, &rr, 1, 1, 1);
    TEST_ASSERT_EQ_U64(entries[2].served, 0);
    TEST_ASSERT_EQ_U64(entries[3].served, 1);

    TEST_CASE("removing the last entry resumes at the head");
    rr.next = &entries[4].link;
    ngx_media_rr_unlink(&rr, &list, &entries[4].link);
    ngx_queue_remove(&entries[4].link);
    TEST_ASSERT(rr.next == NULL);

    TEST_CASE("an empty list forgets the cursor");
    ngx_queue_init(&list);
    rr.next = &entries[0].link;
    rr_walks(&list, &rr, 1, 1, 0);
    TEST_ASSERT(rr.next == NULL);

    TEST_LEAKS();

    TEST_MAIN_END();
}
