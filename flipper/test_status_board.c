// Host test for status_board.c:
//   cc -std=c11 -Wall -Wextra -Werror test_status_board.c status_board.c -o /tmp/t && /tmp/t
#include "status_board.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

#define MIN 60000u

static StatusBoard b;

static StatusMsgResult send(const char* json, uint32_t now) {
    char buf[STATUS_MAX_WRITE + 1];
    size_t len = strlen(json);
    assert(len <= STATUS_MAX_WRITE);
    memcpy(buf, json, len);
    return status_board_apply(&b, buf, len, now);
}

static const StatusItem* find(uint32_t id) {
    for(int i = 0; i < b.count; i++)
        if(b.items[i].id == id) return &b.items[i];
    return NULL;
}

static void test_update_replace_and_order(void) {
    status_board_init(&b);
    assert(
        send("{\"id\":7,\"name\":\"deploy\",\"state\":\"failed\",\"msg\":\"exit 2\"}", 0) ==
        StatusMsgUpdated);
    assert(send("{\"id\":2,\"name\":\"build\",\"state\":\"active\"}", 0) == StatusMsgUpdated);
    assert(send("{\"id\":7,\"name\":\"deploy\",\"msg\":\"ok\"}", 5) == StatusMsgUpdated);
    assert(b.count == 2);
    assert(b.items[0].id == 2 && b.items[1].id == 7);
    assert(strcmp(find(7)->msg, "ok") == 0);
    assert(find(7)->colour == StatusColourNone); // the state field went away
    assert(find(7)->updated_ms == 5);
    assert(strcmp(find(2)->msg, "") == 0); // missing means empty
}

static void test_default_colours(void) {
    status_board_init(&b);
    send("{\"id\":1,\"state\":\"active\"}", 0);
    send("{\"id\":2,\"state\":\"idle\"}", 0);
    send("{\"id\":3,\"state\":\"failed\"}", 0);
    send("{\"id\":4,\"state\":\"weird\"}", 0);
    assert(find(1)->colour == StatusColourGreen);
    assert(find(2)->colour == StatusColourGrey);
    assert(find(3)->colour == StatusColourRed);
    assert(find(4)->colour == StatusColourNone);
}

static void test_stale_and_expire_boundaries(void) {
    status_board_init(&b);
    send("{\"id\":1,\"state\":\"failed\"}", 1000);
    const StatusItem* it = find(1);
    assert(!status_item_stale(&b, it, 1000 + 30 * MIN - 1));
    assert(status_item_stale(&b, it, 1000 + 30 * MIN));
    assert(status_board_stale_count(&b, 1000 + 30 * MIN) == 1);
    assert(status_board_fail_count(&b) == 1); // a stale failure still counts
    status_board_sweep(&b, 1000 + 360 * MIN - 1);
    assert(b.count == 1);
    status_board_sweep(&b, 1000 + 360 * MIN);
    assert(b.count == 0);
}

static void test_tick_wrap(void) {
    status_board_init(&b);
    uint32_t t0 = 0xFFFFFFFFu - 5 * MIN;
    send("{\"id\":1}", t0);
    uint32_t later = t0 + 10 * MIN; // wrapped past zero
    assert(later < t0);
    assert(!status_item_stale(&b, find(1), later));
    status_board_sweep(&b, later);
    assert(b.count == 1);
}

static void test_full_board_evicts_oldest(void) {
    status_board_init(&b);
    char msg[64];
    for(int i = 0; i < STATUS_SLOTS; i++) {
        snprintf(msg, sizeof(msg), "{\"id\":%d}", i + 100);
        send(msg, i == 10 ? 0 : 50); // id 110 is the oldest
    }
    assert(b.count == STATUS_SLOTS);
    send("{\"id\":1}", 60);
    assert(b.count == STATUS_SLOTS);
    assert(find(110) == NULL);
    assert(find(1) != NULL && b.items[0].id == 1);
}

static void test_pages(void) {
    status_board_init(&b);
    assert(status_board_pages(&b) == 1);
    char msg[32];
    for(int i = 0; i < 6; i++) {
        snprintf(msg, sizeof(msg), "{\"id\":%d}", i);
        send(msg, 0);
    }
    assert(status_board_pages(&b) == 2); // five rows a page
}

static void test_config_accepted(void) {
    status_board_init(&b);
    assert(
        send(
            "{\"config\":{\"stale_min\":2,\"expire_min\":10,\"rules\":[[\"state\",\"down\",\"amber\"],"
            "[\"host\",\"db\",\"cyan\"]]}}",
            0) == StatusMsgConfigSaved);
    assert(b.cfg.stale_min == 2 && b.cfg.expire_min == 10 && b.cfg.rule_count == 2);
    send("{\"id\":1,\"state\":\"active\"}", 0); // default rule gone
    send("{\"id\":2,\"host\":\"db\",\"state\":\"down\"}", 0); // first rule in order wins
    assert(find(1)->colour == StatusColourNone);
    assert(find(2)->colour == StatusColourAmber);
    assert(status_item_stale(&b, find(1), 2 * MIN));
}

static void test_config_missing_fields_keep_defaults(void) {
    status_board_init(&b);
    assert(send("{\"config\":{\"rules\":[]}}", 0) == StatusMsgConfigSaved);
    assert(b.cfg.stale_min == 30 && b.cfg.expire_min == 360 && b.cfg.rule_count == 0);
}

static void test_config_rejected_whole(void) {
    const char* bad[] = {
        "{\"config\":{\"stale\":2}}", // unknown key
        "{\"config\":{\"rules\":[[\"state\",\"x\",\"purple\"]]}}",
        "{\"config\":{\"rules\":[[\"\",\"x\",\"red\"]]}}",
        "{\"config\":{\"rules\":[[\"sixteen_chars_ab\",\"x\",\"red\"]]}}",
        "{\"config\":{\"rules\":[[\"k\",\"twenty_four_chars_abcdef\",\"red\"]]}}",
        "{\"config\":{\"rules\":[[\"k\",\"x\"]]}}",
        "{\"config\":{\"rules\":[[\"k\",1,\"red\"]]}}",
        "{\"config\":{\"rules\":[[\"k\",[\"x\"],\"red\"]]}}",
        "{\"config\":{\"rules\":[[\"k\",\"x\",\"red\",-1]]}}", // order outside 0..255
        "{\"config\":{\"rules\":[[\"k\",\"x\",\"red\",256]]}}",
        "{\"config\":{\"rules\":[[\"k\",\"x\",\"red\",1.5]]}}",
        "{\"config\":{\"rules\":[[\"k\",\"x\",\"red\",\"1\"]]}}",
        "{\"config\":{\"rules\":[[\"k\",\"x\",\"red\",[1]]]}}",
        "{\"config\":{\"rules\":[[\"k\",\"x\",\"red\",1,2]]}}",
        "{\"config\":{\"rules\":{}}}",
        "{\"config\":{\"stale_min\":20,\"expire_min\":10}}",
        "{\"config\":{\"stale_min\":0}}",
        "{\"config\":{\"expire_min\":1441}}",
        "{\"config\":{\"stale_min\":1.5}}",
        "{\"config\":{\"stale_min\":\"5\"}}",
    };
    for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        status_board_init(&b);
        b.cfg.stale_min = 7; // a marker the rejection must leave alone
        assert(send(bad[i], 0) == StatusMsgConfigRejected);
        assert(b.why != NULL);
        assert(b.cfg.stale_min == 7 && b.cfg.rule_count == 3);
    }
    // 17 rules, one past the limit.
    char msg[STATUS_MAX_WRITE + 1] = "{\"config\":{\"rules\":[";
    for(int i = 0; i < 17; i++)
        strcat(msg, i ? ",[\"k\",\"v\",\"red\"]" : "[\"k\",\"v\",\"red\"]");
    strcat(msg, "]}}");
    status_board_init(&b);
    assert(send(msg, 0) == StatusMsgConfigRejected);
}

/// The board's ids, top row first, must be exactly `ids`.
static void expect_rows(const uint32_t* ids, int n) {
    assert(b.count == n);
    for(int i = 0; i < n; i++)
        assert(b.items[i].id == ids[i]);
}

static void test_default_order_active_failed_idle_then_rest(void) {
    status_board_init(&b);
    send("{\"id\":1}", 0);
    send("{\"id\":2,\"state\":\"idle\"}", 0);
    send("{\"id\":3,\"state\":\"failed\"}", 0);
    send("{\"id\":4,\"state\":\"active\"}", 0);
    send("{\"id\":5,\"state\":\"active\"}", 0);
    send("{\"id\":6,\"state\":\"weird\"}", 0);
    const uint32_t ids[] = {4, 5, 3, 2, 1, 6}; // ties by id
    expect_rows(ids, 6);
}

static void test_id_zero_pinned_first(void) {
    status_board_init(&b);
    send("{\"id\":5,\"state\":\"active\"}", 0);
    send("{\"id\":0,\"state\":\"idle\"}", 0); // pinned, whatever its state
    send("{\"id\":3,\"state\":\"failed\"}", 0);
    const uint32_t ids[] = {0, 5, 3};
    expect_rows(ids, 3);
}

static void test_row_moves_when_state_changes(void) {
    status_board_init(&b);
    send("{\"id\":1,\"state\":\"active\"}", 0);
    send("{\"id\":2,\"state\":\"idle\"}", 0);
    send("{\"id\":2,\"state\":\"active\"}", 1);
    send("{\"id\":1,\"state\":\"idle\"}", 2);
    const uint32_t ids[] = {2, 1};
    expect_rows(ids, 2);
}

static void test_config_orders_rows(void) {
    status_board_init(&b);
    assert(
        send(
            "{\"config\":{\"rules\":[[\"state\",\"active\",\"green\",9],[\"state\",\"failed\",\"red\",0],"
            "[\"state\",\"idle\",\"grey\"]]}}",
            0) == StatusMsgConfigSaved);
    send("{\"id\":1,\"state\":\"active\"}", 0);
    send("{\"id\":2,\"state\":\"idle\"}", 0); // a rule without an order ranks with no match
    send("{\"id\":3,\"state\":\"failed\"}", 0);
    send("{\"id\":4}", 0);
    const uint32_t ids[] = {3, 1, 2, 4};
    expect_rows(ids, 4);
    assert(find(2)->colour == StatusColourGrey);
}

static void test_update_may_carry_config_field(void) {
    status_board_init(&b);
    assert(send("{\"id\":3,\"config\":{\"stale_min\":1}}", 0) == StatusMsgUpdated);
    assert(b.cfg.stale_min == 30 && find(3) != NULL);
}

static void test_bad_ids_dropped(void) {
    const char* bad[] = {
        "{\"name\":\"x\"}",
        "{\"id\":-1}",
        "{\"id\":1.5}",
        "{\"id\":\"1\"}",
        "{\"id\":4294967296}",
        "{\"id\":1e999}",
        "{\"id\":true}",
        "{\"id\":null}",
        "{\"id\":1.2.3}",
        "{\"id\":0x10}", // JSON has no hex, octal or bare dots
        "{\"id\":007}",
        "{\"id\":1.}",
        "{\"id\":1e}",
        "{\"id\":-}",
    };
    for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        status_board_init(&b);
        assert(send(bad[i], 0) == StatusMsgDropped);
        assert(b.count == 0 && b.why != NULL);
    }
    status_board_init(&b);
    assert(send("{\"config\":{\"stale_min\":0x5}}", 0) == StatusMsgConfigRejected);
    assert(send("{\"id\":4294967295}", 0) == StatusMsgUpdated);
    assert(send("{\"id\":0}", 0) == StatusMsgUpdated);
    assert(send("{\"id\":12.0}", 0) == StatusMsgUpdated); // a JSON number that is whole
    assert(send("{\"id\":-0}", 0) == StatusMsgUpdated);
    assert(send("{\"id\":5E0}", 0) == StatusMsgUpdated);
    assert(send("{\"id\":2.5e+1}", 0) == StatusMsgUpdated);
    assert(b.count == 5 && find(25) != NULL); // -0 is id 0 again
}

static void test_many_members_fit(void) {
    // About 255 tokens: the most a 512-byte write can hold.
    char msg[STATUS_MAX_WRITE + 1] = "{\"id\":1,\"x\":[0";
    while(strlen(msg) + 4 < STATUS_MAX_WRITE)
        strcat(msg, ",0");
    strcat(msg, "]}");
    status_board_init(&b);
    assert(send(msg, 0) == StatusMsgUpdated);
}

static void test_malformed_dropped(void) {
    const char* bad[] = {
        "",
        "not json",
        "[1,2]",
        "\"str\"",
        "{\"id\":1",
        "{\"id\":1}{\"id\":2}",
        "{\"id\":1} x",
        "{\"id\"}",
        "{\"id\":1,\"a\"}",
        "{\"a\":\"b\":\"c\",\"id\":1}",
        "{\"id\":1,\"x\":[\"a\":1]}",
        "{1:2}",
        "{\"name\":\"a\\q\",\"id\":1}",
    };
    for(size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        status_board_init(&b);
        assert(send(bad[i], 0) == StatusMsgDropped);
        assert(b.count == 0);
    }
    status_board_init(&b);
    assert(send(" {\"id\":1}\n", 0) == StatusMsgUpdated); // whitespace around is fine
}

static void test_escapes_decode(void) {
    status_board_init(&b);
    send("{\"id\":1,\"name\":\"a\\\"b\\\\c\\/d\",\"msg\":\"\\u00e9\\u2713\\ud83d\\ude00\"}", 0);
    assert(strcmp(find(1)->name, "a\"b\\c/d") == 0);
    assert(strcmp(find(1)->msg, "\xc3\xa9\xe2\x9c\x93\xf0\x9f\x98\x80") == 0);
    send("{\"id\":2,\"msg\":\"\\ud83d!\"}", 0); // a lone surrogate
    assert(strcmp(find(2)->msg, "?!") == 0);
    // A rule written raw matches an update that escapes the same text.
    send("{\"config\":{\"rules\":[[\"state\",\"\xe2\x9c\x93\",\"green\"]]}}", 0);
    send("{\"id\":3,\"state\":\"\\u2713\"}", 0);
    assert(find(3)->colour == StatusColourGreen);
    // An escaped key still names the field.
    send("{\"\\u0069d\":4}", 0);
    assert(find(4) != NULL);
}

static void test_long_text_cut_at_char_boundary(void) {
    status_board_init(&b);
    char msg[256] = "{\"id\":1,\"name\":\"";
    for(int i = 0; i < 20; i++)
        strcat(msg, "\xc3\xa9"); // 40 bytes of é
    strcat(msg, "\"}");
    send(msg, 0);
    const char* name = find(1)->name;
    assert(strlen(name) == 30); // 31 would split an é
    for(int i = 0; i < 30; i += 2)
        assert(memcmp(name + i, "\xc3\xa9", 2) == 0);
}

static void test_age_format(void) {
    char out[8];
    status_format_age(59 * MIN + 59999, out, sizeof(out));
    assert(strcmp(out, "59m") == 0);
    status_format_age(60 * MIN, out, sizeof(out));
    assert(strcmp(out, "1h") == 0);
    status_format_age(0, out, sizeof(out));
    assert(strcmp(out, "0m") == 0);
}

// ST's docs leave open how a long write is reported, so the joiner must take
// all three readings: fragment offsets, a repeated offset, one event a chunk.
#define MORE 0x8000

static uint8_t src[STATUS_MAX_WRITE + 100];

static void test_join_single_event(void) {
    StatusJoin j = {0};
    assert(status_join_add(&j, 0, src, 40) == StatusJoinDone && j.value.len == 40);
}

static void test_join_fragments_with_offsets(void) {
    StatusJoin j = {0};
    assert(status_join_add(&j, MORE | 0, src, 245) == StatusJoinWait);
    assert(status_join_add(&j, 245, src + 245, 55) == StatusJoinDone);
    assert(j.value.len == 300 && memcmp(j.value.data, src, 300) == 0);
}

static void test_join_fragments_repeat_offset(void) {
    StatusJoin j = {0};
    assert(status_join_add(&j, MORE | 0, src, 245) == StatusJoinWait);
    assert(status_join_add(&j, MORE | 0, src + 245, 245) == StatusJoinWait);
    assert(status_join_add(&j, 0, src + 490, 22) == StatusJoinDone);
    assert(j.value.len == 512 && memcmp(j.value.data, src, 512) == 0);
}

static void test_join_event_per_chunk(void) {
    StatusJoin j = {0};
    assert(status_join_add(&j, 0, src, 180) == StatusJoinDone); // a prefix: fails to parse
    assert(status_join_add(&j, 180, src + 180, 180) == StatusJoinDone);
    assert(status_join_add(&j, 360, src + 360, 152) == StatusJoinDone);
    assert(j.value.len == 512 && memcmp(j.value.data, src, 512) == 0);
}

static void test_join_gap_breaks_until_next_value(void) {
    StatusJoin j = {0};
    assert(status_join_add(&j, 0, src, 10) == StatusJoinDone);
    assert(status_join_add(&j, 50, src, 10) == StatusJoinBroken); // bytes 10..49 never came
    assert(status_join_add(&j, 60, src, 10) == StatusJoinWait); // counted once
    assert(status_join_add(&j, 0, src + 7, 5) == StatusJoinDone);
    assert(j.value.len == 5 && memcmp(j.value.data, src + 7, 5) == 0);
}

static void test_join_refuses_overflow(void) {
    StatusJoin j = {0};
    assert(status_join_add(&j, MORE | 0, src, 245) == StatusJoinWait);
    assert(status_join_add(&j, MORE | 245, src, 245) == StatusJoinWait);
    assert(status_join_add(&j, 490, src, 245) == StatusJoinBroken);
}

int main(void) {
    for(size_t i = 0; i < sizeof(src); i++)
        src[i] = (uint8_t)(i * 7);
    test_join_single_event();
    test_join_fragments_with_offsets();
    test_join_fragments_repeat_offset();
    test_join_event_per_chunk();
    test_join_gap_breaks_until_next_value();
    test_join_refuses_overflow();
    test_update_replace_and_order();
    test_default_colours();
    test_stale_and_expire_boundaries();
    test_tick_wrap();
    test_full_board_evicts_oldest();
    test_pages();
    test_config_accepted();
    test_config_missing_fields_keep_defaults();
    test_config_rejected_whole();
    test_default_order_active_failed_idle_then_rest();
    test_id_zero_pinned_first();
    test_row_moves_when_state_changes();
    test_config_orders_rows();
    test_update_may_carry_config_field();
    test_bad_ids_dropped();
    test_many_members_fit();
    test_malformed_dropped();
    test_escapes_decode();
    test_long_text_cut_at_char_boundary();
    test_age_format();
    puts("all tests passed");
    return 0;
}
