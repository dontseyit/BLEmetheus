#pragma once
// The board and the message format of BLEmetheus. Plain C, so the host test
// builds it with cc. README.md has the rules.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define STATUS_MAX_WRITE     512 // ATT caps one attribute value at 512 bytes
#define STATUS_MAX_RULES     16
#define STATUS_SLOTS         48
#define STATUS_ROWS_PER_PAGE 5

typedef enum {
    StatusColourNone,
    StatusColourGreen,
    StatusColourGrey,
    StatusColourRed,
    StatusColourAmber,
    StatusColourCyan,
} StatusColour;

/// Rank of a row that matched no rule, or a rule without an order. Orders are
/// 0 to 255, so such rows sort after every ordered one.
#define STATUS_UNORDERED 256

typedef struct {
    char key[16];
    char value[24];
    StatusColour colour;
    uint16_t rank; ///< the rule's order, or STATUS_UNORDERED
} StatusRule;

typedef struct {
    uint16_t stale_min;
    uint16_t expire_min;
    uint8_t rule_count;
    StatusRule rules[STATUS_MAX_RULES];
} StatusConfig;

typedef struct {
    uint32_t id;
    char name[32];
    char msg[64];
    StatusColour colour;
    uint16_t rank; ///< set with the colour, when the update arrives
    uint32_t updated_ms;
} StatusItem;

/// The latest update per id, top row first: id 0, then by rank, then by id.
/// Ages are `now - updated_ms` in unsigned arithmetic, so the 49-day tick
/// wrap does no harm.
typedef struct {
    StatusConfig cfg;
    StatusItem items[STATUS_SLOTS];
    int count;
    const char* why; ///< reason for the last dropped write or rejected config
} StatusBoard;

typedef enum {
    StatusMsgUpdated,
    StatusMsgConfigSaved,
    StatusMsgConfigRejected,
    StatusMsgDropped,
} StatusMsgResult;

/// Default config (30 and 360 minutes; `state` active, failed, idle in that
/// order) and no items.
void status_board_init(StatusBoard* b);

/// Applies one write: an update, or {"config": {...}} without an id. Decodes
/// `json` in place, so it needs `len + 1` writable bytes.
StatusMsgResult status_board_apply(StatusBoard* b, char* json, size_t len, uint32_t now_ms);

/// Removes items at or past expire_min.
void status_board_sweep(StatusBoard* b, uint32_t now_ms);

int status_board_pages(const StatusBoard* b); ///< at least 1
bool status_item_stale(const StatusBoard* b, const StatusItem* it, uint32_t now_ms);
int status_board_fail_count(const StatusBoard* b); ///< red items, stale ones included
int status_board_stale_count(const StatusBoard* b, uint32_t now_ms);

/// "42m" under an hour, "3h" from an hour, both floored.
void status_format_age(uint32_t age_ms, char* out, size_t cap);

// ---------------------------------------------------------------------------
//  Joining a write from the radio's attribute-modified events
// ---------------------------------------------------------------------------

/// One complete write, as the app's queue carries it.
typedef struct {
    uint16_t len;
    char data[STATUS_MAX_WRITE];
} StatusWrite;

typedef struct {
    StatusWrite value;
    bool more; ///< the last event set bit 15: more of this value follows
    bool broken; ///< a fragment went missing; skip to the next value
} StatusJoin;

typedef enum {
    StatusJoinWait, ///< nothing to hand over yet
    StatusJoinDone, ///< `value` holds a whole write (or, if the stack reports
    ///< each chunk of a long write on its own, a prefix that will not parse)
    StatusJoinBroken, ///< this value is lost; count one drop
} StatusJoinResult;

/// Adds one event. `offset` is the event's Offset field: bits 0-14 the offset,
/// bit 15 set while more of the value follows. ST's docs fit three ways of
/// reporting a long write, and this takes all of them: fragments carrying their
/// own offsets, fragments repeating the write's offset, and one event per chunk.
StatusJoinResult
    status_join_add(StatusJoin* j, uint16_t offset, const uint8_t* data, uint16_t len);
