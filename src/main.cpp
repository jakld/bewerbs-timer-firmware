#include <Arduino.h>
#include <WiFi.h>
#include <ESPAsyncWebServer.h>
#include <AsyncTCP.h>
#include <ArduinoJson.h>
#include "esp_timer.h"
#if __has_include("secrets.h")
#include "secrets.h"            // optional, gitignored: own WIFI_AP_PASS
#endif

// ============================ Config ============================
#define BUTTON_PIN 27
// LiPo voltage: the Feather ESP32 V2 routes VBAT through a 1:2 divider to GPIO 35.
#define BATT_PIN BATT_MONITOR

static const char* AP_SSID = "BewerbsTimer";
// WPA2-PSK. Must stay >= 8 chars: a shorter passphrase makes softAP() FAIL
// (no AP at all) rather than silently fall back to an open network.
// Public default (shown in the app's help text); override it in include/secrets.h.
#ifndef WIFI_AP_PASS
#define WIFI_AP_PASS "bewerbstimer"
#endif
static const char* AP_PASS = WIFI_AP_PASS;
static_assert(sizeof(WIFI_AP_PASS) - 1 >= 8, "WIFI_AP_PASS needs at least 8 characters");

// All time math is in microseconds. 1/100 s target = 10'000 us.
static const int64_t DEBOUNCE_US  = 10000;     // 10 ms  contact debounce
static const int64_t LONGPRESS_US = 1500000;   // 1.5 s  long press -> reset display (never while running)
static const int64_t ARM_TIMEOUT_US = 25000000; // 25 s: must outlast the app's 18 s force-start

// ============================ Server ============================
AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

// ============================ Timer state =======================
// Single source of truth. Mutated ONLY from the loop() task (see queue below).
// Read from the async task in broadcastState() -> guarded by stateMux.
// ARMING = a start signal is playing on the phone(s); the run has not begun.
enum TimerState { IDLE, ARMING, RUNNING };
portMUX_TYPE stateMux = portMUX_INITIALIZER_UNLOCKED;

TimerState timerState = IDLE;
int64_t    startTs    = 0;     // esp_timer us at the moment the timer started
int64_t    lastResult = 0;     // last measured elapsed us (for clients that join after a stop)
int64_t    lastStopTs = 0;     // instant of the last stop (re-acked to retried stop commands)
bool       hasResult  = false;
bool       prerollEnabled = true;  // authoritative copy of the app's "Startsignal" toggle

// Arm deadline: only ever touched from the loop() task.
int64_t armDeadline = 0;

// ============================ Command queue =====================
// Phone commands arrive on the async task; we hand them to loop() so that
// exactly one task ever mutates timer state. (ping/pong is answered inline.)
enum CmdKind { CMD_START, CMD_STOP, CMD_RESET, CMD_SET_PREROLL, CMD_GET_STATE, CMD_ARMING, CMD_ARM_CANCEL, CMD_GET_BATTERY };
struct Cmd {
  CmdKind  kind;
  uint32_t clientId;   // ws client that sent it (0 = physical button / none)
  int64_t  reqId;      // client-chosen request id, echoed in the ack; -1 = none
  bool     value;      // payload for CMD_SET_PREROLL
};
QueueHandle_t cmdQ;

// ============================ ISR edge capture ==================
// The first falling edge is the true contact instant. Capturing it in the ISR
// makes the recorded timestamp immune to loop jitter (ws.cleanupClients, etc.).
volatile int64_t edgeTs = 0;
volatile bool    edgePending = false;
portMUX_TYPE     edgeMux = portMUX_INITIALIZER_UNLOCKED;

void IRAM_ATTR onFallingEdge() {
  portENTER_CRITICAL_ISR(&edgeMux);
  if (!edgePending) {                 // latch the FIRST edge until loop consumes it
    edgeTs = esp_timer_get_time();
    edgePending = true;
  }
  portEXIT_CRITICAL_ISR(&edgeMux);
}

// ============================ Button SM (loop) ==================
enum BtnPhase { WAIT_PRESS, DEBOUNCE_PRESS, HELD };
BtnPhase btnPhase = WAIT_PRESS;
int64_t  pressTs = 0;          // accepted press instant (from ISR) -> used as event timestamp
int64_t  debounceStart = 0;
bool     pressHandled = false; // this press already acted (stop or long-press reset); ignore the rest of it

// ============================ Helpers ===========================
static inline int64_t nowUs() { return esp_timer_get_time(); }

static void sendJson(AsyncWebSocketClient* client, JsonDocument& doc) {
  String out;
  serializeJson(doc, out);
  if (client) client->text(out);
  else        ws.textAll(out);
}

// Reply to the client a queued command came from (it may have disconnected).
static void sendToClient(uint32_t clientId, JsonDocument& doc) {
  if (clientId == 0) return;
  AsyncWebSocketClient* c = ws.client(clientId);
  if (c) sendJson(c, doc);
}

static inline TimerState currentState() {
  portENTER_CRITICAL(&stateMux);
  TimerState s = timerState;
  portEXIT_CRITICAL(&stateMux);
  return s;
}

// ---- state transitions: called ONLY from loop() task ----

static void doArmCancel() {
  bool changed = false;
  portENTER_CRITICAL(&stateMux);
  if (timerState == ARMING) { timerState = IDLE; changed = true; }
  portEXIT_CRITICAL(&stateMux);
  if (!changed) return;

  JsonDocument doc; doc["type"] = "armCancel";
  sendJson(nullptr, doc);
  Serial.println("ARM CANCEL");
}

static void doStart(int64_t ts, uint32_t clientId, int64_t reqId) {
  bool changed = false; int64_t curStart = 0;
  portENTER_CRITICAL(&stateMux);
  if (timerState != RUNNING) { startTs = ts; hasResult = false; timerState = RUNNING; changed = true; }
  curStart = startTs;
  portEXIT_CRITICAL(&stateMux);

  JsonDocument doc; doc["type"] = "started"; doc["ts"] = curStart;
  if (reqId >= 0) doc["reqId"] = reqId;

  if (changed) {
    sendJson(nullptr, doc);
    Serial.printf("START @ %lld us\n", curStart);
  } else {
    // Already running: a retried/racing phone start. Re-ack the original start
    // to the requester only, so its pending request resolves without a restart.
    sendToClient(clientId, doc);
  }
}

static void doStop(int64_t ts, uint32_t clientId, int64_t reqId) {
  bool changed = false, wasArming = false, haveOld = false;
  int64_t elapsed = 0, oldTs = 0, oldElapsed = 0;

  portENTER_CRITICAL(&stateMux);
  if (timerState == RUNNING) {
    elapsed = ts - startTs;
    if (elapsed < 0) elapsed = 0;     // guard against clock weirdness
    lastResult = elapsed; lastStopTs = ts; hasResult = true; timerState = IDLE; changed = true;
  } else if (timerState == ARMING) {
    timerState = IDLE; wasArming = true;   // stop during the start signal = abort
  } else if (hasResult) {
    haveOld = true; oldTs = lastStopTs; oldElapsed = lastResult;
  }
  portEXIT_CRITICAL(&stateMux);

  if (changed) {
    JsonDocument doc; doc["type"] = "stopped"; doc["ts"] = ts; doc["elapsed_us"] = elapsed;
    if (reqId >= 0) doc["reqId"] = reqId;
    sendJson(nullptr, doc);
    Serial.printf("STOP  @ %lld us  elapsed=%lld us\n", ts, elapsed);
  } else if (wasArming) {
    JsonDocument doc; doc["type"] = "armCancel";
    sendJson(nullptr, doc);
    Serial.println("ARM CANCEL (stop during arming)");
  } else if (haveOld) {
    // Already stopped: re-ack the recorded result to the requester (retry-safe).
    JsonDocument doc; doc["type"] = "stopped"; doc["ts"] = oldTs; doc["elapsed_us"] = oldElapsed;
    if (reqId >= 0) doc["reqId"] = reqId;
    sendToClient(clientId, doc);
  }
}

static void doReset(int64_t reqId) {
  bool wasArming = false;
  portENTER_CRITICAL(&stateMux);
  wasArming = (timerState == ARMING);
  timerState = IDLE; startTs = 0; lastResult = 0; lastStopTs = 0; hasResult = false;
  portEXIT_CRITICAL(&stateMux);

  if (wasArming) {
    JsonDocument c; c["type"] = "armCancel";
    sendJson(nullptr, c);
  }
  JsonDocument doc; doc["type"] = "reset";
  if (reqId >= 0) doc["reqId"] = reqId;
  sendJson(nullptr, doc);
  Serial.println("RESET");
}

static void doSetPreroll(bool value, int64_t reqId) {
  portENTER_CRITICAL(&stateMux);
  prerollEnabled = value;
  portEXIT_CRITICAL(&stateMux);

  // Broadcast so every phone's cached copy follows (last write wins).
  JsonDocument doc; doc["type"] = "preroll"; doc["value"] = value;
  if (reqId >= 0) doc["reqId"] = reqId;
  sendJson(nullptr, doc);
  Serial.printf("PREROLL = %s\n", value ? "on" : "off");
}

// Ask the connected app(s) to run their start-signal sequence. The timer is NOT
// started here: the phone plays the start audio and only then sends `start`, so
// the run begins exactly when the signal finishes. We sit in ARMING with a
// deadline in case every phone dies mid-playback.
static void doArm() {
  portENTER_CRITICAL(&stateMux);
  timerState = ARMING;
  portEXIT_CRITICAL(&stateMux);
  armDeadline = nowUs() + ARM_TIMEOUT_US;

  JsonDocument doc; doc["type"] = "armRequest";
  sendJson(nullptr, doc);
  Serial.println("ARM REQUEST (button) -> waiting for app start");
}

// A phone announced it began playing the start signal (phone-initiated preroll).
// Enter/refresh ARMING so the physical button can cancel it and the deadline
// backstop applies.
// Battery voltage in mV, averaged over a few samples (the ADC is noisy). The app
// turns it into a percentage. On USB power without a battery this reads ~4.2 V.
static uint32_t batteryMillivolts() {
  uint32_t sum = 0;
  for (int i = 0; i < 16; i++) sum += analogReadMilliVolts(BATT_PIN);
  return sum / 16 * 2;                       // undo the 1:2 divider
}

static void doBattery(uint32_t clientId, int64_t reqId) {
  JsonDocument doc; doc["type"] = "battery"; doc["mv"] = batteryMillivolts();
  if (reqId >= 0) doc["reqId"] = reqId;
  sendToClient(clientId, doc);
}

static void doPhoneArming() {
  bool ok = false;
  portENTER_CRITICAL(&stateMux);
  if (timerState != RUNNING) { timerState = ARMING; ok = true; }
  portEXIT_CRITICAL(&stateMux);
  if (ok) armDeadline = nowUs() + ARM_TIMEOUT_US;
}

// Snapshot current state for a freshly connected client / getState request.
static void broadcastState(AsyncWebSocketClient* client, int64_t reqId = -1) {
  TimerState s; int64_t st, lr; bool hr, pre;
  portENTER_CRITICAL(&stateMux);
  s = timerState; st = startTs; lr = lastResult; hr = hasResult; pre = prerollEnabled;
  portEXIT_CRITICAL(&stateMux);

  JsonDocument doc;
  doc["type"]    = "state";
  doc["running"] = (s == RUNNING);
  doc["arming"]  = (s == ARMING);
  doc["preroll"] = pre;
  doc["startTs"] = st;
  doc["now"]     = nowUs();
  if (hr && s != RUNNING) doc["lastResult"] = lr;
  if (reqId >= 0) doc["reqId"] = reqId;
  sendJson(client, doc);
}

// ============================ WebSocket =========================
void onWsEvent(AsyncWebSocket* s, AsyncWebSocketClient* client,
               AwsEventType type, void* arg, uint8_t* data, size_t len) {
  switch (type) {
    case WS_EVT_CONNECT:
      Serial.printf("Client %u connected\n", client->id());
      broadcastState(client);                 // immediately sync the new client's display
      break;

    case WS_EVT_DISCONNECT:
      Serial.printf("Client %u disconnected\n", client->id());
      break;

    case WS_EVT_DATA: {
      AwsFrameInfo* info = (AwsFrameInfo*)arg;
      if (!(info->final && info->index == 0 && info->len == len)) return; // ignore fragmented
      JsonDocument doc;
      if (deserializeJson(doc, data, len)) return;                        // ignore malformed
      const char* cmd = doc["cmd"] | "";

      // ping/pong: answered inline for the lowest possible latency (read-only).
      if (strcmp(cmd, "ping") == 0) {
        JsonDocument r; r["type"] = "pong"; r["id"] = doc["id"].as<long long>(); r["esp"] = nowUs();
        sendJson(client, r);
        return;
      }

      // Everything that mutates state is queued to the loop() task.
      Cmd c;
      if      (strcmp(cmd, "start")      == 0) c.kind = CMD_START;
      else if (strcmp(cmd, "stop")       == 0) c.kind = CMD_STOP;
      else if (strcmp(cmd, "reset")      == 0) c.kind = CMD_RESET;
      else if (strcmp(cmd, "setPreroll") == 0) c.kind = CMD_SET_PREROLL;
      else if (strcmp(cmd, "getState")   == 0) c.kind = CMD_GET_STATE;
      else if (strcmp(cmd, "arming")     == 0) c.kind = CMD_ARMING;
      else if (strcmp(cmd, "armCancel")  == 0) c.kind = CMD_ARM_CANCEL;
      else if (strcmp(cmd, "getBattery") == 0) c.kind = CMD_GET_BATTERY;
      else return;

      c.clientId = client->id();
      c.reqId    = doc["reqId"].is<long long>() ? doc["reqId"].as<long long>() : -1;
      c.value    = doc["value"] | false;
      xQueueSend(cmdQ, &c, 0);
      break;
    }
    default: break;
  }
}

// ============================ Setup / Loop ======================
void setup() {
  Serial.begin(115200);

  pinMode(BUTTON_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), onFallingEdge, FALLING);

  cmdQ = xQueueCreate(8, sizeof(Cmd));

  WiFi.mode(WIFI_AP);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);            // max power
  // max_conn=1: a second device's association attempt is rejected by the AP
  // while the first stays connected (looks like a wrong password to the
  // second device — the AP layer cannot signal "slot full").
  WiFi.softAP(AP_SSID, AP_PASS, 6, 0, 1);         // ssid, pass, channel, hidden, max_conn

  Serial.println("\n--- BewerbsTimer AP Started (WPA2, max 1 client) ---");
  Serial.print("SSID: "); Serial.println(AP_SSID);
  Serial.print("IP:   "); Serial.println(WiFi.softAPIP());

  ws.onEvent(onWsEvent);
  server.addHandler(&ws);
  server.begin();
  Serial.println("WebSocket server started on /ws");
}

void loop() {
  ws.cleanupClients();

  // ---- 1) drain phone commands (single mutator: this task only) ----
  Cmd c;
  while (xQueueReceive(cmdQ, &c, 0) == pdTRUE) {
    switch (c.kind) {
      case CMD_START:       doStart(nowUs(), c.clientId, c.reqId); break;
      case CMD_STOP:        doStop(nowUs(),  c.clientId, c.reqId); break;
      case CMD_RESET:       doReset(c.reqId);                      break;
      case CMD_SET_PREROLL: doSetPreroll(c.value, c.reqId);        break;
      case CMD_GET_STATE: {
        AsyncWebSocketClient* cl = ws.client(c.clientId);
        if (cl) broadcastState(cl, c.reqId);   // requester may already be gone
        break;
      }
      case CMD_ARMING:      doPhoneArming();                       break;
      case CMD_ARM_CANCEL:  doArmCancel();                         break;
      case CMD_GET_BATTERY: doBattery(c.clientId, c.reqId);        break;
    }
  }

  // ---- 2) arm deadline: no phone finished its start signal in time ----
  if (currentState() == ARMING && nowUs() > armDeadline) {
    Serial.println("ARM TIMEOUT");
    doArmCancel();
  }

  // ---- 3) consume the latched falling edge from the ISR ----
  bool haveEdge = false; int64_t capTs = 0;
  portENTER_CRITICAL(&edgeMux);
  if (edgePending) { haveEdge = true; capTs = edgeTs; edgePending = false; }
  portEXIT_CRITICAL(&edgeMux);

  bool    down = (digitalRead(BUTTON_PIN) == LOW);
  int64_t now  = nowUs();

  // ---- 4) button state machine ----
  switch (btnPhase) {
    case WAIT_PRESS:
      if (haveEdge && down) {                 // first falling edge of a new press
        pressTs       = capTs;                // <-- accurate, ISR-captured instant
        debounceStart = now;
        pressHandled  = false;
        btnPhase      = DEBOUNCE_PRESS;
      }
      break;

    case DEBOUNCE_PRESS:
      if (!down) {                            // bounced back high -> not a real press
        btnPhase = WAIT_PRESS;
      } else if (now - debounceStart >= DEBOUNCE_US) {
        btnPhase = HELD;                      // confirmed genuine press
        // While running, a press is always the stop — acted on right away, at the
        // true press instant (finish line), however long the button is then held.
        // The rest of this press (long-press reset, release) is ignored.
        if (currentState() == RUNNING) {
          doStop(pressTs, 0, -1);
          pressHandled = true;
        }
      }
      break;

    case HELD:
      if (down) {
        if (!pressHandled && (now - pressTs) >= LONGPRESS_US) {
          doReset(-1);                        // long press -> reset display (instant feedback)
          pressHandled = true;
        }
      } else {                                // released
        if (!pressHandled) {                  // genuine short press
          TimerState s; bool hr;
          portENTER_CRITICAL(&stateMux); s = timerState; hr = hasResult; portEXIT_CRITICAL(&stateMux);
          switch (s) {
            case RUNNING:
              // Not running when the press began (that case stopped at the press) —
              // a phone started the run while the button was held: not a stop.
              break;
            case ARMING:
              doArmCancel();                  // press during the start signal aborts it
              break;
            case IDLE:
              if (hr) {
                // A result is still showing: short press must NOT restart.
                // Only long-press reset (or reset from the phone) re-arms.
              } else if (prerollEnabled && ws.count() > 0) {
                doArm();                      // phones play the signal, then send `start`
              } else {
                doStart(pressTs, 0, -1);      // preroll off or standalone -> start immediately
              }
              break;
          }
        }
        btnPhase = WAIT_PRESS;
      }
      break;
  }
}
