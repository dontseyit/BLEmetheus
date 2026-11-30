#pragma once
// The BLE side of BLEmetheus: a profile with one write characteristic that
// only a Mac paired by numeric comparison can write. The contract is
// tools/blemetheus.py's.

#include "status_board.h"

#include <bt/bt_service/bt.h>
#include <furi.h>

#define STATUS_LINK_NAME "Stats" ///< 5 characters at most: the 128-bit UUID fills the rest

/// Switches the radio to this app's profile and advertises. Complete writes
/// land in `queue` (items of StatusWrite). NULL when the stack refused.
FuriHalBleProfileBase* status_link_start(Bt* bt, FuriMessageQueue* queue);

/// Restores the default profile and key store. Call before freeing `queue`,
/// even when start failed.
void status_link_stop(Bt* bt);

/// Deletes every bond in this app's key store.
void status_link_forget(Bt* bt);

/// Writes lost to a full queue or to a broken long write.
uint32_t status_link_dropped(const FuriHalBleProfileBase* profile);
