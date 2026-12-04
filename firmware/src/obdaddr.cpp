#include "obdaddr.h"

#include <string.h>

uint8_t obdRespClassify(uint32_t id, bool extd, uint8_t *addr) {
  if (!extd) {
    if (id < 0x7E8 || id > 0x7EF) return OBD_PROTO_NONE;
    if (addr) *addr = (uint8_t)(id & 0xFF);
    return OBD_PROTO_11;
  }
  if ((id & 0x1FFFFF00u) != OBD29_RESP_BASE) return OBD_PROTO_NONE;
  if (addr) *addr = (uint8_t)(id & 0xFF);
  return OBD_PROTO_29;
}

uint32_t obdFuncReqId(uint8_t proto) {
  return proto == OBD_PROTO_29 ? OBD29_FUNC_REQ : 0x7DFu;
}

uint32_t obdPhysReqId(uint8_t proto, uint8_t addr) {
  if (proto == OBD_PROTO_29) return OBD29_PHYS_BASE | ((uint32_t)addr << 8);
  return 0x700u | (uint8_t)(addr - 8);
}

uint32_t obdRespId(uint8_t proto, uint8_t addr) {
  return proto == OBD_PROTO_29 ? (OBD29_RESP_BASE | addr) : (0x700u | addr);
}

int obdAddrSlot(ObdAddr &a, uint8_t addr, bool learn) {
  if (a.proto == OBD_PROTO_11) {
    if (addr < 0xE8 || addr > 0xEF) return -1;
    if (learn) {
      bool known = false;
      for (uint8_t i = 0; i < a.n; i++) known |= a.resp[i] == addr;
      if (!known && a.n < OBD_MAX_RESPONDERS) a.resp[a.n++] = addr;
    }
    return addr - 0xE8;
  }
  if (a.proto != OBD_PROTO_29) return -1;
  for (uint8_t i = 0; i < a.n; i++)
    if (a.resp[i] == addr) return i;
  if (!learn || a.n >= OBD_MAX_RESPONDERS) return -1;
  a.resp[a.n] = addr;
  return a.n++;
}

uint8_t obdAddrOf(const ObdAddr &a, int slot) {
  if (a.proto == OBD_PROTO_29)
    return (slot >= 0 && slot < a.n) ? a.resp[slot] : 0;
  return (uint8_t)(0xE8 + slot);
}

size_t obdAddrEncode(const ObdAddr &a, uint8_t *buf, size_t cap) {
  const size_t n = 3u + a.n;
  if (a.n > OBD_MAX_RESPONDERS || cap < n) return 0;
  buf[0] = 1;
  buf[1] = a.proto;
  buf[2] = a.n;
  memcpy(buf + 3, a.resp, a.n);
  return n;
}

bool obdAddrDecode(const uint8_t *buf, size_t n, ObdAddr *out) {
  if (n < 3 || buf[0] != 1) return false;
  if (buf[1] != OBD_PROTO_11 && buf[1] != OBD_PROTO_29) return false;
  if (buf[2] > OBD_MAX_RESPONDERS || n != 3u + buf[2]) return false;
  ObdAddr a = {};
  a.proto = buf[1];
  a.n = buf[2];
  memcpy(a.resp, buf + 3, a.n);
  for (uint8_t i = 0; i < a.n; i++) {
    if (a.proto == OBD_PROTO_11 && (a.resp[i] < 0xE8 || a.resp[i] > 0xEF)) return false;
    for (uint8_t j = 0; j < i; j++)
      if (a.resp[j] == a.resp[i]) return false;
  }
  *out = a;
  return true;
}

const char *obdProtoName(uint8_t proto) {
  return proto == OBD_PROTO_11 ? "11bit" : proto == OBD_PROTO_29 ? "29bit" : "none";
}

// --- detector ----------------------------------------------------------------

static uint8_t other(uint8_t p) {
  return p == OBD_PROTO_29 ? OBD_PROTO_11 : OBD_PROTO_29;
}

void obdDetectInit(ObdDetect &d, const ObdAddr *stored) {
  memset(&d, 0, sizeof(d));
  if (stored && (stored->proto == OBD_PROTO_11 || stored->proto == OBD_PROTO_29)) {
    d.a = *stored;
    d.locked = true;
    d.fromNvs = true;
  } else {
    d.a.proto = OBD_PROTO_11;
  }
}

ObdDetEv obdDetectTimeout(ObdDetect &d, uint8_t tries) {
  if (d.manual || d.anyReply) return OBD_DET_NONE;  // it answered once: a miss
                                                    // is the car, not the protocol
  if (++d.misses < tries) return OBD_DET_NONE;
  // Unlocked, or a stored lock that has not been answered this session.
  d.a.proto = other(d.a.proto);
  d.a.n = 0;
  d.locked = false;
  d.fromNvs = false;
  d.misses = 0;
  d.switches++;
  return OBD_DET_SWITCHED;
}

bool obdDetectAccepts(ObdDetect &d, uint8_t fp) {
  if (fp == OBD_PROTO_NONE) return false;
  if (!d.locked || fp == d.a.proto) return true;
  d.bothSeen = true;
  return false;
}

ObdDetEv obdDetectOnReply(ObdDetect &d, uint8_t fp, uint8_t addr) {
  if (fp == OBD_PROTO_NONE) return OBD_DET_NONE;
  if (d.locked && fp != d.a.proto) { d.bothSeen = true; return OBD_DET_OTHER; }
  d.misses = 0;
  d.anyReply = true;
  if (!d.locked) {
    // fp may be the protocol we just switched AWAY from (a late reply): the
    // first protocol to answer wins either way.
    d.a.proto = fp;
    d.a.n = 0;
    d.locked = true;
    obdAddrSlot(d.a, addr, true);
    return OBD_DET_LOCKED;
  }
  const uint8_t before = d.a.n;
  if (obdAddrSlot(d.a, addr, true) < 0) return OBD_DET_DROPPED;
  return d.a.n != before ? OBD_DET_LEARNED : OBD_DET_NONE;
}

void obdDetectForce(ObdDetect &d, uint8_t proto) {
  if (d.a.proto != proto) d.a.n = 0;
  d.a.proto = proto;
  d.locked = true;
  d.manual = true;
  d.fromNvs = false;
  d.misses = 0;
}
