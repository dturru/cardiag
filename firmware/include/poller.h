#pragma once

// MODE_POLL runtime: runs the hub-supplied poll plan (pollplan.h) without
// blocking. canTask keeps receiving every frame and hands OBD replies
// (0x7E8..0x7EF and 29-bit 0x18DAF1xx) to a queue; loop() matches them, retires timeouts and sends
// the next due request -- one in flight, every transmit through the TX gate
// (cantx.h). Nothing here waits on the bus.
//
// The plan lives in NVS (namespace "pollplan"), which an app upload does not
// touch, so it survives reboot and reflash.

#include <stddef.h>
#include <stdint.h>
#include <driver/twai.h>

#include "pollplan.h"
#include "obdaddr.h"

// Load the stored plan and create the reply queue. Call once from setup(),
// before canTask can run in MODE_POLL.
void pollerBegin();

// Entering / leaving MODE_POLL. Enter restarts the schedule and says what it
// will poll -- or that there is no plan and the mode idles.
void pollerEnter();
void pollerExit();

// loop(), MODE_POLL only. Non-blocking.
void pollerTick();

// canTask, MODE_POLL only: offer a received frame. Cheap; never blocks.
void pollerNoteFrame(const twai_message_t &rx);

// POST /api/v1/pollplan. Validates, persists, applies. On POLLPLAN_OK the
// canonical hash is written to hashOut. Empty entries clears the plan.
PollPlanResult pollerSetFromJson(const char *json, size_t n,
                                 char hashOut[POLL_HASH_HEX + 1]);

// For /api/v1/session: false if no plan is stored.
bool    pollerHasPlan();
// False if NVS was unreadable (or held an invalid plan): session hash = null.
bool    pollerNvsOk();
uint8_t pollerEntries();
void    pollerHash(char out[POLL_HASH_HEX + 1]);

// Serial status line (MODE_POLL stats interval). Starts with the debug lines
// below.
void pollerPrintStats();

// Civic poll debug: TWAI status, RX counts per id in 0x7E0..0x7EF, the first
// 3 raw frames in that range, and the OBD addressing state.
void pollerPrintDebug();

// Serial key 'a' in MODE_POLL: functional <-> physical requests, in the
// current protocol (physical = first learned responder: 0x7E0+i / 0x18DAxxF1).
// Not persisted; boots functional.
void pollerToggleReqId();

// Serial key 'z' in MODE_POLL: request padding 0x00 <-> 0x55. Boots 0x00.
void pollerTogglePad();

// Serial key 'x' in MODE_POLL: force the other protocol (11 <-> 29-bit) by
// hand, overriding auto-detect until MODE_POLL is entered again. Not persisted.
void pollerToggleExt();

// True once any plan entry has been answered since the last pollerEnter().
bool pollerAnyReply();

uint32_t pollerRxDropped();

// OBD protocol auto-detect (obdaddr.h): live state, and the NVS lock.
const ObdDetect &pollerObd();
const ObdAddr   &pollerObdStored();   // replies lost to a full queue since boot
