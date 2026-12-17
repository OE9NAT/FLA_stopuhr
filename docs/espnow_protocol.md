# ESP-NOW-Protokoll

Kommunikation zwischen den Remotes (Slaves) und dem Master. Alle Geräte arbeiten auf **WLAN-Kanal 1**.

Der Master ist die einzige Zeitbasis. Remotes melden nur, *dass* und *vor wie langer Zeit* ein Taster gedrückt wurde.

## Ereignistypen

| `eventType` | Bedeutung |
|---:|---|
| 1 | START |
| 2 | Zwischenzeit 1 |
| 3 | Zwischenzeit 2 |
| 4 | STOPP |
| 100 | Heartbeat |
| 200 | ACK (nur Master → Remote) |

## Protokoll v2 (aktuell)

Der Master erkennt die Version an der Paketlänge. v1-Pakete (10 Byte) werden weiter angenommen, bekommen aber kein ACK und keine Latenzkorrektur.

### Remote → Master: `RemotePacketV2` (20 Byte, little endian, packed)

```cpp
struct __attribute__((packed)) RemotePacketV2 {
  uint16_t magic;         // 0x4654
  uint8_t  version;       // 2
  uint8_t  eventType;     // 1..4 oder 100
  uint8_t  senderId;      // Stationsnummer des Remotes
  uint8_t  attempt;       // 0 = erster Versand, 1.. = Wiederholung
  uint32_t packetId;      // gleich für alle Wiederholungen eines Ereignisses
  uint32_t remoteMicros;  // micros() beim Tastendruck
  uint32_t ageUs;         // micros() beim Senden minus remoteMicros
  uint16_t batteryMv;     // Batteriespannung in mV, 0 = unbekannt
};
```

### Master → Remote: `AckPacket` (12 Byte)

```cpp
struct __attribute__((packed)) AckPacket {
  uint16_t magic;      // 0x4654
  uint8_t  version;    // 2
  uint8_t  eventType;  // 200
  uint8_t  senderId;   // Empfänger-Remote
  uint8_t  result;     // siehe unten
  uint8_t  raceState;  // 0 READY, 1 RUNNING, 2 FINISHED
  uint8_t  reserved;
  uint32_t packetId;   // bestätigtes Paket
};
```

Das ACK geht als Unicast an die MAC-Adresse, von der das Paket kam.

| `result` | Bedeutung |
|---:|---|
| 0 | Ereignis angenommen und für die Zeit verwendet |
| 1 | Ereignis empfangen, aber im aktuellen Zustand ungültig (z. B. STOPP ohne laufenden Lauf) |
| 2 | Heartbeat empfangen, Master erreichbar |
| 3 | unbekannter `eventType` |

Kommt ein Paket mit bereits bekannter `packetId` erneut an, wertet der Master es nicht noch einmal aus, sondern schickt das ACK mit dem ursprünglichen Ergebnis erneut.

## Latenzkorrektur

Der Master rechnet:

```text
Ereigniszeit = Empfangszeit am Master - ageUs
```

`ageUs` misst das Remote mit seiner eigenen Uhr, aber nur über eine kurze Spanne (Millisekunden). Die Gangabweichung zweier Quarze (typisch unter 50 ppm) ist dabei vernachlässigbar. Eine Uhrensynchronisation ist dafür nicht nötig.

Damit verfälschen Wiederholungen und Sendeverzögerungen auf dem Remote die Zeit nicht mehr. Übrig bleibt die reine Funkstrecke und die Verarbeitung im Master (typisch wenige Millisekunden).

Werte über 10 s gelten als ungültig; dann nimmt der Master die Empfangszeit.

## Heartbeat und Online-Status

- Remotes senden alle 5 s einen Heartbeat (`eventType` 100).
- Der Master zeigt ein Remote als OFFLINE, wenn 15 s lang kein Paket kam.
- Die Webseite zeigt über der Zeit eine Warnung, solange ein erwarteter Messpunkt offline ist.
- Heartbeats zählen nicht als Bedienung. Der Master geht trotz eingeschalteter Remotes nach 5 Minuten in Deep Sleep.

## Vorgaben für die Remote-Firmware (v2)

1. Beim Tastendruck im Interrupt nur `micros()` speichern.
2. Paket mit neuer `packetId` bauen. Die `packetId` nach dem Einschalten mit einem Zufallswert beginnen (z. B. `os_random()`), damit nach einem Neustart keine ID doppelt vorkommt.
3. Vor **jedem** Versuch `ageUs = micros() - remoteMicros` neu berechnen und `attempt` hochzählen.
4. Auf das ACK mit passender `packetId` warten (etwa 100 ms). Ohne ACK bis zu 5 Versuche.
5. ESP-NOW-Rolle `ESP_NOW_ROLE_COMBO`, damit das Remote die ACKs empfangen kann.
6. LED-Rückmeldung nach `result`: angenommen, ignoriert, kein ACK.
7. Heartbeat alle 5 s. Bleibt das ACK auf den Heartbeat aus, ist der Master nicht erreichbar.

## Protokoll v1 (alt)

```cpp
struct __attribute__((packed)) RemotePacket {
  uint32_t packetId;
  uint8_t  eventType;
  uint8_t  senderId;
  uint32_t remoteMicros;
};
```

Bei v1 nimmt der Master die Empfangszeit als Ereigniszeit.
