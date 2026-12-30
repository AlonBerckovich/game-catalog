#include "site.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static char lower(char c)
{
    return (c >= 'A' && c <= 'Z') ? (char)(c + 32) : c;
}

static const char *find(const char *s, const char *end, const char *needle)
{
    size_t n = strlen(needle);
    for (; s && s + n <= end; s++) {
        size_t i = 0;
        while (i < n && lower(s[i]) == lower(needle[i])) {
            i++;
        }
        if (i == n) {
            return s;
        }
    }
    return NULL;
}

static bool has(const char *s, const char *needle)
{
    return find(s, s + strlen(s), needle) != NULL;
}

// Copies text without tags, decodes entities and collapses white space.
static void copy_text(const char *s, const char *end, char *out, size_t n)
{
    size_t o = 0;
    bool space = false;
    while (s < end && o + 4 < n) {
        char c = *s;
        if (c == '<') {
            const char *gt = memchr(s, '>', (size_t)(end - s));
            if (!gt) {
                break;
            }
            s = gt + 1;
            space = true;
            continue;
        }
        size_t used = 1;
        if (c == '&') {
            const char *semi = memchr(s, ';', (size_t)(end - s) < 10 ? (size_t)(end - s) : 10);
            if (semi) {
                static const struct { const char *name; char ch; } ENT[] = {
                    {"&amp;", '&'}, {"&quot;", '"'}, {"&apos;", '\''},
                    {"&lt;", '<'}, {"&gt;", '>'}, {"&nbsp;", ' '},
                };
                used = (size_t)(semi - s) + 1;
                c = 0;
                if (s[1] == '#') {
                    bool hex = s[2] == 'x' || s[2] == 'X';
                    long v = strtol(s + (hex ? 3 : 2), NULL, hex ? 16 : 10);
                    if (v == 0x2019) {
                        v = '\'';
                    } else if (v == 0xA0) {
                        v = ' ';
                    }
                    if (v > 0 && v < 0x80) {
                        c = (char)v;
                    } else if (v >= 0x80 && v < 0x800) {
                        if (space && o) {
                            out[o++] = ' ';
                        }
                        space = false;
                        out[o++] = (char)(0xC0 | (v >> 6));
                        out[o++] = (char)(0x80 | (v & 0x3F));
                    }
                } else {
                    for (size_t i = 0; i < sizeof(ENT) / sizeof(ENT[0]); i++) {
                        if (strlen(ENT[i].name) == used && memcmp(s, ENT[i].name, used) == 0) {
                            c = ENT[i].ch;
                        }
                    }
                }
            }
        }
        s += used;
        if (c == 0) {
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            space = true;
            continue;
        }
        if (space && o) {
            out[o++] = ' ';
        }
        space = false;
        out[o++] = c;
    }
    // never end in the middle of a UTF-8 character
    if (s < end && ((unsigned char)*s & 0xC0) == 0x80) {
        while (o && ((unsigned char)out[o - 1] & 0xC0) == 0x80) {
            o--;
        }
        if (o) {
            o--;
        }
    }
    out[o] = 0;
}

static void copy_attr(const char *s, const char *end, const char *name, char *out, size_t n)
{
    out[0] = 0;
    const char *p = find(s, end, name);
    if (!p) {
        return;
    }
    p += strlen(name);
    const char *q = memchr(p, '"', (size_t)(end - p));
    if (q) {
        copy_text(p, q, out, n);
    }
}

static bool excluded(const char *title)
{
    static const char *const WORDS[] = {
        "controller", "בקר", "שלט", "אוזניות", "headset", "מטען", "charger", "כיסוי", "case",
        "כונן", "ssd", "מנוי", "subscription", "playstation plus", "wallet", "ארנק", "כרטיס",
        "gift card", "מקלדת", "עכבר", "מוניטור", "קונסולה", "console", "מסך", "דיסק", "אביזר",
        "accessory", "joy-con", "joycon", "switch lite", "נרתיק", "כפתור", "מתאם", "adapter",
        "עמדת", "טעינה", "dualsense", "dual sense", "dualshock", "dual shock", "vr2",
        "replacement", "חלופי", "charging", "switch 2+", "מצלמה", "סטנד", "code", "קוד דיגיטלי",
        "קוד מינוי", "fc נקודות", "game pass", "12 months", "12 חודשים", "nintendo switch online",
        "vbucks", "v-bucks", "currency", "credit", "רצועה", "הגאים", "כבל", "cable",
        // seen on the live pages, missing from the server's list
        "שנאי", "ערכת נשיאה", "switch 1.1", "playstation 5 slim", "ps5 slim",
    };
    for (size_t i = 0; i < sizeof(WORDS) / sizeof(WORDS[0]); i++) {
        if (has(title, WORDS[i])) {
            return true;
        }
    }
    return false;
}

gd_site_console_t gd_site_parse_game(const char *start, const char *end, char *title, size_t n)
{
    char maker[48];
    char url[96];
    if (n < 8 || !find(start, end, "href=\"/brand/")) {
        return GD_SITE_NONE;
    }
    copy_attr(start, end, "href=\"/brand/", url, sizeof(url));
    copy_attr(start, end, "data-manufacturer=\"", maker, sizeof(maker));
    title[0] = 0;
    const char *h = find(start, end, "<h4");
    const char *close = h ? find(h, end, "</h4>") : NULL;
    if (close) {
        copy_text(h, close, title, n);
    }
    if (!title[0]) {
        copy_attr(start, end, "data-fullName=\"", title, n);
    }
    if (!title[0] || excluded(title)) {
        return GD_SITE_NONE;
    }
    if (has(maker, "switch") || has(title, "switch")) {
        bool v2 = has(title, "switch 2") || has(title, "switch2") || has(title, "ns2") ||
                  has(title, "ns 2") || has(title, "סוויץ 2") || has(title, "סוויץ' 2");
        return v2 ? GD_SITE_SWITCH2 : GD_SITE_SWITCH;
    }
    if (has(maker, "ps5") || has(maker, "playstation 5") || has(url, "ps5")) {
        return GD_SITE_PS5;
    }
    if (has(maker, "ps4") || has(maker, "playstation 4") || has(url, "ps4")) {
        return GD_SITE_PS4;
    }
    if (has(maker, "xbox") || has(title, "xbox")) {
        return GD_SITE_XBOX;
    }
    return GD_SITE_NONE;
}
