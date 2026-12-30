#pragma once
// Holon Branch 40 stock rules. Plain C with no ESP-IDF dependencies, so the
// parsing and the "may this game be shown?" decision can be tested on a PC
// (see firmware/test_host).

#include <stdbool.h>
#include <stdint.h>

#define GD_STOCK_MAX_MISSES 3
#define GD_STOCK_MAX_UNLISTED 2

typedef enum {
    GD_STOCK_UNKNOWN = 0,   // never confirmed by the branch check
    GD_STOCK_IN = 1,
    GD_STOCK_OUT = 2,
} gd_stock_state_t;

typedef enum {
    GD_INV_RATE_LIMITED = -2,  // throttled or no response: retry the same game later
    GD_INV_UNKNOWN = -1,       // answered, but not in a form we understand
    GD_INV_OUT = 0,
    GD_INV_IN = 1,
} gd_inv_result_t;

typedef struct {
    uint8_t state;      // gd_stock_state_t
    uint8_t misses;     // consecutive GD_INV_UNKNOWN answers
    bool presale;       // site badge: pre-order, so not on the shelf yet
    uint8_t unlisted;   // complete price syncs in a row that did not list it
} gd_stock_t;

// A game is shown only when Branch 40 confirmed it, it is not a pre-order, and
// the site still lists it, because otherwise its price cannot be verified.
bool gd_stock_visible(const gd_stock_t *s);

// Applies one inventory answer. Returns true when the visibility changed.
bool gd_stock_apply(gd_stock_t *s, gd_inv_result_t r);

gd_inv_result_t gd_stock_parse_branch40(const char *html, int len);

// True when an <img alt="..."> between start and end is a pre-order badge.
bool gd_stock_has_presale_badge(const char *start, const char *end);
