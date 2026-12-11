# Audi DIS / FIS (Instrument Cluster) — DDP 1.0 & DDP 2.0 Protocol

**Tested / observed on:**
- **DDP 1.0 (CAN):** Audi A8 4E (D3) with MMI 2G / 2G High (PeakCAN)
- **DDP 2.0 (CAN):** Audi Instrument Cluster on Cluster CAN (`0x490` / `0x491`)
- **Firmware-verified against:**
  - Audi MMI 3G `P1001` — `MMI3GApplication` (SH-4 LE: `CDataDisplayPresCtrl v1.08` & `CDataDisplayDDP2PresCtrl v3.18`)
  - Audi MMI 3G `P1001` — `MuIOC/V850app.bin` (V850E IOC: `cfTP20` TP 2.0 transport & `DDPS` DDP 2.0 MOST↔CAN gateway)

<img width="997" height="771" alt="cluster" src="https://github.com/user-attachments/assets/94657e35-08e7-4df5-9fb7-f312ba62fa5d" />

---

## Architecture Overview: DDP over MOST & CAN TP 2.0

This protocol is **Audi DDP (Data Display Protocol)** — **not** VW/Audi BAP (though often mistaken for it).

Inside the MMI head unit, the display controller (`MMI3GApplication`) speaks **MOST Function Block `0x90` (`DataDisplay`)**:
- **DDP 1.0:** `FBlock 0x90`, `InstID 0x01` (MMI 2G & MMI 3G with CAN clusters such as A8 4E, A6 4F, Q7 4L, A4/A5 B8). Bridged to CAN by the external **CAN Gateway (J533)**.
- **DDP 2.0:** `FBlock 0x90`, `InstID 0x04` (MMI 3G / 3G+ newer clusters). On MMI 3G, the head unit's internal **V850 IOC (`V850app.bin`, module `DDPS`)** acts directly as the MOST/IPC ↔ Cluster CAN TP 2.0 (`0x490`/`0x491`) bridge (with an 8-slot, 100-byte max payload TX FIFO).

On the Cluster CAN bus (**500 kbps**), DDP messages travel over **VW/Audi TP 2.0** (`0x490` / `0x491`) in the uniform format:

```text
<Opcode> <PayloadLength> <PayloadBytes...>
```

| Physical Bus | Speed | IDs / Addressing |
| --- | --- | --- |
| **Cluster CAN** | **500 kbps** | `0x490` (MMI / V850 / Gateway / Injector → Cluster)<br>`0x491` (Cluster → MMI / V850 / Gateway / Injector) |
| **MOST Bus** | MOST25 | `FBlock 0x90`, `Inst 0x01` (DDP 1.0) or `Inst 0x04` (DDP 2.0) |

---

## 1. Transport Layer: VW/Audi CAN TP 2.0 (`0x490` / `0x491`)

Disassembled and verified against `V850app.bin` (`cfTP20`, 10 ms state machine tick, static channel `0` config `0x0490` / `0x0491`).

CAN frames use **variable DLC (1–8 bytes)** depending on the frame type:
- Control frames (`A3`, `A4`, `A8`, `BX`, `9X`): **DLC 1**
- Channel parameter frames (`A0`, `A1`): **DLC 6** (or DLC 2 in short fallback mode)
- Data frames (`0X`, `1X`, `2X`, `3X`): **DLC 2–8** (Byte 0 = TP 2.0 header, Bytes 1..7 = up to 7 payload bytes)

> In the DDP opcode sections below, the TP 2.0 header byte (Byte 0) is omitted for readability.

### Byte 0 — TP 2.0 Frame Header

For data and ACK frames, Byte 0 splits into two 4-bit nibbles:
- **High Nibble (bits 7..4):** Packet Type
- **Low Nibble (bits 3..0):** 4-bit Sequence Counter (`0x0..0xF`, wraps modulo 16)

| Type | Name | DLC | Description | Example |
| --- | --- | --- | --- | --- |
| `0xA0` | `TP_OPEN` / `PARAM_REQ` | 6 | Open channel + timing params (`A0 0F 8A FF 4A FF`) | `A0 0F 8A FF 4A FF` |
| `0xA1` | `TP_OPEN_RESP` / `PONG` | 6 (or 2) | Channel open response & keep-alive reply (`A1 0F 8A FF 4A FF`) | `A1 0F 8A FF 4A FF` |
| `0xA3` | `TP_PING` | 1 | Keep-alive heartbeat ("Are you still there?") | `A3` |
| `0xA4` | `TP_BREAK` | 1 | Request peer to abort current multi-frame TX | `A4` |
| `0xA8` | `TP_DISCONNECT` | 1 | Logical channel reset / disconnect ("Kill Switch") | `A8` |
| `0x00` | `DATA BODY (ACK)` | 8 | Intermediate frame at **block-size boundary (`BS`)**; more frames follow, expects ACK | `0x0E` |
| `0x10` | `DATA END (ACK)` | 2–8 | Single frame **or** last frame of a multi-frame message; expects ACK | `0x15` |
| `0x20` | `DATA BODY` | 8 | Intermediate frame of a multi-frame message; no immediate ACK | `0x25` |
| `0x30` | `DATA END (NO ACK)` | 2–8 | Last frame without ACK request *(handled on RX by V850)* | `0x35` |
| `0xB0` | `ACK` (Ready) | 1 | Acknowledgment; low nibble = **next sequence number** expected | `0xB5` |
| `0x90` | `ACK_BUSY` (RNR) | 1 | Receiver busy (pause 100 ms); low nibble = **next sequence number** expected | `0x95` |

*(Dynamic TP 2.0 channels on other ECUs use 7-byte `0xC0`/`0xD0` setup frames on `0x200 + id`; the Cluster DIS channel `0x490`/`0x491` is a **static** channel and starts directly with `0xA0`.)*

### Timing Byte Encoding (`A0` / `A1` Parameters)
Default V850 DIS parameters: **`A0 0F 8A FF 4A FF`** (`BS = 15`, `T1 = 100 ms`, `T2 = unused`, `T3 = 10 ms`, `T4 = unused`).

Bits `7..6` encode the time unit, bits `5..0` encode the value (`0..63`):
- `00` (`0x00..0x3F`): `0.1 ms` steps (`0..6.3 ms`)
- `01` (`0x40..0x7F`): `1 ms` steps (`0x4A` = `10 × 1 ms` = **10 ms**, `T3` inter-frame gap)
- `10` (`0x80..0xBF`): `10 ms` steps (`0x8A` = `10 × 10 ms` = **100 ms**, `T1` ACK timeout)
- `11` (`0xC0..0xFF`): `100 ms` steps (`0xFF` = unused)

### Sequence Counter, ACK, Busy (`0x9X`) & Exact Rewind Rules (V850-Verified)
- **Independent TX/RX counters:** `0x490` (MMI → Cluster) and `0x491` (Cluster → MMI) each maintain their **own** 4-bit sequence counter (`0..15`, reset to `0` on `A0`/`A1`).
  - Bit 5 of a data header (`0x20`) controls ACK requests: `(hdr & 0x20) == 0` (`0x0X` or `0x1X`) requests an immediate `0xBX` ACK.
  - Bit 4 (`0x10`) marks the last frame of the message (`0x1X` or `0x3X`).
  - On RX, only frames matching `rx_seq` are appended and increment `rx_seq`. Out-of-order frames do not increment `rx_seq`, so the next `0xBX` ACK tells the sender the exact missed sequence number.
- **Note on sequence numbering:** The 4-bit counter is strictly a transport-layer sequence counter (not a request-to-response pairing ID). Because the cluster can transmit autonomous messages (such as `0x33` DisplayStatus or `0x3B` notifications), its TX counter advances independently of the MMI's TX counter.
- **Block-size (`BS`) boundary:** When sending messages longer than `BS * 7` bytes (default `15 * 7 = 105` bytes), the `BS`-th frame uses **`0x00 | seq`** (NOT `0x10 | seq`) to request an intermediate ACK without ending the message.
- **ACK Timeout (`T1`):** V850 sets the ACK timeout to `(T1_ms + 50) / 10 + 1` ticks (**160 ms** for `T1 = 100 ms`). On timeout, it rewinds **only the last frame** (`tx_offset -= last_frame_len`, `tx_seq--`) and retries up to **3 times** before sending **`0xA8`**.
- **Hardware Busy (`0x9X`) & Sequence-Mismatch Rewind:**
  - `0x9X` does **not** mean "wait X × 10 ms" — it means "I am busy (pause **`100 ms`**), and the next sequence I expect is `X`."
  - For **both** `0xBX` and `0x9X`, if `X == tx_seq`, the block is accepted (and on `0x9X`, the next transmission is delayed by `100 ms`).
  - If `X != tx_seq` (the receiver missed frames in a burst), V850 rewinds the exact number of unacknowledged bytes:
    ```text
    missed_frames = (tx_seq - ack_seq) & 0x0F
    rewind_bytes  = (missed_frames - 1) * 7 + last_frame_len
    ```
    and resumes transmitting from `tx_seq = ack_seq` (up to **6 retries** before sending **`0xA8`**).

### Handshake, Keep-Alive (`A3` ↔ `A1`) & Disconnect (`A8`) Timings (V850-Verified)
- **Open Retries (`0xA0`):** After sending `A0 0F 8A FF 4A FF`, V850 waits **`100 ms`** for `A1` and retries up to **11 times** before sending **`A8`** and resetting.
- **Keep-Alive (`A3` ↔ `A1`):**
  - The initiator becomes keep-alive master on receiving `A1`: it sends its first `A3` after **`1050 ms`**, then every **`1000 ms`**. Each `A1` pong resets the retry counter to **7**; **7 unanswered `A3` pings** trigger **`A8`**.
  - The responder replies immediately with `A1 0F 8A FF 4A FF` to every `A3` and resets a **`1050 ms`** fallback timer; if the peer stops pinging for `1050 ms`, the responder automatically takes over sending `A3`.
- **TX Priority Order (every 10 ms tick when `T3` inter-frame timer == 0):**
  1. Pending `A1` Pong → 2. `A3` Keep-Alive Ping → 3. `A4` Break → 4. `BX`/`9X` RX ACK → 5. ACK-timeout single-frame retransmit → 6. Next data frame (when not waiting for ACK and `busy_timer == 0`) → 7. Re-parameterization (`A0`).
- **Channel Disconnect (`0xA8` — Fail-Fast Rule):** On receiving `A8` (e.g. ignored `0x09` error, missed keep-alive/ACK, or Kl.15 ignition OFF), immediately stop transmitting, flush all TX queues, echo `A8` / mark disconnected, and restart from a fresh `A0 → A1` handshake.

---

# PART A — DDP 1.0 (`FBlock 0x90`, `Inst 0x01`)

Used on MMI 2G / 2G High and MMI 3G with CAN clusters (A8 4E, A6 4F, Q7 4L, early B8).
*(Note: `P1001/MuIOC/V850app.bin` only implements DDP 2.0; DDP 1.0 MOST↔CAN translation is handled by the external CAN Gateway J533.)*

The DDP 1.0 cluster operates as a **VRAM Pointer State Machine**:
1. **Claim / Focus (`36 01 XX`)** points the cluster's write cursor at Zone `XX`.
2. **Write (`E0`, `E2`, `E4`, `DC`, `DE`)** updates the background VRAM buffer of the focused zone (does not draw yet).
3. **Release / Render (`32 01 XX`)** pushes Zone `XX`'s VRAM buffer to the physical display; cluster replies `3B 02 XX <status>`.

---

## 2. DDP 1.0 Handshake & Reconnection Sequence

Perform this full sequence after power-on, >5 s silence, `0x09` fatal error, or `0xA8` disconnect.

### Step 1 — TP 2.0 Open Request
```text
→ 0x490 (MMI):     A0 0F 8A FF 4A FF
← 0x491 (Cluster): A1 0F 8A FF 4A FF
```
The MMI always initiates `A0`; the cluster will not open the channel on its own.

### Step 2 — Ping-Pong Stabilization (~1 second)
Respond to every `A3` ping with `A1 0F 8A FF 4A FF` until stable.

### Step 3 — Power & Version Exchange (Strictly Sequential — ACK Every Frame!)

Firmware disassembly of `MMI3GApplication` (`CDataDisplayDDP1FSM`) confirms these are **Power OFF (`0x0300`) → Power ON (`0x0300`) → Get Version (`0x0302`)**:

| Step | Dir | DDP Payload (after TP header) | Meaning (Firmware-Verified) |
| --- | --- | --- | --- |
| 1 | → MMI | `00 02 4D 02` | **Power OFF** (`FuncID 0x0300`: addr `0x4D` on CAN / `0x3F` on MOST, mode `02`=OFF) |
| | ← Cluster | `01 03 48 02 02` | **Power Status** (`addr=0x48`, `old=02 OFF`, `new=02 OFF`; changes with Kl.15) |
| Delay | ←/→ | `A3` ↔ `A1 0F 8A FF 4A FF` | Keep responding to heartbeat pings! |
| 2 | → MMI | `00 02 4D 02` | **Power OFF** (2nd confirmation observed on A8 4E; MMI retries up to 5× if mismatch) |
| | ← Cluster | `01 03 48 02 02` | **Power Status** (`old=02`, `new=02`) |
| 3 | → MMI | `00 02 4D 01` | **Power ON** (`mode=01` ON) |
| | ← Cluster | `01 03 48 02 01` | **Power Status** (`old=02 OFF` → `new=01 ON`) |
| 4 | → MMI | `02 01 48` | **Get Version Fingerprint** (`FuncID 0x0302`) |
| | ← Cluster | `03 10 48 0B 50 08 0C 45 30 39 00 00 01 00 02 01 01 10` | **Version Status** (multi-frame burst: manufacturer, SW year/week, 4-byte project `"E09\0"`, country/variant, language, DDP major/minor, frame ver, bitmap ver, color depth) |

### Step 4 — Subscribe to Display Zones (`FrameRequest` `0x30`)

Subscribe to the 3 display zones (`01` = StateLine/Top, `02` = List/Middle, `03` = RGI/Nav):

| Step | Dir | DDP Payload | Meaning |
| --- | --- | --- | --- |
| 5 | → MMI | `30 01 01` | Subscribe Zone `01` (Top Line / STL) |
| | ← Cluster | `31 03 01 01 04` | FrameRequest ACK for Zone `01` |
| 6 | → MMI | `30 01 02` | Subscribe Zone `02` (Middle / LIST) |
| | ← Cluster | `31 03 02 01 04` | FrameRequest ACK for Zone `02` |
| 7 | → MMI | `30 01 03` | Subscribe Zone `03` (Navigation / RGI) |
| | ← Cluster | `31 03 03 01 04` | FrameRequest ACK for Zone `03` |

Channel is now **OPEN** and ready for display commands.

---

## 3. DDP 1.0 Opcodes & Wire Format

Every CAN DDP 1.0 message follows **`<Opcode> <PayloadLength> <Params...>`**:

| CAN Opcode | MOST `FuncID` | Example | Description |
| --- | --- | --- | --- |
| `00` | `0x0300` | `00 02 4D 01` | **Power** (`addr`, `01`=ON / `02`=OFF) |
| `01` | `0x0300` | `01 03 48 02 01` | **Power Status** (`addr=0x48`, `oldState`, `newState`) |
| `02` | `0x0302` | `02 01 48` | **Get Version** |
| `03` | `0x0302` | `03 10 48 ...` | **Version Fingerprint Status** |
| `09` | *(Error)* | `09 02 03 E0` | **DDP Fatal Error** (send `A8` & re-handshake!) |
| `30` | `0x0330` | `30 01 AA` | **FrameRequest** — Subscribe to Zone `AA` |
| `31` | `0x0330` | `31 03 AA 01 04` | **FrameRequest Response** |
| `32` | `0x0332` (`cmd=0`) | `32 01 AA` | **Show / Render Frame** — Commit Zone `AA` VRAM to LCD |
| `34` | `0x0332` (`cmd=1`) | `34 01 AA` | **Hide Frame** — Stop displaying Zone `AA` (return to Trip Computer) |
| `36` | `0x0336` | `36 01 AA` | **FrameStart / Claim** — Set VRAM focus pointer to Zone `AA` |
| `3B` | `0x0332` (Status) | `3B 02 AA EE` | **Frame Status Confirmation** (Zone `AA`, Status `EE`) |
| `DC` | `0x03DC` | `DC FF GG HH...` | **DrawRGI** — Navigation turn arrow (`Len`, `Group`, `Data...`) |
| `DE` | `0x03DE` / `0x03DA` | `DE 01 KK` / `DE 00` | **Distance Bar** (`Len=01` + fill `0x00..0xF9`; `Len=00` hides bar) |
| `E0` | `0x03E0` | `E0 DD CC LL ...` | **DrawText** (`Len = 2 + textLen`, `LineID`, `Invert`, `Text[<=94]`) |
| `E2` | `0x03E2` | `E2 01 BB` | **SetStyle** — Force source / color theme (Zone `02` must be active) |
| `E4` | `0x03E4` | `E4 02 PP RR` | **DrawCursor** — List highlight & scroll arrows (Zone `02` must be active) |

### Parameter Reference

#### `AA` — Zone IDs
- `01` → Top Line (`STL`)
- `02` → Middle Area (`LIST`)
- `03` → Navigation Screen (`RGI`)

#### `BB` — Style / Source IDs (Opcode `E2`, verified in `MMI3GApplication` `0x083e2e68`)
- `01` → Telephone (Green)
- `02` → Radio (Red)
- `03` → Address Book
- `04` → Car
- `05` → Navi *(dropped by MMI3GApplication)*
- `06` → Media (Red)

#### `CC` — Text Line IDs (Opcode `E0`)
- **Zone `01` (Top Line):**
  - `01` → Top line complete
  - `02` → Top line left
  - `03` → Top line middle (split mode)
  - `04` → Top line right (split mode / Phone signal bars)
- **Zone `02` (Middle Area):**
  - `05` → Middle header (Title line)
  - `06` → Middle body line 1
  - `07` → Middle body line 2
  - `08` → Middle body line 3
  - `09` → Middle body line 4
- **Zone `03` (Navigation Screen):**
  - `0A` → Street name (Headline)
  - `0B` → Distance to next maneuver (Top left)
  - `0C` → Distance to destination (Bottom left)
  - `0D` → Estimated time of arrival / ETA (Bottom right)

#### `DD` & `LL` — Text Length & Inversion (Opcode `E0`)
- `DD` = `2 + text_byte_length` (max text length in MMI3G firmware: **94 bytes** `0x5E`).
- Example (`"Hello"` on Line `01`, normal): `E0 07 01 00 48 65 6C 6C 6F`
- `LL` (Inversion flag):
  - Lines `01–05`: `00` = White, `01` = Red/Inverted
  - Lines `06–09`: `00` = Source color, `01` = White/Inverted
- To clear a line, send empty text: `E0 02 <LineID> 00`.

#### `PP` & `RR` — Cursor & Scroll Arrows (Opcode `E4`)
Format: **`E4 02 <LinePos> <Arrows>`** (length byte is always `02` — verified in `0x083e693a` & `0x083e2f6c`):
- `LinePos` (`PP`): `00` = no highlight, `01` = Line `06`, `02` = Line `07`, `03` = Line `08`, `04` = Line `09`
- `Arrows` (`RR`, bitmask): `00` = none, `01` = Up arrow (`bit 0`), `02` = Down arrow (`bit 1`), `03` = Up + Down

#### `EE` — Status Codes (Opcode `3B 02 <Zone> <Status>`)
- `00` → Back to Trip Computer / Evicted (cluster took the screen for a warning or menu)
- `01` → Showing after Busy (cluster warning cleared; VRAM content is now visible again)
- `02` → Busy (cluster is currently displaying a warning; will send `01` once free)
- `03` → Showing (Success)
- `04` → Stopped showing (Success after `34 01 <Zone>`)
- `E0` → Fatal Error (appears in `09 02 03 E0` — send `A8` and re-handshake!)

---

## 4. DDP 1.0 Transactions & Pointer Rules

### The VRAM Pointer Rule (Smart Tracking)
- The cluster ignores `E0`/`E2`/`E4` if the currently claimed zone (`36 01 XX`) does not match the target line/opcode (`E2` and `E4` require Zone `02`).
- Just like `MMI3GApplication`'s `activateFrame()` (`0x083e304c`), the pointer **persists** in the last claimed zone until you switch zones, hide the zone, or get evicted. If Zone `02` is already active (e.g. scrolling a list), you can send `E4 02 <pos> <arrows>` + `32 01 02` without re-sending `36 01 02`.

### Full Screen Update (Top + Middle)
| Dir | DDP Payload | Description |
| --- | --- | --- |
| → MMI | `36 01 01` | Claim / Focus Zone `01` (Top Line) |
| → MMI | `E0 DD 01 00 ...` | Write Top Line text |
| → MMI | `36 01 02` | Claim / Focus Zone `02` (Middle Area) |
| → MMI | `E0 DD 05 00 ...` | Write Middle Header |
| → MMI | `E0 DD 06 00 ...` | Write Middle Body 1 (repeat for `07`, `08`, `09`) |
| → MMI | `E4 02 01 02` | Highlight Line 1 (`06`) + Down arrow |
| → MMI | `32 01 02` | Commit / Render **Middle Area** (Zone `02`) |
| ← Cluster | `3B 02 02 03` | Confirms Zone `02` is showing |
| → MMI | `32 01 01` | Commit / Render **Top Line** (Zone `01`) |
| ← Cluster | `3B 02 01 03` | Confirms Zone `01` is showing |

*(Wait for `0xBX` ACK after every transmitted message and send `0xBX` ACK for every received `3B`!)*

### Eviction & Recovery (`3B 02 <Zone> 00/02` and `09 02 03 E0`)
- **Eviction (`3B 02 XX 00` or `02`):** The car needs the screen (e.g., low fuel / ice warning). Send `34 01 XX` to yield cleanly, or wait for the cluster's autonomous `3B 02 XX 01` ("Showing after Busy").
- **Fatal Error (`09 02 03 E0`):** You wrote data without claiming the right zone or violated the zone transition order. Send `A8`, flush queues, and perform a fresh `A0` handshake.

---

## 5. DDP 1.0 Navigation Screen (Zone `0x03`)

### Distance Bar (`DE`)
- **Show:** `DE 01 <fill>` (`0x00` = empty → `0xF9` = full; maps from MOST `0x03DE`)
- **Hide:** `DE 00` (0-byte payload; maps from MOST `0x03DA`)

### Turn Arrows (`DC`)
Format: `DC <Len> <Group> <Data...>`
- `0A`: Standard turn arrows (`00` = Straight, `10` = 20° left, `80` = 180° U-turn left, …)
- `0B`: Highway / Autobahn arrows (`FF` = Long straight from bottom)
- `0C`: Highway exits (`C0` = Exit right, `40` = Exit left)
- `0D`: Complex junctions / overlapping streets
- `0F`: Lane merges (`00` = Merge right)

### Entering Navigation Mode (From Media/Phone)
Flush Zone `02` before claiming Zone `03` to avoid `09 02 03 E0`:
```text
1. Claim Standard   → 36 01 02        (wait ACK)
2. Clear Headline   → E0 02 05 00     (wait ACK)
3. Release Standard → 32 01 02        (wait ACK)
4. Confirm Flush    ← 3B 02 02 00     (send ACK)
5. Claim Nav        → 36 01 03        (wait ACK)
6. Write Texts      → E0 ... 0A/0B/0C/0D (wait ACK)
7. Draw Arrow       → DC ...          (wait ACK)
8. Draw Bar         → DE 01 ...       (wait ACK)
9. Release Nav      → 32 01 03        (wait ACK)
10. Confirm Show    ← 3B 02 03 03     (send ACK)
```

### Exiting Navigation Mode (Back to Media/Phone)
```text
1. Force Source     → E2 01 06        (06 = Media, 01 = Phone)
2. Claim Standard   → 36 01 02
3. Release Standard → 32 01 02
4. Confirm Flush    ← 3B 02 03 00
5. Confirm Show     ← 3B 02 02 03
```

---

## 6. DDP 1.0 Phone Screen & Split Top Line

When using Phone mode (`E2 01 01`), the Top Line (Zone `01`) can be split into Line `03` (middle text) and Line `04` (right side, e.g. signal bars `EE 80 80`..`EE 80 85`):

```text
1. Claim Top Line    → 36 01 01
2. Write Middle      → E0 DD 03 00 ...
3. Write Signal Bars → E0 05 04 00 EE 80 8X   (X = 0..5 bars)
4. Release Top Line  → 32 01 01
5. Confirm Top Line  ← 3B 02 01 03
```

**Switching between Split (`03`+`04`) and Full (`01`) Top Line:** Always clear the old line IDs first (`E0 02 03 00` + `E0 02 04 00` → `32 01 01` ← `3B 02 01 03`, then write `01` — or clear `01` before writing `03`/`04`), otherwise old text remains visible underneath!

---

## 7. Giving Screen Back to Cluster (Stop Displaying)

Send `34 01 <Zone>` (e.g. `34 01 02` for middle area, `34 01 03` after ending navigation).
The cluster confirms with `3B 02 <Zone> 04`. Keep `A3` ↔ `A1` heartbeats active so you can reclaim the screen anytime.

---

## 8. Special Characters & Icons (`EE 80 XX`)

Audi encodes special glyphs/icons using a 3-byte `EE 80 XX` sequence (extended from UTF-8 Unicode Private Use Area `U+E000..U+E0FF`):

| Sign / Icon | Hex Data | Description |
| --- | --- | --- |
| `!` .. `&`, `(` | `EE 80 21` .. `26`, `28` | Punctuation |
| `0` .. `9` | `EE 80 30` .. `39` | Digits |
| `:` .. `@` | `EE 80 3A` .. `40` | Symbols |
| `A` .. `Z` | `EE 80 41` .. `5A` | Uppercase A–Z |
| `[` `\` `]` `^` `_` `` ` `` | `EE 80 5B` .. `60` | Symbols |
| `a` .. `z` | `EE 80 61` .. `7A` | Lowercase a–z |
| `{` `|` `}` `~` | `EE 80 7B` .. `7E` | Braces / bar / tilde |
| Signal `0/5` .. `5/5` | `EE 80 80` .. `85` | Phone signal strength bars |
| Phone Pickup | `EE 80 88` | Call pickup icon |
| `...` | `EE 80 89` | Ellipsis |
| Antenna | `EE 80 9A` | Antenna symbol |
| Speaker crossed | `EE 80 9B` | Muted speaker |
| `→` | `EE 80 9C` | Right arrow |
| `AM` / `PM` | `EE 80 9D` / `9E` | Time AM / PM logo |
| Speaker | `EE 80 9F` | Speaker symbol |
| Play | `EE 80 A0` | Play logo |
| `TP` / `TMC` | `EE 80 A1` / `A2` | TP / TMC badge |
| Speaker crossed (alt) | `EE 80 A3` | Muted speaker (alt) |
| Factory / House / Phone / Mobile / Fax / Pager / Car | `EE 80 A4` .. `AA` | Contact / POI icons |
| Thick `?` | `EE 80 AB` | Bold question mark |
| SIM card | `EE 80 AC` | SIM card symbol |
| `▼` / `►` | `EE 80 AD` / `AE` | Down / right triangle |
| Folder | `EE 80 AF` | Folder symbol |
| Wide Space | `EE 80 BE` | Wide blank space |

---

# PART B — DDP 2.0 (`FBlock 0x90`, `Inst 0x04`)

Used on newer MMI 3G / 3G+ clusters (e.g. A4/A5 B8 FL, Q5, A6/A7 C7, A8 D4).
All 32 CAN TX handlers and all 4 CAN RX parsers have been directly verified in **`V850app.bin` (`DDPS`, `0x29240`–`0x2a0da`)** as well as `MMI3GApplication`.

### Key Differences from DDP 1.0
1. **No `30` FrameRequest / `36` Claim / `32` Release cycle.** Every draw command includes an explicit `frameId` byte.
2. **Dual `Draw` (`0xA0..0xB3`) vs `Update` (`0xC0..0xD3`) opcodes:** `Draw` writes into the cluster's frame cache; `Update` writes and immediately refreshes the visible screen.
3. **Frame visibility & focus** are controlled via `SetFrameStatus` (`0x30`), `FrameUpdate` (`0x31`), `GetDisplayStatus` (CAN TX **`0x32 0x00`**), and cluster-reported `DisplayStatus` (CAN RX **`0x33`**).
4. **System state broadcasts** (`0x40..0x43`) tell the cluster HMI, Navigation, Telephone, and Media readiness.
5. **New UI primitives:** Compass (`0xA1`/`0xC1`), Lane Guidance (`0xA3`/`0xA4`), Traffic Signs (`0xA5`/`0xC5`), Horizontal Deviation Bar (`0xA6`/`0xC6`), Color (`0xB2`/`0xD2`), TextStyle (`0xB3`/`0xD3`), and CodePage (`0x34`).

### Live-CAN & V850-Verified DDP 2.0 Handshake (`0x490` / `0x491`)

1. **TP 2.0 Open & Keep-Alive:** Same as DDP 1.0 (`A0 0F 8A FF 4A FF` ↔ `A1 0F 8A FF 4A FF`; `0x490` polls `A3` after `1050 ms` then every `1000 ms` ↔ `0x491` replies `A1 ...`).
2. **Autonomous `DisplayStatus` (`0x33`)** may arrive from the cluster even before Power init — always ACK it (`0xBX`)!
   - Observed live examples:
     - `33 06 01 05 01 0D 00 00` → `context=0x01, reason=0x05, numVis=1, frame=0x0D (focus=0, offset=0)`
     - `33 09 02 05 02 0B 00 00 04 00 00` → `context=0x02, reason=0x05, numVis=2, frames=0x0B & 0x04`
3. **Power OFF → Power ON → Version:**
   - `→ 0x490`: `00 02 3F 02` (**V850 forwards `0x3F` verbatim**, unlike DDP 1.0's `0x4D`!)
   - `← 0x491`: `01 03 48 02 02` (**ACK with `0xBX`!** Response opcode `0x01`, cluster addr `0x48`)
   - `→ 0x490`: `00 02 3F 01` → `← 0x491`: `01 03 48 02 01`
   - `→ 0x490`: `02 01 3F` → `← 0x491`: `03 <len> 48 <ident> <4B raw sw_version> <windowCaching> ...` (21-field version fingerprint, including `WindowCaching` and up to 18 unsupported frame IDs).
4. **Operating immediately** (no `FrameRequest` step!).

### Important V850 MOST ↔ CAN Gateway Translation Quirks (`V850app.bin`)

If you are talking directly to a DDP 2.0 cluster over CAN (bypassing the MMI/V850), note these exact differences from MOST `FBlock 0x90 Inst 0x04`:

- **`GetDisplayStatus` is CAN `0x32 00` (NOT `0x33`!):** MOST `FuncID 0x0333 Get` translates to CAN TX **`0x32 00`** (`V850app.bin` `0x29fb4`). CAN opcode **`0x33`** is RX-only (`Cluster → MMI`).
- **`Version` RX (`0x03`) keeps `0x48` and uses raw 4-byte ASCII `sw_version`:**
  - For **`0x01` (Power RX)** (`0x2926c`), V850 checks `byte[2] == 0x48` and strips `0x48` before forwarding `<old> <new>` to MOST.
  - For **`0x03` (Version RX)** (`0x292e4`), V850 checks `byte[2] == 0x48` and **keeps `0x48`** as field 0 (`manufacturer`), then wraps the raw 4-byte CAN `sw_version` (`byte[4..7]`) into a 6-byte MOST string (`0x01 <4 chars> 0x00`). On raw CAN, do **not** strip `0x48`, and read `sw_version` as 4 raw bytes with no `0x01` prefix and no `0x00` NUL.
- **`Text` (`0xB0` / `0xD0`) has no encoding byte and no NUL terminator on CAN (`0x29bc8` / `0x29842`):** V850 strips the MOST string encoding prefix byte and stops at the NUL terminator, sending `[0xB0/0xD0, 3 + strlen, frame, cell, style, chars...]` (max 100 payload bytes total).
- **`LaneGuidanceData` (`0xA4` / `0xC4`) payload quirk (`0x29ce6` / `0x29960`):** V850 computes `len = buf[3] - 2` and transmits from `&buf[3]` rather than forwarding `buf[0..]` directly.
- **`TxBufferStatus` (`0x0405`) never appears on CAN (`0x296fc`):** It is answered locally by the V850 reporting free slots in its 8-slot CAN TX ring.
- **Complete V850 CAN RX parser (`0x29240`):** Only 4 incoming opcodes are handled from the cluster: `0x01` (Power), `0x03` (Version), `0x33` (DisplayStatus), and `0x09` (Error, logged only).

### Complete DDP 2.0 CAN / MOST Opcode Table (32 CAN TX + 4 CAN RX, Firmware-Verified)

| CAN TX / Draw | CAN TX / Update | MOST `FuncID` | Name | Verified CAN Wire Payload (after `<Op> <Len>`) |
| --- | --- | --- | --- | --- |
| `00` | — | `0x0300` | **Power** | TX (len 2): `(addr=0x3F, mode: 1=ON / 2=OFF)`; CAN RX `01`: `(0x48, old, new)` |
| `02` | — | `0x0302` | **Version** | TX (len 1): `(addr=0x3F)`; CAN RX `03`: `(0x48, ident, 4B raw sw_ver, 17+ fields)` |
| *(RX `09`)* | — | *(Error)* | **DDP Error** | CAN RX `09`: error bytes (logged by V850) |
| `30` | — | `0x0330` | **SetFrameStatus** | Var (`1 + 2*N`): `(u8 count, [frameId, status]×N)` *(Frame `0x07` = 30 s Compass timer)* |
| `31` | — | `0x0331` | **FrameUpdate** | Var (`1 + 2*N`): `(u8 count, [frameId, param]×N)` |
| `32` | — | `0x0333` (`Get`) | **GetDisplayStatus** | TX (len 0): `32 00` → triggers cluster CAN RX **`33`** |
| *(RX `33`)* | — | `0x0333` (`Status`) | **DisplayStatus** | CAN RX `33`: `(u8 context, u8 reason, u8 numVis, [frame, focus, offset]×N)` |
| `34` | — | `0x0334` | **SetCodePage** | Len 1: `(u8 codePage)` |
| `40` | — | `0x0340` | **DrawHMIState** | Len 3: `(u8 mmi[0..2], u8 display[0..2], u8 audio[0..2])` |
| `41` | — | `0x0341` | **DrawNavigationState** | Len 2: `(u8 navi[0..3], u8 rguide[0..6])` |
| `42` | — | `0x0342` | **DrawTelephoneState** | Len 3: `(u8 phone[0..3], u8 callState[0..4], u8 callType[0..3])` |
| `43` | — | `0x0343` | **DrawMediaState** | Len 1: `(u8 media[0..3])` |
| `A0` | `C0` | `0x03A0` / `0x03C0` | **RGI (Maneuver)** | Var: `(u8 frame, u8 mainElem[0..37], u8 dir[default 0xFF], Stream[<=20])` |
| `A1` | `C1` | `0x03A1` / `0x03C1` | **Compass** | Var: `(u8 frame, u8 mode[0..4], s16 BE angle, Stream[<=4])` |
| `A2` | `C2` | `0x03A2` / `0x03C2` | **DistanceBar** | Var (1 or 2 B): `(u8 frame, [u8 fill])` *(1 byte = hide, 2 bytes = show)* |
| `A3` | `C3` | `0x03A3` / `0x03C3` | **LaneGuidanceHeader** | Len 5: `(u8 frame, u8 boxID, u8 shift, u8 numLanes, u8 laneStructure)` |
| `A4` | `C4` | `0x03A4` / `0x03C4` | **LaneGuidanceData** | Var: V850 sends `buf[3]-2` bytes starting at `&buf[3]` *(see quirk above)* |
| `A5` | `C5` | `0x03A5` / `0x03C5` | **TrafficSign** | Len 4: `(u8 frame, u8 cellNo, u8 symbol, u8 restriction)` |
| `A6` | `C6` | `0x03A6` / `0x03C6` | **HorizDistBar (DevBar)** | Var (1 or 2 B): `(u8 frame, [u8 deviation])` *(1 byte = hide, 2 bytes = show)* |
| `B0` | `D0` | `0x03B0` / `0x03D0` | **Text** | Var: `(u8 frame, u8 cellNo, u8 style, chars[<=97B, no NUL])` |
| `B1` | `D1` | `0x03B1` / `0x03D1` | **Cursor** | Len 5: `(u8 frame, u8 position, u8 style, u8 sl_length, u8 sl_pos)` |
| `B2` | `D2` | `0x03B2` / `0x03D2` | **Color** | Var: `(u8 frame, u8 cellNo, Stream[<=6])` |
| `B3` | `D3` | `0x03B3` / `0x03D3` | **TextStyle** | Len 4: `(u8 frame, u8 cellNo, u8 font, u8 style)` |
| *(Local)* | — | `0x0405` | **TxBufferStatus** | V850/MOST-only local flow control (8-slot TX FIFO free count; never on CAN) |
