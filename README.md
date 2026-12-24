# Wii Smart Scale – ESP32 + ESPHome + Home Assistant

[![Build](https://github.com/PsychoOW/Wii-Smart-Scale-with-LCD2004-Display-Home-Assistant-ESPHome/actions/workflows/build.yml/badge.svg)](https://github.com/PsychoOW/Wii-Smart-Scale-with-LCD2004-Display-Home-Assistant-ESPHome/actions/workflows/build.yml)

🇩🇪 [Deutsch](#-deutsch) · 🇬🇧 [English](#-english)

---

## 🇩🇪 Deutsch

Eine alte **Nintendo Wii Balance Board** wird zur smarten Waage: Ein ESP32 spielt per Bluetooth Classic die Wii-Konsole, empfängt die Messwerte des Boards und schickt sie über ESPHome an Home Assistant. Ein kleines 20x4-LCD zeigt die letzte Messung und das Wetter an.

Das ist ein Hobbyprojekt, das ich einfach teile. Es läuft bei mir im Alltag, ist aber nicht perfekt. **Vorschläge, Verbesserungen und Pull Requests sind jederzeit willkommen** – einfach ein Issue aufmachen.

### Funktionen

- Gewicht in kg als Sensor in Home Assistant (`Balance Board Weight`)
- Dazu Board-Temperatur, Referenztemperatur und Batteriestand des Boards (in 25-%-Stufen) sowie ein „Syncing“-Sensor
- Temperaturkorrektur des Gewichts und **Stabilitätsfilter**: Ein Wert wird erst übernommen, wenn die Standardabweichung der letzten 64 Messpunkte unter dem Grenzwert liegt (`standard_deviation`, Standard 0,4 kg) und der Mittelwert über 10 kg liegt
- 20x4-LCD (I²C):
  - Seite 1: letztes Gewicht, Datum und Uhrzeit der letzten Messung (aus Home-Assistant-Helfern)
  - Seite 2: Wetter (Zustand, Temperatur, Luftfeuchte, Wind, Druck) aus `weather.forecast_home`
- Hintergrundbeleuchtung geht nach 180 s aus
- Stromsparen: rastender Power-Taster plus Deep Sleep, zusätzlich nach 300 s Inaktivität
- Zusatz-Buttons in Home Assistant: **Start Sync**, **Display an + Seite wechseln**, **Waage Neustart**

### Wie es funktioniert

1. Der ESP32 nutzt den Bluetooth-Classic-Controller im reinen HCI-/VHCI-Modus. Der Stack in `components/wii_balance_board/` implementiert HCI, L2CAP und das Wiimote-Protokoll selbst.
2. **Einmalig koppeln:** In Home Assistant auf **Start Sync** drücken und gleichzeitig die rote **SYNC-Taste** im Batteriefach des Boards drücken. Der ESP sucht per Inquiry nach Geräten mit Wiimote-Geräteklasse, fragt den Namen ab und verbindet sich mit `Nintendo RVL-WBC-01`. Das PIN-Passwort ist (wie bei der Wii üblich) die umgedrehte Bluetooth-MAC des ESP.
3. **Danach:** Die **Power-Taste** am Board drücken. Das Board verbindet sich von selbst mit dem ESP (der ESP akzeptiert Verbindungen von Geräten mit Wiimote-Geräteklasse), und man stellt sich drauf.
4. Der ESP liest die Kalibrierdaten des Boards (0 kg, 17 kg, 34 kg je Ecke und Referenztemperatur), rechnet die vier Ecksensoren in kg um und korrigiert die Temperatur.
5. Sobald der Stabilitätsfilter einen gültigen Wert findet, wird er sofort an Home Assistant gesendet. Danach trennt der ESP die Verbindung zum Board.
6. Bleibt die Verbindung offen, wird sie nach spätestens 60 s getrennt.

### Warum startet der ESP nach jeder Messung neu?

Beobachtung aus der Praxis: Ohne Neustart stürzt der ESP nach dem Trennen der Verbindung ab, was zu Reboot-Schleifen und der Fallback-Firmware (Safe Mode) führt. Der **kontrollierte Neustart** ca. 1,5–2 s nach der Messung (bzw. dem Trennen) umgeht das zuverlässig. Der Wert ist vorher bereits an Home Assistant gesendet.

**Wahrscheinlichste Ursache (noch nicht an Hardware bestätigt):** Die Waage sendet Messpakete viel schneller, als `loop()` sie abholt (früher nur ein Paket pro Durchlauf). Nach dem Trennen lagen noch Pakete im Puffer. Für das schon gelöschte Board rief der Code `connectedBoards.at()` auf, und das bricht bei ESPHome (keine Exceptions) mit `abort()` ab. Dazu kamen weitere Stellen, an denen nach einem Trennen veralteter Zustand übrig blieb. Das ist ab Version 1.1.0 behoben. Ob damit der Crash wirklich weg ist, muss sich im Alltag zeigen:

```yaml
wii_balance_board:
  restart_after_measurement: false   # Neustart abschalten, zum Testen
```

Mit `debug:` und dem Sensor `reset_reason` (siehe `wii-waage.yaml`) sieht man in Home Assistant, ob der ESP abgestürzt ist (`Exception/Panic`) oder sauber neu gestartet wurde. Falls er trotzdem abstürzt, hilft ein Log per USB-Kabel (`esphome logs wii-waage.yaml`) mit dem Panic-Backtrace. Gerne als Issue melden. 🙏

### Teileliste (zum 1:1 Nachbauen)

| Teil | Hinweis |
|---|---|
| Nintendo **Wii Balance Board** (RVL-WBC-01) | mit funktionierenden Batterien/Akkus |
| **ESP32** Dev Board (`esp32dev`) | Es muss ein **klassischer ESP32** sein. ESP32-S2/S3/C3/C6 haben kein Bluetooth Classic (BR/EDR) und funktionieren nicht. |
| **LCD 2004** (20x4, HD44780) mit **PCF8574-I²C-Adapter** | Adresse `0x27`; die meisten Module brauchen 5 V, bitte bei deinem Modul prüfen |
| 1× **rastender Taster** (Push-Button mit Einrasten) | Power-Schalter |
| 1× **6-mm-Taster** (Standard-Tactile-Switch) | Seiten-/Display-Taster |
| Optional: LED + Vorwiderstand | Sync-Anzeige (`led_pin`) |
| Stromversorgung | USB-Netzteil 5 V / 1 A (bei mir ein altes IKEA-Netzteil, wird nicht mehr verkauft) und ein USB-Kabel |

### Verdrahtung

| Funktion | ESP32-Pin | Anmerkung |
|---|---|---|
| LCD SDA | GPIO21 | I²C |
| LCD SCL | GPIO22 | I²C |
| Power-Schalter (rastend) | GPIO33 ↔ GND | eingerastet = an, ausgerastet = Deep Sleep; Aufwachen über diesen Pin |
| Seiten-Taster (6 mm) | GPIO12 ↔ GND | interner Pull-up. GPIO12 ist ein Strapping-Pin: den Taster nur gegen **GND** schalten, den Pin beim Booten nie auf HIGH ziehen |
| Sync-LED (optional) | frei wählbar (`led_pin`) | leuchtet, wenn der Pin auf LOW liegt |

### Einrichtung

1. **Komponente einbinden:** Kein Kopieren nötig. ESPHome lädt die Komponente beim Kompilieren selbst aus GitHub. In deiner ESPHome-Datei:

   ```yaml
   external_components:
     - source: github://PsychoOW/Wii-Smart-Scale-with-LCD2004-Display-Home-Assistant-ESPHome@v1.1.0
       components: [ wii_balance_board ]
   ```

   `@v1.1.0` ist die feste Version (empfohlen). Mit `@main` bekommst du immer den neuesten Stand. Updates: Version ändern, neu kompilieren und flashen.

   <details><summary>Alternative: Dateien lokal kopieren (offline / zum Entwickeln)</summary>

   Den Ordner `components/` aus diesem Repo neben deine ESPHome-Datei kopieren (bei Home Assistant: nach `/config/esphome/components/`) und einbinden:

   ```yaml
   external_components:
     - source:
         type: local
         path: components
       components: [ wii_balance_board ]
   ```
   </details>

2. **Konfiguration anpassen:** Als Ausgangspunkt gibt es zwei Dateien:
   - [`wii-waage.yaml`](wii-waage.yaml): meine komplette Konfiguration (LCD, Taster, Deep Sleep, Wetterseite)
   - [`examples/minimal.yaml`](examples/minimal.yaml): nur die Waage, ohne Display und Taster

   Zugangsdaten stehen nicht in der Datei, sondern in deiner `secrets.yaml`. Vorlage: [`secrets.example.yaml`](secrets.example.yaml). Den API-Schlüssel erzeugst du mit `openssl rand -base64 32`.
3. **Wichtig: nur ESP-IDF.** Die Komponente funktioniert nur mit `framework: type: esp-idf` und den Bluetooth-`sdkconfig_options` aus der Beispieldatei. Ab ESPHome 2026.2.0 werden ungenutzte IDF-Komponenten nicht mehr mitgebaut. Die Komponente fordert deshalb `bt` in `__init__.py` selbst an (bei älteren Versionen wird das ignoriert).
4. **Home-Assistant-Helfer anlegen** (für die Anzeige der letzten Messung):
   - `input_number.waage_gewicht_1`
   - `input_datetime.waage_letzte_messung` (mit Datum **und** Uhrzeit)
   - `weather.forecast_home` für die Wetterseite
5. **Automatisierung** in Home Assistant, die bei einem neuen Gewicht die Helfer füllt. Beispiel (Entity-ID an dein Gerät anpassen):

   ```yaml
   alias: Waage - letzte Messung speichern
   triggers:
     - trigger: state
       entity_id: sensor.wii_waage_balance_board_weight
   conditions:
     - condition: template
       value_template: "{{ trigger.to_state.state not in ['unknown', 'unavailable'] }}"
   actions:
     - action: input_number.set_value
       target:
         entity_id: input_number.waage_gewicht_1
       data:
         value: "{{ trigger.to_state.state | float }}"
     - action: input_datetime.set_datetime
       target:
         entity_id: input_datetime.waage_letzte_messung
       data:
         datetime: "{{ now().strftime('%Y-%m-%d %H:%M:%S') }}"
   ```

6. Flashen, in Home Assistant **Start Sync** drücken, SYNC-Taste am Board drücken, fertig gekoppelt. Ab jetzt reicht die Power-Taste am Board.

### Optionen der Komponente

```yaml
wii_balance_board:
  id: board
  standard_deviation: 0.3   # Stabilitätsgrenze in kg (0–5, Standard 0.4)
  led_pin: -1               # optionale Sync-LED, -1 = aus
  restart_after_measurement: true   # ESP nach der Messung neu starten (Standard true)
  restore_last_values: true         # letzte Werte über Neustarts behalten (Standard true)
  weight:                   # alle Sensoren sind optional und haben Standardnamen
    name: "Balance Board Weight"
  temperature_sensor:
    name: "Balance Board Temperature"
  reference_temperature_sensor:
    name: "Balance Board Reference Temperature"
  battery_level:
    name: "Balance Board Battery Level"
  syncing:
    name: "Balance Board Syncing"
```

**Letzte Werte behalten:** Gewicht, beide Temperaturen und Batterie werden im Flash gespeichert und nach einem Neustart sofort wieder gemeldet, statt in Home Assistant auf „unbekannt“ zu springen. Bei jeder neuen Messung wird das Gewicht kurz auf „unbekannt“ gesetzt und dann der Wert gesendet. So löst auch ein Gewicht, das genau dem letzten entspricht, den Wechsel `unknown → Wert` aus, und eine Automation wie oben (Bedingung `not in ['unknown', 'unavailable']`) funktioniert unverändert. Möchtest du das nicht, setze `restore_last_values: false`.


### Mitmachen

Ideen, Bugs, Verbesserungen? Gerne als Issue oder Pull Request. Besonders interessant: die Ursache für den Crash ohne Neustart.

### Herkunft / Danksagung

Dieses Projekt baut auf der Arbeit anderer auf. Vielen Dank dafür!

- Die Komponente `wii_balance_board` stammt ursprünglich von **Michael Mortensen (gulrotkake)**: [gulrotkake/esphome, Branch `balance-board`](https://github.com/gulrotkake/esphome/tree/balance-board/esphome/components/wii_balance_board). Dort gibt es auch eine ausführlichere Anleitung: [tightloop.io](https://tightloop.io/homeassistant+balanceboard/index.html).
- Der Wiimote-Bluetooth-Code geht zurück auf [takeru/Wiimote](https://github.com/takeru/Wiimote), erweitert in [gulrotkake/esp32_wiimote](https://github.com/gulrotkake/esp32_wiimote).

**Meine Änderungen** gegenüber dem Original (Stand: Branch `balance-board`, letzter Commit 24.01.2026):

- **ESP-IDF statt Arduino:** Bluetooth-Controller-Init über die ESP-IDF-API (`esp_bt.h`, `esp_bt_main.h`), Logging und GPIO über ESP-IDF statt `esp32-hal-*` bzw. `pinMode`/`digitalWrite`.
- **ESPHome ab 2026.2.0:** `bt` wird in `__init__.py` explizit als IDF-Komponente angefordert.
- **Gewicht sofort veröffentlichen** (zusammen mit Batterie und Temperaturen), sobald der Messwert stabil ist, statt erst beim Trennen der Verbindung.
- **Automatischer Neustart** kurz nach der Messung bzw. nach dem Trennen, ausgelöst aus `loop()` und nicht aus dem Bluetooth-Callback, weil der ESP sonst abstürzt. Abschaltbar mit `restart_after_measurement: false`.
- **Letzte Werte bleiben erhalten** (Gewicht, Temperaturen, Batterie) und überstehen den Neustart (`restore_last_values`).
- **Robustere Bluetooth-Verarbeitung** (vermutete Crash-Ursache): bis zu 16 Pakete pro `loop()`, Längenprüfungen für alle Pakete, kein `.at()` mehr (führt ohne Exceptions zu `abort()`), L2CAP-Signalisierung nur auf Kanal 1, Aufräumen auch beim Trennen durch die Waage oder bei Verbindungsabbruch, nicht blockierender Empfangs-Callback, unausgerichtete 8-Byte-Zugriffe entfernt.
- **Fehlerkorrekturen:** Zeitplaner war eine Max- statt Min-Halde (`TaskQueue`), das 64er-Messfenster wurde nicht mit NaN gefüllt, Eckenlast als `uint16_t` lief ab 65 kg pro Ecke über, `led_pin: 0` wurde ignoriert, Gewicht wurde beim Trennen doppelt veröffentlicht.
- **Direkt aus GitHub nutzbar** (`external_components` mit `github://`), mit Beispielconfigs (`wii-waage.yaml`, `examples/minimal.yaml`) und einem automatischen Build-Test, der die Beispiele regelmäßig gegen die neueste ESPHome-Version kompiliert.

### Lizenz

Wie im ESPHome-Projekt, in dem das Original liegt: **C/C++-Dateien (`.cpp`, `.h`) unter GPLv3**, **Python-Code und alles Übrige unter MIT**. Details in der Datei [`LICENSE`](LICENSE).

---

## 🇬🇧 English

Turns an old **Nintendo Wii Balance Board** into a smart scale: an ESP32 pretends to be the Wii console over Bluetooth Classic, receives the board's readings and forwards them to Home Assistant via ESPHome. A small 20x4 LCD shows the last measurement and the weather.

This is a hobby project that I'm simply sharing. It works for me day to day, but it isn't perfect. **Suggestions, improvements and pull requests are always welcome** – just open an issue.

### Features

- Weight in kg as a Home Assistant sensor (`Balance Board Weight`)
- Plus board temperature, reference temperature and the board's battery level (in 25 % steps) and a "syncing" sensor
- Temperature correction and a **stability filter**: a reading is only accepted once the standard deviation of the last 64 data points is below the threshold (`standard_deviation`, default 0.4 kg) and the mean is above 10 kg
- 20x4 LCD (I²C):
  - Page 1: last weight, date and time of the last measurement (from Home Assistant helpers)
  - Page 2: weather (condition, temperature, humidity, wind, pressure) from `weather.forecast_home`
- Backlight turns off after 180 s
- Power saving: latching power button plus deep sleep, also after 300 s of inactivity
- Extra buttons in Home Assistant: **Start Sync**, **Display on + switch page**, **Scale restart**

### How it works

1. The ESP32 uses the Bluetooth Classic controller in raw HCI/VHCI mode. The stack in `components/wii_balance_board/` implements HCI, L2CAP and the Wiimote protocol itself.
2. **Pair once:** press **Start Sync** in Home Assistant and at the same time press the red **SYNC button** in the board's battery compartment. The ESP runs an inquiry for devices with the Wiimote device class, requests the name and connects to `Nintendo RVL-WBC-01`. As on the Wii, the PIN is the reversed Bluetooth MAC of the ESP.
3. **After that:** press the **power button** on the board. It connects to the ESP on its own (the ESP accepts connections from devices with the Wiimote device class), then step on it.
4. The ESP reads the board's calibration data (0 kg, 17 kg, 34 kg per corner and the reference temperature), converts the four corner sensors to kg and corrects for temperature.
5. As soon as the stability filter finds a valid value, it is sent to Home Assistant immediately. Then the ESP disconnects from the board.
6. If the connection stays open, it is dropped after 60 s at the latest.

### Why does the ESP restart after every measurement?

Observed in practice: without a restart the ESP crashes after the board disconnects, leading to reboot loops and the fallback firmware (safe mode). A **controlled restart** about 1.5–2 s after the measurement (or disconnect) avoids this reliably. The value has already been sent to Home Assistant by then.

**Most likely cause (not yet confirmed on hardware):** the board sends reports much faster than `loop()` picked them up (it used to process one packet per iteration). After the disconnect, packets were still queued. For the already removed board the code called `connectedBoards.at()`, which ends in `abort()` on ESPHome (exceptions are disabled). There were also other places where stale state stayed behind after a disconnect. This is fixed as of version 1.1.0. Whether the crash is really gone has to be proven in daily use:

```yaml
wii_balance_board:
  restart_after_measurement: false   # disable the restart, for testing
```

With `debug:` and its `reset_reason` sensor (see `wii-waage.yaml`) Home Assistant shows whether the ESP crashed (`Exception/Panic`) or restarted cleanly. If it still crashes, a log over a USB cable (`esphome logs wii-waage.yaml`) with the panic backtrace helps a lot. Please open an issue. 🙏

### Parts list (to rebuild 1:1)

| Part | Note |
|---|---|
| Nintendo **Wii Balance Board** (RVL-WBC-01) | with working batteries |
| **ESP32** dev board (`esp32dev`) | Must be a **classic ESP32**. ESP32-S2/S3/C3/C6 have no Bluetooth Classic (BR/EDR) and will not work. |
| **LCD 2004** (20x4, HD44780) with **PCF8574 I²C adapter** | address `0x27`; most modules need 5 V, please check yours |
| 1× **latching push button** | power switch |
| 1× **6 mm tactile button** (standard tact switch) | page / display button |
| Optional: LED + series resistor | sync indicator (`led_pin`) |
| Power supply | USB power adapter 5 V / 1 A (mine is an old IKEA one that is no longer sold) and a USB cable |

### Wiring

| Function | ESP32 pin | Note |
|---|---|---|
| LCD SDA | GPIO21 | I²C |
| LCD SCL | GPIO22 | I²C |
| Power switch (latching) | GPIO33 ↔ GND | latched = on, released = deep sleep; also the wake-up pin |
| Page button (6 mm) | GPIO12 ↔ GND | internal pull-up. GPIO12 is a strapping pin: only switch it to **GND**, never pull it HIGH at boot |
| Sync LED (optional) | any (`led_pin`) | lights up while the pin is LOW |

### Setup

1. **Add the component:** No copying needed. ESPHome fetches the component from GitHub when compiling. In your ESPHome file:

   ```yaml
   external_components:
     - source: github://PsychoOW/Wii-Smart-Scale-with-LCD2004-Display-Home-Assistant-ESPHome@v1.1.0
       components: [ wii_balance_board ]
   ```

   `@v1.1.0` pins a fixed version (recommended). With `@main` you always get the latest state. To update: change the version, recompile and flash.

   <details><summary>Alternative: copy the files locally (offline / for development)</summary>

   Copy the `components/` folder from this repo next to your ESPHome file (on Home Assistant: to `/config/esphome/components/`) and use it like this:

   ```yaml
   external_components:
     - source:
         type: local
         path: components
       components: [ wii_balance_board ]
   ```
   </details>

2. **Adjust the configuration:** Two files to start from:
   - [`wii-waage.yaml`](wii-waage.yaml): my complete configuration (LCD, buttons, deep sleep, weather page)
   - [`examples/minimal.yaml`](examples/minimal.yaml): just the scale, no display or buttons

   Credentials are not in the file but in your `secrets.yaml`. Template: [`secrets.example.yaml`](secrets.example.yaml). Generate the API key with `openssl rand -base64 32`.
3. **Important: ESP-IDF only.** The component only works with `framework: type: esp-idf` and the Bluetooth `sdkconfig_options` from the example file. Since ESPHome 2026.2.0, unused IDF components are no longer built by default. The component therefore requests `bt` itself in `__init__.py` (ignored on older versions).
4. **Create the Home Assistant helpers** (for showing the last measurement):
   - `input_number.waage_gewicht_1`
   - `input_datetime.waage_letzte_messung` (with date **and** time)
   - `weather.forecast_home` for the weather page
5. **Automation** in Home Assistant that fills the helpers on a new weight. Example (adjust the entity ID to your device):

   ```yaml
   alias: Scale - store last measurement
   triggers:
     - trigger: state
       entity_id: sensor.wii_waage_balance_board_weight
   conditions:
     - condition: template
       value_template: "{{ trigger.to_state.state not in ['unknown', 'unavailable'] }}"
   actions:
     - action: input_number.set_value
       target:
         entity_id: input_number.waage_gewicht_1
       data:
         value: "{{ trigger.to_state.state | float }}"
     - action: input_datetime.set_datetime
       target:
         entity_id: input_datetime.waage_letzte_messung
       data:
         datetime: "{{ now().strftime('%Y-%m-%d %H:%M:%S') }}"
   ```

6. Flash it, press **Start Sync** in Home Assistant, press the SYNC button on the board – paired. From now on the board's power button is all you need.

### Component options

```yaml
wii_balance_board:
  id: board
  standard_deviation: 0.3   # stability limit in kg (0–5, default 0.4)
  led_pin: -1               # optional sync LED, -1 = off
  restart_after_measurement: true   # restart the ESP after a measurement (default true)
  restore_last_values: true         # keep the last values across restarts (default true)
  weight:                   # all sensors are optional and have default names
    name: "Balance Board Weight"
  temperature_sensor:
    name: "Balance Board Temperature"
  reference_temperature_sensor:
    name: "Balance Board Reference Temperature"
  battery_level:
    name: "Balance Board Battery Level"
  syncing:
    name: "Balance Board Syncing"
```

**Keep last values:** weight, both temperatures and battery are stored in flash and reported again right after a restart, instead of jumping to "unknown" in Home Assistant. For every new measurement the weight is briefly set to "unknown" and then the value is sent. So even a weight identical to the last one triggers the `unknown → value` change, and an automation like the one above (condition `not in ['unknown', 'unavailable']`) keeps working unchanged. If you do not want this, set `restore_last_values: false`.


### Contributing

Ideas, bugs, improvements? Issues and pull requests are welcome. Especially interesting: the root cause of the crash without the restart.

### Origin / Credits

This project builds on the work of others. Many thanks!

- The `wii_balance_board` component was originally written by **Michael Mortensen (gulrotkake)**: [gulrotkake/esphome, branch `balance-board`](https://github.com/gulrotkake/esphome/tree/balance-board/esphome/components/wii_balance_board). There is also a more detailed guide at [tightloop.io](https://tightloop.io/homeassistant+balanceboard/index.html).
- The Wiimote Bluetooth code goes back to [takeru/Wiimote](https://github.com/takeru/Wiimote), extended in [gulrotkake/esp32_wiimote](https://github.com/gulrotkake/esp32_wiimote).

**My changes** compared to the original (state: branch `balance-board`, last commit 24 Jan 2026):

- **ESP-IDF instead of Arduino:** Bluetooth controller init via the ESP-IDF API (`esp_bt.h`, `esp_bt_main.h`), logging and GPIO via ESP-IDF instead of `esp32-hal-*` and `pinMode`/`digitalWrite`.
- **ESPHome 2026.2.0 and later:** `bt` is requested explicitly as an IDF component in `__init__.py`.
- **Publish the weight immediately** (together with battery and temperatures) as soon as the reading is stable, instead of only when the connection is closed.
- **Automatic restart** shortly after the measurement or after the disconnect, triggered from `loop()` and not from the Bluetooth callback, because the ESP crashes otherwise. Can be disabled with `restart_after_measurement: false`.
- **Last values are kept** (weight, temperatures, battery) and survive the restart (`restore_last_values`).
- **More robust Bluetooth handling** (suspected crash cause): up to 16 packets per `loop()`, length checks for all packets, no more `.at()` (leads to `abort()` without exceptions), L2CAP signalling only on channel 1, cleanup also when the board disconnects itself or the link drops, non-blocking receive callback, unaligned 8 byte reads removed.
- **Bug fixes:** the scheduler was a max-heap instead of a min-heap (`TaskQueue`), the 64 sample window was not filled with NaN, corner loads as `uint16_t` overflowed above 65 kg per corner, `led_pin: 0` was ignored, weight was published twice on disconnect.
- **Usable straight from GitHub** (`external_components` with `github://`), with example configs (`wii-waage.yaml`, `examples/minimal.yaml`) and an automatic build test that regularly compiles the examples against the newest ESPHome version.

### License

As in the ESPHome project that hosts the original: **C/C++ files (`.cpp`, `.h`) under GPLv3**, **Python code and everything else under MIT**. See the [`LICENSE`](LICENSE) file for details.
