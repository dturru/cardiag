// obdaddr.h: reply classification, request ids, protocol auto-detect and its
// NVS blob, plus the scheduler matching real 29-bit replies.

#include <stdio.h>
#include <string.h>
#include <unity.h>

#include "obdaddr.h"
#include "pollplan.h"

void setUp(void) {}
void tearDown(void) {}

// ⭐ HARDWARE-CAPTURED 2026-12-03, 2012 Civic, engine idling (poller debug
// "hi" lines, 'x' 29-bit functional 0x18DB33F1). Do NOT hand-edit.
static const char *const kCivic29[] = {
    "x18DAF10E [8] 04 41 0C 0B 54 55 55 55",   // RPM 0x0B54/4 = 725
    "x18DAF10E [8] 03 41 0D 00 55 55 55 55",   // speed 0 km/h
    "x18DAF10E [8] 04 41 10 00 BE 55 55 55",   // MAF
    "x18DAF10E [8] 03 41 11 24 55 55 55 55",   // TPS 14%
    "x18DAF10E [8] 03 41 0F 6F 55 55 55 55",   // IAT
};

struct Cap { uint32_t id; bool extd; uint8_t dlc; uint8_t d[8]; };

static Cap parseCap(const char *line) {
  Cap c = {};
  unsigned id = 0, dlc = 0, b[8] = {};
  const int n = sscanf(line, "x%x [%u] %x %x %x %x %x %x %x %x", &id, &dlc,
                       &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &b[6], &b[7]);
  TEST_ASSERT_EQUAL_MESSAGE(10, n, line);
  c.id = id;
  c.extd = line[0] == 'x';
  c.dlc = (uint8_t)dlc;
  for (int i = 0; i < 8; i++) c.d[i] = (uint8_t)b[i];
  return c;
}

void test_classify(void) {
  uint8_t a = 0;
  TEST_ASSERT_EQUAL(OBD_PROTO_11, obdRespClassify(0x7E8, false, &a));
  TEST_ASSERT_EQUAL_HEX8(0xE8, a);
  TEST_ASSERT_EQUAL(OBD_PROTO_11, obdRespClassify(0x7EF, false, &a));
  TEST_ASSERT_EQUAL(OBD_PROTO_NONE, obdRespClassify(0x7E0, false, &a));   // a request
  TEST_ASSERT_EQUAL(OBD_PROTO_NONE, obdRespClassify(0x7E8, true, &a));    // 29-bit 0x7E8
  TEST_ASSERT_EQUAL(OBD_PROTO_29, obdRespClassify(0x18DAF10E, true, &a));
  TEST_ASSERT_EQUAL_HEX8(0x0E, a);
  TEST_ASSERT_EQUAL(OBD_PROTO_NONE, obdRespClassify(0x18DAF10E, false, &a));
  TEST_ASSERT_EQUAL(OBD_PROTO_NONE, obdRespClassify(0x18DB33F1, true, &a)); // functional req
  TEST_ASSERT_EQUAL(OBD_PROTO_NONE, obdRespClassify(0x18DA0EF1, true, &a)); // physical req
}

void test_request_ids(void) {
  TEST_ASSERT_EQUAL_HEX32(0x7DF, obdFuncReqId(OBD_PROTO_11));
  TEST_ASSERT_EQUAL_HEX32(0x18DB33F1, obdFuncReqId(OBD_PROTO_29));
  TEST_ASSERT_EQUAL_HEX32(0x7E0, obdPhysReqId(OBD_PROTO_11, 0xE8));
  TEST_ASSERT_EQUAL_HEX32(0x7E7, obdPhysReqId(OBD_PROTO_11, 0xEF));
  // Civic ECM: the LEARNED address 0x0E, not ISO's 0x10.
  TEST_ASSERT_EQUAL_HEX32(0x18DA0EF1, obdPhysReqId(OBD_PROTO_29, 0x0E));
  TEST_ASSERT_EQUAL_HEX32(0x18DAF10E, obdRespId(OBD_PROTO_29, 0x0E));
  TEST_ASSERT_TRUE(obdReqExtd(OBD_PROTO_29));
  TEST_ASSERT_FALSE(obdReqExtd(OBD_PROTO_11));
}

void test_slots(void) {
  ObdAddr a = {};
  a.proto = OBD_PROTO_11;
  TEST_ASSERT_EQUAL(1, obdAddrSlot(a, 0xE9, true));          // fixed: id - 0x7E8
  TEST_ASSERT_EQUAL(0, obdAddrSlot(a, 0xE8, true));
  TEST_ASSERT_EQUAL_UINT8(2, a.n);
  TEST_ASSERT_EQUAL_HEX8(0xE9, obdAddrOf(a, 1));
  ObdAddr b = {};
  b.proto = OBD_PROTO_29;
  TEST_ASSERT_EQUAL(-1, obdAddrSlot(b, 0x0E, false));
  TEST_ASSERT_EQUAL(0, obdAddrSlot(b, 0x0E, true));          // first heard = slot 0
  TEST_ASSERT_EQUAL(1, obdAddrSlot(b, 0x10, true));
  TEST_ASSERT_EQUAL(0, obdAddrSlot(b, 0x0E, true));
  TEST_ASSERT_EQUAL_HEX8(0x10, obdAddrOf(b, 1));
  for (uint8_t x = 0x20; b.n < OBD_MAX_RESPONDERS; x++) obdAddrSlot(b, x, true);
  TEST_ASSERT_EQUAL(-1, obdAddrSlot(b, 0x77, true));         // full
}

// --- scheduler against the captured Civic replies ---------------------------

void test_civic_29bit_single_frames_matched(void) {
  PollPlan p;
  const char *j = "{\"version\":1,\"entries\":["
      "{\"mode\":1,\"pid\":12,\"period_ms\":200},{\"mode\":1,\"pid\":13,\"period_ms\":200},"
      "{\"mode\":1,\"pid\":16,\"period_ms\":200},{\"mode\":1,\"pid\":17,\"period_ms\":200},"
      "{\"mode\":1,\"pid\":15,\"period_ms\":200}]}";
  TEST_ASSERT_EQUAL(POLLPLAN_OK, pollPlanParse(j, strlen(j), &p).status);
  PollSched s;
  pollSchedInit(s, p, 0);
  ObdDetect d;
  obdDetectInit(d, nullptr);
  for (int k = 0; k < OBD_DETECT_TRIES; k++)        // 11-bit: ACKed, ignored
    obdDetectTimeout(d, OBD_DETECT_TRIES);
  TEST_ASSERT_EQUAL(OBD_PROTO_29, d.a.proto);
  TEST_ASSERT_FALSE(d.locked);
  const uint8_t wantLen[5] = {2, 1, 2, 1, 1};
  const uint8_t wantB0[5]  = {0x0B, 0x00, 0x00, 0x24, 0x6F};
  uint32_t now = 0;
  for (int k = 0; k < 5; k++) {
    const Cap c = parseCap(kCivic29[k]);
    uint8_t a = 0;
    const uint8_t fp = obdRespClassify(c.id, c.extd, &a);
    TEST_ASSERT_EQUAL(OBD_PROTO_29, fp);
    TEST_ASSERT_TRUE(obdDetectAccepts(d, fp));
    // Send whichever entry asks for this pid.
    int i = -1;
    for (int e = 0; e < p.n; e++) if (p.e[e].pid == c.d[2]) i = e;
    TEST_ASSERT_TRUE(i >= 0);
    pollSchedSent(s, i, now);
    uint8_t pl[8], len = 0;
    TEST_ASSERT_EQUAL(POLL_RX_OK, pollSchedOnFrame(s, c.d, c.dlc, now + 15, pl, &len));
    TEST_ASSERT_EQUAL_UINT8(wantLen[k], len);
    TEST_ASSERT_EQUAL_HEX8(wantB0[k], pl[0]);
    TEST_ASSERT_EQUAL_UINT32(1, s.st[i].replies);
    const ObdDetEv ev = obdDetectOnReply(d, fp, a);
    TEST_ASSERT_EQUAL(k == 0 ? OBD_DET_LOCKED : OBD_DET_NONE, ev);
    now += 50;
  }
  TEST_ASSERT_TRUE(d.locked);
  TEST_ASSERT_EQUAL(OBD_PROTO_29, d.a.proto);
  TEST_ASSERT_EQUAL_UINT8(1, d.a.n);
  TEST_ASSERT_EQUAL_HEX8(0x0E, d.a.resp[0]);
  TEST_ASSERT_EQUAL_HEX32(0x18DA0EF1, obdPhysReqId(d.a.proto, d.a.resp[0]));
}

// --- detector -----------------------------------------------------------------

void test_detect_falls_back_11_to_29(void) {
  ObdDetect d;
  obdDetectInit(d, nullptr);
  TEST_ASSERT_FALSE(d.locked);
  TEST_ASSERT_EQUAL(OBD_PROTO_11, d.a.proto);              // 11-bit first
  for (int k = 0; k < OBD_DETECT_TRIES - 1; k++)
    TEST_ASSERT_EQUAL(OBD_DET_NONE, obdDetectTimeout(d, OBD_DETECT_TRIES));
  TEST_ASSERT_EQUAL(OBD_DET_SWITCHED, obdDetectTimeout(d, OBD_DETECT_TRIES));
  TEST_ASSERT_EQUAL(OBD_PROTO_29, d.a.proto);
  TEST_ASSERT_EQUAL_HEX32(0x18DB33F1, obdFuncReqId(d.a.proto));
  TEST_ASSERT_EQUAL(OBD_DET_LOCKED, obdDetectOnReply(d, OBD_PROTO_29, 0x0E));
  TEST_ASSERT_TRUE(d.locked);
  TEST_ASSERT_EQUAL(OBD_PROTO_29, d.a.proto);
  // Once answered, a miss is the car, not the protocol: no switching.
  for (int k = 0; k < 10; k++)
    TEST_ASSERT_EQUAL(OBD_DET_NONE, obdDetectTimeout(d, OBD_DETECT_TRIES));
  TEST_ASSERT_EQUAL(OBD_PROTO_29, d.a.proto);
}

void test_detect_cycles_while_silent(void) {
  ObdDetect d;
  obdDetectInit(d, nullptr);
  for (int k = 0; k < OBD_DETECT_TRIES * 2; k++) obdDetectTimeout(d, OBD_DETECT_TRIES);
  TEST_ASSERT_EQUAL(OBD_PROTO_11, d.a.proto);              // 11 -> 29 -> 11
  TEST_ASSERT_EQUAL_UINT8(2, d.switches);
  TEST_ASSERT_FALSE(d.locked);
}

void test_detect_11bit_path_unchanged(void) {
  ObdDetect d;
  obdDetectInit(d, nullptr);
  TEST_ASSERT_EQUAL_HEX32(0x7DF, obdFuncReqId(d.a.proto));
  TEST_ASSERT_EQUAL(OBD_DET_LOCKED, obdDetectOnReply(d, OBD_PROTO_11, 0xE8));
  TEST_ASSERT_EQUAL(OBD_DET_LEARNED, obdDetectOnReply(d, OBD_PROTO_11, 0xE9));
  TEST_ASSERT_EQUAL(OBD_DET_NONE, obdDetectOnReply(d, OBD_PROTO_11, 0xE8));
  TEST_ASSERT_EQUAL_UINT8(2, d.a.n);
  TEST_ASSERT_EQUAL_HEX32(0x7E0, obdPhysReqId(d.a.proto, d.a.resp[0]));
}

void test_both_answer_first_wins(void) {
  ObdDetect d;
  obdDetectInit(d, nullptr);
  // Unlocked: either protocol may be offered; the first match locks.
  TEST_ASSERT_TRUE(obdDetectAccepts(d, OBD_PROTO_29));
  TEST_ASSERT_EQUAL(OBD_DET_LOCKED, obdDetectOnReply(d, OBD_PROTO_29, 0x0E));
  TEST_ASSERT_FALSE(d.bothSeen);
  TEST_ASSERT_FALSE(obdDetectAccepts(d, OBD_PROTO_11));    // the loser is dropped
  TEST_ASSERT_TRUE(d.bothSeen);                            // and reported
  TEST_ASSERT_EQUAL(OBD_PROTO_29, d.a.proto);
  TEST_ASSERT_EQUAL(OBD_DET_OTHER, obdDetectOnReply(d, OBD_PROTO_11, 0xE8));
  TEST_ASSERT_FALSE(obdDetectAccepts(d, OBD_PROTO_NONE));
}

void test_stored_lock_redetects_when_silent(void) {
  // Stored from the Civic; logger moved to an 11-bit car.
  ObdAddr st = {};
  st.proto = OBD_PROTO_29;
  st.n = 1;
  st.resp[0] = 0x0E;
  ObdDetect d;
  obdDetectInit(d, &st);
  TEST_ASSERT_TRUE(d.locked);
  TEST_ASSERT_TRUE(d.fromNvs);
  TEST_ASSERT_EQUAL(OBD_PROTO_29, d.a.proto);
  for (int k = 0; k < OBD_DETECT_TRIES - 1; k++) obdDetectTimeout(d, OBD_DETECT_TRIES);
  TEST_ASSERT_EQUAL(OBD_DET_SWITCHED, obdDetectTimeout(d, OBD_DETECT_TRIES));
  TEST_ASSERT_FALSE(d.locked);
  TEST_ASSERT_FALSE(d.fromNvs);
  TEST_ASSERT_EQUAL(OBD_PROTO_11, d.a.proto);
  TEST_ASSERT_EQUAL_UINT8(0, d.a.n);
  TEST_ASSERT_EQUAL(OBD_DET_LOCKED, obdDetectOnReply(d, OBD_PROTO_11, 0xE8));
}

void test_stored_lock_kept_when_answered(void) {
  ObdAddr st = {};
  st.proto = OBD_PROTO_29;
  st.n = 1;
  st.resp[0] = 0x0E;
  ObdDetect d;
  obdDetectInit(d, &st);
  TEST_ASSERT_EQUAL(OBD_DET_NONE, obdDetectOnReply(d, OBD_PROTO_29, 0x0E));
  for (int k = 0; k < 10; k++) obdDetectTimeout(d, OBD_DETECT_TRIES);
  TEST_ASSERT_TRUE(d.locked);
  TEST_ASSERT_EQUAL(OBD_PROTO_29, d.a.proto);
}

void test_manual_force_never_switches(void) {
  ObdDetect d;
  obdDetectInit(d, nullptr);
  obdDetectForce(d, OBD_PROTO_29);
  for (int k = 0; k < 10; k++)
    TEST_ASSERT_EQUAL(OBD_DET_NONE, obdDetectTimeout(d, OBD_DETECT_TRIES));
  TEST_ASSERT_EQUAL(OBD_PROTO_29, d.a.proto);
  TEST_ASSERT_TRUE(d.manual);
}

void test_nvs_blob_round_trip_and_rejects(void) {
  ObdAddr a = {};
  a.proto = OBD_PROTO_29;
  a.n = 2;
  a.resp[0] = 0x0E;
  a.resp[1] = 0x1A;
  uint8_t b[OBDADDR_BLOB_MAX];
  const size_t n = obdAddrEncode(a, b, sizeof(b));
  TEST_ASSERT_EQUAL(5, n);
  ObdAddr q;
  TEST_ASSERT_TRUE(obdAddrDecode(b, n, &q));
  TEST_ASSERT_EQUAL(OBD_PROTO_29, q.proto);
  TEST_ASSERT_EQUAL_UINT8(2, q.n);
  TEST_ASSERT_EQUAL_HEX8(0x1A, q.resp[1]);
  TEST_ASSERT_FALSE(obdAddrDecode(b, n - 1, &q));          // length
  b[1] = 3;
  TEST_ASSERT_FALSE(obdAddrDecode(b, n, &q));              // protocol
  b[1] = OBD_PROTO_11;
  TEST_ASSERT_FALSE(obdAddrDecode(b, n, &q));              // 0x0E is not 0xE8..EF
  b[1] = OBD_PROTO_29;
  b[4] = 0x0E;
  TEST_ASSERT_FALSE(obdAddrDecode(b, n, &q));              // duplicate
  b[0] = 2;
  TEST_ASSERT_FALSE(obdAddrDecode(b, n, &q));              // version
}

int main(int, char **) {
  UNITY_BEGIN();
  RUN_TEST(test_classify);
  RUN_TEST(test_request_ids);
  RUN_TEST(test_slots);
  RUN_TEST(test_civic_29bit_single_frames_matched);
  RUN_TEST(test_detect_falls_back_11_to_29);
  RUN_TEST(test_detect_cycles_while_silent);
  RUN_TEST(test_detect_11bit_path_unchanged);
  RUN_TEST(test_both_answer_first_wins);
  RUN_TEST(test_stored_lock_redetects_when_silent);
  RUN_TEST(test_stored_lock_kept_when_answered);
  RUN_TEST(test_manual_force_never_switches);
  RUN_TEST(test_nvs_blob_round_trip_and_rejects);
  return UNITY_END();
}
