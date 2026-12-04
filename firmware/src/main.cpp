// cardiag
//
// Four modes. The mode is chosen at RUNTIME -- serial key or the BOOT button --
// and persisted in NVS, so changing it no longer means a reflash.
//
//   MODE_SELFTEST : TWAI_MODE_NO_ACK + self-reception. *** TRANSMITS ***.
//                   NOT an internal loopback: frames go out through the CAN1
//                   transceiver onto X1 and come back on RX. Nobody ACKs them
//                   and NO_ACK mode does not need it. Bench only, CAN1
//                   termination ON (docs/selftest-bench.md).
//   MODE_LISTEN   : Listen-only frame dump. Never transmits, never ACKs.
//   MODE_SNIFF    : Listen-only per-ID table with sticky change marks. The
//                   readable mode; use this on a live bus.
//   MODE_POLL     : OBD-II Mode 01 polling. *** TRANSMITS ***.
//
// SAFETY: the two transmitting modes are reachable ONLY by a confirmed
// keystroke. They are never restored from NVS at boot and the button never
// selects them. SELFTEST counts as transmitting -- TWAI_MODE_NO_ACK still
// drives the bus, so running it plugged into a car would put frames onto a
// live vehicle bus.
//
// API verified 2026-08-20 against ESP-IDF v5.x legacy TWAI driver docs and the
// Autosport Labs reference example. Note the ESP-IDF v6 handle-based API
// (esp_twai.h / twai_new_node_onchip) is a DIFFERENT driver -- not this one.

#include <Arduino.h>
#include <Preferences.h>
#include "driver/twai.h"

#include "config.h"
#include "obd.h"
#include "coredump.h"
#include "sniffer.h"
#include "recorder.h"
#include "webui.h"
#include "session.h"
#include "hublink.h"
#include "hubstream.h"
#include "looptime.h"
#include "candrops.h"
#include "logq.h"
#include "selftest_profile.h"
#include "filestore.h"
#include "transceiver.h"
#include "bootguard.h"
#include "bootguard_rt.h"
#include "creds.h"
#include "poller.h"
#include "power.h"
#include "cantx.h"
#include "canrecov.h"
#include "stackguard.h"
#include "rtc.h"
#include "heapdiag.h"
#include <esp_task_wdt.h>
#include <esp_system.h>   // esp_reset_reason() -- why this boot was a boot
#include <esp_core_dump.h>  // and, on a crash, WHERE it died

static void selfTestReset();
static void selfTestTask(void *);

// ---------------------------------------------------------------------------
// Rolling stats. On a live bus the useful first question is not "what does
// this byte mean" but "how busy is this bus and how many distinct messages
// are on it." That tells you immediately whether you're actually connected.
// ---------------------------------------------------------------------------

static uint32_t g_frames         = 0;   // frames since mode start
static uint32_t g_framesLastTick = 0;   // for frames/sec
static uint32_t g_lastStatsMs    = 0;

// Distinct 11-bit standard IDs seen, as a bitmap. 2048 bits = 256 bytes.
static uint8_t  g_seenStd[256]   = {0};
static uint16_t g_uniqueIds      = 0;

static uint8_t     g_mode    = CARDIAG_MODE;
static bool        g_twaiUp  = false;
static bool        g_paused  = false;
static Preferences g_prefs;

// A transmitting mode requested but not yet confirmed, and when it was asked.
static uint8_t  g_pendingMode = 0xFF;
static uint32_t g_pendingAtMs = 0;

// The CAN drain runs in its own task so the web server's blocking client
// handling cannot delay it. g_canPause / g_canIdle are a handshake: the driver
// must not be uninstalled while the task sits inside twai_receive().
static TaskHandle_t  g_canTask  = nullptr;
static volatile bool g_canPause = false;
static volatile bool g_canIdle  = false;

// SELFTEST's transmitter has its own task too, and honours the same pause.
// See selfTestTask() for why it left loop().
static TaskHandle_t  g_stTask = nullptr;
static volatile bool g_stIdle = true;

static void noteId(uint32_t id, bool extended) {
  if (extended || id >= 2048) return;   // standard IDs only
  const uint16_t byteIdx = id >> 3;
  const uint8_t  bitMask = 1 << (id & 0x7);
  if (!(g_seenStd[byteIdx] & bitMask)) {
    g_seenStd[byteIdx] |= bitMask;
    g_uniqueIds++;
  }
}

// Runs on canTask. ONE line, built here and queued whole (logq.h): canTask
// never writes Serial itself, so a frame line cannot land in the middle of
// loop()'s stats line, and a slow port cannot stall the CAN task.
static void printFrame(const twai_message_t &msg) {
  // Worst case ~60 chars (29-bit id, 8 bytes); `left()` keeps every append
  // in bounds regardless.
  char line[96];
  size_t n = 0;
  auto left = [&]() { return n < sizeof(line) ? sizeof(line) - n : 0; };
  auto adv = [&](int w) { if (w > 0) n += (size_t)w; if (n >= sizeof(line)) n = sizeof(line) - 1; };
  adv(snprintf(line, sizeof(line), "[%8lu] %s 0x%03lX  dlc=%u  ",
               (unsigned long)millis(), msg.extd ? "EXT" : "STD",
               (unsigned long)msg.identifier, msg.data_length_code));
  if (msg.rtr) {
    adv(snprintf(line + n, left(), "RTR"));
  } else {
    for (int i = 0; i < msg.data_length_code && i < 8; i++) {
      adv(snprintf(line + n, left(), "%02X ", msg.data[i]));
    }
  }
  adv(snprintf(line + n, left(), "\n"));
  logqPush(line, n);
}

// ---------------------------------------------------------------------------
// Modes
// ---------------------------------------------------------------------------

static const char *modeName(uint8_t m) {
  switch (m) {
    case MODE_SELFTEST: return "SELFTEST";
    case MODE_LISTEN:   return "LISTEN";
    case MODE_POLL:     return "POLL";
    case MODE_SNIFF:    return "SNIFF";
    default:            return "?";
  }
}

// The single place that decides whether a mode puts frames on the wire.
static bool modeTransmits(uint8_t m) {
  return m == MODE_SELFTEST || m == MODE_POLL;
}

static twai_mode_t twaiModeFor(uint8_t m) {
  // TX gate (cantx.h): NORMAL ACKs and NO_ACK drives, so with the gate shut
  // the controller is listen-only whatever the mode says.
  if (!canTxAllowed()) return TWAI_MODE_LISTEN_ONLY;
  switch (m) {
    case MODE_SELFTEST: return TWAI_MODE_NO_ACK;      // drives the bus
    case MODE_POLL:     return TWAI_MODE_NORMAL;      // drives the bus
    default:            return TWAI_MODE_LISTEN_ONLY; // provably passive
  }
}

static bool startTwai(twai_mode_t mode) {
  twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT(
      (gpio_num_t)CAN1_TX_GPIO, (gpio_num_t)CAN1_RX_GPIO, mode);

  // The default RX queue is shallow. Deepening it buys headroom on a busy bus,
  // but it is NOT the real fix -- Phase 2 drains in an ISR into a ring buffer.
  // Until then, a full queue shows up as rx_missed in the stats line, which is
  // exactly the signal we want to see rather than silently losing frames.
  // Raised from 32 when the hub work landed: WebServer and the UDP stream
  // now share core 1 with the CAN task, so the queue has to absorb a
  // scheduling hiccup rather than drop frames. 128 x 16 B is ~2 kB.
  g.rx_queue_len = 128;

  // Default is 5. SELFTEST now emits ~237 frames/s across 14 ids, and several
  // can come due in the same loop pass, so a queue of 5 would refuse frames
  // for scheduling reasons and the refusals would look like a driver problem.
  // 32 x 16 B is ~512 B. Only SELFTEST and POLL ever transmit.
  g.tx_queue_len = 32;

  twai_timing_config_t t = TWAI_TIMING_CONFIG_500KBITS();
  twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();

  esp_err_t err = twai_driver_install(&g, &t, &f);
  if (err != ESP_OK) {
    Serial.printf("FATAL: twai_driver_install failed: %s\n", esp_err_to_name(err));
    return false;
  }

  err = twai_start();
  if (err != ESP_OK) {
    Serial.printf("FATAL: twai_start failed: %s\n", esp_err_to_name(err));
    return false;
  }

  return true;
}

static void blinkMode(uint8_t m) {
  // Blocking, but only on a mode change -- and a mode change restarts the
  // driver anyway, so no frames are lost that were not already lost.
  for (uint8_t i = 0; i <= m; i++) {
    digitalWrite(PIN_USER_LED, HIGH);
    delay(120);
    digitalWrite(PIN_USER_LED, LOW);
    delay(120);
  }
}

// Ask the receive task to step away from the driver, and wait for it to say it
// has. Bounded: worst case is one twai_receive timeout.
static void canPause() {
  if (!g_canTask && !g_stTask) return;
  g_canPause = true;
  const uint32_t t0 = millis();
  // Both tasks must be off the driver: the receiver, and the SELFTEST
  // transmitter, which would otherwise call twai_transmit() on a driver
  // being uninstalled.
  while (((g_canTask && !g_canIdle) || (g_stTask && !g_stIdle)) &&
         millis() - t0 < CAN_RX_WAIT_MS * 3) {
    delay(1);
  }
}

static void canResume() { g_canPause = false; }

// The mode an ignition OFF dropped to LISTEN, to bring back on the ON edge.
static ModeRestore g_modeRestore = {MODE_RESTORE_NONE};

static void applyMode(uint8_t m, bool persist) {
  // persist == a deliberate choice (key, button, hub): it supersedes any mode
  // waiting to be restored after an ignition OFF.
  if (persist) modeRestoreCancel(g_modeRestore);
  canPause();

  pollerExit();
  if (g_twaiUp) {
    twai_stop();
    twai_driver_uninstall();
    g_twaiUp = false;
  }

  g_mode           = m;
  g_frames         = 0;
  g_framesLastTick = 0;
  g_uniqueIds      = 0;
  memset(g_seenStd, 0, sizeof(g_seenStd));
  snifferReset();

  Serial.println();
  Serial.printf("Mode: %s%s\n", modeName(m),
                modeTransmits(m) ? "   *** TRANSMITS ***" : "  (passive)");

  if (!startTwai(twaiModeFor(m))) {
    Serial.println("TWAI did not start. Mode is inactive.");
    return;
  }
  g_twaiUp = true;

  // Only passive modes are remembered. A board that boots into a transmitting
  // mode because of a setting made weeks ago is exactly the failure this
  // avoids.
  if (persist && !modeTransmits(m)) {
    g_prefs.putUChar("mode", m);
  }

  if (m == MODE_POLL) pollerEnter();

  // Files are tagged with the mode that produced them and never span two, so
  // a synthetic bench run cannot end up inside a real capture's file.
  filestoreSetMode(m);
  filestoreSetEnabled(true);

  if (m == MODE_SELFTEST) {
    selfTestReset();
    // Seed the fast list so the bench exercises it without needing the hub to
    // configure anything first. This is the ONE place firmware picks a fast id
    // by itself, and it is gated on SELFTEST: on a real bus the list stays
    // empty until the hub sets it, because the logger does not know what any
    // id means and must not pretend to.
    const uint32_t fast = SELFTEST_FAST_ID;
    hubstreamSetFastIds(&fast, 1);
    Serial.printf("[selftest] %u ids, ~%u frames/s, fast id 0x%03X @ %u Hz\n",
                  (unsigned)SELFTEST_ID_COUNT, 237u,
                  (unsigned)SELFTEST_FAST_ID, (unsigned)HUB_FAST_HZ);
  } else {
    // Leaving SELFTEST drops the synthetic fast id. Carrying a bench id into a
    // live capture would stream a nonexistent signal at 20 Hz.
    hubstreamSetFastIds(nullptr, 0);
  }

  blinkMode(m);
  g_lastStatsMs = millis();
  canResume();
}

// ---------------------------------------------------------------------------
// Accessors for the web layer. Declared in webui.h so that layer can read
// state and request a mode change without owning either.
// ---------------------------------------------------------------------------

uint32_t cardiagFrames() { return g_frames; }

static uint32_t statusField(bool wantMissed) {
  if (!g_twaiUp) return 0;
  twai_status_info_t st;
  twai_get_status_info(&st);
  return wantMissed ? st.rx_missed_count : st.bus_error_count;
}

uint32_t    cardiagMissed()   { return statusField(true); }

CanDrops cardiagCanDrops() {
  CanDrops d = {g_twaiUp, 0, 0, recorderChangeDropped(), snifferOverflow(),
                recorderRawBusyDropped(), recorderChangeLogStatus()};
  if (g_twaiUp) {
    twai_status_info_t st;
    if (twai_get_status_info(&st) == ESP_OK) {
      d.rxMissed = st.rx_missed_count;
      d.rxOverrun = st.rx_overrun_count;
    }
  }
  return d;
}
uint32_t    cardiagBusErr()   { return statusField(false); }
const char *cardiagModeName() { return modeName(g_mode); }

bool cardiagSetPassiveMode(uint8_t m) {
  // The air gap: nothing arriving over Wi-Fi may select a transmitting mode.
  if (m != MODE_LISTEN && m != MODE_SNIFF) return false;
  if (m != g_mode) applyMode(m, true);
  return true;
}

// ---------------------------------------------------------------------------

static void canTask(void *) {
  twai_message_t rx;

  for (;;) {
    if (g_canPause || !g_twaiUp) {
      g_canIdle = true;
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    g_canIdle = false;

    // MODE_POLL is NOT special-cased here any more: this task stays the one
    // reader of the bus in every mode, and hands OBD replies to the poll
    // scheduler through a queue (poller.h). A blocking request/reply in loop()
    // used to own the RX queue in this mode and starved everything else.

    // Blocks rather than polls, so an idle bus costs nothing.
    if (twai_receive(&rx, pdMS_TO_TICKS(CAN_RX_WAIT_MS)) != ESP_OK) continue;

    g_frames++;
    noteId(rx.identifier, rx.extd);

    // Bus activity re-arms the clean-key-off close. One volatile store; this
    // is the ~1,500 frames/s path.
    filestoreNoteBusActivity();

    // The ring always rolls, in every passive mode. You cannot decide to keep
    // the interesting thirty seconds after they have already gone past.
    recorderNoteRaw(rx);

    if (g_mode == MODE_SNIFF) {
      snifferNote(rx);   // also feeds the change log
    } else {
      // The per-ID table is what the hub's UDP snapshot reads, so keep it
      // current in LISTEN and SELFTEST as well. feedRecorder=false: loopback
      // and listen frames must not be written into the change log, which is a
      // record of the CAR, not of the bench.
      //
      // ⚠ The ONE exception is env:esp32-can-x2-fstest, which exists so the
      // retention path is reachable without a car: Tier A is fed only by the
      // change log, so the Tier A cap -- and the unacked eviction it triggers
      // -- cannot otherwise be exercised on a desk. The discipline above is
      // NOT relaxed in any shipping build.
#if defined(FSTEST_BENCH_CHANGELOG) && FSTEST_BENCH_CHANGELOG
      snifferNote(rx, g_mode == MODE_SELFTEST);
#else
      // MODE_POLL: the replies ARE the car's data, so they feed the change
      // log as raw frames (the logger never decodes them -- rule 3).
      snifferNote(rx, g_mode == MODE_POLL);
#endif
      if (g_mode == MODE_POLL) pollerNoteFrame(rx);
      else if (!g_paused) printFrame(rx);
    }
  }
}

// ---------------------------------------------------------------------------
// Controls
// ---------------------------------------------------------------------------

static void printHelp() {
  Serial.println();
  Serial.println("keys:  1 listen   2 sniff   3 selftest*   4 poll*   (* transmits, asks to confirm)");
  Serial.println("       c clear marks   p pause   r reset table   w wifi ap   h help");
  Serial.println("       a (POLL) functional <-> physical   z (POLL) pad 00 <-> 55");
  Serial.println("       x (POLL) force 11 <-> 29-bit (overrides auto-detect until POLL re-entry)");
  Serial.println("       l start/stop change log   k clear change log");
  Serial.println("       :cred help   hub-link credentials (NVS)");
  Serial.println("button: short press cycles LISTEN <-> SNIFF (passive modes only)");
  Serial.println();
}

static void requestMode(uint8_t m) {
  if (modeTransmits(m) && !canTxAllowed()) {
    Serial.printf("refused: %s transmits and the ignition is off\n", modeName(m));
    return;
  }
  if (m == g_mode) {
    Serial.printf("already in %s\n", modeName(m));
    return;
  }
  if (modeTransmits(m)) {
    g_pendingMode = m;
    g_pendingAtMs = millis();
    Serial.printf("\n*** %s TRANSMITS onto the bus. Press 'y' within %us to confirm. ***\n",
                  modeName(m), (unsigned)(POLL_CONFIRM_WINDOW_MS / 1000));
    return;
  }
  applyMode(m, true);
}

#if defined(CARDIAG_DEBUG_PANIC) && CARDIAG_DEBUG_PANIC
// ⚠️ CAPTEST-ONLY DEBUG: a deliberate crash, so the coredump path can be
// tested on hardware end to end -- crash, reboot, GET /api/v1/coredump, ack,
// confirm it is erased and crashes_total went up. Built only when the env sets
// CARDIAG_DEBUG_PANIC (platformio.ini, captest); no shipping build has it.
//
// A store through a null pointer, not abort(): it goes through the same
// exception -> panic -> coredump path as a real firmware bug. noinline so the
// function name shows up in the dump's backtrace.
static uint32_t g_panicArmedMs = 0;
static void __attribute__((noinline)) debugPanicNow() {
  Serial.println("[debug] DELIBERATE PANIC now (CARDIAG_DEBUG_PANIC build)");
  Serial.flush();
  delay(100);
  volatile uint32_t *p = nullptr;
  *p = 0xDEADC0DE;
}
#endif

static void handleKeys() {
  credsConsoleTick();
  while (Serial.available()) {
    const int ch = Serial.read();

    // A ':' line (and a `:cred ca` PEM) belongs to creds and is never seen
    // as single keys -- a '3' inside a password must not start SELFTEST.
    if (credsConsoleFeed(ch)) continue;

#if defined(CARDIAG_DEBUG_PANIC) && CARDIAG_DEBUG_PANIC
    // '!' arms, 'y' within the confirm window fires. Anything else disarms.
    if (g_panicArmedMs) {
      const bool go = (ch == 'y' || ch == 'Y') &&
                      millis() - g_panicArmedMs < POLL_CONFIRM_WINDOW_MS;
      g_panicArmedMs = 0;
      if (go) debugPanicNow();
      Serial.println("panic cancelled.");
      continue;
    }
    if (ch == '!') {
      g_panicArmedMs = millis();
      if (!g_panicArmedMs) g_panicArmedMs = 1;
      Serial.printf("\n*** DEBUG: press 'y' within %us to PANIC the board "
                    "(coredump test). ***\n",
                    (unsigned)(POLL_CONFIRM_WINDOW_MS / 1000));
      continue;
    }
#endif

    if (g_pendingMode != 0xFF) {
      if (ch == 'y' || ch == 'Y') {
        const uint8_t m = g_pendingMode;
        g_pendingMode = 0xFF;
        applyMode(m, true);
      } else {
        g_pendingMode = 0xFF;
        Serial.println("cancelled.");
      }
      continue;
    }

    switch (ch) {
      case '1': requestMode(MODE_LISTEN);   break;
      case '2': requestMode(MODE_SNIFF);    break;
      case '3': requestMode(MODE_SELFTEST); break;
      case '4': requestMode(MODE_POLL);     break;
      case 'a': case 'A':
        if (g_mode == MODE_POLL) pollerToggleReqId();
        else Serial.println("-- 'a' (functional/physical) works in POLL only --");
        break;
      case 'z': case 'Z':
        if (g_mode == MODE_POLL) pollerTogglePad();
        else Serial.println("-- 'z' (pad 00/55) works in POLL only --");
        break;
      case 'x': case 'X':
        if (g_mode == MODE_POLL) pollerToggleExt();
        else Serial.println("-- 'x' (11/29-bit) works in POLL only --");
        break;
      case 'c': case 'C':
        snifferClearMarks();
        Serial.println("-- marks cleared, baseline re-taken --");
        break;
      case 'r': case 'R':
        snifferReset();
        Serial.println("-- table reset --");
        break;
      case 'p': case 'P':
        g_paused = !g_paused;
        Serial.printf("-- %s --\n", g_paused ? "paused" : "resumed");
        break;
      case 'w': case 'W':
        if (webuiRunning()) {
          webuiStop();
          g_prefs.putBool("ap", false);
        } else {
          // 'w' is the manual radio toggle and stays AP-only: it is the
          // "I want the standalone UI now" key, not a hub-join request.
          webuiStart();
          g_prefs.putBool("ap", true);
        }
        break;
      case 'l': case 'L':
        if (recorderRunning()) {
          recorderStop();
          Serial.printf("-- change log STOPPED, %lu entries --\n",
                        (unsigned long)recorderChangeStored());
        } else {
          recorderStart();
          Serial.println("-- change log RUNNING (needs SNIFF mode to fill) --");
        }
        break;
      case 'k': case 'K':
        recorderClear();
        Serial.println("-- change log cleared --");
        break;
      case 'h': case 'H': case '?':
        printHelp();
        break;
      default: break;
    }
  }

  if (g_pendingMode != 0xFF &&
      millis() - g_pendingAtMs > POLL_CONFIRM_WINDOW_MS) {
    g_pendingMode = 0xFF;
    Serial.println("confirm window expired; staying passive.");
  }
}

static void handleButton() {
  static bool     wasDown  = false;
  static uint32_t lastEdge = 0;

  const bool isDown = (digitalRead(PIN_MODE_BUTTON) == LOW);
  if (isDown == wasDown) return;
  if (millis() - lastEdge < BUTTON_DEBOUNCE_MS) return;

  lastEdge = millis();
  wasDown  = isDown;

  // Act on release, so a long hold for the bootloader is not a mode change.
  if (isDown) return;

  // Passive modes only. The button must never be able to start transmitting.
  applyMode(g_mode == MODE_SNIFF ? MODE_LISTEN : MODE_SNIFF, true);
}

// ---------------------------------------------------------------------------

void setup() {
  Serial.begin(115200);
  // Native USB CDC blocks on write when no host is draining the TX buffer.
  // In the car there is no laptop attached, so an unguarded Serial.print can
  // stall the whole loop. 0 = never block; drop instead.
  Serial.setTxTimeoutMs(0);
  // Before any other task exists: from here on only loop() writes Serial.
  logqBegin();
  delay(2000);   // let USB CDC enumerate before the first print

  pinMode(PIN_USER_LED, OUTPUT);
  digitalWrite(PIN_USER_LED, LOW);
  pinMode(PIN_MODE_BUTTON, INPUT_PULLUP);

  Serial.println();
  Serial.println("cardiag");

  // ⭐ WHY THIS BOOT WAS A BOOT. Nothing printed it before, although the
  // handoff notes twice claimed "the firmware prints the reset reason on boot
  // and settles it in one line" -- it did not, which is why the 2026-09-24
  // mid-run reboot went three sessions without an answer. A soak that counts
  // reboots but cannot say WHY is a reboot counter, not a diagnosis.
  //
  // BROWNOUT here means the supply sagged: on the bench that is the dupont
  // harness or the USB cable, not a firmware fault. TASK_WDT, INT_WDT and
  // PANIC are ours. Keeping the two classes separable is the whole point.
  {
    const esp_reset_reason_t rr = esp_reset_reason();
    const char *name;
    switch (rr) {
      case ESP_RST_POWERON:   name = "POWERON";   break;
      case ESP_RST_EXT:       name = "EXT";       break;
      case ESP_RST_SW:        name = "SW";        break;
      case ESP_RST_PANIC:     name = "PANIC";     break;
      case ESP_RST_INT_WDT:   name = "INT_WDT";   break;
      case ESP_RST_TASK_WDT:  name = "TASK_WDT";  break;
      case ESP_RST_WDT:       name = "WDT";       break;
      case ESP_RST_DEEPSLEEP: name = "DEEPSLEEP"; break;
      case ESP_RST_BROWNOUT:  name = "BROWNOUT";  break;
      case ESP_RST_SDIO:      name = "SDIO";      break;
      // ⚠️ THE TAIL OF THE ENUM IS NOT OPTIONAL. Reason 11 (USB) is what a
      // host-side esptool reset produces, and it showed up on the very first
      // bench check -- printed as "UNKNOWN (11)", which reads exactly like
      // firmware too old to classify. On an overnight soak that would send
      // someone chasing a stale flash instead of a USB event. PWR_GLITCH and
      // CPU_LOCKUP matter for the same reason: both are real findings and
      // neither is "unknown".
      case ESP_RST_USB:       name = "USB";       break;
      case ESP_RST_JTAG:      name = "JTAG";      break;
      case ESP_RST_EFUSE:     name = "EFUSE";     break;
      case ESP_RST_PWR_GLITCH: name = "PWR_GLITCH"; break;
      case ESP_RST_CPU_LOCKUP: name = "CPU_LOCKUP"; break;
      default:                name = "UNKNOWN";   break;
    }
    Serial.printf("[boot] RESET REASON: %s (%d)\n", name, (int)rr);

    // ⭐ A FAIL MUST ARRIVE WITH ITS EVIDENCE. The reason alone says a crash
    // happened; the coredump says WHERE.
    //
    // 🐛 IT USED TO BE ERASED RIGHT HERE, after a six-frame summary. That is
    // how the soak's cycle-135 TASK_WDT lost its dump. It is now KEPT until
    // the hub fetches it (GET /api/v1/coredump) and acks that exact dump by
    // sha256 -- see coredump.h. The summary still prints on every boot a dump
    // is present, marked as possibly older than this boot.
    coredumpBegin((int)rr);
  }

  snifferBegin();
  recorderBegin();
  // Hub-link credentials from NVS, before anything that uses them. Prints
  // PROVISIONED (fingerprints only) or STANDALONE.
  credsBegin();
  g_prefs.begin("cardiag", false);
  uint8_t stored = g_prefs.getUChar("mode", CARDIAG_MODE);
  if (modeTransmits(stored)) {
    // Refuse to resume a transmitting mode unattended.
    Serial.printf("stored mode %s transmits; starting in LISTEN instead.\n",
                  modeName(stored));
    stored = MODE_LISTEN;
  }

  Serial.println("Bitrate: 500 kbit/s");
  printHelp();

  // Identity first: boot_id and device_id must exist before any packet, log
  // line, file name or API response can reference them. This moved AHEAD of
  // applyMode() in Phase B -- filenames carry boot_id, so the filestore cannot
  // open anything until the session exists, and applyMode() now opens files.
  sessionBegin();
  // A previous boot's heap-integrity failure (RTC memory), and the sample
  // the stats line and /api/v1/session report from now on (heapdiag.h).
  heapdiagBegin();
  // Lowest-trust time anchor, only if the RTC's voltage-low flag is clear.
  rtcBegin();
  // Before the boot-time sleep check below: under the ignition policy that
  // check needs the input's first sample.
  powerBegin();

  // Persistence. A mount failure is NOT fatal: rule 1 says the logger is
  // standalone, and a board that refuses to log to PSRAM because its flash is
  // unhappy would be worse than one that says so and carries on.
  //
  // ========================================================================
  // ⭐ BOUNDED, AND REMEMBERED IF IT IS NOT.
  //
  // 🐛 2026-09-25: after a 200-cycle soak this call took 187 s (a quadratic
  // directory scan), with no watchdog, because the watchdog was deliberately
  // armed only AFTER it -- to protect an automatic format that no longer
  // exists. A slower disk, or a real hang, would have held the board here
  // forever, awake on an unswitched feed with no radio up to say so.
  //
  // Now: the watchdog is armed FIRST with the boot budget FS_BOOT_WDT_S, the
  // attempt is recorded (RTC + NVS) before the start and cleared only after it
  // finishes, and BG_FAIL_LIMIT unfinished starts in a row boot SAFE MODE:
  // no filestore, radio and API up, `filestore_failed` on /api/v1/session,
  // and a person or the hub decides between retry and erase. Never a format
  // on its own.
  // ========================================================================
  static_assert(FS_BOOT_WDT_S >= WDT_TIMEOUT_S,
                "FS_BOOT_WDT_S is floored at WDT_TIMEOUT_S; see config.h");
  {
    const uint8_t prior = bootguardBegin();
    if (bgShouldSafeMode(prior)) {
      filestoreBeginSafeMode(prior);
    } else {
      bootguardArmTaskWdt(FS_BOOT_WDT_S);
      Serial.printf("[wdt] boot watchdog armed, %us, covering the filestore "
                    "start\n", (unsigned)FS_BOOT_WDT_S);
      bootguardMarkStart(prior);
      // A mount failure returns false WITHOUT clearing: it counts as a failed
      // start, so a partition that never mounts reaches safe mode instead of
      // being retried (or, as before, formatted) on every boot.
      if (filestoreBegin()) bootguardClear();
    }
  }

  // ========================================================================
  // FAILSAFE LAYER 2 -- BOOT-TIME CHECK.
  //
  // This is what catches the reset layer 1 just caused. Waking up, finding a
  // dead car, and cheerfully staying awake would turn a watchdog SAVE into
  // exactly the battery drain the watchdog fired to prevent.
  //
  // Any leftover .part from the boot that just died is closed here as a side
  // effect of the same call, so a crash artifact stops being open the moment
  // the board comes back rather than lingering until the next mode change.
  //
  // Deliberately AFTER filestoreBegin() -- it needs the scan to know what is
  // open -- and BEFORE the radio starts, because there is no point joining a
  // network on a car that left twenty minutes ago.
  //
  // ⚠ On the dev board this can only log; there is no INH path to switch. On
  // the carrier it removes power here.
  //
  // ========================================================================
  // FAILSAFE LAYER 1 -- HARDWARE TASK WATCHDOG.
  //
  // The TCAN1043**G** on the carrier has NO tINACTIVE / SWE failsafe (the A
  // variant does; ours does not), and INH sits on the UNSWITCHED OBD pin 16.
  // So nothing in hardware will ever turn this board off, and a firmware hang
  // with INH asserted is an ESP32 awake on the car battery until the battery
  // is flat. The other two layers are code and cannot help when the code is
  // what stopped running; this one can.
  //
  // Already armed (with the boot budget) above; this narrows it to the loop
  // window. There is no longer any unwatched stretch of setup(). Everything
  // slow that runs after this point feeds the watchdog as it makes progress
  // -- see the esp_task_wdt_reset() calls in filestore.cpp's retention,
  // hydration and download paths. A watchdog that fires during a legitimate
  // long operation is worse than no watchdog.
  // ========================================================================
  bootguardArmTaskWdt(WDT_TIMEOUT_S);
  Serial.printf("[wdt] task watchdog armed, %us (no hardware failsafe on "
                "the TCAN1043G -- this is the only one that survives a "
                "hang)\n", (unsigned)WDT_TIMEOUT_S);

  transceiverRequestSleep();

  pollerBegin();
  applyMode(stored, false);

  xTaskCreatePinnedToCore(canTask, "can", CAN_TASK_STACK, nullptr,
                          CAN_TASK_PRIO, &g_canTask, CAN_TASK_CORE);
  // Idle unless the mode is SELFTEST; same core as loop() (see the task).
  xTaskCreatePinnedToCore(selfTestTask, "selftest", SELFTEST_TASK_STACK,
                          nullptr, SELFTEST_TASK_PRIO, &g_stTask,
                          SELFTEST_TASK_CORE);

  // On by default: the whole point is that the board is usable with no laptop,
  // and a board that needs one to switch its radio on would defeat that.
  //
  // hublinkBegin() tries the hub network FIRST and falls back to webuiStart(),
  // so the standalone behaviour above is preserved exactly. If the radio was
  // deliberately switched off with 'w', respect that and start nothing --
  // EXCEPT in safe mode, where the radio is the only way anyone can reach the
  // board to retry or erase. A safe mode nobody can talk to is just a hang.
  if (g_prefs.getBool("ap", true) || filestoreSafeMode()) {
    hublinkBegin();
    hubstreamBegin();
  }
}

// Transmit a frame to ourselves once per second and verify it comes back.
// If TX succeeds but nothing is received, the driver is running but the
// self-reception request is not being honoured -- a config problem, not wiring.
// ---------------------------------------------------------------------------
// SELFTEST traffic generator.
//
// Emits the 14 ids from the 2026-09-08 Civic capture at their measured rates
// (see selftest_profile.h for why those numbers and what they are not).
//
// PAYLOAD SHAPE, and why it is not just a counter:
//
//   d0            rolling counter, moves EVERY frame -> the sniffer classifies
//                 it as a heartbeat and suppresses it
//   d[dlc-1]      running checksum, also every frame -> also a heartbeat
//   d1            steps once per SELFTEST_SIGNAL_STEP_MS -> the only byte that
//                 survives the filter, so it is what reaches the change log
//   rest          constant, per id
//
// That mix is the part that matters. A payload where every byte moves would
// make the heartbeat filter look like it works while never testing that a real
// signal gets through it; a payload where nothing moves would never populate
// the change log at all. Both failures were reachable with the old one-id
// workload and neither would have been visible.
// ---------------------------------------------------------------------------

static uint32_t g_stNext[SELFTEST_ID_COUNT];
static uint8_t  g_stCounter[SELFTEST_ID_COUNT];
static bool     g_stOnce[SELFTEST_ID_COUNT];
static uint32_t g_stFrames  = 0;
static uint32_t g_stTxFails = 0;
static uint32_t g_stResyncs = 0;

static void selfTestReset() {
  const uint32_t now = millis();
  for (uint16_t i = 0; i < SELFTEST_ID_COUNT; i++) {
    // Stagger the phases. Starting every id at the same instant would put all
    // 14 transmits in one loop pass forever, which is a burst pattern the real
    // bus does not have and which would hide a tx-queue problem behind a
    // permanent worst case.
    g_stNext[i]    = now + (i * 7);
    g_stCounter[i] = 0;
    g_stOnce[i]    = false;
  }
  g_stFrames = g_stTxFails = g_stResyncs = 0;
}

static void selfTestTick() {
  const uint32_t now = millis();

  for (uint16_t i = 0; i < SELFTEST_ID_COUNT; i++) {
    const SelfTestId &p = SELFTEST_IDS[i];

    if (p.periodMs == 0) {
      if (g_stOnce[i]) continue;      // emitted once per run, by design
      g_stOnce[i] = true;
    } else {
      if ((int32_t)(now - g_stNext[i]) < 0) continue;
      g_stNext[i] += p.periodMs;
      // If the scheduler fell behind (a long web request, a Wi-Fi transition),
      // do NOT try to catch up: replaying the backlog would emit a burst that
      // never happens on a real bus and would misrepresent the rate. Resync
      // and count it, so the log says how often it happened.
      if ((int32_t)(now - g_stNext[i]) > (int32_t)p.periodMs) {
        g_stNext[i] = now + p.periodMs;
        g_stResyncs++;
      }
    }

    twai_message_t tx = {};     // zero-init: clears extd/rtr/ss/dlc_non_comp
    tx.identifier       = p.id;
    tx.self             = 1;    // self-reception request
    tx.data_length_code = p.dlc;

    const uint8_t ctr = g_stCounter[i]++;
    tx.data[0] = ctr;
    if (p.dlc > 2) tx.data[1] = (uint8_t)((now / SELFTEST_SIGNAL_STEP_MS) + i);
    for (uint8_t b = 2; b + 1 < p.dlc; b++) tx.data[b] = (uint8_t)(p.id + b);
    if (p.dlc > 1) {
      uint8_t sum = 0;
      for (uint8_t b = 0; b + 1 < p.dlc; b++) sum = (uint8_t)(sum + tx.data[b]);
      tx.data[p.dlc - 1] = (uint8_t)(~sum);
    }

    // Non-blocking. At ~237 frames/s a blocking transmit would stall loop()
    // behind the tx queue, which would slow the web server and the UDP stream
    // -- the very things this workload exists to exercise. A refused frame is
    // counted instead, and a rising count is a real finding.
    if (canTransmit(&tx, 0) != ESP_OK) g_stTxFails++;
    else g_stFrames++;
  }
}

// ---------------------------------------------------------------------------
// SELFTEST RUNS IN ITS OWN TASK, LIKE A REAL BUS.
//
// 🐛 WHY (2026-09-25). selfTestTick() used to be called from loop(), so any
// loop() stall -- an 8 s Wi-Fi join, a slow HTTP client -- stopped the
// board's own loopback traffic. On a car the bus keeps talking whatever
// loop() is doing; on the bench it went silent, the filestore read >= 3 s of
// silence as key-off and closed every file, and the 200-cycle soak ended with
// 686 ~5 KB files. A bench workload that pauses when the firmware is busy
// also hides exactly the stalls a soak is meant to find.
//
// Same core as loop(), so the pause handshake with canPause() needs no
// cross-core ordering: `g_stIdle = false` is published BEFORE the pause flag
// is re-read, so canPause() can never see "idle" while a tick is starting.
// ---------------------------------------------------------------------------
static void selfTestTask(void *) {
  for (;;) {
    g_stIdle = false;
    if (g_canPause || !g_twaiUp || g_mode != MODE_SELFTEST) {
      g_stIdle = true;
      vTaskDelay(pdMS_TO_TICKS(5));
      continue;
    }
    selfTestTick();
    vTaskDelay(pdMS_TO_TICKS(SELFTEST_TASK_PERIOD_MS));
  }
}

// ---------------------------------------------------------------------------
// LOOP LATENCY. The non-blocking join's promise is "no call in loop() blocks
// more than ~100 ms"; this is how that is checked instead of believed.
// Max pass since boot, which stage was slowest in that pass, and how many
// passes went over 100 ms. On /api/v1/session ("loop") and in the hublink
// stats line the soak parses.
// ---------------------------------------------------------------------------
#define LOOP_SLOW_US 100000u

static LoopStats g_loopStats = {0, 0, "", 0, 0};
static LoopStats g_loopWin[2] = {{0, 0, "", 0, 0}, {0, 0, "", 0, 0}};

const LoopStats *cardiagLoopStats() { return &g_loopStats; }

LoopStats cardiagLoopTakeWindow(LoopWindowId w) {
  const LoopStats out = g_loopWin[w];
  g_loopWin[w] = {0, 0, "", 0, 0};
  return out;
}

// ---------------------------------------------------------------------------
// Loop stack margin (stackguard.h). The high-water mark is the task's lowest
// margin ever, so a 1 s sample still catches a peak between samples.
// ---------------------------------------------------------------------------
static StackGuard g_stackGuard = {UINT32_MAX, false};
static uint32_t   g_stackLastMs = 0;

static void stackGuardTick(uint32_t now) {
  if (now - g_stackLastMs < 1000) return;
  g_stackLastMs = now;
  const uint32_t freeB = uxTaskGetStackHighWaterMark(nullptr);  // bytes on ESP-IDF
  if (stackGuardSample(&g_stackGuard, freeB, STACKGUARD_MARGIN_BYTES)) {
    Serial.printf("[stack] WARNING: loop task stack margin down to %lu B "
                  "(warn below %u B). A large local in a handler? See "
                  "stackguard.h.\n",
                  (unsigned long)freeB, (unsigned)STACKGUARD_MARGIN_BYTES);
  }
}

uint32_t cardiagLoopStackFreeMin() { return g_stackGuard.minFree; }

// ---------------------------------------------------------------------------
// CAN controller recovery (canrecov.h). Runs on the loop task, once a second,
// while the driver is up. RESTART is applyMode() with the current mode, which
// re-derives the TWAI mode from the TX gate: recovery never transmits and never
// opens the gate.
// ---------------------------------------------------------------------------
static CanRecov g_canRecov;
static bool     g_canRecovInit = false;
static uint32_t g_canRecovLastMs = 0;

static uint8_t canBusStateOf(twai_state_t s) {
  switch (s) {
    case TWAI_STATE_RUNNING:    return CANBUS_RUNNING;
    case TWAI_STATE_BUS_OFF:    return CANBUS_BUS_OFF;
    case TWAI_STATE_RECOVERING: return CANBUS_RECOVERING;
    default:                    return CANBUS_STOPPED;
  }
}

static void canRecoveryTick(uint32_t now) {
  if (!g_canRecovInit) {
    canRecovInit(&g_canRecov, now);
    g_canRecovInit = true;
  }
  if (now - g_canRecovLastMs < 1000) return;
  g_canRecovLastMs = now;
  twai_status_info_t st;
  if (twai_get_status_info(&st) != ESP_OK) return;
  const uint8_t state = canBusStateOf(st.state);
  const CanRecovAction a = canRecovStep(&g_canRecov, state, st.tx_error_counter,
                                        canTxFailed(), now);
  if (a == CANRECOV_NONE) return;
  Serial.printf("[can] %s: state=%s tec=%lu rec=%lu bus_err=%lu txfail=%lu "
                "(action #%lu; next no sooner than +%lu ms)\n",
                a == CANRECOV_RECOVER ? "bus-off, initiating recovery"
                                      : "restarting the TWAI driver",
                canBusStateName(state), (unsigned long)st.tx_error_counter,
                (unsigned long)st.rx_error_counter,
                (unsigned long)st.bus_error_count,
                (unsigned long)canTxFailed(),
                (unsigned long)g_canRecov.recoveries,
                (unsigned long)(g_canRecov.nextAllowedMs - now));
  if (a == CANRECOV_RECOVER) {
    const esp_err_t err = twai_initiate_recovery();
    if (err != ESP_OK) {
      Serial.printf("[can] twai_initiate_recovery: %s\n", esp_err_to_name(err));
    }
  } else {
    applyMode(g_mode, false);
  }
}

CanBusInfo cardiagCanBus() {
  CanBusInfo i = {g_twaiUp, CANBUS_STOPPED, 0, 0, g_canRecov.recoveries,
                  g_canRecov.lastAction, g_canRecov.lastActionMs};
  if (g_twaiUp) {
    twai_status_info_t st;
    if (twai_get_status_info(&st) == ESP_OK) {
      i.state = canBusStateOf(st.state);
      i.tec = st.tx_error_counter;
      i.rec = st.rx_error_counter;
    }
  }
  return i;
}

static void loopNote(LoopStats &s, uint32_t pass, const char *slow,
                     uint32_t slowUs) {
  s.passes++;
  if (pass > LOOP_SLOW_US) s.over100ms++;
  if (pass > s.maxUs) {
    s.maxUs = pass;
    s.maxStage = slow;
    s.maxStageUs = slowUs;
  }
}

// Times one stage and remembers the slowest stage of this pass.
#define LOOP_STAGE(name, stmt)                                  \
  do {                                                          \
    const uint32_t _t = micros();                               \
    stmt;                                                       \
    const uint32_t _d = micros() - _t;                          \
    if (_d > slowUs) { slowUs = _d; slow = (name); }            \
  } while (0)

static void loopAccount(uint32_t t0, const char *slow, uint32_t slowUs) {
  const uint32_t pass = micros() - t0;
  loopNote(g_loopWin[LOOP_WIN_API], pass, slow, slowUs);
  loopNote(g_loopWin[LOOP_WIN_LOG], pass, slow, slowUs);
  const uint32_t prevMax = g_loopStats.maxUs;
  loopNote(g_loopStats, pass, slow, slowUs);
  if (pass > prevMax) {
    // Loud only past the budget, and only when the record moves, so a
    // healthy board says nothing and a regression says what and where.
    if (pass > LOOP_SLOW_US) {
      Serial.printf("[loop] new max pass %lu ms; slowest stage %s %lu ms\n",
                    (unsigned long)(pass / 1000), slow,
                    (unsigned long)(slowUs / 1000));
    }
  }
}

// IGNITION POLICY, once per loop() pass.
//   * Ignition OFF: a transmitting mode drops to LISTEN (the TX gate already
//     refuses every frame; this also stops NORMAL mode ACKing).
//   * OFF long enough: close -> SAFE TO CUT POWER -> go-to-sleep, re-issued
//     every IGN_RESLEEP_MS while the board is still awake.
//   * Backstop: OFF for CAN_MAX_AWAKE_MS and still awake -> forced sequence.
static void ignitionPowerTick() {
  static uint32_t lastCmdMs = 0;
  static bool commanded = false;
  static uint32_t lastBackstopMs = 0;
  static bool wasOn = true;
  if (powerIgnitionOn()) {
    commanded = false;
    // ON edge: bring back the mode the OFF dropped, if the gate allows it.
    if (!wasOn) {
      const uint8_t m = modeRestoreOnOn(g_modeRestore, canTxAllowed());
      if (m != MODE_RESTORE_NONE && m != g_mode) {
        Serial.printf("[power] ignition back on: restoring %s\n", modeName(m));
        applyMode(m, false);
      }
    }
    wasOn = true;
    return;
  }
  wasOn = false;
  if (modeTransmits(g_mode)) {
    Serial.printf("[power] ignition off: %s -> LISTEN (no TX while off; "
                  "restored if it comes back on)\n", modeName(g_mode));
    modeRestoreOnOff(g_modeRestore, g_mode, true);
    applyMode(MODE_LISTEN, false);
  }
  const uint32_t now = millis();
  const uint32_t off = powerQuietNowMs();
  if (CAN_MAX_AWAKE_MS && off >= CAN_MAX_AWAKE_MS) {
    if (!lastBackstopMs || now - lastBackstopMs >= IGN_RESLEEP_MS) {
      lastBackstopMs = now ? now : 1;
      char why[64];
      snprintf(why, sizeof(why), "ignition off %lus and still awake",
               (unsigned long)(off / 1000));
      transceiverForceSleep(why);
    }
    return;
  }
  if (off < powerThresholdsNow().sleepMs) return;
  if (commanded && now - lastCmdMs < IGN_RESLEEP_MS) return;
  commanded = true;
  lastCmdMs = now;
  transceiverRequestSleep();
}

void loop() {
  const uint32_t t0 = micros();
  const char *slow = "";
  uint32_t slowUs = 0;

  // Layer 1: feed the watchdog. If loop() stops running, the chip resets and
  // layer 2 decides what to do about it on the way back up.
  esp_task_wdt_reset();

  // FAILSAFE LAYER 3 -- MAX-AWAKE BACKSTOP. Checked every pass and cheap: it
  // is two integer comparisons until the bus has actually been quiet for
  // CAN_MAX_AWAKE_MS. transceiverRequestSleep() owns the invariant, including
  // closing any file that is somehow still open at the backstop.
  // The clock is the power policy's (power.h): bus silence, or ignition-off
  // time -- never bus silence under the ignition policy.
  powerLoop();
  if (powerPolicy() == POWER_IGNITION) {
    ignitionPowerTick();
  } else {
    const uint32_t sleepMs = powerThresholdsNow().sleepMs;
    if (sleepMs && powerQuietNowMs() >= sleepMs) transceiverRequestSleep();
  }

  LOOP_STAGE("keys",      handleKeys());
  LOOP_STAGE("button",    handleButton());
  LOOP_STAGE("webui",     webuiLoop());
  LOOP_STAGE("hublink",   hublinkLoop());
  LOOP_STAGE("hubstream", hubstreamLoop());
  LOOP_STAGE("filestore", filestoreLoop());
  // millis() wraps at ~49.7 d; this closes the session and starts a new
  // boot_id so relative time stays monotonic within a session.
  LOOP_STAGE("session", if (sessionTick()) hubstreamRequestFullSnapshot());
  // Lines other tasks queued (canTask frames, ESP-IDF logs), written whole.
  LOOP_STAGE("log", logqDrain(LOGQ_DRAIN_PER_PASS));
  LOOP_STAGE("heap", heapdiagLoop());
  stackGuardTick(millis());

  if (g_twaiUp) LOOP_STAGE("canrecov", canRecoveryTick(millis()));

  if (!g_twaiUp) {
    loopAccount(t0, slow, slowUs);
    delay(10);
    return;
  }

  // Receiving happens in canTask. This loop only transmits, prints and serves.
  // Non-blocking: match queued replies, retire a timeout, send the next due
  // request. Never waits on the bus.
  if (g_mode == MODE_POLL) LOOP_STAGE("poll", pollerTick());

  // SELFTEST transmits from selfTestTask(), not from here -- see above.

  const uint32_t now      = millis();
  const uint32_t interval =
      (g_mode == MODE_SNIFF) ? SNIFF_PRINT_INTERVAL_MS : STATS_INTERVAL_MS;

  if (now - g_lastStatsMs >= interval) {
    twai_status_info_t st;
    twai_get_status_info(&st);

    if (g_mode == MODE_POLL) {
      pollerPrintStats();
    } else if (g_mode == MODE_SNIFF) {
      if (!g_paused) {
        snifferPrint(g_frames, st.rx_missed_count, st.bus_error_count);
      }
    } else {
      const uint32_t elapsed = now - g_lastStatsMs;
      const uint32_t fps     = (g_frames - g_framesLastTick) * 1000UL / elapsed;

      Serial.printf(
          "-- %lu fps | %lu total | %u unique IDs | rx_q=%lu missed=%lu "
          "overrun=%lu bus_err=%lu tx_err=%lu\n",
          (unsigned long)fps,
          (unsigned long)g_frames,
          g_uniqueIds,
          (unsigned long)st.msgs_to_rx,
          (unsigned long)st.rx_missed_count,
          (unsigned long)st.rx_overrun_count,
          (unsigned long)st.bus_error_count,
          (unsigned long)st.tx_error_counter);

      if (g_mode == MODE_SELFTEST) {
        Serial.printf("-- selftest tx=%lu txfail=%lu resync=%lu | "
                      "udp pkts=%lu recs=%lu fast_pkts=%lu fast_recs=%lu\n",
                      (unsigned long)g_stFrames,
                      (unsigned long)g_stTxFails,
                      (unsigned long)g_stResyncs,
                      (unsigned long)hubstreamPacketsSent(),
                      (unsigned long)hubstreamRecordsSent(),
                      (unsigned long)hubstreamFastPacketsSent(),
                      (unsigned long)hubstreamFastRecordsSent());
      }

      g_framesLastTick = g_frames;
    }

    g_lastStatsMs = now;
  }

  loopAccount(t0, slow, slowUs);
  delay(1);
}
