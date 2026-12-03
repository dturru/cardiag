#include <Arduino.h>
#include <WebServer.h>
#include <esp_heap_caps.h>
#include <stdarg.h>

#include "hubapi.h"
#include "hubproto.h"
#include "looptime.h"
#include "candrops.h"
#include "hublink.h"
#include "hubstream.h"
#include "filestore.h"
#include "session.h"
#include "rtc.h"
#include "sniffer.h"
#include "config.h"
#include "creds.h"
#include "hubresolve.h"
#include "heapdiag.h"
#include "poller.h"
#include "coredump.h"
#include "logq.h"
#include "power.h"
#include "cantx.h"
#include "canrecov.h"
#include "stackguard.h"

// The token lives in NVS (creds.h); the compare is constant-time
// (credTokenEqual) and fails closed when no token is provisioned.
static bool tokenOk(WebServer &srv) {
  if (!srv.hasHeader("X-Hub-Token")) return false;
  const String got = srv.header("X-Hub-Token");
  return credsTokenOk(got.c_str(), got.length());
}

bool hubapiTokenOk(WebServer &srv) { return tokenOk(srv); }

static void denied(WebServer &srv) {
  srv.send(401, "application/json", "{\"error\":\"bad or missing X-Hub-Token\"}");
}

// snprintf returns the length it WOULD have written, so chaining it by adding
// the return value walks the cursor past the buffer as soon as one field does
// not fit -- and the next call then gets a negative size, which converts to a
// huge size_t. This clamps instead: the JSON truncates, which a parser rejects
// loudly, rather than the stack being overwritten quietly.
static int jsonAppend(char *buf, size_t cap, int n, const char *fmt, ...) {
  if (n < 0 || (size_t)n >= cap) return (int)cap;
  va_list ap;
  va_start(ap, fmt);
  const int w = vsnprintf(buf + n, cap - (size_t)n, fmt, ap);
  va_end(ap);
  if (w < 0) return (int)cap;
  n += w;
  return ((size_t)n >= cap) ? (int)cap : n;
}

// GET /api/v1/session
static void handleSession(WebServer &srv) {
  // The hub polls this every 30 s: proof it can reach us (hubresolve.h).
  {
    const IPAddress r = srv.client().remoteIP();
    hubResolveNoteRequest((uint32_t)r[0] << 24 | (uint32_t)r[1] << 16 |
                          (uint32_t)r[2] << 8 | r[3]);
  }
  const uint16_t ids = snifferIdCount();
  const uint32_t rate = sessionSnapshotBytesPerSec(ids);
  const uint32_t secs = sessionSnapshotSeconds(ids);

  // 2048 was already the working size; the per-tier eviction counters added
  // ~130 bytes of storage block, which is close enough to the edge to be worth
  // the headroom. This runs on the Arduino loop task (8 kB stack), not the CAN
  // task, so the extra half-kB is not the constraint. jsonAppend() truncates
  // rather than overflowing if this is ever wrong, and a truncated body fails
  // the hub's parse loudly instead of corrupting the stack.
  //
  // 2560 -> 3072 (2026-09-25): safe mode and the boot-scan block add ~300
  // bytes, which took the worst case to ~2.1 kB of 2.5. Same reasoning as
  // above: another half-kB on an 8 kB loop stack is not the constraint.
  //
  // 3072 -> 3584 (2026-09-25): loop.interval, fs_tick and can_drops add ~380
  // bytes, which would leave the worst case within ~300 B of the edge. Same
  // reasoning again: half a kB more on the loop task's stack is not the
  // constraint, and jsonAppend() truncates rather than overflowing.
  //
  // 3584 -> 4096 (2026-10-05): pollplan (~80 B) and hub_addr.mdns (~230 B)
  // together would eat the remaining headroom.
  //
  // STATIC since 2026-10-06 (bench 4): the reasoning above was wrong. This
  // frame (~4 kB) plus pollPlanHash's (1.6 kB, called below) plus newlib's
  // printf DID overflow the 8 kB loop stack, silently into the heap on normal
  // builds and as a stack-canary panic on the heap-debug build, on every
  // session GET once this buffer grew. Every WebServer handler runs on the
  // loop task, one request at a time, so one static buffer is safe.
  // 4096 -> 5120 now that size no longer costs stack: heapdiag (~330 B) and
  // can_bus + loop_stack (~200 B) on top of the mDNS block.
  static char buf[5120];
  int n = jsonAppend(buf, sizeof(buf), 0,
      "{\"proto\":%d,"
      "\"device_id\":%lu,"
      "\"boot_id\":%lu,"
      "\"uptime_ms\":%lu,"
      "\"link\":\"%s\","
      // Serial lines other tasks queued that did not fit (logq.h), since
      // boot. Non-zero = the serial log is missing lines.
      "\"log_dropped\":%lu,",
      HUB_PROTO_VERSION,
      (unsigned long)sessionDeviceId(),
      (unsigned long)sessionBootId(),
      (unsigned long)millis(),
      hublinkStateName(),
      (unsigned long)logqDropped());

  // Where live UDP goes and how it was found (hubaddr.h): source is mdns |
  // mdns-cache | nvs | gateway | none. `mdns` is the discovery itself,
  // including what the component cost when it started.
  {
    const HubMdnsStats *m = hubResolveStats();
    const uint32_t c = m->lastAnswerIp;
    char cache[24] = "null";
    if (c)
      snprintf(cache, sizeof(cache), "\"%u.%u.%u.%u\"", (unsigned)(c >> 24),
               (unsigned)(c >> 16 & 0xFF), (unsigned)(c >> 8 & 0xFF), (unsigned)(c & 0xFF));
    // How the hub can find US (hubresolve.h): <logger_name>.local and a
    // _cardiag._tcp service whose TXT carries device_id.
    n = jsonAppend(buf, sizeof(buf), n,
        "\"mdns_self\":{\"host\":\"%s\",\"service\":\"%s.%s\",\"port\":%u,"
        "\"advertised\":%s},",
        hubResolveSelfName()[0] ? hubResolveSelfName() : "",
        LOGGER_MDNS_SERVICE, LOGGER_MDNS_PROTO, (unsigned)WEB_HTTP_PORT,
        m->advertised ? "true" : "false");
    n = jsonAppend(buf, sizeof(buf), n,
        "\"hub_addr\":{\"ip\":\"%s\",\"source\":\"%s\",\"name\":\"%s\","
        "\"mdns\":{\"init\":%s,\"queries\":%lu,\"answers\":%lu,\"failures\":%lu,"
        "\"last_query_ms\":%lu,\"cached\":%s,\"heap_cost\":%ld,"
        "\"largest_before\":%lu,\"largest_after\":%lu}},",
        hublinkHubIp().toString().c_str(),
        hubAddrSourceName(hubResolveSource()), hubResolveName(),
        m->initOk ? "true" : "false", (unsigned long)m->queries,
        (unsigned long)m->answers, (unsigned long)m->failures,
        (unsigned long)m->lastQueryMs, cache,
        (long)m->heapBefore - (long)m->heapAfter,
        (unsigned long)m->largestBefore, (unsigned long)m->largestAfter);

    // heapdiag.h: what this build does with mDNS, the mdns task's stack
    // headroom, and (heapdebug envs) the integrity checks. The heap numbers
    // further down are this sample's, `sample_age_ms` old.
    const HeapSample *hs = heapdiagSample();
    const HeapCheckState *hc = heapdiagCheck();
    char prev[160] = "null";
    if (hc->prevValid)
      snprintf(prev, sizeof(prev),
               "{\"boot_id\":%lu,\"fail_ms\":%lu,\"last_ok_ms\":%lu,\"mdns\":\"%s\"}",
               (unsigned long)hc->prevBootId, (unsigned long)hc->prevFailMs,
               (unsigned long)hc->prevLastOkMs, hc->prevMdns);
    n = jsonAppend(buf, sizeof(buf), n,
        "\"heapdiag\":{\"mdns_build\":{\"resolve\":%s,\"advertise\":%s},"
        "\"mdns_parked\":%lu,\"mdns_reaped\":%lu,"
        "\"sample_age_ms\":%lu,\"mdns_stack_free\":%ld,\"mdns_stack_free_min\":%ld,"
        "\"check\":{\"enabled\":%s,\"checks\":%lu,\"failures\":%lu,"
        "\"last_ok_ms\":%lu,\"first_fail_ms\":%lu,\"max_check_us\":%lu,"
        "\"first_fail_mdns\":\"%s\"},\"prev_boot_fail\":%s},",
        CARDIAG_MDNS_RESOLVE ? "true" : "false",
        CARDIAG_MDNS_ADVERTISE ? "true" : "false",
        (unsigned long)m->parked, (unsigned long)m->reaped,
        (unsigned long)(millis() - hs->atMs),
        (long)hs->mdnsStackFree, (long)hs->mdnsStackFreeMin,
        hc->enabled ? "true" : "false", (unsigned long)hc->checks,
        (unsigned long)hc->failures, (unsigned long)hc->lastOkMs,
        (unsigned long)hc->firstFailMs, (unsigned long)hc->maxCheckUs,
        hc->firstFailMdns, prev);
  }

  // Why this boot happened and what the power policy sees now. `ignition` is
  // null under bus-quiet, which has no ignition input.
  if (powerPolicy() == POWER_IGNITION) {
    n = jsonAppend(buf, sizeof(buf), n,
        "\"power\":{\"policy\":\"%s\",\"wake_source\":\"%s\","
        "\"ignition\":%s,\"tx_blocked\":%lu},",
        powerPolicyName(powerPolicy()), wakeSourceName(powerWakeSource()),
        powerIgnitionOn() ? "true" : "false", (unsigned long)canTxBlocked());
  } else {
    n = jsonAppend(buf, sizeof(buf), n,
        "\"power\":{\"policy\":\"%s\",\"wake_source\":\"%s\","
        "\"ignition\":null,\"tx_blocked\":0},",
        powerPolicyName(powerPolicy()), wakeSourceName(powerWakeSource()));
  }

  if (sessionAnchorValid()) {
    n = jsonAppend(buf, sizeof(buf), n,
        "\"anchor\":{\"epoch_ms\":%llu,\"uptime_ms\":%lu,\"source\":\"%s\"},",
        (unsigned long long)sessionAnchorEpochMs(),
        (unsigned long)sessionAnchorUptimeMs(),
        sessionTimeSourceName());
  } else {
    // Protocol 3.4: no anchor means null. Never a guessed timestamp.
    n = jsonAppend(buf, sizeof(buf), n, "\"anchor\":null,");
  }

  // The hub-supplied poll plan (protocol §2, POST /api/v1/pollplan). No plan
  // reports the EMPTY plan's hash, the same one POST returns for a clear, so
  // the two always agree; null only when NVS could not be read.
  if (pollerHasPlan() || pollerNvsOk()) {
    char h[POLL_HASH_HEX + 1];
    pollerHash(h);
    n = jsonAppend(buf, sizeof(buf), n,
        "\"pollplan\":{\"hash\":\"%s\",\"entries\":%u,\"source\":\"%s\"},",
        h, (unsigned)pollerEntries(), pollerHasPlan() ? "nvs" : "none");
  } else {
    n = jsonAppend(buf, sizeof(buf), n,
        "\"pollplan\":{\"hash\":null,\"entries\":0,\"source\":\"none\"},");
  }

  // OBD addressing (obdaddr.h). protocol = what MODE_POLL transmits now;
  // state detecting|locked|manual; source nvs|detected|manual; responders =
  // full reply ids, slot order (a bookend's ecu byte indexes this list in
  // 29-bit mode). stored = the NVS lock, null if none. ~200 B worst case.
  {
    const ObdDetect &d = pollerObd();
    const ObdAddr &st = pollerObdStored();
    n = jsonAppend(buf, sizeof(buf), n,
        "\"obd\":{\"protocol\":\"%s\",\"state\":\"%s\",\"source\":\"%s\","
        "\"both_answered\":%s,\"switches\":%u,\"responders\":[",
        obdProtoName(d.a.proto),
        d.manual ? "manual" : d.locked ? "locked" : "detecting",
        d.manual ? "manual" : d.fromNvs ? "nvs" : "detected",
        d.bothSeen ? "true" : "false", (unsigned)d.switches);
    for (uint8_t i = 0; i < d.a.n; i++)
      n = jsonAppend(buf, sizeof(buf), n, "%s\"%lX\"", i ? "," : "",
                     (unsigned long)obdRespId(d.a.proto, d.a.resp[i]));
    n = jsonAppend(buf, sizeof(buf), n, "],\"stored\":");
    if (st.proto) {
      n = jsonAppend(buf, sizeof(buf), n, "{\"protocol\":\"%s\",\"responders\":[",
                     obdProtoName(st.proto));
      for (uint8_t i = 0; i < st.n; i++)
        n = jsonAppend(buf, sizeof(buf), n, "%s\"%lX\"", i ? "," : "",
                       (unsigned long)obdRespId(st.proto, st.resp[i]));
      n = jsonAppend(buf, sizeof(buf), n, "]}},");
    } else {
      n = jsonAppend(buf, sizeof(buf), n, "null},");
    }
  }

  // Retention is MEASURED, not assumed: distinct ids counted at runtime, so the
  // projection is right for this car without a code change -- and will be right
  // for the BMW too, which will have a different id count.
  //
  // TWO projections, because they answer different questions and quoting only
  // the first would overstate retention by 2.5x:
  //   projected_seconds_nominal  the whole partition, ignoring Tier C
  //   projected_seconds          Tier B's GUARANTEED share -- what the device
  //                              actually promises to keep, since Tier C is
  //                              capped at FS_TIER_A_MAX_PCT and the rest is
  //                              Tier B's floor
  const FileStoreStats *fsb = filestoreStats();
  const uint64_t fsTotal = fsb->totalBytes ? fsb->totalBytes
                                           : (uint64_t)HUB_FS_USABLE_BYTES;
  const uint64_t tierBFloor = fsTotal * (100 - FS_TIER_A_MAX_PCT) / 100;
  n = jsonAppend(buf, sizeof(buf), n,
      "\"snapshot\":{"
        "\"ids_observed\":%u,"
        "\"ids_max\":%u,"
        "\"overflow\":%u,"
        "\"bytes_per_sec\":%lu,"
        "\"projected_seconds\":%lu,"
        "\"projected_seconds_nominal\":%lu,"
        "\"tier_b_floor_bytes\":%llu,"
        "\"fs_total_bytes\":%llu,"
        "\"basis\":\"runtime id count; block = u32 ms + u16 count + N*13; "
        "tier B floor = %u%% of the partition\"},",
      (unsigned)ids, (unsigned)SNIFF_MAX_IDS, (unsigned)snifferOverflow(),
      (unsigned long)rate,
      (unsigned long)(rate ? (uint32_t)(tierBFloor / rate) : 0),
      (unsigned long)secs,
      (unsigned long long)tierBFloor,
      (unsigned long long)fsTotal,
      (unsigned)(100 - FS_TIER_A_MAX_PCT));

  // loop() latency since boot. The Wi-Fi join is a step-per-pass state
  // machine on the promise that no call blocks more than ~100 ms; this is the
  // measurement. `over_100ms` should stay 0; `max_stage` names the culprit.
  //
  // `interval` is the same since the PREVIOUS session read, and this read
  // resets it: the since-boot max says a slow pass happened once, the
  // interval says whether it is still happening.
  {
    const LoopStats *ls = cardiagLoopStats();
    const LoopStats iv = cardiagLoopTakeWindow(LOOP_WIN_API);
    n = jsonAppend(buf, sizeof(buf), n,
        "\"loop\":{\"max_us\":%lu,\"max_stage\":\"%s\",\"max_stage_us\":%lu,"
        "\"passes\":%lu,\"over_100ms\":%lu,"
        "\"interval\":{\"max_us\":%lu,\"max_stage\":\"%s\",\"max_stage_us\":%lu,"
        "\"passes\":%lu,\"over_100ms\":%lu}},",
        (unsigned long)ls->maxUs, ls->maxStage ? ls->maxStage : "",
        (unsigned long)ls->maxStageUs, (unsigned long)ls->passes,
        (unsigned long)ls->over100ms,
        (unsigned long)iv.maxUs, iv.maxStage ? iv.maxStage : "",
        (unsigned long)iv.maxStageUs, (unsigned long)iv.passes,
        (unsigned long)iv.over100ms);
  }

  // Where the filestore tick spends its time (fsprof.h): the worst EXCLUSIVE
  // sub-stage of any single pass, since the previous session read (this read
  // resets it) and since boot. `pass_us` is the whole tick in that pass.
  {
    //
    // `walks` counts filesystem walks (usedBytes()/totalBytes()) in the tick;
    // usage is tracked in RAM (fsusage.h), so only the rare idle resync may
    // walk. `usage` says when that last happened and how far off the tracked
    // figure had drifted.
    const FsSubWindow iv = filestoreTakeSubWindow(0);
    const FsSubWindow bt = filestoreSubBoot();
    const FsUsageReport ur = filestoreUsageReport();
    n = jsonAppend(buf, sizeof(buf), n,
        "\"fs_tick\":{\"interval\":{\"worst_stage\":\"%s\",\"worst_us\":%lu,"
        "\"pass_us\":%lu,\"walks\":%lu},\"boot\":{\"worst_stage\":\"%s\","
        "\"worst_us\":%lu,\"pass_us\":%lu,\"walks\":%lu},"
        "\"walks_total\":%lu,\"usage\":{\"tracked\":%s,\"resyncs\":%lu,"
        "\"last_drift_bytes\":%ld,\"since_resync_ms\":%lu}},",
        iv.worstUs ? fsSubName(iv.worstSub) : "", (unsigned long)iv.worstUs,
        (unsigned long)iv.passUs, (unsigned long)iv.walks,
        bt.worstUs ? fsSubName(bt.worstSub) : "", (unsigned long)bt.worstUs,
        (unsigned long)bt.passUs, (unsigned long)bt.walks,
        (unsigned long)ur.walksTotal, ur.tracked ? "true" : "false",
        (unsigned long)ur.resyncs, (long)ur.lastDriftBytes,
        (unsigned long)ur.sinceResyncMs);
  }

  // Every place a received frame can be lost before the file (candrops.h).
  {
    const CanDrops d = cardiagCanDrops();
    n = jsonAppend(buf, sizeof(buf), n,
        "\"can_drops\":{\"twai_up\":%s,\"rx_missed\":%lu,\"rx_overrun\":%lu,"
        "\"changelog_dropped\":%lu,\"id_overflow\":%lu,\"raw_ring_busy\":%lu,"
        // "ok", or why there is no Tier A change log (no PSRAM: it is OFF,
        // not shrunk to a size that drops rows).
        "\"change_log\":\"%s\"},",
        d.twaiUp ? "true" : "false", (unsigned long)d.rxMissed,
        (unsigned long)d.rxOverrun, (unsigned long)d.changelogDropped,
        (unsigned long)d.idOverflow, (unsigned long)d.rawRingBusy,
        d.changeLog ? d.changeLog : "");
  }

  // Stream counters. The hub counts datagrams it RECEIVED; these are what the
  // logger SENT. Publishing both is what lets a disagreement be attributed to
  // the network instead of being argued about.
  n = jsonAppend(buf, sizeof(buf), n,
      "\"stream\":{\"packets\":%lu,\"records\":%lu,"
      "\"fast_packets\":%lu,\"fast_records\":%lu,"
      "\"snapshot_hz\":%u,\"fast_hz\":%u},",
      (unsigned long)hubstreamPacketsSent(),
      (unsigned long)hubstreamRecordsSent(),
      (unsigned long)hubstreamFastPacketsSent(),
      (unsigned long)hubstreamFastRecordsSent(),
      (unsigned)HUB_SNAPSHOT_HZ, (unsigned)HUB_FAST_HZ);

  // A stored core dump the hub has not fetched and acked yet. It stays on
  // the board until POST /api/v1/coredump/ack names this sha256 (coredump.h),
  // so `present` is a to-do for the hub, not a history.
  n = jsonAppend(buf, sizeof(buf), n,
      "\"coredump\":{\"present\":%s,\"bytes\":%lu,\"format\":\"%s\","
      "\"sha256\":%s%s%s,"
      // LIFETIME, NVS. The board keeps one dump and a new crash overwrites
      // it, so crashes_total - dumps_acked - present = crashes whose dump
      // the hub never got.
      "\"crashes_total\":%lu,\"dumps_acked\":%lu,\"last_crash_reason\":\"%s\"},",
      coredumpPresent() ? "true" : "false",
      (unsigned long)coredumpBytes(), coredumpFormat(),
      coredumpPresent() ? "\"" : "", coredumpPresent() ? coredumpSha256Hex() : "null",
      coredumpPresent() ? "\"" : "",
      (unsigned long)coredumpCrashesTotal(), (unsigned long)coredumpDumpsAcked(),
      coredumpLastCrashReason());

  // Storage. Protocol 2.3 says the logger warns "well before" it has to delete
  // anything -- it has no MQTT client, so it reports here and the hub's sync
  // loop publishes to hub/health. `deleted_unacked` is the number that
  // matters: anything above zero means retention destroyed data the hub had
  // not collected, which is the one outcome the tiering exists to prevent.
  //
  // ⚠️ `warn` comes from filestoreWarn(), NOT from usage_pct. Computing it here
  // is what made it mean only "the partition is filling", so the Tier A cap
  // could destroy unacked data at 55% usage with warn still false (retention
  // run 2, 2026-09-23). A consumer must NOT reconstruct it from usage_pct and
  // warn_pct -- those two still describe only the total-usage arm of the rule.
  //
  // 🔑 TWO DIFFERENT BASES IN THIS BLOCK, and mixing them up is the trap:
  //   deleted_acked / deleted_unacked   SINCE BOOT   (RAM, reset every key-off)
  //   lost_files / lost_bytes           LIFETIME     (NVS, monotonic, per tier)
  // They will NOT agree, and that is correct: a reboot zeroes the first pair
  // and never the second. `lost_*` is the one to act on, because the board
  // power-cycles at every key-off. `loss_recorded_files` is the hub's own
  // watermark over lost_files_total -- warn's second arm is simply
  // lost_files_total > loss_recorded_files.
  const FileStoreStats *fs = filestoreStats();
  n = jsonAppend(buf, sizeof(buf), n,
      "\"storage\":{\"mounted\":%s,\"used\":%lu,\"total\":%lu,"
      "\"usage_pct\":%u,\"warn_pct\":%u,\"warn\":%s,"
      "\"files\":%u,\"open\":%u,\"leftover_parts\":%u,"
      "\"pending_unacked\":%u,"
      "\"acked_through\":%ld,"
      "\"tier_a_bytes\":%lu,\"tier_b_bytes\":%lu,\"tier_c_bytes\":%lu,"
      "\"deleted_acked\":%lu,\"deleted_unacked\":%lu,"
      "\"lost_bytes\":{\"A\":%llu,\"B\":%llu,\"C\":%llu},"
      "\"lost_files\":{\"A\":%lu,\"B\":%lu,\"C\":%lu},"
      "\"lost_files_total\":%lu,\"loss_recorded_files\":%lu,"
      "\"write_errors\":%lu,\"rows_dropped\":%lu,"
      // Safe mode and the boot scan. `filestore_failed` is true when the
      // store is not running for ANY reason -- safe mode or a failed mount --
      // so the hub has one field to alert on; `safe_mode` says which.
      "\"filestore_failed\":%s,\"safe_mode\":%s,\"boot_attempts\":%u,"
      "\"erases\":%lu,\"max_files\":%u,\"unhydrated\":%u,"
      "\"scan\":{\"mount_ms\":%lu,\"scan_ms\":%lu,\"entries\":%lu,"
      "\"files\":%lu,\"foreign\":%lu,\"evicted_for_room\":%lu,"
      "\"budget_ms\":%lu}},",
      fs->mounted ? "true" : "false",
      (unsigned long)fs->usedBytes, (unsigned long)fs->totalBytes,
      (unsigned)filestoreUsagePct(), (unsigned)FS_WARN_USAGE_PCT,
      filestoreWarn() ? "true" : "false",
      (unsigned)fs->files, (unsigned)fs->openFiles,
      (unsigned)fs->leftoverParts, (unsigned)fs->pendingUnacked, (long)fs->ackedThrough,
      (unsigned long)fs->tierABytes, (unsigned long)fs->tierBBytes,
      (unsigned long)fs->tierCBytes,
      (unsigned long)fs->deletedAcked, (unsigned long)fs->deletedUnacked,
      (unsigned long long)fs->lostBytes[0],
      (unsigned long long)fs->lostBytes[1],
      (unsigned long long)fs->lostBytes[2],
      (unsigned long)fs->lostFiles[0],
      (unsigned long)fs->lostFiles[1],
      (unsigned long)fs->lostFiles[2],
      (unsigned long)fsLostFilesTotal(fs),
      (unsigned long)fs->lostAckedFiles,
      (unsigned long)fs->writeErrors, (unsigned long)fs->rowsDropped,
      (fs->safeMode || !fs->mounted) ? "true" : "false",
      fs->safeMode ? "true" : "false",
      (unsigned)fs->bootAttempts, (unsigned long)fs->erases,
      (unsigned)FS_MAX_FILES, (unsigned)fs->unhydrated,
      (unsigned long)fs->mountMs, (unsigned long)fs->scanMs,
      (unsigned long)fs->scanEntries, (unsigned long)fs->scanFiles,
      (unsigned long)fs->scanForeign, (unsigned long)fs->scanEvictedForRoom,
      (unsigned long)FS_BOOT_WDT_S * 1000ul);

  // The CAN controller (canrecov.h) and the loop stack (stackguard.h).
  // `recoveries` counts bus-off recoveries and driver restarts since boot; a
  // non-zero value with state "running" is a stuck transmitter that came
  // back. `loop_stack.free_min` is the loop task's lowest stack margin seen,
  // in bytes; `warn` once it has gone under `warn_below`.
  {
    const CanBusInfo cb = cardiagCanBus();
    const uint32_t sf = cardiagLoopStackFreeMin();
    n = jsonAppend(buf, sizeof(buf), n,
        "\"can_bus\":{\"state\":\"%s\",\"tec\":%lu,\"rec\":%lu,"
        "\"recoveries\":%lu,\"last_action\":\"%s\",\"last_action_ms\":%lu},"
        "\"loop_stack\":{\"free_min\":%ld,\"warn_below\":%u,\"warn\":%s},",
        cb.twaiUp ? canBusStateName(cb.state) : "down",
        (unsigned long)cb.tec, (unsigned long)cb.rec,
        (unsigned long)cb.recoveries,
        cb.lastAction == CANRECOV_RECOVER   ? "recover"
        : cb.lastAction == CANRECOV_RESTART ? "restart" : "none",
        (unsigned long)cb.lastActionMs,
        sf == UINT32_MAX ? -1L : (long)sf, (unsigned)STACKGUARD_MARGIN_BYTES,
        (sf != UINT32_MAX && sf < STACKGUARD_MARGIN_BYTES) ? "true" : "false");
  }

  // Link transition counters, for the AP<->STA soak test. A fault that
  // RECOVERED leaves no other trace.
  const HubLinkStats *ls = hublinkStats();
  n = jsonAppend(buf, sizeof(buf), n,
      "\"link_stats\":{\"sta_joins\":%lu,\"sta_drops\":%lu,"
      "\"event_drops\":%lu,\"poll_drops\":%lu,\"join_failures\":%lu,"
      "\"ap_starts\":%lu,\"last_reason\":%u,"
      "\"last_fallback_ms\":%lu,\"worst_fallback_ms\":%lu},"
      // ⭐ FIELD GUARD FOR THE LEAK CLASS (added after the handler leak).
      //
      // `free` alone would NOT have caught that leak until the board was
      // already dying: it is restored by every reboot, so a hub sampling only
      // the current value sees a healthy number shortly after each crash.
      // `min_free` is the low-water mark and only ever falls, so a downward
      // trend in it is a leak whether or not the board rebooted in between.
      //
      // `largest_block` is the other half and is not redundant: the heap can
      // fragment into many small holes, so a few-kB allocation fails while
      // `free` still reads comfortable. Watching only the total means the
      // first symptom of fragmentation is a malloc returning null.
      "\"heap\":{\"free\":%lu,\"min_free\":%lu,\"largest_block\":%lu,"
      "\"largest_block_internal\":%lu},"
      // ⚠ COMPILE-TIME TEST HOOKS, ALWAYS REPORTED.
      //
      // Emitted as an array that is EMPTY in a production build rather
      // than omitted, so the hub can assert on it. An absent field is
      // indistinguishable from an old firmware; an empty array is a
      // positive statement that nothing is hooked.
      //
      // Any hook here changes what the device measures or writes, so a
      // build carrying one must never be mistaken for a car build. The
      // files such a build produces are marked synthetic independently,
      // via MODE_SELFTEST.
      "\"test_hooks\":[%s]}",
      (unsigned long)ls->staJoins, (unsigned long)ls->staDrops,
      (unsigned long)ls->eventDrops, (unsigned long)ls->pollDrops,
      (unsigned long)ls->joinFailures, (unsigned long)ls->apStarts,
      (unsigned)ls->lastReason,
      (unsigned long)ls->lastFallbackMs,
      (unsigned long)ls->worstFallbackMs,
      (unsigned long)ESP.getFreeHeap(),
      (unsigned long)ESP.getMinFreeHeap(),
      // Both sampled in loop() every HEAP_SAMPLE_MS (heapdiag.h): the
      // largest-block call walks the heap, and a corrupted heap made this
      // handler the place it crashed (PR #29 bench, boots 99->101).
      (unsigned long)heapdiagSample()->largest8bit,
      // Internal SRAM specifically. PSRAM is 8 MB and would mask exhaustion of
      // the internal heap, which is what WiFi, lwIP and the WebServer actually
      // allocate from -- the pool that ran out at cycle 34.
      (unsigned long)heapdiagSample()->largestInternal,
#if defined(FSTEST_BENCH_CHANGELOG) && FSTEST_BENCH_CHANGELOG
      "\"fstest_bench_changelog\""
#else
      ""
#endif
      );

  srv.send(200, "application/json", buf);
}

// GET /api/v1/fast -- the current fast list.
static void handleFastGet(WebServer &srv) {
  uint32_t ids[HUB_FAST_MAX_IDS];
  const uint16_t n = hubstreamFastIds(ids, HUB_FAST_MAX_IDS);

  char buf[256];
  int k = snprintf(buf, sizeof(buf), "{\"max\":%u,\"hz\":%u,\"ids\":[",
                   (unsigned)HUB_FAST_MAX_IDS, (unsigned)HUB_FAST_HZ);
  for (uint16_t i = 0; i < n; i++) {
    k += snprintf(buf + k, sizeof(buf) - k, "%s%lu",
                  i ? "," : "", (unsigned long)ids[i]);
  }
  snprintf(buf + k, sizeof(buf) - k, "],\"fast_packets\":%lu}",
           (unsigned long)hubstreamFastPacketsSent());
  srv.send(200, "application/json", buf);
}

// POST /api/v1/fast   {"ids": [145, 348]}   -- decimal or 0x-prefixed.
//
// Protocol 1.5: the hub owns this list. The logger has no idea what an id
// means and must never populate it from a guess, so this endpoint is the only
// way it gets set on a live bus.
static void handleFastPost(WebServer &srv) {
  if (!tokenOk(srv)) { denied(srv); return; }

  const String body = srv.arg("plain");
  const int open = body.indexOf('[');
  const int close = body.indexOf(']', open + 1);
  if (open < 0 || close < 0) {
    srv.send(400, "application/json",
             "{\"error\":\"need {\\\"ids\\\":[...]}\"}");
    return;
  }

  uint32_t ids[HUB_FAST_MAX_IDS];
  uint16_t n = 0;
  bool overflow = false;
  int i = open + 1;
  while (i < close) {
    while (i < close && (body[i] == ' ' || body[i] == ',' || body[i] == '"')) i++;
    if (i >= close) break;
    char *end = nullptr;
    // Base 0: accepts 145 and 0x91 alike. CAN ids get written both ways and
    // silently reading "0x91" as 0 would be a very quiet way to be wrong.
    const unsigned long v = strtoul(body.c_str() + i, &end, 0);
    if (end == body.c_str() + i) break;       // no digits; stop rather than spin
    if (n < HUB_FAST_MAX_IDS) ids[n++] = (uint32_t)v;
    else overflow = true;
    i = (int)(end - body.c_str());
    while (i < close && body[i] == '"') i++;
  }

  const uint16_t applied = hubstreamSetFastIds(n ? ids : nullptr, n);

  char buf[192];
  snprintf(buf, sizeof(buf),
           "{\"ok\":true,\"applied\":%u,\"max\":%u,\"hz\":%u,"
           "\"truncated\":%s}",
           (unsigned)applied, (unsigned)HUB_FAST_MAX_IDS,
           (unsigned)HUB_FAST_HZ, overflow ? "true" : "false");
  srv.send(200, "application/json", buf);
}

// POST /api/v1/time   {"epoch_ms": <u64>, "source": "gps"|"ntp"|"rtc"}
static void handleTime(WebServer &srv) {
  if (!tokenOk(srv)) { denied(srv); return; }

  const String body = srv.arg("plain");
  // Deliberately a minimal parse rather than pulling in a JSON library for two
  // fields. If this grows a third field, use ArduinoJson.
  long long epoch = -1;
  int k = body.indexOf("\"epoch_ms\"");
  if (k >= 0) {
    int c = body.indexOf(':', k);
    if (c >= 0) epoch = atoll(body.c_str() + c + 1);
  }
  SessionTimeSource src = TIME_NONE;
  if (body.indexOf("\"gps\"") >= 0)      src = TIME_GPS;
  else if (body.indexOf("\"ntp\"") >= 0) src = TIME_NTP;
  else if (body.indexOf("\"rtc\"") >= 0) src = TIME_RTC;

  if (epoch <= 0 || src == TIME_NONE) {
    srv.send(400, "application/json",
             "{\"error\":\"need epoch_ms and source in {gps,ntp,rtc}\"}");
    return;
  }

  const bool applied = sessionSetAnchor((uint64_t)epoch, src);
  // Keep the RTC on the best time the hub has given (gps/ntp only).
  if (applied) rtcSyncFromAnchor();
  char buf[192];
  snprintf(buf, sizeof(buf),
      "{\"ok\":true,\"applied\":%s,\"source\":\"%s\",\"uptime_ms\":%lu}",
      applied ? "true" : "false", sessionTimeSourceName(),
      (unsigned long)sessionAnchorUptimeMs());
  srv.send(200, "application/json", buf);
}

// POST /api/v1/pollplan  {"version":1,"entries":[{"mode":1,"pid":12,"period_ms":200}]}
// 200 {"ok":true,"hash":"<16 hex>"} | 400 malformed JSON | 401 bad token |
// 422 {"ok":false,"error":"<reason>"}. Empty entries clears the plan.
static void handlePollPlan(WebServer &srv) {
  if (!tokenOk(srv)) { denied(srv); return; }
  const String body = srv.arg("plain");
  char hash[POLL_HASH_HEX + 1] = "";
  const PollPlanResult r = pollerSetFromJson(body.c_str(), body.length(), hash);
  char buf[160];
  if (r.status == POLLPLAN_OK) {
    snprintf(buf, sizeof(buf), "{\"ok\":true,\"hash\":\"%s\"}", hash);
    srv.send(200, "application/json", buf);
  } else if (r.status == POLLPLAN_MALFORMED) {
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", r.error);
    srv.send(400, "application/json", buf);
  } else {
    snprintf(buf, sizeof(buf), "{\"ok\":false,\"error\":\"%s\"}", r.error);
    srv.send(422, "application/json", buf);
  }
}

void hubapiRegister(WebServer &srv) {
  // WebServer only retains headers it was told to collect.
  // ONE call for the whole server: collectHeaders REPLACES the retained list,
  // so a second call anywhere else would silently drop whatever this one asked
  // for. "Range" is needed by the filestore's resumable fetch (protocol 2).
  const char *wanted[] = {"X-Hub-Token", "Range"};
  srv.collectHeaders(wanted, 2);

  srv.on("/api/v1/session", HTTP_GET,  [&srv]() { handleSession(srv); });
  srv.on("/api/v1/time",    HTTP_POST, [&srv]() { handleTime(srv); });
  srv.on("/api/v1/fast",    HTTP_GET,  [&srv]() { handleFastGet(srv); });
  srv.on("/api/v1/fast",    HTTP_POST, [&srv]() { handleFastPost(srv); });
  srv.on("/api/v1/pollplan", HTTP_POST, [&srv]() { handlePollPlan(srv); });
}
