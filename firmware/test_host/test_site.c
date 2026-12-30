// Host test for the category page parser:
//   gcc -Wall -Wextra -Werror -I firmware/main firmware/test_host/test_site.c firmware/main/site.c -o /tmp/t && /tmp/t
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "site.h"

static char title[140];

static gd_site_console_t parse(const char *maker, const char *h4)
{
    char tile[600];
    snprintf(tile, sizeof(tile), "123\" data-manufacturer=\"%s\" data-fullName=\"Full name\">"
             "<a href=\"/brand/x\"></a><h4>\n <a href=\"/brand/x\"> %s </a>\n</h4>", maker, h4);
    return gd_site_parse_game(tile, tile + strlen(tile), title, sizeof(title));
}

int main(void)
{
    assert(parse("Nintendo Switch", "EA Sports FC 27 Nintendo Switch 2") == GD_SITE_SWITCH2);
    assert(strcmp(title, "EA Sports FC 27 Nintendo Switch 2") == 0);
    assert(parse("Nintendo Switch", "It Takes Two עבור NS2") == GD_SITE_SWITCH2);
    assert(parse("Nintendo Switch", "Everybody 1-2 Switch") == GD_SITE_SWITCH);
    assert(parse("Playstation - PS5", "Ratchet &amp; Clank&#39;s") == GD_SITE_PS5);
    assert(strcmp(title, "Ratchet & Clank's") == 0);
    assert(parse("Playstation - PS4", "God of War") == GD_SITE_PS4);
    assert(parse("XBOX SERIES", "GTA V") == GD_SITE_XBOX);
    assert(parse("Nintendo Switch", "") == GD_SITE_SWITCH && strcmp(title, "Full name") == 0);

    assert(parse("Nintendo Switch", "זוג בקרי שליטה") == GD_SITE_NONE);
    assert(parse("Nintendo Switch", "Joy-Con pair") == GD_SITE_NONE);
    assert(parse("Playstation - PS5", "PS5 Slim 1TB") == GD_SITE_NONE);
    assert(parse("Logitech", "Mouse") == GD_SITE_NONE);
    const char *no_link = "1\" data-manufacturer=\"XBOX\"><h4>GTA</h4>";
    assert(gd_site_parse_game(no_link, no_link + strlen(no_link), title, sizeof(title)) == GD_SITE_NONE);

    char tiny[12];   // a cut title must stay valid UTF-8
    const char *heb = "href=\"/brand/a\"<h4>xאבגדהוזחט</h4> data-manufacturer=\"xbox\"";
    assert(gd_site_parse_game(heb, heb + strlen(heb), tiny, sizeof(tiny)) == GD_SITE_XBOX);
    assert(strlen(tiny) % 2 == 1);
    puts("site parser: OK");
    return 0;
}
