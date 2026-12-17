#include <Arduino.h>
#include <ESP8266WiFi.h>
#include <ESP8266WebServer.h>
#include <EEPROM.h>
#include <espnow.h>

// =====================================================================
// FLA Timer MASTER (ESP8266)
// Board: NodeMCU 1.0 (ESP-12E Module)
//
// Funktionen:
//   - Zeitmessung mit START, Zwischenzeit 1, Zwischenzeit 2, STOPP, Reset
//   - lokaler START (D1) und STOPP (D2) per Interrupt
//   - ESP-NOW Empfang von Remote-Ereignissen ueber eine Warteschlange
//   - ESP-NOW Protokoll v2: ACK an das Remote, Heartbeat, Latenzkorrektur
//     (abwaertskompatibel zu Remotes mit Protokoll v1)
//   - Online-/Offline-Anzeige der Remotes auf der Webseite
//   - EEPROM: letzte 5 Laeufe, Top 5, Kommentare
//   - Smartphone-Zeitsynchronisation, Bestzeit-Popup, Status-LED
//   - Deep Sleep nach Inaktivitaet (Aufwecken per Reset oder Stromtrennung)
//
// Protokollbeschreibung: docs/espnow_protocol.md
// =====================================================================

// ---------------------------------------------------------------------
// Konfiguration
// ---------------------------------------------------------------------
constexpr char AP_SSID[] = "FLA-Timer";
constexpr char AP_PASSWORD[] = "12345678";
constexpr uint8_t WIFI_CHANNEL = 1;  // ESP-NOW und Access Point muessen denselben Kanal nutzen

constexpr uint8_t PIN_START = D1;
constexpr uint8_t PIN_STOP = D2;

constexpr uint32_t BUTTON_LOCKOUT_US = 15000;   // erste Flanke zaehlt, danach 15 ms sperren
constexpr uint32_t REMOTE_OFFLINE_MS = 15000;   // 3 verpasste Heartbeats (Remote sendet alle 5 s)
constexpr uint32_t MAX_EVENT_AGE_US = 10000000; // groessere Alterswerte gelten als ungueltig
constexpr uint32_t SLEEP_MS = 300000;           // 5 Minuten ohne Bedienung -> Deep Sleep

constexpr uint16_t EEPROM_SIZE = 2048;
constexpr uint32_t EEPROM_MAGIC = 0x464C4132;
constexpr uint16_t EEPROM_VERSION = 2;
constexpr uint8_t MAX_RUNS = 5;

// ---------------------------------------------------------------------
// ESP-NOW Protokoll
// ---------------------------------------------------------------------
enum EventType : uint8_t {
  EVENT_START = 1,
  EVENT_SPLIT1 = 2,
  EVENT_SPLIT2 = 3,
  EVENT_STOP = 4,
  EVENT_HEARTBEAT = 100,
  EVENT_ACK = 200
};

enum AckResult : uint8_t {
  ACK_ACCEPTED = 0,      // Ereignis wurde fuer die Zeitmessung verwendet
  ACK_IGNORED = 1,       // empfangen, aber im aktuellen Zustand nicht gueltig (z. B. STOPP ohne Lauf)
  ACK_HEARTBEAT_OK = 2,  // Heartbeat empfangen, Master ist erreichbar
  ACK_UNKNOWN_EVENT = 3  // unbekannter eventType
};

constexpr uint16_t PROTOCOL_MAGIC = 0x4654;  // "FT"
constexpr uint8_t PROTOCOL_VERSION = 2;

// Protokoll v1 (aktuelle Slave-Firmware), 10 Byte. Wird weiterhin akzeptiert, ohne ACK.
struct __attribute__((packed)) RemotePacketV1 {
  uint32_t packetId;
  uint8_t eventType;
  uint8_t senderId;
  uint32_t remoteMicros;
};

// Protokoll v2, 20 Byte.
struct __attribute__((packed)) RemotePacketV2 {
  uint16_t magic;         // PROTOCOL_MAGIC
  uint8_t version;        // PROTOCOL_VERSION
  uint8_t eventType;      // EventType
  uint8_t senderId;       // Stationsnummer des Remotes
  uint8_t attempt;        // 0 = erster Versand, 1.. = Wiederholung
  uint32_t packetId;      // gleich fuer alle Wiederholungen eines Ereignisses
  uint32_t remoteMicros;  // micros() beim Tastendruck (fuer spaetere Uhrensynchronisation)
  uint32_t ageUs;         // micros() beim Senden minus remoteMicros
  uint16_t batteryMv;     // Batteriespannung in mV, 0 = unbekannt
};

// Antwort des Masters an das Remote, 12 Byte.
struct __attribute__((packed)) AckPacket {
  uint16_t magic;
  uint8_t version;
  uint8_t eventType;  // EVENT_ACK
  uint8_t senderId;   // Empfaenger-Remote
  uint8_t result;     // AckResult
  uint8_t raceState;  // RaceState des Masters
  uint8_t reserved;
  uint32_t packetId;  // bestaetigtes Paket
};

static_assert(sizeof(RemotePacketV1) == 10, "RemotePacketV1 muss 10 Byte haben");
static_assert(sizeof(RemotePacketV2) == 20, "RemotePacketV2 muss 20 Byte haben");
static_assert(sizeof(AckPacket) == 12, "AckPacket muss 12 Byte haben");

// ---------------------------------------------------------------------
// Datentypen
// ---------------------------------------------------------------------
enum RaceState : uint8_t { READY, RUNNING, FINISHED };

struct RunRecord {
  uint32_t runId;
  float raceTime;
  float split1;
  float split2;
  uint32_t startTimestamp;
  char comment[48];
};

struct StoredData {
  uint32_t magic;
  uint16_t version;
  uint8_t lastCount;
  uint8_t topCount;
  uint32_t nextRunId;
  RunRecord last[MAX_RUNS];
  RunRecord top[MAX_RUNS];
};

struct RemoteStatus {
  uint8_t senderId;
  bool expected;         // wird auch ohne Kontakt als OFFLINE angezeigt
  const char* name;
  const char* role;
  bool used;
  uint32_t lastSeenMs;
  uint32_t packets;
  uint32_t events;
  uint32_t duplicates;
  uint32_t retries;      // Pakete mit attempt > 0
  bool hasLastPacket;
  uint32_t lastPacketId;
  uint8_t lastResult;
  uint8_t lastEventType;
  uint32_t lastAgeUs;
  uint8_t protocol;      // 1 oder 2
  uint16_t batteryMv;
  uint8_t mac[6];
  bool macKnown;
  bool idConflict;       // zwei Geraete mit derselben senderId
};

constexpr uint8_t MAX_REMOTES = 8;
RemoteStatus remotes[MAX_REMOTES];  // Eintraege werden in setupRemotes() bzw. beim ersten Paket belegt

// Warteschlange zwischen ESP-NOW-Callback und loop().
struct RxEntry {
  uint32_t rxUs;
  uint8_t mac[6];
  uint8_t len;
  uint8_t data[sizeof(RemotePacketV2)];
};
constexpr uint8_t RX_QUEUE_SIZE = 16;
RxEntry rxQueue[RX_QUEUE_SIZE];
volatile uint8_t rxHead = 0, rxTail = 0;
volatile uint32_t rxOverflow = 0, rxInvalid = 0;

// ---------------------------------------------------------------------
// Globale Variablen
// ---------------------------------------------------------------------
ESP8266WebServer server(80);
StoredData store;
RaceState state = READY;

uint32_t startUs = 0, stopUs = 0, split1Us = 0, split2Us = 0;
bool split1Set = false, split2Set = false;
uint32_t currentRunId = 0;  // runId des zuletzt abgeschlossenen Laufs

volatile bool startPending = false, stopPending = false;
volatile uint32_t startIrqUs = 0, stopIrqUs = 0, lastStartEdgeUs = 0, lastStopEdgeUs = 0;

uint32_t epochBase = 0, epochBaseMillis = 0, lastActivityMs = 0, lastPopupRunId = 0;
bool newBest = false;
bool espNowReady = false;

// ---------------------------------------------------------------------
// Interrupts: nur Zeitstempel erfassen und Flag setzen
// ---------------------------------------------------------------------
void IRAM_ATTR onStart() {
  uint32_t n = micros();
  if ((uint32_t)(n - lastStartEdgeUs) < BUTTON_LOCKOUT_US) return;
  lastStartEdgeUs = n;
  startIrqUs = n;
  startPending = true;
}

void IRAM_ATTR onStop() {
  uint32_t n = micros();
  if ((uint32_t)(n - lastStopEdgeUs) < BUTTON_LOCKOUT_US) return;
  lastStopEdgeUs = n;
  stopIrqUs = n;
  stopPending = true;
}

// ---------------------------------------------------------------------
// Hilfsfunktionen
// ---------------------------------------------------------------------
float elapsed(uint32_t a, uint32_t b) { return (uint32_t)(a - b) / 1000000.0f; }
bool isAfter(uint32_t t, uint32_t ref) { return (int32_t)(t - ref) >= 0; }
const char* stateName() { return state == RUNNING ? "RUNNING" : state == FINISHED ? "FINISHED" : "READY"; }
uint32_t nowEpoch() { return epochBase ? epochBase + (millis() - epochBaseMillis) / 1000 : 0; }
float currentTime() { return state == RUNNING ? elapsed(micros(), startUs) : state == FINISHED ? elapsed(stopUs, startUs) : 0; }
void activity() { lastActivityMs = millis(); }

const char* eventName(uint8_t t) {
  switch (t) {
    case EVENT_START: return "START";
    case EVENT_SPLIT1: return "ZWISCHENZEIT 1";
    case EVENT_SPLIT2: return "ZWISCHENZEIT 2";
    case EVENT_STOP: return "STOPP";
    default: return "";
  }
}

// ---------------------------------------------------------------------
// EEPROM
// ---------------------------------------------------------------------
void initStore() {
  memset(&store, 0, sizeof(store));
  store.magic = EEPROM_MAGIC;
  store.version = EEPROM_VERSION;
  store.nextRunId = 1;
}
void saveStore() {
  EEPROM.put(0, store);
  EEPROM.commit();
}
void loadStore() {
  EEPROM.get(0, store);
  if (store.magic != EEPROM_MAGIC || store.version != EEPROM_VERSION || store.lastCount > MAX_RUNS || store.topCount > MAX_RUNS) {
    initStore();
    saveStore();
  }
}
void copyRecord(RunRecord& d, const RunRecord& s) { memcpy(&d, &s, sizeof(RunRecord)); }

void insertLast(const RunRecord& r) {
  for (int i = min<int>(store.lastCount, MAX_RUNS - 1); i > 0; i--) copyRecord(store.last[i], store.last[i - 1]);
  copyRecord(store.last[0], r);
  if (store.lastCount < MAX_RUNS) store.lastCount++;
}

void rebuildTop(const RunRecord& r) {
  RunRecord temp[MAX_RUNS + 1];
  uint8_t n = 0;
  for (uint8_t i = 0; i < store.topCount; i++) copyRecord(temp[n++], store.top[i]);
  copyRecord(temp[n++], r);
  for (uint8_t i = 0; i < n; i++)
    for (uint8_t j = i + 1; j < n; j++)
      if (temp[j].raceTime < temp[i].raceTime) {
        RunRecord x = temp[i];
        temp[i] = temp[j];
        temp[j] = x;
      }
  store.topCount = min<uint8_t>(n, MAX_RUNS);
  for (uint8_t i = 0; i < store.topCount; i++) copyRecord(store.top[i], temp[i]);
}

void completeRun() {
  RunRecord r{};
  r.runId = store.nextRunId++;
  r.raceTime = elapsed(stopUs, startUs);
  r.split1 = split1Set ? elapsed(split1Us, startUs) : -1;
  r.split2 = split2Set ? elapsed(split2Us, startUs) : -1;
  r.startTimestamp = nowEpoch();
  r.comment[0] = 0;
  float oldBest = store.topCount ? store.top[0].raceTime : 1e9;
  insertLast(r);
  rebuildTop(r);
  newBest = r.raceTime < oldBest;
  lastPopupRunId = r.runId;
  currentRunId = r.runId;
  saveStore();
}

// Eine Zwischenzeit kann nach STOPP eintreffen, wenn ihr Paket wiederholt werden musste.
// Liegt der korrigierte Zeitpunkt zwischen START und STOPP, wird der gespeicherte Lauf ergaenzt.
bool patchFinishedSplit(uint8_t type, uint32_t t) {
  if (store.lastCount == 0 || store.last[0].runId != currentRunId) return false;
  if (!isAfter(t, startUs) || !isAfter(stopUs, t)) return false;
  float v = elapsed(t, startUs);
  if (type == EVENT_SPLIT1 && !split1Set) {
    split1Us = t;
    split1Set = true;
    store.last[0].split1 = v;
    for (uint8_t i = 0; i < store.topCount; i++) if (store.top[i].runId == currentRunId) store.top[i].split1 = v;
  } else if (type == EVENT_SPLIT2 && !split2Set) {
    split2Us = t;
    split2Set = true;
    store.last[0].split2 = v;
    for (uint8_t i = 0; i < store.topCount; i++) if (store.top[i].runId == currentRunId) store.top[i].split2 = v;
  } else {
    return false;
  }
  saveStore();
  return true;
}

// ---------------------------------------------------------------------
// Zustandsmaschine. Gibt true zurueck, wenn das Ereignis verwendet wurde.
// t ist der Ereigniszeitpunkt in Master-micros().
// ---------------------------------------------------------------------
bool processEvent(uint8_t type, uint32_t t) {
  activity();
  switch (type) {
    case EVENT_START:
      if (state == RUNNING) return false;
      state = RUNNING;
      startUs = t;
      stopUs = split1Us = split2Us = 0;
      split1Set = split2Set = false;
      newBest = false;
      return true;

    case EVENT_SPLIT1:
    case EVENT_SPLIT2: {
      if (state == FINISHED) return patchFinishedSplit(type, t);
      if (state != RUNNING || !isAfter(t, startUs)) return false;
      bool& set = (type == EVENT_SPLIT1) ? split1Set : split2Set;
      uint32_t& us = (type == EVENT_SPLIT1) ? split1Us : split2Us;
      if (set) return false;
      us = t;
      set = true;
      return true;
    }

    case EVENT_STOP:
      if (state != RUNNING || !isAfter(t, startUs)) return false;
      stopUs = t;
      state = FINISHED;
      completeRun();
      return true;
  }
  return false;
}

// ---------------------------------------------------------------------
// Remote-Verwaltung
// ---------------------------------------------------------------------
RemoteStatus* findRemote(uint8_t id) {
  for (auto& r : remotes)
    if ((r.used || r.expected) && r.senderId == id) return &r;
  for (auto& r : remotes)
    if (!r.used && !r.expected) {
      r.senderId = id;
      r.name = "Remote";
      r.role = "";
      r.used = true;
      return &r;
    }
  return nullptr;
}

// Erwartete Remotes werden auch ohne Kontakt als OFFLINE angezeigt.
// START ist am Master angeschlossen und wird deshalb nicht erwartet.
// Weitere Remotes (z. B. ein START-Remote) erscheinen automatisch, sobald sie senden.
void addExpectedRemote(uint8_t slot, uint8_t id, const char* name, const char* role) {
  RemoteStatus& r = remotes[slot];
  memset(&r, 0, sizeof(r));
  r.senderId = id;
  r.expected = true;
  r.name = name;
  r.role = role;
}
void setupRemotes() {
  memset(remotes, 0, sizeof(remotes));
  addExpectedRemote(0, 2, "Slave 1", "ZWISCHENZEIT 1");
  addExpectedRemote(1, 3, "Slave 2", "ZWISCHENZEIT 2");
  addExpectedRemote(2, 4, "Slave 3", "ENDE");
}

bool online(const RemoteStatus& r) { return r.lastSeenMs && (uint32_t)(millis() - r.lastSeenMs) < REMOTE_OFFLINE_MS; }

void sendAck(const uint8_t* mac, uint8_t senderId, uint32_t packetId, uint8_t result) {
  if (!espNowReady) return;
  uint8_t peer[6];
  memcpy(peer, mac, 6);
  if (!esp_now_is_peer_exist(peer)) esp_now_add_peer(peer, ESP_NOW_ROLE_COMBO, WIFI_CHANNEL, nullptr, 0);
  AckPacket a{};
  a.magic = PROTOCOL_MAGIC;
  a.version = PROTOCOL_VERSION;
  a.eventType = EVENT_ACK;
  a.senderId = senderId;
  a.result = result;
  a.raceState = state;
  a.packetId = packetId;
  esp_now_send(peer, reinterpret_cast<uint8_t*>(&a), sizeof(a));
}

// ESP-NOW-Callback: nur Empfangszeit und Rohdaten in die Warteschlange legen.
void onEspNowReceive(uint8_t* mac, uint8_t* data, uint8_t len) {
  uint32_t rxUs = micros();
  if (len != sizeof(RemotePacketV1) && len != sizeof(RemotePacketV2)) {
    rxInvalid++;
    return;
  }
  uint8_t next = (rxHead + 1) % RX_QUEUE_SIZE;
  if (next == rxTail) {
    rxOverflow++;
    return;
  }
  RxEntry& e = rxQueue[rxHead];
  e.rxUs = rxUs;
  memcpy(e.mac, mac, 6);
  e.len = len;
  memcpy(e.data, data, len);
  rxHead = next;
}

void handlePacket(const RxEntry& e) {
  uint8_t protocol, eventType, senderId, attempt = 0;
  uint32_t packetId, ageUs = 0;
  uint16_t batteryMv = 0;

  if (e.len == sizeof(RemotePacketV2)) {
    RemotePacketV2 p;
    memcpy(&p, e.data, sizeof(p));
    if (p.magic != PROTOCOL_MAGIC || p.version != PROTOCOL_VERSION) {
      rxInvalid++;
      return;
    }
    protocol = 2;
    eventType = p.eventType;
    senderId = p.senderId;
    attempt = p.attempt;
    packetId = p.packetId;
    ageUs = p.ageUs <= MAX_EVENT_AGE_US ? p.ageUs : 0;
    batteryMv = p.batteryMv;
  } else {
    RemotePacketV1 p;
    memcpy(&p, e.data, sizeof(p));
    protocol = 1;
    eventType = p.eventType;
    senderId = p.senderId;
    packetId = p.packetId;
  }

  RemoteStatus* r = findRemote(senderId);
  if (!r) return;  // Tabelle voll

  // Gleiche senderId von einem anderen Geraet, waehrend das erste noch online ist.
  if (r->macKnown && memcmp(r->mac, e.mac, 6) != 0 && online(*r)) r->idConflict = true;

  r->lastSeenMs = millis();
  r->packets++;
  r->protocol = protocol;
  if (batteryMv) r->batteryMv = batteryMv;
  if (attempt) r->retries++;
  memcpy(r->mac, e.mac, 6);
  r->macKnown = true;

  if (eventType == EVENT_HEARTBEAT) {
    if (protocol >= 2) sendAck(e.mac, senderId, packetId, ACK_HEARTBEAT_OK);
    return;
  }

  // Wiederholung eines bereits verarbeiteten Pakets: erneut bestaetigen, nicht erneut auswerten.
  if (r->hasLastPacket && r->lastPacketId == packetId) {
    r->duplicates++;
    if (protocol >= 2) sendAck(e.mac, senderId, packetId, r->lastResult);
    return;
  }

  uint8_t result;
  if (eventType < EVENT_START || eventType > EVENT_STOP) {
    result = ACK_UNKNOWN_EVENT;
  } else {
    // Latenzkorrektur: Ereigniszeit = Empfangszeit - Alter des Ereignisses beim Senden.
    uint32_t eventUs = e.rxUs - ageUs;
    result = processEvent(eventType, eventUs) ? ACK_ACCEPTED : ACK_IGNORED;
    r->events++;
    r->lastEventType = eventType;
    r->lastAgeUs = ageUs;
    if (!r->expected) r->role = eventName(eventType);
  }

  r->hasLastPacket = true;
  r->lastPacketId = packetId;
  r->lastResult = result;
  if (protocol >= 2) sendAck(e.mac, senderId, packetId, result);
}

void processRxQueue() {
  while (rxTail != rxHead) {
    RxEntry e;
    memcpy(&e, &rxQueue[rxTail], sizeof(e));
    rxTail = (rxTail + 1) % RX_QUEUE_SIZE;
    handlePacket(e);
  }
}

// ---------------------------------------------------------------------
// JSON fuer die Webseite
// ---------------------------------------------------------------------
String esc(const char* s) {
  String o;
  for (; *s; s++) {
    if (*s == '"') o += "\\\"";
    else if (*s == '\\') o += "\\\\";
    else if (*s == '\n') o += "\\n";
    else o += *s;
  }
  return o;
}

String macOf(const RemoteStatus& r) {
  if (!r.macKnown) return "noch nicht gesehen";
  char b[18];
  snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X", r.mac[0], r.mac[1], r.mac[2], r.mac[3], r.mac[4], r.mac[5]);
  return b;
}

String recordJson(const RunRecord& r) {
  return "{\"id\":" + String(r.runId) + ",\"time\":" + String(r.raceTime, 3) + ",\"s1\":" + String(r.split1, 3) +
         ",\"s2\":" + String(r.split2, 3) + ",\"ts\":" + String(r.startTimestamp) + ",\"comment\":\"" + esc(r.comment) + "\"}";
}

String remoteJson(const RemoteStatus& r) {
  return "{\"id\":" + String(r.senderId) + ",\"name\":\"" + esc(r.name) + "\",\"role\":\"" + esc(r.role) +
         "\",\"expected\":" + String(r.expected ? "true" : "false") + ",\"online\":" + String(online(r) ? "true" : "false") +
         ",\"age\":" + String(r.lastSeenMs ? (millis() - r.lastSeenMs) / 1000 : 0) + ",\"packets\":" + String(r.packets) +
         ",\"events\":" + String(r.events) + ",\"dups\":" + String(r.duplicates) + ",\"retries\":" + String(r.retries) +
         ",\"proto\":" + String(r.protocol) + ",\"lastAgeMs\":" + String(r.lastAgeUs / 1000.0f, 1) +
         ",\"lastResult\":" + String(r.hasLastPacket ? r.lastResult : 255) + ",\"lastEvent\":\"" + eventName(r.lastEventType) +
         "\",\"battery\":" + String(r.batteryMv) + ",\"conflict\":" + String(r.idConflict ? "true" : "false") +
         ",\"mac\":\"" + macOf(r) + "\"}";
}

String statusJson() {
  String j = "{\"state\":\"" + String(stateName()) + "\",\"time\":" + String(currentTime(), 3) +
             ",\"split1\":" + String(split1Set ? elapsed(split1Us, startUs) : -1, 3) +
             ",\"split2\":" + String(split2Set ? elapsed(split2Us, startUs) : -1, 3) +
             ",\"newBest\":" + String(newBest ? "true" : "false") + ",\"popupRunId\":" + String(lastPopupRunId) +
             ",\"rxOverflow\":" + String(rxOverflow) + ",\"rxInvalid\":" + String(rxInvalid) + ",\"last\":[";
  for (uint8_t i = 0; i < store.lastCount; i++) {
    if (i) j += ',';
    j += recordJson(store.last[i]);
  }
  j += "],\"top\":[";
  for (uint8_t i = 0; i < store.topCount; i++) {
    if (i) j += ',';
    j += recordJson(store.top[i]);
  }
  j += "],\"slaves\":[";
  bool first = true;
  for (auto& r : remotes) {
    if (!r.expected && !r.used) continue;
    if (!first) j += ',';
    first = false;
    j += remoteJson(r);
  }
  return j + "]}";
}

// ---------------------------------------------------------------------
// Webseite
// ---------------------------------------------------------------------
const char PAGE[] PROGMEM = R"HTML(
<!doctype html><html lang="de"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1"><title>FLA Timer</title><style>
:root{--r:#b71c1c;--g:#168447;--bg:#edf1f5;--ink:#172033}*{box-sizing:border-box}body{margin:0;background:var(--bg);font:15px system-ui;color:var(--ink)}main{max-width:980px;margin:auto;padding:14px}header,.card{border-radius:16px;padding:18px;margin-bottom:14px}header{background:var(--r);color:#fff;text-align:center}.card{background:#fff;box-shadow:0 4px 16px #0002}h1,h2{margin:0 0 10px}.state{text-align:center;font-weight:800;letter-spacing:.12em}.timer{text-align:center;font-size:clamp(52px,13vw,96px);font-weight:850;font-variant-numeric:tabular-nums}.btn{width:100%;border:0;border-radius:11px;padding:15px;background:#c62828;color:white;font-weight:800}.splits,.slaves{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:10px;margin-top:12px}.box{border:1px solid #dce2ea;border-radius:12px;padding:12px}.dot{display:inline-block;width:11px;height:11px;border-radius:50%;margin-right:7px}.on{background:var(--g)}.off{background:#d32f2f}.pill{float:right;background:#e8edf3;border-radius:999px;padding:3px 8px;font-size:12px}.warn{display:none;margin-bottom:12px;padding:10px 12px;border-radius:11px;background:#fff4ce;border:1px solid #e8c44a;font-weight:700}.okbar{display:none;margin-bottom:12px;padding:8px 12px;border-radius:11px;background:#e3f4ea;border:1px solid #9fd3b3;font-weight:700;color:#0f5c31}table{width:100%;border-collapse:collapse}th,td{text-align:left;padding:9px 6px;border-bottom:1px solid #e5e9ef}.muted{color:#667085;font-size:12px}.comment{display:flex;gap:7px}.comment input{min-width:120px;flex:1;padding:8px}.comment button{padding:8px}.popup{position:fixed;inset:0;background:#0008;display:none;place-items:center}.popup>div{background:#fff;padding:30px;border-radius:16px;text-align:center;font-size:24px}@media(max-width:650px){th:nth-child(3),td:nth-child(3),th:nth-child(4),td:nth-child(4){display:none}}
</style></head><body><main><header><h1>🚒 FLA TIMER</h1><div>Feuerwehr-Trainingszeitmessung</div></header>
<section class="card"><div id="warn" class="warn"></div><div id="okbar" class="okbar">✔ Alle Messpunkte online</div><div id="state" class="state">READY</div><div id="timer" class="timer">0.000</div><button class="btn" onclick="resetRun()">RESET / LAUF ABBRECHEN</button><div class="splits"><div class="box">Zwischenzeit 1<br><b id="s1">--</b></div><div class="box">Zwischenzeit 2<br><b id="s2">--</b></div></div></section>
<section class="card"><h2>Letzter Lauf</h2><div id="latest"></div></section>
<section class="card"><h2>Top 5 Bestzeiten</h2><div id="top"></div></section>
<section class="card"><h2>Letzte 5 Durchgänge</h2><div id="last"></div></section>
<section class="card"><h2>Verbindungsstatus Slaves</h2><div id="slaves" class="slaves"></div></section></main><div id="popup" class="popup" onclick="this.style.display='none'"><div>🏆 <b>NEUE BESTZEIT!</b><br><span id="best"></span> s</div></div>
<script>
let shown=0,latestRenderedId=0,clockState='READY',clockValue=0,clockAt=performance.now();
const ft=n=>n<0?'--':Number(n).toFixed(3)+' s';const fd=t=>t?new Date(t*1000).toLocaleString():'Zeit nicht synchronisiert';
const RES=['bestätigt','ignoriert','','unbekannt'];
function safeComment(v){return String(v||'').replace(/&/g,'&amp;').replace(/"/g,'&quot;').replace(/</g,'&lt;')}
function latestRun(a){if(!a.length)return '<p class="muted">Noch kein Durchgang gespeichert.</p>';const r=a[0];return `<div class="box"><div style="font-size:34px;font-weight:850">${ft(r.time)}</div><div class="muted">${fd(r.ts)} · Split 1: ${ft(r.s1)} · Split 2: ${ft(r.s2)}</div><div class="comment" style="margin-top:12px"><input id="c${r.id}" maxlength="47" autocomplete="off" placeholder="Kommentar zum letzten Lauf" value="${safeComment(r.comment)}"><button onclick="saveComment(${r.id})">Speichern</button></div></div>`}
function table(a){if(!a.length)return '<p class="muted">Noch keine Durchgänge gespeichert.</p>';return '<table><tr><th>Zeit</th><th>Start</th><th>Split 1</th><th>Split 2</th><th>Kommentar</th></tr>'+a.map(r=>`<tr><td><b>${ft(r.time)}</b></td><td>${fd(r.ts)}</td><td>${ft(r.s1)}</td><td>${ft(r.s2)}</td><td>${safeComment(r.comment)||'--'}</td></tr>`).join('')+'</table>'}
function slave(x){const info=[];info.push('ID '+x.id+' · '+x.mac);info.push(x.online?'zuletzt vor '+x.age+' s':'keine aktuelle Verbindung');info.push('Pakete '+x.packets+' · Ereignisse '+x.events+' · Wiederholungen '+x.retries+' · Duplikate '+x.dups);if(x.proto)info.push(x.proto>=2?'Protokoll v2 (ACK, Latenzkorrektur)':'Protokoll v1 (ohne ACK und Latenzkorrektur)');if(x.lastEvent)info.push('Letztes Ereignis: '+x.lastEvent+(RES[x.lastResult]?' ('+RES[x.lastResult]+')':'')+(x.proto>=2?' · Korrektur '+x.lastAgeMs+' ms':''));if(x.battery)info.push('Batterie '+(x.battery/1000).toFixed(2)+' V');const c=x.conflict?'<div style="color:#b71c1c;font-weight:700">⚠ Zwei Geräte mit derselben ID</div>':'';return `<div class="box"><span class="dot ${x.online?'on':'off'}"></span><b>${safeComment(x.name)}</b><span class="pill">${x.online?'ONLINE':'OFFLINE'}</span><div>${safeComment(x.role)||'--'}</div>${c}<div class="muted">${info.join('<br>')}</div></div>`}
function readiness(d){const off=d.slaves.filter(x=>x.expected&&!x.online).map(x=>x.name+' ('+x.role+')');warn.style.display=off.length?'block':'none';okbar.style.display=off.length?'none':'block';if(off.length)warn.textContent='⚠ Offline: '+off.join(', ')}
function animateClock(now){let shownTime=clockValue;if(clockState==='RUNNING')shownTime+=(now-clockAt)/1000;timer.textContent=shownTime.toFixed(3);requestAnimationFrame(animateClock)}
async function update(){try{let d=await fetch('/status',{cache:'no-store'}).then(x=>x.json());clockState=d.state;clockValue=Number(d.time);clockAt=performance.now();state.textContent=d.state;s1.textContent=ft(d.split1);s2.textContent=ft(d.split2);const newest=d.last.length?d.last[0].id:0;const typing=document.activeElement&&document.activeElement.id===('c'+newest);if(!typing&&(latestRenderedId!==newest||document.activeElement?.tagName!=='INPUT')){latest.innerHTML=latestRun(d.last);latestRenderedId=newest}top.innerHTML=table(d.top);last.innerHTML=table(d.last);slaves.innerHTML=d.slaves.map(slave).join('');readiness(d);if(d.newBest&&d.popupRunId&&shown!=d.popupRunId){shown=d.popupRunId;best.textContent=Number(d.time).toFixed(3);popup.style.display='grid'}}catch(e){state.textContent='VERBINDUNG FEHLT'}}
async function saveComment(id){const input=document.getElementById('c'+id);if(!input)return;const v=input.value;await fetch('/comment?id='+id,{method:'POST',headers:{'Content-Type':'text/plain'},body:v});input.blur();latestRenderedId=0;update()}
async function resetRun(){if(confirm('Lauf wirklich zurücksetzen?'))await fetch('/reset',{method:'POST'});update()}
fetch('/time?epoch='+Math.floor(Date.now()/1000),{method:'POST'});setInterval(update,1000);requestAnimationFrame(animateClock);update();
</script></body></html>)HTML";

void handleRoot() { server.send_P(200, "text/html; charset=utf-8", PAGE); }

void handleReset() {
  state = READY;
  startUs = stopUs = split1Us = split2Us = 0;
  split1Set = split2Set = false;
  newBest = false;
  currentRunId = 0;
  activity();
  server.send(200, "text/plain", "OK");
}

void handleTime() {
  if (server.hasArg("epoch")) {
    epochBase = strtoul(server.arg("epoch").c_str(), nullptr, 10);
    epochBaseMillis = millis();
  }
  server.send(200, "text/plain", "OK");
}

void handleComment() {
  if (!server.hasArg("id")) {
    server.send(400, "text/plain", "missing id");
    return;
  }
  if (store.lastCount == 0) {
    server.send(404, "text/plain", "no run");
    return;
  }
  uint32_t id = strtoul(server.arg("id").c_str(), nullptr, 10);
  if (id != store.last[0].runId) {
    server.send(403, "text/plain", "comment only allowed for latest run");
    return;
  }
  String c = server.arg("plain");
  c.trim();
  if (c.length() > 47) c.remove(47);
  c.toCharArray(store.last[0].comment, 48);
  for (uint8_t i = 0; i < store.topCount; i++)
    if (store.top[i].runId == id) c.toCharArray(store.top[i].comment, 48);
  saveStore();
  activity();
  server.send(200, "text/plain", "OK");
}

// ---------------------------------------------------------------------
// Setup und Loop
// ---------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  EEPROM.begin(EEPROM_SIZE);
  loadStore();
  setupRemotes();

  pinMode(PIN_START, INPUT_PULLUP);
  pinMode(PIN_STOP, INPUT_PULLUP);
  pinMode(LED_BUILTIN, OUTPUT);
  attachInterrupt(digitalPinToInterrupt(PIN_START), onStart, FALLING);
  attachInterrupt(digitalPinToInterrupt(PIN_STOP), onStop, FALLING);

  WiFi.persistent(false);
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP(AP_SSID, AP_PASSWORD, WIFI_CHANNEL);
  if (esp_now_init() == 0) {
    // COMBO: der Master empfaengt Ereignisse und sendet ACKs zurueck.
    esp_now_set_self_role(ESP_NOW_ROLE_COMBO);
    esp_now_register_recv_cb(onEspNowReceive);
    espNowReady = true;
  }

  server.on("/", HTTP_GET, handleRoot);
  server.on("/status", HTTP_GET, [] { server.send(200, "application/json", statusJson()); });
  server.on("/reset", HTTP_POST, handleReset);
  server.on("/time", HTTP_POST, handleTime);
  server.on("/comment", HTTP_POST, handleComment);
  server.begin();

  Serial.println();
  Serial.println(F("FLA Timer Master"));
  Serial.print(F("ESP-NOW: "));
  Serial.println(espNowReady ? F("BEREIT") : F("FEHLER"));
  Serial.print(F("Master MAC (STA): "));
  Serial.println(WiFi.macAddress());
  Serial.println(F("HTTP: http://192.168.4.1"));
  activity();
}

void loop() {
  // Lokale Taster haben die genaueste Zeit (Interrupt-Zeitstempel) und werden zuerst verarbeitet.
  noInterrupts();
  bool a = startPending;
  uint32_t at = startIrqUs;
  startPending = false;
  bool b = stopPending;
  uint32_t bt = stopIrqUs;
  stopPending = false;
  interrupts();
  if (a) processEvent(EVENT_START, at);
  if (b) processEvent(EVENT_STOP, bt);

  processRxQueue();
  server.handleClient();
  processRxQueue();

  static uint32_t ledAt = 0;
  static bool led = false;
  uint32_t iv = state == RUNNING ? 150 : 800;
  if (millis() - ledAt >= iv) {
    ledAt = millis();
    led = !led;
    digitalWrite(LED_BUILTIN, led ? LOW : HIGH);
  }

  // Heartbeats zaehlen nicht als Aktivitaet, damit der Master trotz eingeschalteter Remotes schlaeft.
  // Alle Daten werden schon beim Speichern eines Laufs oder Kommentars geschrieben.
  if (state != RUNNING && millis() - lastActivityMs >= SLEEP_MS) {
    digitalWrite(LED_BUILTIN, HIGH);
    ESP.deepSleep(0);
  }
  yield();
}
