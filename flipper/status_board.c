#include "status_board.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JSMN_STATIC
#define JSMN_STRICT
#define JSMN_PARENT_LINKS
#include "jsmn.h"

#define MINUTE_MS   60000u
#define MAX_MINUTES 1440
#define MAX_FIELDS  32 ///< string members past this are left out of rule matching
/// Every token takes at least two bytes ("0,"), so 512 bytes hold at most 257.
#define MAX_TOKENS  257

// ---------------------------------------------------------------------------
//  Config
// ---------------------------------------------------------------------------

static const struct {
    const char* name;
    StatusColour colour;
} colour_names[] = {
    {"green", StatusColourGreen},
    {"grey", StatusColourGrey},
    {"red", StatusColourRed},
    {"amber", StatusColourAmber},
    {"cyan", StatusColourCyan},
};

/// NULL on success, else why the rule was refused. Changes `c` only on success.
static const char* add_rule(
    StatusConfig* c,
    const char* key,
    const char* value,
    const char* colour,
    uint16_t rank) {
    if(c->rule_count >= STATUS_MAX_RULES) return "more than 16 rules";
    StatusRule* r = &c->rules[c->rule_count];
    if(key[0] == '\0') return "empty key";
    if(strlen(key) >= sizeof(r->key)) return "key over 15 characters";
    if(strlen(value) >= sizeof(r->value)) return "value over 23 characters";
    for(size_t i = 0; i < sizeof(colour_names) / sizeof(colour_names[0]); i++) {
        if(strcmp(colour, colour_names[i].name) == 0) {
            strcpy(r->key, key);
            strcpy(r->value, value);
            r->colour = colour_names[i].colour;
            r->rank = rank;
            c->rule_count++;
            return NULL;
        }
    }
    return "unknown colour";
}

static StatusConfig default_config(void) {
    StatusConfig c = {.stale_min = 30, .expire_min = 360};
    add_rule(&c, "state", "active", "green", 1);
    add_rule(&c, "state", "idle", "grey", 3);
    add_rule(&c, "state", "failed", "red", 2);
    return c;
}

// ---------------------------------------------------------------------------
//  Items
// ---------------------------------------------------------------------------

typedef struct {
    const char* key;
    const char* value;
} Field;

/// Copies `src` and cuts at a UTF-8 character boundary, so no partial
/// sequence remains. NULL reads as "".
static void copy_text(char* out, size_t cap, const char* src) {
    if(!src) src = "";
    size_t len = strlen(src);
    size_t n = len < cap - 1 ? len : cap - 1;
    // A cut inside the text backs up to the lead byte it splits.
    if(n < len)
        while(n > 0 && ((uint8_t)src[n] & 0xC0) == 0x80)
            n--;
    memcpy(out, src, n);
    out[n] = '\0';
}

/// The first rule, in rule order, that matches any field; NULL for none.
static const StatusRule* rule_for(const StatusConfig* c, const Field* f, int n) {
    for(int r = 0; r < c->rule_count; r++)
        for(int i = 0; i < n; i++)
            if(strcmp(f[i].key, c->rules[r].key) == 0 &&
               strcmp(f[i].value, c->rules[r].value) == 0)
                return &c->rules[r];
    return NULL;
}

/// Row order as one number: id 0 first, then by rank, then by id.
static uint64_t sort_key(uint32_t id, uint16_t rank) {
    return (uint64_t)(id != 0) << 48 | (uint64_t)rank << 32 | id;
}

static void remove_at(StatusBoard* b, int i) {
    memmove(&b->items[i], &b->items[i + 1], (size_t)(b->count - i - 1) * sizeof(StatusItem));
    b->count--;
}

static void update(
    StatusBoard* b,
    uint32_t id,
    const char* name,
    const char* msg,
    const Field* f,
    int n,
    uint32_t now) {
    // An update can change a row's rank, so the row comes out and goes back in.
    int i = 0;
    while(i < b->count && b->items[i].id != id)
        i++;
    if(i < b->count) {
        remove_at(b, i);
    } else if(b->count == STATUS_SLOTS) { // a full board drops the item updated longest ago
        int oldest = 0;
        for(int k = 1; k < b->count; k++)
            if(now - b->items[k].updated_ms > now - b->items[oldest].updated_ms) oldest = k;
        remove_at(b, oldest);
    }

    const StatusRule* rule = rule_for(&b->cfg, f, n);
    StatusItem it = {
        .id = id,
        .colour = rule ? rule->colour : StatusColourNone,
        .rank = rule ? rule->rank : STATUS_UNORDERED,
        .updated_ms = now,
    };
    copy_text(it.name, sizeof(it.name), name);
    copy_text(it.msg, sizeof(it.msg), msg);

    uint64_t key = sort_key(id, it.rank);
    int at = 0;
    while(at < b->count && sort_key(b->items[at].id, b->items[at].rank) < key)
        at++;
    memmove(&b->items[at + 1], &b->items[at], (size_t)(b->count - at) * sizeof(StatusItem));
    b->items[at] = it;
    b->count++;
}

// ---------------------------------------------------------------------------
//  JSON on jsmn tokens
//
//  After parsing, every string token is unescaped in place and every leaf is
//  NUL-terminated, so `js + t.start` is a C string.
// ---------------------------------------------------------------------------

static jsmntok_t toks[MAX_TOKENS]; // one caller at a time: the app thread

/// jsmn accepts a few shapes JSON does not ({"a"}, {"a":"b":"c"}, two roots).
/// True when every object member is a key with one value and nothing else
/// carries a value.
static bool tree_ok(const jsmntok_t* t, int n) {
    for(int i = 0; i < n; i++) {
        int p = t[i].parent;
        bool has_value = t[i].type == JSMN_STRING && t[i].size != 0;
        if(p < 0) {
            if(i != 0) return false;
        } else if(t[p].type == JSMN_OBJECT) {
            if(t[i].type != JSMN_STRING || t[i].size != 1) return false;
        } else if(t[p].type == JSMN_PRIMITIVE || has_value) {
            return false;
        }
    }
    return true;
}

static unsigned hex4(const char* s) {
    unsigned v = 0;
    for(int i = 0; i < 4; i++)
        v = v * 16 + (unsigned)(s[i] <= '9' ? s[i] - '0' : (s[i] | 0x20) - 'a' + 10);
    return v;
}

static int put_utf8(char* o, uint32_t cp) {
    if(cp < 0x80) {
        o[0] = (char)cp;
        return 1;
    }
    if(cp < 0x800) {
        o[0] = (char)(0xC0 | cp >> 6);
        o[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    }
    if(cp < 0x10000) {
        o[0] = (char)(0xE0 | cp >> 12);
        o[1] = (char)(0x80 | (cp >> 6 & 0x3F));
        o[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    }
    o[0] = (char)(0xF0 | cp >> 18);
    o[1] = (char)(0x80 | (cp >> 12 & 0x3F));
    o[2] = (char)(0x80 | (cp >> 6 & 0x3F));
    o[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}

/// Decodes a string token in place. jsmn has checked every escape, and a
/// decoded escape is never longer than its source.
static void unescape(char* js, const jsmntok_t* t) {
    char* out = js + t->start;
    for(int i = t->start; i < t->end; i++) {
        if(js[i] != '\\') {
            *out++ = js[i];
            continue;
        }
        char c = js[++i];
        if(c == 'u') {
            uint32_t cp = hex4(js + i + 1);
            i += 4;
            if(cp >= 0xD800 && cp < 0xDC00 && i + 6 < t->end && js[i + 1] == '\\' &&
               js[i + 2] == 'u') {
                uint32_t lo = hex4(js + i + 3);
                if(lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    i += 6;
                }
            }
            if(cp >= 0xD800 && cp < 0xE000) cp = '?'; // a lone surrogate
            out += put_utf8(out, cp);
        } else {
            *out++ = c == 'b' ? '\b' :
                     c == 'f' ? '\f' :
                     c == 'n' ? '\n' :
                     c == 'r' ? '\r' :
                     c == 't' ? '\t' :
                                c; // " \ /
        }
    }
    *out = '\0';
}

/// Value token of member `key` in object `o`, or -1.
static int member(const char* js, const jsmntok_t* t, int n, int o, const char* key) {
    for(int i = o + 1; i < n && t[i].start < t[o].end; i++)
        if(t[i].parent == o && strcmp(js + t[i].start, key) == 0) return i + 1;
    return -1;
}

static bool is_string(const jsmntok_t* t, int i) {
    return i >= 0 && t[i].type == JSMN_STRING;
}

static const char* digits(const char* s) {
    while(*s >= '0' && *s <= '9')
        s++;
    return s;
}

/// JSON's number grammar. strtod() alone would take hex, "007" and "1.".
static bool json_number(const char* s) {
    if(*s == '-') s++;
    if(*s == '0')
        s++;
    else if(*s >= '1' && *s <= '9')
        s = digits(s);
    else
        return false;
    if(*s == '.') {
        const char* f = s + 1;
        if((s = digits(f)) == f) return false;
    }
    if(*s == 'e' || *s == 'E') {
        if(*++s == '+' || *s == '-') s++;
        const char* e = s;
        if((s = digits(e)) == e) return false;
    }
    return *s == '\0';
}

static bool number(const char* js, const jsmntok_t* t, int i, double* out) {
    if(i < 0 || t[i].type != JSMN_PRIMITIVE) return false;
    const char* s = js + t[i].start;
    if(!json_number(s)) return false; // also true, false, null
    char* end;
    *out = strtod(s, &end);
    return *end == '\0';
}

/// The SDK builds with -fsingle-precision-constant, so the bounds stay integers.
static bool whole_in(double v, uint32_t lo, uint32_t hi) {
    return v >= (double)lo && v <= (double)hi && v == (double)(uint32_t)v;
}

static StatusMsgResult reject(StatusBoard* b, const char* why) {
    b->why = why;
    return StatusMsgConfigRejected;
}

/// Builds a scratch config and installs it only when all of it is valid. A
/// missing member keeps its default. An unknown key rejects the config,
/// because a misspelt one would quietly restore a default.
static StatusMsgResult apply_config(StatusBoard* b, const char* js, int n, int o) {
    const jsmntok_t* t = toks;
    StatusConfig c = default_config();

    for(int i = o + 1; i < n && t[i].start < t[o].end; i++) {
        const char* k = js + t[i].start;
        if(t[i].parent == o && strcmp(k, "stale_min") != 0 && strcmp(k, "expire_min") != 0 &&
           strcmp(k, "rules") != 0)
            return reject(b, "unknown key");
    }

    int st = member(js, t, n, o, "stale_min");
    int ex = member(js, t, n, o, "expire_min");
    double stale = c.stale_min, expire = c.expire_min;
    if((st >= 0 && !number(js, t, st, &stale)) || (ex >= 0 && !number(js, t, ex, &expire)))
        return reject(b, "stale_min and expire_min must be numbers");
    if(!whole_in(stale, 1, MAX_MINUTES) || !whole_in(expire, 1, MAX_MINUTES) || stale > expire)
        return reject(b, "stale_min or expire_min out of range");
    c.stale_min = (uint16_t)stale;
    c.expire_min = (uint16_t)expire;

    int rules = member(js, t, n, o, "rules");
    if(rules >= 0) {
        if(t[rules].type != JSMN_ARRAY) return reject(b, "rules must be an array");
        c.rule_count = 0;
        for(int r = rules + 1; r < n && t[r].start < t[rules].end; r++) {
            if(t[r].parent != rules) continue;
            int size = t[r].size;
            if(t[r].type != JSMN_ARRAY || (size != 3 && size != 4) || r + size >= n)
                return reject(
                    b, "a rule must be [key, value, colour] or [key, value, colour, order]");
            for(int k = r + 1; k <= r + 3; k++)
                if(t[k].parent != r || t[k].type != JSMN_STRING)
                    return reject(b, "a rule starts with three strings");
            uint16_t rank = STATUS_UNORDERED;
            if(size == 4) {
                double order;
                if(t[r + 4].parent != r || !number(js, t, r + 4, &order) ||
                   !whole_in(order, 0, 255))
                    return reject(b, "a rule's order must be a whole number from 0 to 255");
                rank = (uint16_t)order;
            }
            const char* err =
                add_rule(&c, js + t[r + 1].start, js + t[r + 2].start, js + t[r + 3].start, rank);
            if(err) return reject(b, err);
        }
    }

    b->cfg = c;
    return StatusMsgConfigSaved;
}

static StatusMsgResult apply_update(StatusBoard* b, const char* js, int n, uint32_t now) {
    const jsmntok_t* t = toks;
    double v;
    if(!number(js, t, member(js, t, n, 0, "id"), &v) || !whole_in(v, 0, UINT32_MAX)) {
        b->why = "id must be a whole number from 0 to 4294967295";
        return StatusMsgDropped;
    }

    Field f[MAX_FIELDS];
    int nf = 0;
    for(int i = 1; i < n && nf < MAX_FIELDS; i++)
        if(t[i].parent == 0 && is_string(t, i + 1))
            f[nf++] = (Field){js + t[i].start, js + t[i + 1].start};

    int name = member(js, t, n, 0, "name");
    int msg = member(js, t, n, 0, "msg");
    update(
        b,
        (uint32_t)v,
        is_string(t, name) ? js + t[name].start : NULL,
        is_string(t, msg) ? js + t[msg].start : NULL,
        f,
        nf,
        now);
    return StatusMsgUpdated;
}

// ---------------------------------------------------------------------------
//  Public
// ---------------------------------------------------------------------------

void status_board_init(StatusBoard* b) {
    memset(b, 0, sizeof(*b));
    b->cfg = default_config();
}

StatusMsgResult status_board_apply(StatusBoard* b, char* js, size_t len, uint32_t now_ms) {
    jsmn_parser p;
    jsmn_init(&p);
    int n = jsmn_parse(&p, js, len, toks, MAX_TOKENS);
    if(n < 1 || toks[0].type != JSMN_OBJECT || !tree_ok(toks, n)) {
        b->why = "not one JSON object";
        return StatusMsgDropped;
    }
    // A primitive ends at a delimiter, so its NUL lands outside every leaf.
    for(int i = 0; i < n; i++) {
        if(toks[i].type == JSMN_STRING) unescape(js, &toks[i]);
        if(toks[i].type == JSMN_PRIMITIVE) js[toks[i].end] = '\0';
    }

    // A config has an object under "config" and no id. An update may carry a
    // "config" member like any other.
    int cfg = member(js, toks, n, 0, "config");
    if(cfg >= 0 && toks[cfg].type == JSMN_OBJECT && member(js, toks, n, 0, "id") < 0)
        return apply_config(b, js, n, cfg);
    return apply_update(b, js, n, now_ms);
}

void status_board_sweep(StatusBoard* b, uint32_t now_ms) {
    uint32_t expire_ms = b->cfg.expire_min * MINUTE_MS;
    for(int i = b->count - 1; i >= 0; i--)
        if(now_ms - b->items[i].updated_ms >= expire_ms) remove_at(b, i);
}

int status_board_pages(const StatusBoard* b) {
    return b->count == 0 ? 1 : (b->count + STATUS_ROWS_PER_PAGE - 1) / STATUS_ROWS_PER_PAGE;
}

bool status_item_stale(const StatusBoard* b, const StatusItem* it, uint32_t now_ms) {
    return now_ms - it->updated_ms >= b->cfg.stale_min * MINUTE_MS;
}

int status_board_fail_count(const StatusBoard* b) {
    int n = 0;
    for(int i = 0; i < b->count; i++)
        n += b->items[i].colour == StatusColourRed;
    return n;
}

int status_board_stale_count(const StatusBoard* b, uint32_t now_ms) {
    int n = 0;
    for(int i = 0; i < b->count; i++)
        n += status_item_stale(b, &b->items[i], now_ms);
    return n;
}

StatusJoinResult
    status_join_add(StatusJoin* j, uint16_t offset, const uint8_t* data, uint16_t len) {
    bool continues = j->more;
    j->more = (offset & 0x8000) != 0;
    // A continuation follows on from what came before, whatever offset it
    // repeats. Anything else starts at its own offset.
    uint16_t off = continues ? j->value.len : (offset & 0x7FFF);
    if(!continues && off == 0) {
        j->value.len = 0;
        j->broken = false;
    }
    if(j->broken) return StatusJoinWait;
    if(off != j->value.len || off + len > STATUS_MAX_WRITE) {
        j->broken = true;
        return StatusJoinBroken;
    }
    memcpy(j->value.data + off, data, len);
    j->value.len = off + len;
    return j->more ? StatusJoinWait : StatusJoinDone;
}

void status_format_age(uint32_t age_ms, char* out, size_t cap) {
    uint32_t minutes = age_ms / MINUTE_MS;
    if(minutes < 60)
        snprintf(out, cap, "%lum", (unsigned long)minutes);
    else
        snprintf(out, cap, "%luh", (unsigned long)(minutes / 60));
}
