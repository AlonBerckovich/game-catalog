#include "stock.h"

#include <stddef.h>
#include <string.h>

bool gd_stock_visible(const gd_stock_t *s)
{
    return s->state == GD_STOCK_IN && !s->presale && s->unlisted < GD_STOCK_MAX_UNLISTED;
}

bool gd_stock_apply(gd_stock_t *s, gd_inv_result_t r)
{
    bool before = gd_stock_visible(s);
    switch (r) {
    case GD_INV_IN:
        s->state = GD_STOCK_IN;
        s->misses = 0;
        break;
    case GD_INV_OUT:
        s->state = GD_STOCK_OUT;
        s->misses = 0;
        break;
    case GD_INV_UNKNOWN:
        // One odd answer must not hide a real game, but a game the site keeps
        // failing to confirm must not stay on screen either.
        if (s->misses < GD_STOCK_MAX_MISSES) {
            s->misses++;
        }
        if (s->misses >= GD_STOCK_MAX_MISSES) {
            s->state = GD_STOCK_UNKNOWN;
        }
        break;
    case GD_INV_RATE_LIMITED:
        break;
    }
    return before != gd_stock_visible(s);
}

gd_inv_result_t gd_stock_parse_branch40(const char *html, int len)
{
    if (!html || len <= 0) {
        return GD_INV_RATE_LIMITED;
    }
    // BUG's 20/min check-inventory rate-limit message
    if (strstr(html, "לא ניתן לבדוק מלאי") || strstr(html, "נסו שוב בעוד דקה")) {
        return GD_INV_RATE_LIMITED;
    }
    if (strstr(html, "חסר זמנית במלאי") || strstr(html, "אזל מהמלאי")) {
        return GD_INV_OUT;
    }
    if (!strstr(html, "branch-label")) {
        // A short notice instead of the branch list. This used to be treated
        // as throttling, which retried the same game forever and left every
        // game after it unchecked.
        return GD_INV_UNKNOWN;
    }
    const char *b40 = strstr(html, "openBranchModal(40)");
    if (!b40) {
        b40 = strstr(html, "חולון - קניון חולון");
    }
    if (!b40) {
        return GD_INV_OUT;  // a full branch list without Holon: not sold there
    }
    const char *inv = strstr(b40, "data-inventory=");
    if (!inv || (inv - b40) > 260) {
        return GD_INV_UNKNOWN;
    }
    inv += 15;
    if (*inv == '\'' || *inv == '"') {
        inv++;
    }
    if (*inv == '1') {
        return GD_INV_IN;
    }
    if (*inv == '0') {
        return GD_INV_OUT;
    }
    return GD_INV_UNKNOWN;
}

static bool range_contains(const char *start, const char *end, const char *needle)
{
    size_t n = strlen(needle);
    for (const char *p = start; p + n <= end; p++) {
        if (memcmp(p, needle, n) == 0) {
            return true;
        }
    }
    return false;
}

bool gd_stock_has_presale_badge(const char *start, const char *end)
{
    // Only alt texts count: the page menu also links to a pre-order category.
    for (const char *p = start; p + 5 < end; p++) {
        if (memcmp(p, "alt=", 4) != 0 || (p[4] != '"' && p[4] != '\'')) {
            continue;
        }
        const char *val = p + 5;
        const char *close = memchr(val, p[4], (size_t)(end - val));
        if (!close) {
            return false;
        }
        if (range_contains(val, close, "מכירה מוקדמת") ||
            range_contains(val, close, "הזמנה מוקדמת")) {
            return true;
        }
        p = close;
    }
    return false;
}
