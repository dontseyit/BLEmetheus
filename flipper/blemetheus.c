// BLEmetheus: a status board that a paired Mac fills over Bluetooth.
//
// tools/blemetheus.py sends keyed updates; the board keeps the latest per id
// and marks an item that stops reporting.

#include "status_board.h"
#include "status_link.h"

#include <furi.h>
#include <gui/elements.h>
#include <gui/gui.h>
#include <input/input.h>
#include <notification/notification_messages.h>
#include <storage/storage.h>

#include <string.h>

#define TAG         "BLEmetheus"
#define CONFIG_PATH APP_DATA_PATH("config.json")
#define TICK_MS     100 ///< furi_get_tick() counts milliseconds on the Flipper
#define TOAST_MS    2000

#define SCREEN_W 128
#define HEADER_H 11 ///< title row and its rule; five rows of 10 px fill the rest
#define ROW_H    10
#define NAME_X   10 ///< left of it is the mark
#define MSG_X    60

typedef enum {
    ScreenBoard,
    ScreenLink,
} Screen;

typedef struct {
    FuriMutex* mutex; ///< guards everything below the records
    FuriMessageQueue* input;
    FuriMessageQueue* writes;
    ViewPort* view_port;
    Gui* gui;
    NotificationApp* notifications;
    Bt* bt;
    FuriHalBleProfileBase* profile; ///< NULL when Bluetooth failed

    volatile BtStatus bt_status;
    StatusBoard board;
    Screen screen;
    int page;
    bool forgot;
    char toast[24];
    uint32_t toast_until;
    FuriString* fit; ///< draw thread only
    StatusWrite write;
    char work[STATUS_MAX_WRITE + 1]; ///< status_board_apply() decodes in place
} App;

// ---------------------------------------------------------------------------
//  Config file: the last accepted {"config": ...} write, byte for byte
// ---------------------------------------------------------------------------

static bool save_config(const char* data, size_t len) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    bool ok = storage_file_open(file, CONFIG_PATH, FSAM_WRITE, FSOM_CREATE_ALWAYS) &&
              storage_file_write(file, data, len) == len;
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
    return ok;
}

static void load_config(App* app) {
    Storage* storage = furi_record_open(RECORD_STORAGE);
    File* file = storage_file_alloc(storage);
    if(storage_file_open(file, CONFIG_PATH, FSAM_READ, FSOM_OPEN_EXISTING)) {
        size_t len = storage_file_read(file, app->work, STATUS_MAX_WRITE);
        if(status_board_apply(&app->board, app->work, len, 0) != StatusMsgConfigSaved) {
            FURI_LOG_W(TAG, "ignoring %s: %s", CONFIG_PATH, app->board.why);
            status_board_init(&app->board); // in case the file held an update
        }
    }
    storage_file_close(file);
    storage_file_free(file);
    furi_record_close(RECORD_STORAGE);
}

// ---------------------------------------------------------------------------
//  Drawing (GUI thread)
// ---------------------------------------------------------------------------

static const char* link_name(BtStatus s) {
    switch(s) {
    case BtStatusAdvertising:
        return "waiting for a Mac";
    case BtStatusConnected:
        return "linked";
    case BtStatusOff:
        return "off";
    default:
        return "unavailable";
    }
}

/// Text cut to `w` pixels, with an ellipsis when cut.
static void draw_fit(Canvas* c, App* app, int x, int y, int w, const char* text) {
    if(w <= 0) return;
    furi_string_set(app->fit, text);
    elements_string_fit_width(c, app->fit, w);
    canvas_draw_str(c, x, y, furi_string_get_cstr(app->fit));
}

/// The monochrome stand-in for a row colour, centred on (4, cy).
static void draw_mark(Canvas* c, StatusColour colour, int cy) {
    switch(colour) {
    case StatusColourGreen:
        canvas_draw_disc(c, 4, cy, 3);
        break;
    case StatusColourGrey:
        canvas_draw_circle(c, 4, cy, 3);
        break;
    case StatusColourAmber:
        canvas_draw_triangle(c, 4, cy + 3, 7, 6, CanvasDirectionBottomToTop);
        break;
    case StatusColourCyan:
        canvas_draw_box(c, 1, cy - 3, 7, 7);
        break;
    case StatusColourRed:
        canvas_draw_line(c, 1, cy - 3, 7, cy + 3);
        canvas_draw_line(c, 1, cy + 3, 7, cy - 3);
        break;
    case StatusColourNone:
        break;
    }
}

/// A live red row is inverted. A stale row is never inverted and shows its
/// age: the last state, not a current one.
static void draw_row(Canvas* c, App* app, const StatusItem* it, int y, uint32_t now) {
    bool stale = status_item_stale(&app->board, it, now);
    if(it->colour == StatusColourRed && !stale) {
        canvas_draw_box(c, 0, y, SCREEN_W, ROW_H);
        canvas_set_color(c, ColorWhite);
    }
    int base = y + 8;
    draw_mark(c, it->colour, y + 5);
    int msg_right = SCREEN_W;
    if(stale) {
        char age[8];
        status_format_age(now - it->updated_ms, age, sizeof(age));
        canvas_draw_str_aligned(c, SCREEN_W - 1, base, AlignRight, AlignBottom, age);
        msg_right -= canvas_string_width(c, age) + 3;
    }
    draw_fit(c, app, NAME_X, base, MSG_X - NAME_X - 2, it->name);
    draw_fit(c, app, MSG_X, base, msg_right - MSG_X, it->msg);
    canvas_set_color(c, ColorBlack);
}

static void draw_board(Canvas* c, App* app, uint32_t now) {
    canvas_set_font(c, FontSecondary);
    if(app->board.count == 0) {
        canvas_draw_str_aligned(c, 64, 30, AlignCenter, AlignBottom, "waiting for updates");
        canvas_draw_str_aligned(
            c,
            64,
            44,
            AlignCenter,
            AlignBottom,
            app->profile ? link_name(app->bt_status) : "Bluetooth failed");
        return;
    }
    int first = app->page * STATUS_ROWS_PER_PAGE;
    for(int r = 0; r < STATUS_ROWS_PER_PAGE && first + r < app->board.count; r++) {
        draw_row(c, app, &app->board.items[first + r], HEADER_H + r * ROW_H, now);
    }
}

static void draw_link(Canvas* c, App* app) {
    canvas_set_font(c, FontSecondary);
    canvas_draw_str(c, 0, 21, "Link");
    canvas_draw_str(c, 44, 21, app->profile ? link_name(app->bt_status) : "failed");
    canvas_draw_str(c, 0, 31, "Name");
    canvas_draw_str(c, 44, 31, STATUS_LINK_NAME);
    canvas_draw_str(c, 0, 41, "Dropped");
    char n[12];
    snprintf(n, sizeof(n), "%lu", app->profile ? status_link_dropped(app->profile) : 0UL);
    canvas_draw_str(c, 44, 41, n);
    if(app->forgot) {
        canvas_draw_str(c, 0, 53, "Forgotten. Remove it on");
        canvas_draw_str(c, 0, 62, "the Mac too.");
    } else {
        canvas_draw_str(c, 0, 58, "Hold OK to forget paired Macs");
    }
}

/// Title, then the badge (FAIL, then STALE, then NO LINK) and the page. A toast
/// covers the row for two seconds.
static void draw_header(Canvas* c, App* app, uint32_t now) {
    canvas_draw_line(c, 0, HEADER_H - 1, SCREEN_W - 1, HEADER_H - 1);
    if((int32_t)(app->toast_until - now) > 0) {
        canvas_draw_box(c, 0, 0, SCREEN_W, HEADER_H - 1);
        canvas_set_color(c, ColorWhite);
        canvas_set_font(c, FontPrimary);
        canvas_draw_str_aligned(c, 64, 9, AlignCenter, AlignBottom, app->toast);
        canvas_set_color(c, ColorBlack);
        return;
    }
    canvas_set_font(c, FontPrimary);
    canvas_draw_str(c, 0, 9, app->screen == ScreenLink ? "Link" : "Status");

    canvas_set_font(c, FontSecondary);
    int right = SCREEN_W - 1;
    if(app->screen == ScreenBoard) {
        char page[24];
        snprintf(page, sizeof(page), "%d/%d", app->page + 1, status_board_pages(&app->board));
        canvas_draw_str_aligned(c, right, 8, AlignRight, AlignBottom, page);
        right -= canvas_string_width(c, page) + 5;
    }

    char badge[20] = "";
    int fails = status_board_fail_count(&app->board);
    int stale = status_board_stale_count(&app->board, now);
    if(fails > 0) {
        snprintf(badge, sizeof(badge), "%d FAIL", fails);
    } else if(stale > 0) {
        snprintf(badge, sizeof(badge), "%d STALE", stale);
    } else if(app->bt_status != BtStatusConnected) {
        snprintf(badge, sizeof(badge), "NO LINK");
    }
    if(!badge[0]) return;
    int w = canvas_string_width(c, badge);
    if(fails > 0) { // the loud one is inverted
        canvas_draw_box(c, right - w - 2, 0, w + 3, HEADER_H - 1);
        canvas_set_color(c, ColorWhite);
    }
    canvas_draw_str_aligned(c, right, 8, AlignRight, AlignBottom, badge);
    canvas_set_color(c, ColorBlack);
}

static void draw_callback(Canvas* c, void* context) {
    App* app = context;
    furi_mutex_acquire(app->mutex, FuriWaitForever);
    uint32_t now = furi_get_tick();
    canvas_clear(c);
    if(app->screen == ScreenLink) {
        draw_link(c, app);
    } else {
        draw_board(c, app, now);
    }
    draw_header(c, app, now);
    furi_mutex_release(app->mutex);
}

// ---------------------------------------------------------------------------
//  Events (app thread)
// ---------------------------------------------------------------------------

/// Runs on the GUI thread under its lock, so it must never wait: a full queue
/// drops the press.
static void input_callback(InputEvent* event, void* context) {
    App* app = context;
    furi_message_queue_put(app->input, event, 0);
}

static void bt_status_callback(BtStatus status, void* context) {
    App* app = context;
    // The bt service reads the callback and its context apart, so clearing
    // them can briefly hand over a NULL context.
    if(app) app->bt_status = status;
}

static void toast(App* app, const char* text, uint32_t now) {
    strlcpy(app->toast, text, sizeof(app->toast));
    app->toast_until = now + TOAST_MS;
}

/// False when the app should exit. Sets `*forget` for a hold of OK on the link
/// screen, which the caller runs without the lock.
static bool handle_input(App* app, const InputEvent* ev, bool* forget) {
    if(app->screen == ScreenLink) {
        if(ev->key == InputKeyBack && ev->type == InputTypeShort) app->screen = ScreenBoard;
        if(ev->key == InputKeyOk && ev->type == InputTypeLong && app->profile) *forget = true;
        return true;
    }
    if(ev->type != InputTypeShort && ev->type != InputTypeRepeat) return true;
    int pages = status_board_pages(&app->board);
    switch(ev->key) {
    case InputKeyBack:
        return ev->type != InputTypeShort;
    case InputKeyOk:
        app->screen = ScreenLink;
        app->forgot = false;
        break;
    case InputKeyLeft:
    case InputKeyUp:
        app->page = (app->page + pages - 1) % pages;
        break;
    case InputKeyRight:
    case InputKeyDown:
        app->page = (app->page + 1) % pages;
        break;
    default:
        break;
    }
    return true;
}

/// Drains the queue: `blemetheus.py stream` can deliver several writes a tick.
static void apply_writes(App* app, uint32_t now) {
    while(furi_message_queue_get(app->writes, &app->write, 0) == FuriStatusOk) {
        size_t len = app->write.len;
        memcpy(app->work, app->write.data, len);
        switch(status_board_apply(&app->board, app->work, len, now)) {
        case StatusMsgConfigSaved:
            toast(
                app, save_config(app->write.data, len) ? "config saved" : "config not saved", now);
            break;
        case StatusMsgConfigRejected:
            FURI_LOG_W(TAG, "config rejected: %s", app->board.why);
            toast(app, "config rejected", now);
            break;
        case StatusMsgDropped:
            FURI_LOG_W(TAG, "dropped: %s", app->board.why);
            break;
        case StatusMsgUpdated:
            break;
        }
    }
}

int32_t blemetheus_app(void* p) {
    UNUSED(p);
    App* app = malloc(sizeof(App));
    memset(app, 0, sizeof(*app));
    status_board_init(&app->board);
    load_config(app);
    app->bt_status = BtStatusOff;
    app->fit = furi_string_alloc();
    app->mutex = furi_mutex_alloc(FuriMutexTypeNormal);
    app->input = furi_message_queue_alloc(8, sizeof(InputEvent));
    app->writes = furi_message_queue_alloc(8, sizeof(StatusWrite));

    // The radio restarts first (about half a second), so the board never
    // shows "Bluetooth failed" while it is still starting.
    app->bt = furi_record_open(RECORD_BT);
    bt_set_status_changed_callback(app->bt, bt_status_callback, app);
    app->profile = status_link_start(app->bt, app->writes);
    if(!app->profile) toast(app, "Bluetooth failed", furi_get_tick());

    app->view_port = view_port_alloc();
    view_port_draw_callback_set(app->view_port, draw_callback, app);
    view_port_input_callback_set(app->view_port, input_callback, app);
    app->gui = furi_record_open(RECORD_GUI);
    gui_add_view_port(app->gui, app->view_port, GuiLayerFullscreen);

    // The board is for glancing at, so the screen stays lit while it is open.
    app->notifications = furi_record_open(RECORD_NOTIFICATION);
    notification_message(app->notifications, &sequence_display_backlight_enforce_on);

    for(bool running = true; running;) {
        InputEvent ev;
        bool got = furi_message_queue_get(app->input, &ev, TICK_MS) == FuriStatusOk;
        bool forget = false;

        furi_mutex_acquire(app->mutex, FuriWaitForever);
        uint32_t now = furi_get_tick();
        if(got) running = handle_input(app, &ev, &forget);
        apply_writes(app, now);
        status_board_sweep(&app->board, now);
        int pages = status_board_pages(&app->board);
        if(app->page >= pages) app->page = pages - 1;
        furi_mutex_release(app->mutex);

        if(forget) {
            status_link_forget(app->bt);
            furi_mutex_acquire(app->mutex, FuriWaitForever);
            app->forgot = true;
            toast(app, "forgotten", furi_get_tick());
            furi_mutex_release(app->mutex);
        }
        view_port_update(app->view_port);
    }

    // The view port goes before the slow radio restart, so presses made while
    // the radio restarts no longer reach the app.
    view_port_enabled_set(app->view_port, false);
    gui_remove_view_port(app->gui, app->view_port);
    furi_record_close(RECORD_GUI);
    view_port_free(app->view_port);

    notification_message(app->notifications, &sequence_display_backlight_enforce_auto);
    furi_record_close(RECORD_NOTIFICATION);

    bt_set_status_changed_callback(app->bt, NULL, NULL);
    status_link_stop(app->bt);
    furi_record_close(RECORD_BT);

    furi_message_queue_free(app->writes);
    furi_message_queue_free(app->input);
    furi_mutex_free(app->mutex);
    furi_string_free(app->fit);
    free(app);
    return 0;
}
