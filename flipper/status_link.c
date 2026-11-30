#include "status_link.h"

#include <ble/core/ble_defs.h>
#include <ble/core/ble_std.h>
#include <furi_ble/event_dispatcher.h>
#include <furi_ble/gatt.h>
#include <furi_hal_bt.h>
#include <furi_hal_version.h>
#include <storage/storage.h>

#include <stdio.h>
#include <string.h>

#define KEYS_PATH APP_DATA_PATH(".bt_status.keys")

// The HCI framing the event dispatcher hands to a handler. The SDK ships the
// BLE types but not tl.h, so these three layouts are copied from it.
typedef struct __attribute__((packed)) {
    uint8_t type;
    uint8_t data[];
} HciPacket;

typedef struct __attribute__((packed)) {
    uint8_t evt;
    uint8_t plen;
    uint8_t data[];
} HciEvent;

typedef struct __attribute__((packed)) {
    uint16_t ecode;
    uint8_t data[];
} AciEvent;

#define TAG                                    "BLEmetheus"
#define ACI_GATT_ATTRIBUTE_MODIFIED_VSEVT_CODE 0x0C01

// 9d5baf2f-d12d-4853-bbd3-115d9a18f15c and 437108a2-090f-4d89-bd1f-6fe3621e3131,
// least significant byte first as the stack wants them.
#define SERVICE_UUID \
    {0x5c, 0xf1, 0x18, 0x9a, 0x5d, 0x11, 0xd3, 0xbb, 0x53, 0x48, 0x2d, 0xd1, 0x2f, 0xaf, 0x5b, 0x9d}
#define CHAR_UUID \
    {0x31, 0x31, 0x1e, 0x62, 0xe3, 0x6f, 0x1f, 0xbd, 0x89, 0x4d, 0x0f, 0x09, 0xa2, 0x08, 0x71, 0x43}

static const Service_UUID_t service_uuid = {.Service_UUID_128 = SERVICE_UUID};

// An advertisement holds 31 bytes. The stack adds Flags (3) and TX Power (3);
// the name takes 2 + its length and the 128-bit UUID list 18. Over the limit,
// aci_gap_set_discoverable() fails with 0x92 and nothing is advertised.
_Static_assert(
    3 + 3 + 2 + sizeof(STATUS_LINK_NAME) - 1 + 18 <= 31,
    "STATUS_LINK_NAME is too long for the advertisement");

/// Write with response, 1 to 512 bytes. The stack refuses a write over a link
/// that the passkey did not authenticate, before any of this code runs.
static const BleGattCharacteristicParams status_char = {
    .name = "Status",
    .data_prop_type = FlipperGattCharacteristicDataFixed,
    .data.fixed.length = STATUS_MAX_WRITE,
    .uuid.Char_UUID_128 = CHAR_UUID,
    .uuid_type = UUID_TYPE_128,
    .char_properties = CHAR_PROP_WRITE,
    .security_permissions = ATTR_PERMISSION_AUTHEN_WRITE,
    .gatt_evt_mask = GATT_NOTIFY_ATTRIBUTE_WRITE,
    .is_variable = CHAR_VALUE_LEN_VARIABLE,
};

typedef struct {
    FuriHalBleProfileBase base;
    FuriMessageQueue* queue;
    GapSvcEventHandler* handler;
    uint16_t svc_handle;
    BleGattCharacteristicInstance chr;
    StatusJoin join; ///< BLE event thread only
    volatile uint32_t dropped;
} StatusProfile;

static const FuriHalBleProfileTemplate profile_template;

/// Runs on the BLE event thread. It only copies: the app parses. A value
/// longer than one event (about 245 bytes) arrives in fragments, which
/// status_join_add() puts back together.
static BleEventAckStatus on_event(void* event, void* context) {
    StatusProfile* p = context;
    const HciEvent* ev = (const HciEvent*)((const HciPacket*)event)->data;
    if(ev->evt != HCI_VENDOR_SPECIFIC_DEBUG_EVT_CODE) return BleEventNotAck;
    const AciEvent* aci = (const AciEvent*)ev->data;
    if(aci->ecode != ACI_GATT_ATTRIBUTE_MODIFIED_VSEVT_CODE) return BleEventNotAck;
    const aci_gatt_attribute_modified_event_rp0* m = (const void*)aci->data;
    // The value attribute follows the characteristic declaration.
    if(m->Attr_Handle != p->chr.handle + 1) return BleEventNotAck;

    // `log debug` in the Flipper CLI shows these; they settle how this stack
    // reports a long write.
    FURI_LOG_D(TAG, "write: offset %04x, %u bytes", m->Offset, m->Attr_Data_Length);
    switch(status_join_add(&p->join, m->Offset, m->Attr_Data, m->Attr_Data_Length)) {
    case StatusJoinDone:
        if(furi_message_queue_put(p->queue, &p->join.value, 0) != FuriStatusOk) p->dropped++;
        break;
    case StatusJoinBroken:
        p->dropped++;
        break;
    case StatusJoinWait:
        break;
    }
    return BleEventAckFlowEnable;
}

static FuriHalBleProfileBase* profile_start(FuriHalBleProfileParams params) {
    StatusProfile* p = malloc(sizeof(StatusProfile));
    memset(p, 0, sizeof(*p));
    p->base.config = &profile_template;
    p->queue = params;
    // Room for the declaration and value of one characteristic, with a spare.
    if(!ble_gatt_service_add(UUID_TYPE_128, &service_uuid, PRIMARY_SERVICE, 4, &p->svc_handle)) {
        free(p);
        return NULL;
    }
    p->handler = ble_event_dispatcher_register_svc_handler(on_event, p);
    ble_gatt_characteristic_init(p->svc_handle, &status_char, &p->chr);
    return &p->base;
}

static void profile_stop(FuriHalBleProfileBase* base) {
    furi_check(base && base->config == &profile_template);
    StatusProfile* p = (StatusProfile*)base;
    ble_event_dispatcher_unregister_svc_handler(p->handler);
    ble_gatt_characteristic_delete(p->svc_handle, &p->chr);
    ble_gatt_service_delete(p->svc_handle);
    free(p);
}

static void profile_gap_config(GapConfig* config, FuriHalBleProfileParams params) {
    UNUSED(params);
    *config = (GapConfig){
        .adv_service = {.UUID_Type = UUID_TYPE_128, .Service_UUID_128 = SERVICE_UUID},
        .bonding_mode = true,
        // Every other method makes the firmware send a Security Request on
        // connect, and macOS shows no dialog for a pairing the peripheral
        // starts. With None the Mac's first write is refused (the
        // characteristic needs an authenticated link), macOS starts pairing
        // itself and runs numeric comparison: both screens show the code.
        .pairing_method = GapPairingNone,
        .conn_param = {.conn_int_min = 0x06, .conn_int_max = 0x24},
    };
    // The Mac's bond names this address, so it must not change between
    // launches. Bluetooth Remote takes byte 2 + 1; this takes + 2.
    memcpy(config->mac_address, furi_hal_version_get_ble_mac(), sizeof(config->mac_address));
    config->mac_address[2] += 2;
    // The first byte is the advertising data type, as the firmware's profiles do.
    snprintf(
        config->adv_name,
        sizeof(config->adv_name),
        "%c%s",
        furi_hal_version_get_ble_local_device_name_ptr()[0],
        STATUS_LINK_NAME);
}

static const FuriHalBleProfileTemplate profile_template = {
    .start = profile_start,
    .stop = profile_stop,
    .get_gap_config = profile_gap_config,
};

FuriHalBleProfileBase* status_link_start(Bt* bt, FuriMessageQueue* queue) {
    bt_disconnect(bt);
    furi_delay_ms(200); // lets core 2 save the bond store, as Bluetooth Remote does
    bt_keys_storage_set_storage_path(bt, KEYS_PATH);
    FuriHalBleProfileBase* profile = bt_profile_start(bt, &profile_template, queue);
    // The default profile advertises only when Bluetooth is on in Settings.
    if(profile) furi_hal_bt_start_advertising();
    return profile;
}

void status_link_stop(Bt* bt) {
    bt_disconnect(bt);
    furi_delay_ms(200);
    bt_keys_storage_set_default_path(bt);
    furi_check(bt_profile_restore_default(bt));
}

void status_link_forget(Bt* bt) {
    bt_disconnect(bt);
    furi_delay_ms(200);
    furi_hal_bt_stop_advertising();
    bt_forget_bonded_devices(bt);
    furi_hal_bt_start_advertising();
}

uint32_t status_link_dropped(const FuriHalBleProfileBase* profile) {
    return ((const StatusProfile*)profile)->dropped;
}
