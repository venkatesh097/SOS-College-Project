# LoRa Trekker SOS & Emergency Communication System

An off-grid, dual-node emergency communication and safety system built with **ESP32-WROOM-32** microcontrollers, **SX1278 (433 MHz) LoRa** transceivers, **NEO-6M GPS**, **MPU6050** fall-detection sensors, and a companion **Android** application (`LoRa Emergency System`) connected over Classic Bluetooth SPP.

---

## System Architecture

```text
┌─────────────────────────┐          433 MHz LoRa (SX1278)          ┌─────────────────────────┐
│    Android Phone 1      │      D| / A| (ACK) / R| (READ)          │    Android Phone 2      │
│     (Trekker Mode)      │◄───────────────────────────────────────►│     (Rescue Mode)       │
└───────────▲─────────────┘                                         └───────────▲─────────────┘
            │ Classic Bluetooth SPP                                             │ Classic Bluetooth SPP
            │ ("NODE A")                                                        │ ("NODE B")
┌───────────▼─────────────┐                                         ┌───────────▼─────────────┐
│      ESP32 NODE A       │◄────────── RF Link (433 MHz) ──────────►│      ESP32 NODE B       │
│  SX1278 + GPS + MPU6050 │                                         │  SX1278 + GPS + MPU6050 │
│  16x2 LCD + Btn + Buzz  │                                         │  16x2 LCD + Btn + Buzz  │
└─────────────────────────┘                                         └─────────────────────────┘
```

Each hardware unit (**Node A** and **Node B**) runs identical firmware differing only in `NODE_ID` (`"A"` vs `"B"`). Smartphones connect to their local node over Bluetooth SPP (`00001101-0000-1000-8000-00805F9B34FB`), while the nodes exchange text messages, SOS broadcasts, ACKs, and SOS read confirmations over long-range sub-GHz LoRa without requiring cellular coverage or internet.

---

## Core Features

### 1. ESP32 Hardware Node (`Hardware/`)
- **Reliable Peer-to-Peer LoRa Link (`SX1278`, 433 MHz):**
  - Configured at `433 MHz`, Sync Word `0x12`, `SF7`, `BW 125 kHz`, `CR 4/5`, `17 dBm`, with hardware CRC enabled.
  - Supports ACK + retry (`1500 ms` wait per attempt, up to `4` attempts) for messages (`MAX_TEXT_LEN = 100`), SOS alerts, and SOS read confirmations.
- **Physical SOS & Read Confirmation Button (`GPIO 32`, `INPUT_PULLUP`):**
  - **1 press:** Broadcasts a `MANUAL` SOS packet with GPS coordinates.
  - **2 presses:** Ignored (prevents accidental triggers).
  - **3 presses:** Sends a `READ` confirmation (`R|...`) back to the SOS sender to notify them help is aware.
- **Automatic Fall Detection (`MPU6050`):**
  - Triggers on hard impact (`>= 2.8 g`).
  - After a `3 s` grace window, monitors for movement over `120 s` (`FALL_COUNTDOWN_MS = 120000UL`).
  - Sustained movement (`5` consecutive motion hits) cancels the alert (`FALL,CANCEL`); prolonged inactivity automatically transmits an emergency `FALL` SOS.
- **Dual-Source GPS + Phone Fallback:**
  - Uses local `NEO-6M` satellite fix (`< 10 s` age) first; if unavailable indoors or in dense cover, falls back to phone coordinates pushed via Bluetooth (`GPS,lat,lon`, valid for `60 s`) or requests `NEED_GPS` during SOS.
- **Local Diagnostics & Alerts:**
  - `16x2` I2C LCD (auto-detects `0x20–0x27` / `0x38–0x3F`), active piezo buzzer, and optional status LED.
- **Portable Solar + Li-Ion Power Stage:**
  - `70×70 mm` mini solar panel trickle-charges an `18650` `3.7V` Li-Ion cell via a `1N5819` Schottky blocking diode and `TP4056` charger, feeding a calibrated `5.00V` `MT3608` boost converter through an `SPST` power switch.

### 2. Android Companion App (`Android-application/`)
- **Two Operational Modes (switchable in Settings):**
  - **Trekker Mode (Home-first):** Connection status, `Last heard` ticker, node diagnostics, `2 s` hold-to-confirm SOS button with `10 s` cooldown, and live fall-monitoring/cancellation banners.
  - **Rescue Mode (Incidents-first):** Triage dashboard with unacknowledged incident badge count, `SOS`/`FALL` cards, coordinate copy, `Open in Maps` (`geo:` intent), Last Known Positions, and `Acknowledge` (`READ` confirmation back to the sender).
- **Persistent Background Bluetooth Service (`BluetoothService`):**
  - Foreground service (`connectedDevice|location`) with exponential-backoff auto-reconnect (`2s` to `30s`) and a `15 s` `PING` / `45 s` dead-link watchdog.
- **High-Priority Emergency Alerts (`EmergencyAlertManager` + `AlertActivity`):**
  - Full-screen lockscreen activity (`showWhenLocked`, `turnScreenOn`), looping `USAGE_ALARM` audio, continuous vibration, and `60 s` re-notification until acknowledged.
- **Messaging, Quick Replies & History (`Room` DB):**
  - Real-time chat (`Sending...` → `Sent over LoRa` / `Failed (tap to retry)`), role-specific quick-reply chips, filterable message history (`All`, `MSG`, `SOS`, `FALL`), and CSV export via `FileProvider`.
- **Protocol & Pure-Java Testing:**
  - `protocol/` (`LoraProtocol`, `CommandBuilder`, `LoraPacket`, `ParsedLine`, `PacketDeduplicator`) is pure Java and supports both the current comma-separated firmware protocol and legacy pipe-delimited simulator lines.

---

## Hardware Wiring & Pinout (Identical for Node A & Node B)

### Power, Solar Charging & 5V Boost Stage
> **Important:** Calibrate `MT3608 VOUT` to **`5.00V`** with a multimeter before connecting the ESP32 or LCD. Turn the **SPST switch OFF** whenever connecting PC USB.

| Component | Pin | Connected To | Notes |
| :--- | :--- | :--- | :--- |
| **Solar Panel (70×70mm)** | `+` | `1N5819 Diode` Anode → Cathode → `TP4056 IN+` | Blocks nighttime reverse current |
| **Solar Panel (70×70mm)** | `-` | `TP4056 IN-` | Charger input ground |
| **18650 Cell (3.7V)** | `+` / `-` | `TP4056 B+` / `TP4056 B-` *(or `RB-`)* | Keep on `B+`/`B-` so charging works while OFF |
| **SPST 2-Pin Switch** | `Pin 1` ↔ `Pin 2` | `TP4056 OUT+` → Switch → `MT3608 VIN+` | Use `B+` if your TP4056 is a 4-pad board without `OUT+`/`OUT-` |
| **MT3608 Boost** | `VIN-` | `TP4056 OUT-` *(or `B-` on 4-pad)* | Do not short `B-` to `IN-`/`OUT-` on a 6-pad board |
| **MT3608 Boost** | `VOUT+` (`5.00V`) | `ESP32 VIN` + `16×2 LCD VCC` + `NEO-6M VCC` | Regulated `5.0V` rail |
| **MT3608 Boost** | `VOUT-` (`0V`) | `ESP32 GND` (Common GND bus) | Tie all module grounds together |

### ESP32 DevKit V1 GPIO Connections

| Module | Module Pin | ESP32 Pin | Interface / Notes |
| :--- | :--- | :--- | :--- |
| **SX1278 LoRa (433 MHz)** | `VCC` / `GND` | `3V3` / `GND` | **3.3V only** |
| | `SCK` / `MISO` / `MOSI` | `GPIO 18` / `GPIO 19` / `GPIO 23` | SPI bus |
| | `NSS (CS)` / `RST` / `DIO0` | `GPIO 5` / `GPIO 14` / `GPIO 26` | SPI control & IRQ |
| | `ANT` | 433 MHz Antenna | Attach before powering on |
| **16×2 I2C LCD (PCF8574)** | `VCC` / `GND` | `5.00V` (`MT3608 VOUT+`) / `GND` | `5V` required |
| | `SDA` / `SCL` | `GPIO 21` / `GPIO 22` | Shared I2C (`0x20–0x27` / `0x38–0x3F`) |
| **MPU6050 IMU** | `VCC` / `GND` / `AD0` | `3V3` / `GND` / `GND or NC` | I2C address `0x68` |
| | `SDA` / `SCL` | `GPIO 21` / `GPIO 22` | Shared I2C |
| **NEO-6M GPS** | `VCC` / `GND` | `5.00V` / `GND` | Check module regulator (`3.3V–5V`) |
| | `TX` / `RX` | `GPIO 16 (RX2)` / `GPIO 17 (TX2)` | UART2 at `9600` baud |
| **Push Button** | `Pin 1` / `Pin 2` | `GPIO 32` / `GND` | `INPUT_PULLUP` (`1×` SOS, `3×` READ) |
| **Active Piezo Buzzer** | `+` / `-` | `GPIO 25` / `GND` | Audio alerts |
| **Status LED** *(optional)* | `Anode (+)` / `Cathode (-)` | `GPIO 27` (via `220–330 Ω`) / `GND` | Visual alert |

---

## Communication Protocol Summary

- **Over-the-Air LoRa Packets:**
  - `D|<from>|<to>|<id>|<payload>` — Text message or `SOS,<reason>,<lat>,<lon>,<src>` / `SOS,<reason>,GPS_NO_FIX`
  - `A|<from>|<to>|<id>` — Packet acknowledgement
  - `R|<from>|<to>|<sosId>` — SOS read confirmation
- **Bluetooth SPP (Phone → Node):** `MSG,<text>`, `SOS`, `READ`, `GPS,<lat>,<lon>`, `PING`
- **Bluetooth SPP (Node → Phone):** `HELLO,NODE A|B`, `STATUS,<id>,<src>,<lat>,<lon>,<fall>,<sos>`, `NEED_GPS`, `MSG_IN,<from>,<text>`, `SOS_IN,<from>,<reason>,<lat>,<lon>,<src>`, `SOS_READ,<from>`, `MSG_SENT,OK|FAIL`, `SOS_SENDING,...`, `SOS_SENT,OK|FAIL`, `READ_SENT,OK|FAIL`, `FALL,START|CANCEL|SOS`, `PONG`, `ERR,BUSY`

---

## Repository Structure

```text
SOS-College-Project/
├── README.md                                  # Project overview and setup guide
├── TESTING.md                                 # Manual field-testing scenarios
├── Hardware/
│   ├── platformio.ini                         # PlatformIO build config (env:nodeA, env:nodeB)
│   ├── src/main.cpp                           # Unified ESP32 firmware for PlatformIO
│   ├── NodeA/NodeA.ino                        # Arduino IDE sketch for Node A
│   └── NodeB/NodeB.ino                        # Arduino IDE sketch for Node B
├── Android-application/
│   ├── app/src/main/java/com/example/loracommunication/
│   │   ├── bluetooth/                         # BluetoothService (SPP + watchdog + auto-reconnect)
│   │   ├── data/                              # Room DB, DAOs, Entities, NodeRepository
│   │   ├── location/                          # PhoneLocationProvider (GPS fallback)
│   │   ├── protocol/                          # Pure-Java protocol encoder/decoder & deduplicator
│   │   └── ui/                                # Fragments, Adapters, AlertActivity, EmergencyAlertManager
│   └── app/src/test/                          # JUnit unit tests (protocol, Room migration, SOS ack)
└── Documentation/
    ├── Hardware_Components_and_Connections.xlsx
    ├── Finalized_Project_Research_Paper_In_Excel_Format-updated.xlsx
    └── trekker-app-antigravity-prompts.md
```

---

## Build & Setup

### Option A: ESP32 Firmware via PlatformIO (Recommended)
1. Open the **`Hardware/`** folder in VS Code with the **PlatformIO IDE** extension installed.
2. PlatformIO reads [Hardware/platformio.ini](file:///c:/Users/Venkatesh/programs/SOS-College-Project/Hardware/platformio.ini) and automatically installs:
   - `sandeepmistry/LoRa`
   - `marcoschwartz/LiquidCrystal_I2C`
   - `adafruit/Adafruit MPU6050` *(+ Unified Sensor & BusIO)*
   - `mikalhart/TinyGPSPlus`
3. Under **Project Tasks**:
   - Build & upload **`env:nodeA`** to your first ESP32 (`NODE A`).
   - Build & upload **`env:nodeB`** to your second ESP32 (`NODE B`).
4. Open Serial Monitor at **`115200` baud**.

### Option B: ESP32 Firmware via Arduino IDE
1. Install the **`esp32` by Espressif Systems** board core and select **`ESP32 Dev Module`** (`Huge APP` partition scheme recommended).
2. Install `LoRa` (Sandeep Mistry), `LiquidCrystal I2C` (Frank de Brabander), `Adafruit MPU6050`, and `TinyGPSPlus`.
3. Flash [Hardware/NodeA/NodeA.ino](file:///c:/Users/Venkatesh/programs/SOS-College-Project/Hardware/NodeA/NodeA.ino) to Node A and [Hardware/NodeB/NodeB.ino](file:///c:/Users/Venkatesh/programs/SOS-College-Project/Hardware/NodeB/NodeB.ino) to Node B.

### Android Application
1. Open **`Android-application/`** in Android Studio (AGP `9.3.1`, Java `11`, `compileSdk 36`, `minSdk 24`).
2. Build and install onto two Android phones (or run unit tests via `./gradlew test`).
