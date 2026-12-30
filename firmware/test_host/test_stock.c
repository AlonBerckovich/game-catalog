// Host test for the stock rules (no board or ESP-IDF needed):
//   gcc -Wall -Wextra -Werror -I firmware/main firmware/test_host/test_stock.c firmware/main/stock.c -o /tmp/t && /tmp/t
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "stock.h"

static gd_inv_result_t parse(const char *s) { return gd_stock_parse_branch40(s, (int)strlen(s)); }
static bool badge(const char *s) { return gd_stock_has_presale_badge(s, s + strlen(s)); }

#define BR(id, inv) "<a class=\"branch-label\" onclick=\"openBranchModal(" id ")\">x<span data-inventory=\"" inv "\"></span></a>"

int main(void)
{
    assert(parse(BR("12", "1") BR("40", "0")) == GD_INV_OUT);
    assert(parse(BR("12", "0") BR("40", "1")) == GD_INV_IN);
    assert(parse(BR("12", "1")) == GD_INV_OUT);              // Holon is not in the list
    assert(parse("<p>אזל מהמלאי</p>") == GD_INV_OUT);
    assert(parse("לא ניתן לבדוק מלאי") == GD_INV_RATE_LIMITED);
    assert(parse("") == GD_INV_RATE_LIMITED);
    assert(parse("<p>short notice</p>") == GD_INV_UNKNOWN);  // must not block the sweep

    gd_stock_t s = {0};
    assert(!gd_stock_visible(&s));                           // never checked: hidden
    assert(!gd_stock_apply(&s, GD_INV_UNKNOWN) && !gd_stock_visible(&s));
    assert(gd_stock_apply(&s, GD_INV_IN) && gd_stock_visible(&s));
    assert(!gd_stock_apply(&s, GD_INV_RATE_LIMITED) && gd_stock_visible(&s));
    assert(!gd_stock_apply(&s, GD_INV_UNKNOWN) && !gd_stock_apply(&s, GD_INV_UNKNOWN));
    assert(gd_stock_apply(&s, GD_INV_UNKNOWN) && !gd_stock_visible(&s));
    assert(gd_stock_apply(&s, GD_INV_IN));
    s.presale = true;
    assert(!gd_stock_visible(&s));                           // pre-order beats branch stock
    s.presale = false;
    s.unlisted = 1;
    assert(gd_stock_visible(&s));                            // one miss can be a paging glitch
    s.unlisted = GD_STOCK_MAX_UNLISTED;
    assert(!gd_stock_visible(&s));                           // off the site: price unverifiable
    s.unlisted = 0;
    assert(gd_stock_apply(&s, GD_INV_OUT) && !gd_stock_visible(&s));

    assert(badge("<img src='a' alt=\"מכירה מוקדמת\">"));
    assert(badge("<img alt=''><img alt='הזמנה מוקדמת'>"));
    assert(!badge("<a>משחקים במכירה מוקדמת</a><img alt=\"FC 27\">"));
    assert(!badge("<img alt=\"unterminated"));
    puts("stock rules: OK");
    return 0;
}
