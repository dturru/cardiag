#pragma once

// ---------------------------------------------------------------------------
// OBD ADDRESSING + PROTOCOL AUTO-DETECT (ISO 15765-4).
//
//   protocol   functional req   reply ids          physical req (+FC)
//   11-bit     0x7DF            0x7E8..0x7EF       0x7E0..0x7E7
//   29-bit     0x18DB33F1       0x18DAF1xx         0x18DAxxF1
//
// WHY. The 2012 Civic's ECM answers OBD on 29-bit ids ONLY (0x18DAF10E); it
// ACKs 0x7DF / 0x7E0 and never replies. The F30's addressing is UNVERIFIED.
// So nothing may assume either protocol: MODE_POLL starts on 11-bit, switches
// to 29-bit after OBD_DETECT_TRIES timeouts with no reply, and keeps cycling
// until one answers. The first matched reply LOCKS the protocol -- whichever
// format it came in. A reply in the other format after that is logged
// (bothSeen) and dropped.
//
// A responder ADDRESS is one byte, uniform across protocols:
//   11-bit  low byte of the reply id (0xE8..0xEF): reply 0x700|a, phys 0x700|(a-8)
//   29-bit  source address xx of 0x18DAF1xx:       reply 0x18DAF100|a,
//                                                   phys 0x18DA00F1|a<<8
//
// The locked protocol + responders persist (poller.cpp, NVS). A stored lock is
// trusted until the plan gets OBD_DETECT_TRIES timeouts with no reply at all
// since MODE_POLL was entered; then detection restarts on the OTHER protocol
// (the logger was moved to a different car).
//
// Pure: stdint + string.h. test/test_obdaddr drives it.
// ---------------------------------------------------------------------------

#include <stddef.h>
#include <stdint.h>

#define OBD_PROTO_NONE 0
#define OBD_PROTO_11   1
#define OBD_PROTO_29   2

#define OBD29_FUNC_REQ   0x18DB33F1u
#define OBD29_RESP_BASE  0x18DAF100u
#define OBD29_PHYS_BASE  0x18DA00F1u

#define OBD_MAX_RESPONDERS 8
#define OBD_DETECT_TRIES   3

struct ObdAddr {
  uint8_t proto;                       // OBD_PROTO_*
  uint8_t n;                           // responders learned
  uint8_t resp[OBD_MAX_RESPONDERS];    // addresses, in the order first heard
};

// Is this received frame an OBD reply? Returns its protocol (OBD_PROTO_NONE if
// not a reply) and the responder address.
uint8_t obdRespClassify(uint32_t id, bool extd, uint8_t *addr);

// Request ids. obdReqExtd: true for the 29-bit protocol.
uint32_t obdFuncReqId(uint8_t proto);
uint32_t obdPhysReqId(uint8_t proto, uint8_t addr);
inline bool obdReqExtd(uint8_t proto) { return proto == OBD_PROTO_29; }
uint32_t obdRespId(uint8_t proto, uint8_t addr);

// Responder slot (0..OBD_MAX_RESPONDERS-1) for `addr`, or -1.
//   11-bit: fixed, addr - 0xE8 (slot 0 = 0x7E8, the engine by ISO 15765-4).
//   29-bit: index in a.resp; learn = true appends a new address (-1 if full).
//           Slot 0 is the FIRST responder heard -- 29-bit has no fixed ECM
//           address (ISO says 0x10; the Civic ECM is 0x0E).
int obdAddrSlot(ObdAddr &a, uint8_t addr, bool learn);
// Address of `slot` (inverse of obdAddrSlot).
uint8_t obdAddrOf(const ObdAddr &a, int slot);

// NVS blob: u8 version=1 | u8 proto | u8 n | n x u8 addr. Decode validates.
#define OBDADDR_BLOB_MAX (3 + OBD_MAX_RESPONDERS)
size_t obdAddrEncode(const ObdAddr &a, uint8_t *buf, size_t cap);
bool   obdAddrDecode(const uint8_t *buf, size_t n, ObdAddr *out);

const char *obdProtoName(uint8_t proto);   // "11bit" / "29bit" / "none"

// --- detector ----------------------------------------------------------------
enum ObdDetEv : uint8_t {
  OBD_DET_NONE = 0,
  OBD_DET_LOCKED,      // first reply: protocol locked (persist a)
  OBD_DET_LEARNED,     // locked, a new responder joined (persist a)
  OBD_DET_SWITCHED,    // no reply in N tries: now trying the other protocol
  OBD_DET_OTHER,       // locked, a reply came in the other protocol: dropped
  OBD_DET_DROPPED,     // locked, responder table full: dropped
};

struct ObdDetect {
  ObdAddr a;           // a.proto = protocol being transmitted
  bool    locked;
  bool    fromNvs;     // the lock came from NVS, not from this session
  bool    manual;      // forced by the 'x' debug key: no auto switching
  bool    anyReply;    // a reply matched since init
  bool    bothSeen;    // both protocols answered
  uint8_t misses;      // consecutive timeouts on the current protocol
  uint8_t switches;    // protocol switches since init
};

// stored: the NVS lock, or nullptr / proto NONE to detect from 11-bit.
void obdDetectInit(ObdDetect &d, const ObdAddr *stored);
// A plan request timed out. OBD_DET_SWITCHED when the protocol changed.
ObdDetEv obdDetectTimeout(ObdDetect &d, uint8_t tries);
// A reply MATCHED by the scheduler (protocol fp, responder addr).
ObdDetEv obdDetectOnReply(ObdDetect &d, uint8_t fp, uint8_t addr);
// Should a classified reply frame be offered to the scheduler at all?
// Unlocked: either protocol (the first to answer wins). Locked: only its own.
bool obdDetectAccepts(ObdDetect &d, uint8_t fp);
// 'x' key: lock to `proto` by hand. Not persisted; pollerEnter() undoes it.
void obdDetectForce(ObdDetect &d, uint8_t proto);
