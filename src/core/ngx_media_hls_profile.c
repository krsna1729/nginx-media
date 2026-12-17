#include "ngx_media_hls_profile.h"

/*
 * The YouTube Live HLS ingest contract, revision 1.
 *
 * Kept as data rather than as branches in the publisher: when the platform
 * changes its rules, this table changes and nothing else does.
 */
static const ngx_media_hls_profile_t  ngx_media_hls_profiles[] = {

    { "youtube_live", 1,
      1,        /* https required */
      1000,     /* 1s minimum segment */
      4000,     /* 4s maximum segment */
      5,        /* no more than 5 outstanding segments */
      1,        /* MPEG-TS */
      2000,     /* 2s segments by default */
      NGX_MEDIA_HLS_PUSH_POST,
      0,        /* YouTube expires segments itself: no DELETE */
    },

    { NULL, 0, 0, 0, 0, 0, 0, 0, 0, 0 }
};

const ngx_media_hls_profile_t *
ngx_media_hls_profile_find(const ngx_str_t *name)
{
    const ngx_media_hls_profile_t  *profile;

    if (name == NULL || name->len == 0) {
        return NULL;
    }

    for (profile = ngx_media_hls_profiles; profile->name != NULL; profile++) {

        if (ngx_strlen(profile->name) == name->len
            && ngx_strncmp(profile->name, name->data, name->len) == 0)
        {
            return profile;
        }
    }

    return NULL;
}

ngx_int_t
ngx_media_hls_profile_apply(const ngx_media_hls_profile_t *profile,
    const ngx_str_t *url, ngx_media_hls_push_settings_t *settings,
    const char **why)
{
    static const char  *ok = "";
    ngx_uint_t          min, max, window;

    if (why == NULL) {
        why = &ok;
    }

    *why = "";

    if (profile != NULL && profile->https_required) {

        if (url == NULL || url->len < 8
            || ngx_strncasecmp(url->data, (u_char *) "https://", 8) != 0)
        {
            *why = "the profile requires an https endpoint";
            return NGX_DECLINED;
        }
    }

    /*
     * Defaults first, then validation: an unset duration takes the profile's
     * default, and a duration the platform would reject is refused rather
     * than quietly clamped - silently changing an operator's number is worse
     * than telling them it is wrong.
     */
    min = (profile != NULL) ? profile->min_segment_ms
                            : NGX_MEDIA_HLS_PUSH_SEGMENT_MIN;
    max = (profile != NULL) ? profile->max_segment_ms
                            : NGX_MEDIA_HLS_PUSH_SEGMENT_MAX;
    window = (profile != NULL) ? profile->max_window
                               : NGX_MEDIA_HLS_PUSH_WINDOW_MAX;

    if (settings->segment_duration_ms == 0) {
        settings->segment_duration_ms = (profile != NULL)
                                        ? profile->default_segment_ms : 0;

    } else if (settings->segment_duration_ms < min
               || settings->segment_duration_ms > max)
    {
        *why = (profile != NULL)
               ? "segment duration is outside the profile's range"
               : "segment duration must be 1000-30000 ms";
        return NGX_DECLINED;
    }

    /*
     * The longest segment the destination takes: the platform's limit, or
     * for a generic destination twice what it asked for (RFC 8216 lets a
     * segment run to the target duration, and a keyframe interval rarely
     * lands exactly on it).
     */
    settings->segment_max_ms = (profile != NULL)
                               ? profile->max_segment_ms
                               : settings->segment_duration_ms * 2;

    if (settings->playlist_window == 0) {
        settings->playlist_window = (profile != NULL) ? profile->max_window
                                                      : 0;

    } else if (settings->playlist_window > window) {
        *why = (profile != NULL)
               ? "playlist window exceeds the profile's maximum"
               : "playlist window must be 1-32 segments";
        return NGX_DECLINED;
    }

    if (settings->method == 0) {
        settings->method = (profile != NULL) ? profile->default_method
                                             : NGX_MEDIA_HLS_PUSH_PUT;
    }

    if (settings->delete_expired < 0) {
        settings->delete_expired = (profile != NULL)
                                   ? (ngx_int_t) profile->delete_expired : 1;
    }

    return NGX_OK;
}

static ngx_uint_t
ngx_media_redact_alpha(u_char c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}

static ngx_uint_t
ngx_media_redact_scheme_char(u_char c)
{
    return ngx_media_redact_alpha(c) || (c >= '0' && c <= '9')
           || c == '+' || c == '-' || c == '.';
}

static ngx_uint_t
ngx_media_redact_space(u_char c)
{
    return c == ' ' || c == '\t' || c == '\r' || c == '\n'
           || c == '\v' || c == '\f';
}

static ngx_uint_t
ngx_media_redact_separator(u_char c)
{
    return c == '/' || c == '\\';
}

static ngx_uint_t
ngx_media_redact_delim(u_char c)
{
    return ngx_media_redact_space(c) || ngx_media_redact_separator(c);
}

static const u_char *
ngx_media_redact_scheme_start(const u_char *start, const u_char *colon)
{
    const u_char  *p = colon;

    while (p > start && ngx_media_redact_scheme_char(p[-1])) {
        p--;
    }

    /* tolerate malformed whitespace/digit-leading scheme prefixes */
    while (p < colon && !ngx_media_redact_alpha(*p)) {
        p++;
    }

    return (p < colon) ? p : NULL;
}

static void
ngx_media_redact_mask(u_char *buf, size_t cap, ngx_str_t *out,
    const u_char *scheme_start, size_t prefix_len)
{
    size_t  stars = 3;

    if (prefix_len + stars + 1 <= cap) {
        if (prefix_len > 0) {
            ngx_memcpy(buf, scheme_start, prefix_len);
        }
        ngx_memcpy(buf + prefix_len, "***", stars);
        buf[prefix_len + stars] = '\0';
        out->len = prefix_len + stars;
        return;
    }

    if (stars > cap - 1) {
        stars = cap - 1;
    }

    ngx_memcpy(buf, "***", stars);
    buf[stars] = '\0';
    out->len = stars;
}

void
ngx_media_redact_url(const ngx_str_t *url, u_char *buf, size_t cap,
    ngx_str_t *out)
{
    const u_char  *start, *end, *cut, *authority, *authority_end, *p, *r;
    const u_char  *scheme_start;
    u_char        *q, *h;
    size_t         len, prefix_len;
    ngx_uint_t     has_separator, separators;

    out->data = buf;
    out->len = 0;

    if (url == NULL || url->data == NULL || url->len == 0
        || buf == NULL || cap < 2)
    {
        return;
    }

    start = url->data;
    end = start + url->len;

    /* query strings and fragments are credential material too */
    cut = end;
    q = ngx_strlchr((u_char *) start, (u_char *) end, '?');
    if (q != NULL && q < cut) {
        cut = q;
    }
    h = ngx_strlchr((u_char *) start, (u_char *) end, '#');
    if (h != NULL && h < cut) {
        cut = h;
    }

    /*
     * Locate userinfo conservatively across the query/fragment-cut range.
     *
     * 1. Any scheme-like colon followed by a delimiter run (whitespace,
     *    slash or backslash) containing a path separator: the authority is
     *    the slice after the full run up to the next path separator.  Mask
     *    with the scheme prefix if that slice holds an @.  Continue past
     *    matches without @ so an embedded scheme URL inside a path is caught.
     * 2. If no scheme match held userinfo, do the same for any delimiter run
     *    containing two or more path separators (protocol-relative forms).
     * 3. Finally, check start up to the first path separator for @.
     */
    for (p = start; p < cut; p++) {
        if (*p != ':') {
            continue;
        }

        r = p + 1;
        has_separator = 0;

        while (r < cut && ngx_media_redact_delim(*r)) {
            if (ngx_media_redact_separator(*r)) {
                has_separator = 1;
            }
            r++;
        }

        if (!has_separator) {
            continue;
        }

        scheme_start = ngx_media_redact_scheme_start(start, p);

        authority_end = r;
        while (authority_end < cut
               && !ngx_media_redact_separator(*authority_end))
        {
            authority_end++;
        }

        if (authority_end > r
            && ngx_strlchr((u_char *) r, (u_char *) authority_end, '@')
               != NULL)
        {
            if (scheme_start == NULL) {
                ngx_media_redact_mask(buf, cap, out, NULL, 0);
            } else {
                prefix_len = (size_t) (p + 1 - scheme_start);
                ngx_media_redact_mask(buf, cap, out, scheme_start, prefix_len);
            }
            return;
        }
    }

    for (p = start; p < cut; ) {
        if (!ngx_media_redact_delim(*p)) {
            p++;
            continue;
        }

        r = p;
        separators = 0;

        while (r < cut && ngx_media_redact_delim(*r)) {
            if (ngx_media_redact_separator(*r)) {
                separators++;
            }
            r++;
        }

        if (separators >= 2) {
            authority_end = r;
            while (authority_end < cut
                   && !ngx_media_redact_separator(*authority_end))
            {
                authority_end++;
            }

            if (authority_end > r
                && ngx_strlchr((u_char *) r, (u_char *) authority_end, '@')
                   != NULL)
            {
                ngx_media_redact_mask(buf, cap, out, NULL, 0);
                return;
            }
        }

        p = r;
    }

    authority = start;
    authority_end = start;
    while (authority_end < cut
           && !ngx_media_redact_separator(*authority_end))
    {
        authority_end++;
    }

    if (authority_end > authority
        && ngx_strlchr((u_char *) authority, (u_char *) authority_end, '@')
           != NULL)
    {
        ngx_media_redact_mask(buf, cap, out, NULL, 0);
        return;
    }

    len = (size_t) (cut - start);

    if (len >= cap) {
        len = cap - 1;
    }

    ngx_memcpy(buf, start, len);
    buf[len] = '\0';
    out->len = len;
}
