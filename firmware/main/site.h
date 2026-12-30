#pragma once
// Reads a product tile from a bug.co.il category page. Plain C with no ESP-IDF
// dependencies, so it can be tested on a PC (see firmware/test_host).
// The rules mirror classify() and is_excluded() in server/gamedeck_app.py.

#include <stdbool.h>
#include <stddef.h>

#define GD_SITE_MAX_PRICE 700   // dearer items are console bundles, not games

typedef enum {
    GD_SITE_NONE = 0,
    GD_SITE_PS5,
    GD_SITE_PS4,
    GD_SITE_SWITCH,
    GD_SITE_SWITCH2,
    GD_SITE_XBOX,
} gd_site_console_t;

// Range is one tile: from its data-prodID to the next one. Returns the console
// and the UTF-8 title, or GD_SITE_NONE when the tile is not a game.
gd_site_console_t gd_site_parse_game(const char *start, const char *end, char *title, size_t n);
