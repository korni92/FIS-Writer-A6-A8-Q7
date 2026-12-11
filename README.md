Conversation Log
Okay, kann you know invstigate P1001  to find where the protokoll for cluster communication ist? It must be a bit like this, but P1001 should have a more modern version, that is a bit diffrrent. I suspect it in mme-becker, but i am not shure.

# Audi A8 DIS (Instrument Cluster)

**Tested / observed on:** Audi A8 4E (D3) with MMI 2G / 2G High with PeakCan.

<img width="997" height="771" alt="cluster" src="https://github.com/user-attachments/assets/94657e35-08e7-4df5-9fb7-f312ba62fa5d" />

** Audi BAP DIS Protocol: The Instrument Cluster State Machine
Through extensive reverse engineering, we have decoded how the Audi Instrument Cluster (Tacho) manages its display memory. The cluster does not draw text directly to the screen when receiving a message. Instead, it operates on a VRAM (Video RAM) Pointer State Machine.

Understanding this concept is the key to creating fast, flicker-free, and bus-friendly custom interfaces without crashing the cluster.

**CAN Bus:** Cluster **500 kbps**

**CAN IDs used:**
- `0x490` → MMI / Injector → Cluster (sends data + ACKs)
- `0x491` → Cluster → MMI / Injector (sends ACKs + confirmations)

## 1. Packet Structure

Every CAN frame uses **8 bytes**:

- **Byte 0** = Protocol Header 
- **Bytes 1–7** = Payload
Only Open Request, Heartbeat / Keep-Alive and Ping-Pong doesn't have this specific Byte 0 Protocol Header
In the further documentation the Byte 0 is not added to the paiload for easier writing/reading. 

Byte 0 of the protocol consists of two parts:
* **High Nibble (4 bits):** Packet Type
* **Low Nibble (4 bits):** Sequence Counter / Transaction ID (0–15)


| Type   | Name       | Description                                                                                           | Example |
|--------|------------|-------------------------------------------------------------------------------------------------------|---------|
| `0x10` | DATA END   | Single frame **or** the last frame of a multi-frame message. Expects an immediate ACK.                | `0x15`  |
| `0x20` | DATA BODY  | Intermediate frame of a multi-frame message. Usually does not require an immediate ACK.               | `0x25`  |
| `0xB0` | ACK        | Acknowledgment. The lower nibble contains the sequence number the receiver expects *next*.            | `0xB5`  |

**Sequence Counter & Transaction ID Rules**
* **Standard Increment:** The sender generally increments the counter modulo 16: `next frame = (current + 1) % 16`.
* **seperate counter for rx/tx side** The MMI uses the clusters last counter to send `B0 ACK` and the cluster ueses MMIs counter to send matching `B0 ACK`
* **ACK Handling:** After receiving an `ACK(N)` (e.g., `0xB5`), the next transmitted frame must start with Sequence ID `N` (e.g., `5`).
* **The Transaction ID (ReqID) Concept:** The sequence counter is not just a packet counter; it acts as a logical Transaction ID. When the cluster sends an asynchronous logical response (such as a parameter response or a `3B` zone confirmation), it will stamp the response with the **exact same Sequence ID** that was used in your last send data block matching the zone. This allows the system to securely pair requests and responses, even if hundreds of `0xA3` Keep-Alive pings were exchanged in the meantime.

2. Sequence Counters & ACKs
The BAP transport layer is strictly sequential. Every message sent to the cluster includes a Sequence ID (0x00 to 0x0F / 0-15).
You must wait for the cluster to send an Acknowledge (ACK, starting 0xB0) containing your expected sequence number before sending the next frame.
If the cluster is busy rendering, it might reply with a 0x9X (Hardware Busy) ACK. You must wait (~50-100ms) and retry the same sequence.

### Heartbeat / Keep-Alive
Both sides must keep sending heartbeats or the channel dies after ~5 seconds silence from cluster (`0x491`). Usually the reciever of the `open request` sends A3.

- Ping: `A3` (are you stil there?)
- Pong: `A1 0F 8A FF 4A FF` (yes I am!)

Both sides work asyncron!

## 2. Handshake & Reconnection Sequence (Critical!)

This full sequence **must** be performed after power-on, after >5s silence, or after receiving error frame (e.g. `0xA8`).

### Step-by-step Handshake

1. **Open Request**
→ MMI:   A0 0F 8A FF 4A FF
← Cluster: A1 0F 8A FF 4A FF

The MMI takes the active part in opening the channel. The cluster will not do this. 

2. **Ping-Pong Stabilization** (~1 second)
← Cluster: A3 ...
→ MMI:     A1 0F 8A FF 4A FF
(repeat until stable)


3. **Parameter Exchange** (strictly sequential – wait for ACK after each!)

| Step | Direction | Payload (after header)         | Notes                                                |
|------|-----------|--------------------------------|------------------------------------------------------|
| 1    | → MMI     | 00 02 4D 02                    | Param Request 1 (Seq 0)                              |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 1)                             |
|      | ← Cluster | 01 03 48 02 02                 | Param Response (Seq 0) (changes with ignition on off)|
|      | → MMI     | BX                             | ACK from MMI (Seq 1)                                 |
| Delay| ← Cluster | A3                             | Cluster pauses to process. Keep responding to PINGs! |
| Delay| → MMI     | A1 0F 8A FF 4A FF              | send PONG                                            |
| 2    | → MMI     | 00 02 4D 02                    | Param Request 2 (Seq 1)                              |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 2)                             |
|      | ← Cluster | 01 03 48 02 02                 | Param Response (Seq 1)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 2)                                 |
| 3    | → MMI     | 00 02 4D 01                    | Param Request 3 (Seq 2)                              |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 3)                             |
|      | ← Cluster | 01 03 48 02 01                 | Param Response (Seq 2)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 3)                                 |
| 4    | → MMI     | 02 01 48                       | Param Request 4 (Seq 3)                              |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 4)                             |
|      | ← Cluster | 03 10 48 0B 50 08 0C           | Final Burst: BODY Frame 1 (Seq 3)                    |
|      | ← Cluster | 45 30 39 00 00 01 00           | Final Burst: BODY Frame 2 (Seq 4)                    |
|      | ← Cluster | 02 01 01 10                    | Final Burst: END Frame (Seq 5)                       | 
|      | → MMI     | BX                             | Final ACK from MMI (Seq 6)                           |
| 6    | → Cluster | A3                             | Channel Open PING                                    |
|      | → MMI     | A1 0F 8A FF 4A FF              | Channel Open PONG                                    |

It's important to tell the cluster which screen Display Options we want to write to

| Step | Direction | Payload (after header)         | Notes                                                |
|------|-----------|--------------------------------|------------------------------------------------------|
| 7    | → MMI     | 30 01 01                       | Claim Area 1 top line (Seq 4)                        |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 5)                             |
|      | ← Cluster | 31 03 01 01 04                 | Param Response (Seq 6)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 7)                                 |
|      | → MMI     | 30 01 02                       | Claim Area 2 middle part (Seq 5)                     |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 6)                             |
|      | ← Cluster | 31 03 02 01 04                 | Param Response (Seq 7)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 8)                                 |
|      | → MMI     | 30 01 03                       | Claim Area 3 navigation screen(Seq 6)                |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 7)                             |
|      | ← Cluster | 31 03 03 01 04                 | Param Response (Seq 8)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 9)                                 |

* BX: the X is for the sequenz number
  
8. **Channel is now OPEN** – ready to write data

## 3. Messages
Claim Area:
36 01 01 -> Top Line of the cluster (where Radio Station is displayed)
36 01 02 -> To write to the middle section
36 01 03 -> To write to the Nav screen

###The Holy Trinity of Opcodes
36 01 XX (Claim / Focus Pointer):
This tells the cluster: "Set your internal memory pointer to Zone XX." It opens the context. You cannot write data unless the pointer is set to your target zone.

E0, E2, E4 (Write to RAM):
These commands write text, colors, or cursor positions into the background buffer of the currently focused zone. This does not update the physical screen yet!
E2 and E4 can only be used, when the pointer/claimed Zone is at 02. Otherwiese the cluster will simply ignore these opcodes. Pointer/Claim MUST Show to the Zone matching the 
desired line to send data to. Having pointer/claim at 36 01 01 (top line) and using `E0 AA 05` for middle part, will result in the cluster ignoring this data, or when pointer/Claim at 36 01 02 and sending data to line 01-04. 

32 01 XX (Release / Render):
This is the "Execute" command. It tells the cluster: "Take whatever is currently sitting in the VRAM buffer of Zone XX and push it to the physical LCD screen."
The advantage is, you can preload data to the desired area and release when you want to. When VRAM Buffer is released, it Shows its latest content. 

Write Data:
`E0 AA BB LL XX XX XX
XX XX XX XX XX XX XX`

`E0: command to write
AA: 02 + lenght for the Text to show
BB: Line to write to
XX: Data in ASCII`

Text can also be nested, instead of writing each line indiviually. But each line needs to prepared in the way described above. 
Usually it looks like this when the whole content is replaced:

| Dir     | Message                          | Description                              |
|---------|----------------------------------|------------------------------------------|
|→ MMI    | `36 01 01`                       | Claim top line                           |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA BB 00 XX XX XX`           | write top line                           |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `36 01 02`                       | Clear entire zone                        |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 05 00 XX XX XX`           | Middle header                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 06 00 XX XX XX`           | Middle body 1                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 07 00 XX XX XX`           | Middle body 2                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 08 00 XX XX XX`           | Middle body 3                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 09 00 XX XX XX`           | Middle body 4                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E4 02 01 02`                    | Menu/highlight control (when needed)     |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `32 01 02`                       | commit to top line                       |
|← Cluster| `ACK`                            | ACK                                      |
|← Cluster| `3B 02 02 03`                    | cluster confirms that it shows middle    |
|→ MMI    | `ACK`                            | ACK                                      |
|→ MMI    | `32 01 01.`                      | comit to middle part                     |
|← Cluster| `ACK`                            | ACK                                      |
|← Cluster| `3B 02 01 03`                    | cluster confirms that it shows top line  |
|→ MMI    | `ACK`                            | ACK                                      |

Pro-Tip: Smart Tracking (Zero-Overhead Updates)
The pointer stays in the last claimed zone until someone else (like the OEM Radio) claims a different zone.
If you are already in Zone 02 (e.g., scrolling through a menu), you do not need to send 36 01 02 again! You simply send the new cursor position (E4) and the Render command (32 01 02). This cuts CAN bus traffic in half and makes your UI smooth.

## 4. Important Opcodes

| Opcode | Example                          | Description                                                 |
|--------|----------------------------------|-------------------------------------------------------------|
| `30`   | `30 01 AA`                       | Initialize / Subscribe to Zone                              |
| `31`   | `31 03 AA 01 04`                 | Answere to claim                                            |
| `32`   | `32 01 AA`                       | Release / Commit transaction                                |
| `34`   | `34 01 AA`                       | Stop displaying content                                     |
| `36`   | `36 01 AA`                       | Claim / Start transaction (Zone)                            |
| `E0`   | `E0 DD CC LL ...`                | Write text (Len + Line + Text color + data)                 |
| `E4`   | `E4 ...`                         | Menu/highlight control                                      |
| `E2`   | `E2 01 BB`                       | Force source (Phone=01, Media=06, ...)                      |
| `3B`   | `3B 02 AA EE`                    | Cluster confirmation after Release and Status Code          |
| `09`   | `09 ...`                         | BAP Error                                                   |
| `DC`   | `DC FF GG HH`                    | Draw Navigation Arrow (Length + Group + Data)               |
| `DE`   | `DE JJ KK.`                      | Draw Navigation Distance Bar (01 + Fill level, 00 hides)    |

- `AA` → Zone ID
- `BB` → Screen Display Option
- `CC` → Text Line ID
- `DD` → Text Length
- `EE` → Status Code
- `FF` → amount of following bytes
- `GG` → Group of Arrows
- `HH` → Arrow configuration
- `JJ` → 00 = status bar off | 01 = status bar on
- `KK` → FF - 00 full - empty
- `LL` → Text color 00 = 01 Color inversion
  
### AA Zone IDs
- `01` → Top line
- `02` → Middle area
- `03` → Nav screen

### BB Screen Display Option
- `01` → Telephone (Green)
- `02` → Radio (Red)
- `06` → Media (Red)

### CC Text Line IDs (for opcode `E0`)
- `01` Top line complete
- `02` Top line left
- `03` Top line middle
- `04` Top line right side
- `05` Middle header
- `06` Middle body 1
- `07` Middle body 2
- `08` Middle body 3
- `09` Middle body 4

### CC Navigation screen (Only for clamimed Screen Zone ID 03 wirh opcode `E0`)
- `0A` Headline (Street name)
- `0B` Top left (Distance/Turn info)
- `0C` Bottom left (Distance till Destination)
- `0D` Bottom right (Time at arrival)

### EE Status Code (for opcode `3B`)
- `00` → Back to Trip Computer
- `01` → Showing after Busy (Success) (Cluster screen is free again after showing a warning and displaying send data)
- `02` → Busy (Cluster is actively displaying a vehicle warning/info. Will show content automatically after sending status 01)
- `03` → Showing (Success)
- `04` → Stops showing (Success)
- `E0` → FATAL ERROR (needs Hardware Restart)

**Hardware Busy (`0x9X`)**
Receiving a `0x9X` response does **not** mean "wait X * 10 milliseconds". The `X` represents the **Sequence ID** the hardware is currently busy processing or the exact sequence where it lost synchronization.
* **Single-Frame Scenario:** If the cluster replies with `0x9X` after a single frame, it simply means "I am currently busy processing Sequence X." **Do not resend the frame.** Reset your timeout and continue listening until the cluster finishes and sends the actual `0xBX` ACK.
* **Multi-Frame Burst Scenario:** If the cluster replies with `0x9X` in the middle of a fast multi-frame transfer, it means "I lost sync starting at Sequence X." You must immediately abort the current transmission, wait for a short recovery delay, and **resend the entire multi-frame block** from the beginning.

**Fatal Error (`0x09`)**
If you receive a payload indicating a fatal error (e.g., `0x09 02 03 E0` inside a `0x1X` DATA END frame), you have violated the protocol's state machine. Common causes include trying to write to a zone without claiming it first, or failing to release a zone properly. This causes a crash in the cluster's internal parser. To recover, you must send a `0xA8` (Channel End / Reset) to clear the cluster's buffers and initiate a completely new `0xA0` handshake.

**Busy `02`/showing after busy `01`
When the zone is claimed, and the cluster needs it for itself: it sends lineID + 00. When the cluster is finishing shownig whatever it needed the screen for it will send LineID + 01 and showing the last screen content of the zone from VRAM. When trying to new data while cluster is using the zone itself, it will tell LineID + 02, when its done it will send LineID + ß1 and start showing the content. 

03 E0: "You sent payload E0 but I don't know where to put it!"
Cause: You tried to send data (E0/E4) without claiming a zone (36) first, or you previously released/stopped the zone and forgot to reclaim it.
Solution: Always ensure your state machine tracks the current_active_zone. If it doesn't match your target, send 36 first.

The A8 Command (TP_RESET / The Kill Switch)
A8 is the logical channel disconnect. The cluster will send A8 to you if:
- You ignore a 09 error and keep spamming data.
- You take too long to respond to a Ping (TP_PING).
- The car goes to sleep (Kl.15 / Ignition OFF).

The "Fail-Fast" Rule: If you receive an A8, your code must immediately stop sending data, flush all transmit queues, and mark tacho_connected = false. You must wait, and then initiate a completely fresh A0 -> A1 handshake. If you keep sending data after an A8, your messages will timeout indefinitely and the cluster will not to react.

Eviction Status for OPCODE`3B` (The Car Taking Over)
Sometimes, the car needs the screen (e.g., for a low-fuel warning or ice warning).
When you send a Render command (32), the cluster might reply with a confirm message ending in 00 or 02 instead of the successful 03 or 04.
This means Eviction. The cluster is denying your render request.
Protocol compliance: You must be a good guest. Send 34 01 XX (Stop/Abort Zone) immediately to hand control back to the car. Wait 2-3 seconds, then try to redraw your UI.

### DD Text Length Calculation
Len = following Payload of data, expt Byte 0

Example: `"Hello"` (LineID + Text color + 5 chars) → `E0 07 01 00 48 65 6C 6C 6F`

### LL Text color
Line ID 06-09:
Can be inverted between white 01 and Display Screen Option color 00

Line ID 01 - 05
Can be inverted between white 00 and red 01


### Indicator/Highlight (for opcode `E4`)
E4 AA BB CC
- `AA` Line 1-4 (00 for no line, 01 for line at 06, 02 for line at 07, ...)
- `BB` Arrow control (00 no arrow, 01 arrow up, 02 arrow down, 03 arrow up and down)
- `CC` unknown

## 5. Typical Transaction 

Just Top Line
```text
1. Claim     → 36 01 01    → wait ACK
2. Write     → E0 ...      → wait ACK (multi-frame: 20 → 20 → 10)
3. Release   → 32 01 01    → wait ACK
4. Confirm   ← 3B ...      → send ACK
````

Nested Update whole screen
```text
1. Claim     → 36 01 01    → wait ACK
2. Write     → E0 ...      → wait ACK (multi-frame: 20 → 20 → 10)
3. Claim     → 36 01 02    → wait ACK
4. Write     → E0 ...      → wait ACK (multi-frame: 20 → 20 → 10)
5. Indicator → E4 ...      → wait ACK
6. Release   → 32 01 02    → wait ACK
7. Confirm   ← 3B 02 02 03 → send ACK
8. Release   → 32 01 01    → wait ACK
9. Confirm   ← 3B 02 01 03 → send ACK
````

It's also possible to just replace one line or more in the middle part by sending `Write E0` for the wanted line and `Release` if you don't switch the screen between radio, telephone or gave it to the cluster before. This works as long as just the middle part content is update, when top part needs an update, for the next middle part write, it needs to be claimed again with `36`.
For example: The middle area was already claimed for the mode and the lines 05 - 09 need to be updated, just sending the lines that should be updated and release it.

Updating line or lines on the active middle part
```text
1. Write     → E0 ...      → wait ACK (multi-frame: 20 → 20 → 10)
2. Release   → 32 01 02    → wait ACK
3. Confirm   ← 3B 02 02 03 → send ACK
````

Updating just Indicator/Highlight
```text
1. Indicator → E4 ...      → wait ACK
2. Release   → 32 01 02    → wait ACK
3. Confirm   ← 3B 02 02 03 → send ACK
```
Just updating the `Indicator/Highlight` is possible, by sending the Opcode `E4` with needed configuration and after ACK from cluster, just send write command `32 01 02` and this will be confirmed by the cluster. 

If a line needs to be cleared, just send empty Data for it, otherwise the content stays there
till the line ID is used again.

## 6. Navigation Screen (Zone 0x03)

The Navigation screen is handled completely separately from the Media/Telephone views. It utilizes Zone 0x03 and introduces unique graphical opcodes for drawing turn arrows and distance bars.
Navigation Graphics

### Distance Bar (Opcode DE)
Draws the vertical progress bar on the right side of the screen (typically used for distance to next turn).
```text
Show Bar: DE 01 XX (Where XX ranges from 0x00 empty to 0xF9 full).
Hide Bar: DE 00
```

### Turn Arrows (Opcode DC)
Draws the graphical arrows. The structure is: DC AA BB CC CC...
```text
- AA = Length of following bytes
- BB = Arrow Group (Acts like a directory/category)
- CC = Data (Specific arrow modifier/angle. Can be multiple bytes)
```

### Known Arrow Groups (BB):
```text
- 0A: Standard turn arrows (Data 00 = Straight, 10 = 20° left, 80 = 180° U-turn left, etc.)
- 0B: Highway/Autobahn arrows (Data FF = Long straight from bottom)
- 0C: Highway Exits (Data C0 = Exit right, 40 = Exit left)
- 0D: Complex junctions / overlapping streets
- 0F: Lane merges (Data 00 = Merge right)
```

### Navigation Transaction Flows
The cluster state machine is very strict when transitioning between standard modes (Zone 02) and Nav mode (Zone 03). You must explicitly flush the active zone before claiming the other, otherwise the cluster will crash (0x09 E0).

Entering Nav Mode (From Media/Phone)
To enter Nav mode, you must first clear the middle section of the standard screen, release it, and then claim the Nav zone.
```text
1. Claim Standard   → 36 01 02       → wait ACK
2. Write Empty      → E0 02 05 00    → wait ACK (Clear headline)
3. Release Standard → 32 01 02       → wait ACK
4. Confirm Flush    ← 3B 02 02 00    → send ACK (Cluster acknowledges 02 is flushed)
5. Claim Nav        → 36 01 03       → wait ACK
6. Write Texts      → E0 ... 0A/0B/0C→ wait ACK
7. Draw Arrow       → DC ...         → wait ACK
8. Draw Bar         → DE ...         → wait ACK
9. Release Nav      → 32 01 03       → wait ACK
10. Confirm Show    ← 3B 02 03 03    → send ACK
```

### Updating Active Nav Mode
Once Zone `03` is active, you can update it just like Zone `02`.
```text
1. Claim Nav        → 36 01 03       → wait ACK
2. Write/Draw       → E0 / DC / DE   → wait ACK
3. Release Nav      → 32 01 03       → wait ACK
4. Confirm Show     ← 3B 02 03 03    → send ACK
```

### Exiting Nav Mode (Back to Media/Phone)
Just claiming Zone `02` is not enough to force the cluster to leave the Nav screen. You must send a source switch command `E2`, followed by a dummy Claim/Release of Zone `02` to force the UI to redraw.
```text
1. Force Source     → E2 01 06       → wait ACK (06 = Media, 01 = Phone)
2. Claim Standard   → 36 01 02       → wait ACK
3. Release Standard → 32 01 02       → wait ACK
4. Confirm Flush    ← 3B 02 03 00    → send ACK (Cluster acknowledges 03 is flushed)
5. Confirm Show     ← 3B 02 02 03    → send ACK (Cluster confirms 02 is now showing)
```

## 7. Phone Screen Option (E2 01 01)

Specialities of Phone screen option. It has some extra line options and signs.
In Top Line `36 01 01`, lets show an signal strenght indicator in top line with a second message for write to line 4 `E0 DD 04`. If Top line is split, the middle part is adressed with Text Line ID `03` and the right side with Text Line ID `04`

### Phone signal strenght handled for quick update

EE 80 8X

- `X` for filled signal bars 0-5

```text
1. Claim              → 36 01 01                → wait ACK
2. Write middle part  → E0 DD 03 00 ...         → wait ACK (multi-frame: 20 → 20 → 10)
3. Write right part   → E0 DD 04 00 EE 80 8X    → wait ACK 
4. Release            → 32 01 02                → wait ACK
5. Confirm            ← 3B 02 03 03             → send ACK
```

Signal strengh is handled like all other, it can be updated indivdually. 

## 9. Giving screen back to cluster (stop displaying)
If Trip Computer should be displayed again, the Opcode `34` is used for this. I have just seen it in combination with middle part (34 01 02) and after stopping navigation (34 01 03), so the Nav screen cant be reaced when not active. 
The cluster will confirm this with Opcode `3B` with matching zone ID and Status `04` at the end. (3B 02 AA EE).
It's important to keep Heartbeat / Keep-Alive active, so the screen can always be reclaimed. 

## GOOD TO KNOW:

### After using split Top Line
When split Top line (line ID `03` `04` was used and it should be used the whole top line (line ID `01`), the MMI sends claim `36 01 01`, sends empty data for line IDs `03` `04`, releases and after getting confirm `3B`, it claims top line `36 01 01` again and sends data to line ID `01`
Opposite when using split top line, `01` needs to be cleared.
If the previous content is not cleared, when switching, it shows old content underneath the new.

```text
1. Claim              → 36 01 01                → wait ACK
2. Clear Line ID 03   → E0 02 03 00             → wait ACK
3. Clear Line ID 04   → E0 02 04 00             → wait ACK
4. Release            → 32 01 01                → wait ACK
5. Confirm            ← 3B 02 03 03             → send ACK
6. Claim              → 36 01 01                → wait ACK
7. Writes Line ID 01  → E0 DD 01 00 ...         → wait ACK (multi-frame: 20 → 20 → 10)
8. Release            → 32 01 01                → wait ACK
9. Confirm            ← 3B 02 01 03             → send ACK
```
### Special letters

Are treated as letters. Here are the HEX data to send to show the special ones, Audi an own format
| Sign         | Hex Data      | Describtion             |
|--------------|---------------|-------------------------|
| `!`          | EE 80 21      |                         |
| `"`          | EE 80 22      |                         |
| `#`          | EE 80 23      |                         |
| `$`          | EE 80 24      |                         |
| `%`          | EE 80 25      |                         |
| `&`          | EE 80 26      |                         |
| `(`          | EE 80 28      |                         |
| `0`          | EE 80 30      |                         |
| `1`          | EE 80 31      |                         |
| `2`          | EE 80 32      |                         |
| `3`          | EE 80 33      |                         |
| `4`          | EE 80 34      |                         |
| `5`          | EE 80 35      |                         |
| `6`          | EE 80 36      |                         |
| `7`          | EE 80 37      |                         |
| `8`          | EE 80 38      |                         |
| `9`          | EE 80 39      |                         |
| `:`          | EE 80 3A      |                         |
| `;`          | EE 80 3B      |                         |
| `<`          | EE 80 3C      |                         |
| `=`          | EE 80 3D      |                         |
| `>`          | EE 80 3E      |                         |
| `?`          | EE 80 3F      |                         |
| `@`          | EE 80 40      |                         |
| `A`          | EE 80 40 - 5A | Big letters A to Z      |
| `[`          | EE 80 5B      |                         |
| `\`          | EE 80 5C      |                         |
| `]`          | EE 80 5D      |                         |
| `^`          | EE 80 5E      |                         |
| `_`          | EE 80 5F      |                         |
| `            | EE 80 60      |                         |
| `a`          | EE 80 61 - 7A | Small letters a to z    |
| `{`          | EE 80 7B      |                         |
| straight bar | EE 80 7C      |                         |
| `}`          | EE 80 7D      |                         |
| `~`          | EE 80 7E      |                         |
| `Signal 0/5` | EE 80 80      |                         |
| `Signal 1/5` | EE 80 81      |                         |
| `Signal 2/5` | EE 80 82      |                         |
| `Signal 3/5` | EE 80 83      |                         |
| `Signal 4/5` | EE 80 84      |                         |
| `Signal 5/5` | EE 80 85      |                         |
| Phone Pickup | EE 80 88      |                         |
| `...`        | EE 80 89      |                         |
|Antenna symbl | EE 80 9A      |                         |
|Speaker crossed| EE 80 9B      |                         |
| `→`          | EE 80 9C      |                         |
| Time AM Logo | EE 80 9D      |                         |
| Time PM Logo | EE 80 9E      |                         |
| Speaker      | EE 80 9F      |                         |
| Play logo    | EE 80 A0      |                         |
| TP logo      | EE 80 A1      |                         |
| TMC logo     | EE 80 A2      |                         |
|Speaker corssed| EE 80 A3      |                         |
| Factory symbol| EE 80 A4      |                         |
| House symbol | EE 80 A5      |                         |
| Phone symbol | EE 80 A6      |                         |
| Mobil symbol | EE 80 A7      |                         |
| Fax symbol   | EE 80 A8      |                         |
| Pager symbol | EE 80 A9      |                         |
| Car symbol   | EE 80 AA      |                         |
| thick `?`    | EE 80 AB      |                         |
| Simc. symbol | EE 80 AC      |                         |
| `▼`          | EE 80 AD      |                         |
| `►`          | EE 80 AE      |                         |
| Folder symbol| EE 80 AF      |                         |
| Big Space    | EE 80 BE      |                         |



Scanning all P1001 binaries and archives for Kombi, DDP, BAP, and TP2.0 references — waiting for the scan to complete.

Found it — it is not in mme-becker (which is only the multimedia engine). The cluster protocol in P1001 is DDP 2.7 (CombiDDP2 / DSIDataDisplayDDP2), split across lsd.jxe (Java HMI state machine & command pool, 1,831 hits), MMI3GApplication (native C++ DataDisplayDDP2PresCtrl / DDPThread / BapCommDevCtrl, 482 hits), and MMI3GNavigation (CAKombiCompressor for cluster graphics, 219 hits). Next, I'll extract the exact classes, DSI methods, and protocol opcodes from those files.

It is not in mme-becker — mme-becker is only QNX's MultiMedia Engine (audio/media playback & database) and contains no cluster protocol code.

In P1001, the cluster communication stack follows the architecture documented right inside the binary's own trace diagram (| HMI | -> | PresCtrl | -> | FBlock | -> | Kombi |) and lives across three main files:

1. Where the protocol lives in P1001
Native C++ Protocol & State Machine (Main RE Target): MMI3GApplication (SH-4 ELF, 10.7 MB)
Contains both protocol generations side-by-side (stripped ELF, but packed with [DD] / [DD-MSC] / <!DD> trace strings and source filenames):
DDP 1.0 (DataDisplayPresCtrl / CDataDisplayDDP1FSM.cpp, MMI3G_PA DevMain v1.08) — strings around file offsets 0x008d2ce0–0x008d5ce0. This corresponds to the older Audi A8 4E / MMI 2G style protocol you pasted.
DDP 2.0 (DataDisplayDDP2PresCtrl / CDataDisplayDDP2PresCtrl.cpp / CDataDisplayDDP2FSM.cpp, MMI3G+ DevMain v3.18) — strings around file offsets 0x008d7360–0x008dc6cc (plus <!DD> engineering hooks at 0x008dadac–0x008db410). This is the newer protocol version used by P1001.
Car Kombi settings (CCarKombiPresCtrl.cpp, CCarKombiBAPHandler.cpp, CCarKombiCDEFHandler.cpp) — handles board computer / clock / units / SIA settings via BAP or CDEF (separate from DIS screen drawing).
High-Level Screen & Command Builder (Java J9 HMI): lsd.jxe (28.1 MB)
Packages de/audi/tghu/combi/ddp2/* and de/audi/atip/hmi/combi/ddp2/* (CombiConnectorDDP2, CombiDriver, CombiCommandQueue, CombiFrameStatusHandler, CommandPool, CommandTypeInitialisation, CommandTypeInitialisationHUD, CommandTypeScreenUpdateList, CommandTypeScreenUpdateNavi, CommandTypeScreenUpdateMMIHint, DatacontainerPool).
Talks to MMI3GApplication over the DSI interface org.dsi.ifc.datadisplayddp2.DSIDataDisplayDDP2 (exact method list is also readable directly in DSITracer.jar → DSIDataDisplayDDP2Proxy.class & DSIDataDisplayDDP2ListenerProxy.class).
MOST Kombi (KoMo) Color Graphics Streaming: MMI3GNavigation
CAKombiCompressor, CKOMOViewPresCtrl, CKOMONavInfoPresCtrl — used when MOST Kombi Coded is enabled to stream compressed map/image surfaces, fading, and bargraph updates directly over MOST.
Trace Scope Index: ClusterInstrumentScopes.hbtc lists all three subsystems (datadisplay_ddp2, datadisplay_ddp1, and MOST Kombi (KoMo)).
2. Why it differs from your A8 4E (DDP 1.0 / CAN TP 2.0) doc
MOST FBlock instead of direct raw CAN 0x490/0x491: MMI3GApplication does not emit raw CAN TP 2.0 frames (0x490/0x491 / A0/A1/A3/1X/2X/BX) itself. Instead, CDataDisplayDDP2PresCtrl talks to a MOST Function Block (FBlock) via Harman Becker's MOSTSubSystem (CHBLogDev). On CAN-based clusters, the CAN Gateway (J533) bridges MOST DataDisplay FBlock messages onto CAN TP 2.0 (0x490/0x491) — which is why the version screen in MMI3GApplication labels them "DDP1.0 / TP2.0" and "DDP2.0 / TP2.0". On newer D4/C7 clusters (MOSTKombiCoded), the cluster is directly on MOST.
DDP 1.0 (A8 4E) vs. DDP 2.0 (P1001) command model:
DDP 1.0 (CDataDisplayDDP1FSM.cpp) matches your doc: fixed zones (STLFRAME, LISTFRAME, RGIFRAME), showFrame/hideFrame, and fixed cell helpers (drawStatusLine, drawTitleLine, drawTextInList, drawCursor, drawPhoneBar, drawRGI, drawDistanceBar, drawStreetName, drawDistToManeuver, drawETA, drawDTD).
DDP 2.0 (CDataDisplayDDP2PresCtrl.cpp + DSIDataDisplayDDP2) generalizes the screen into Frames + Cells (Frame 0x%02x, Cell 0x%02x) with Window Caching, TxBuffer flow control (getTxBuffer, NORMAL_MODE / QUEUEING_MODE), and explicit Update vs. Draw calls:
Frame lifecycle: SetFrameStatus (visibility/focus/offset), FrameUpdate, GetDisplayStatus → DisplayStatus(Context, Reason, NumVis, Frame, Focus, Offset)
App state broadcasts: DrawHMIState(mmi, display, audio), DrawNavigationState, DrawMediaState, DrawTelephoneState
Text & styling: UpdateText/DrawText, UpdateTextStyle/DrawTextStyle (font + style), UpdateColor/DrawColor, UpdateCursor/DrawCursor (position, style, scrollbar length/pos), SetCodePage
New Nav / Assist primitives: UpdateRgi/DrawRgi (with explicit fallback note "data passed in DDP1.0 format from HMI"), UpdateCompass/DrawCompass, UpdateDistanceBar/DrawDistanceBar, SetDeviationBar, SetTrafficSign, SetLaneGuidanceHeader, SetLaneGuidanceData, and HUD init (CommandTypeInitialisationHUD)
Extended handshake/version fingerprint: DDP%d.%d Ch%d.%d Fr%d.%d Bm%d.%d, WindowCaching, display resolution (88x64 up to 320x240 / 800x480), and an unsupported Frames list.

If you want to go deeper, I can analyze the SH-4 code in MMI3GApplication around CDataDisplayDDP2PresCtrl (and CDataDisplayDDP1FSM) to pull out the exact MOST FBlock ID, FuncIDs, and wire byte layouts for each DDP 2.0 command.

I want to use this to information to send data with an ESP32 to the cluster myself. So first we should save this by trying to disassamble the DDP1.0 and DDP2.0 into c++ so we have the way the MMI does it for TP2.0 also the handshake with the cluster in both versions, can and most

I have finished disassembling the DDP 1.0 (CDataDisplayPresCtrl v1.08 / CDataDisplayDDP1FSM) and DDP 2.0 (CDataDisplayDDP2PresCtrl v3.18 / CDataDisplayDDP2FSM) stacks from MMI3GApplication (P1001, SH-4 LE, load base 0x08040000) and saved the reconstructed ESP32-ready C++17 headers and protocol reference in your workspace:

Created Files
mmi3g_cluster_ddp1.hpp — Header-only, zero-heap C++17 implementation containing:
mmi3g::Tp20Channel: VW/Audi CAN TP 2.0 transport on 0x490/0x491 (A0/A1 open, A3↔A1 keep-alive + 5 s silence watchdog, A8 fail-fast reset, 0x2X/0x1X/0xBX sequencing, and 0x9X Hardware Busy single-frame wait vs. multi-frame burst retry).
DDP 1.0 codecs (can_codec + most_codec): All 14 FBlock 0x90 Inst 0x01 FuncIDs (0x0300..0x0405) and their J533 Gateway CAN mappings (00/01, 02/03, 30/31, 32/34/3B, 36, 09, DC, DE 01/DE 00, E0, E2, E4, plus Audi EE 80 XX PUA symbols).
mmi3g::ddp1::Ddp1Client: Full CDataDisplayDDP1FSM handshake (TpConnecting / MostNotifying → InitTxBuffer → InitPowerOff [5x retry] → InitPowerOn [5x retry] → InitVersion → InitStlFrame → InitListFrame → InitRgiFrame → Operating), plus mActiveFrame pointer tracking (mirroring activateFrame at 0x083e304c to skip redundant 36 01 XX claims).
mmi3g_cluster_ddp2.hpp — Header-only, zero-heap C++17 implementation containing:
All 33 DDP 2.0 FuncIDs (FBlock 0x90, Inst 0x04): Power (0x0300), 21-field Version (0x0302), SetFrameStatus (0x0330), FrameUpdate (0x0331), DisplayStatus (0x0333), SetCodePage (0x0334), system states (0x0340..0x0343), all Draw (0x03A0..0x03B3) and Update (0x03C0..0x03D3) commands (Rgi, Compass, DistanceBar, LaneGuidanceHeader/Data, TrafficSign, HorizDistBar, Text [97-byte cap], Cursor, Color, TextStyle), and TxBufferStatus (0x0405).
mmi3g::ddp2::Ddp2Client: Full CDataDisplayDDP2FSM state machine supporting both MOST FBlock 0x90 Inst 0x04 and a CAN TP 2.0 adapter (most_to_can_ddp2), including the 3-property notification wait, 5x power retries, 30 s TIMERTYPE_KOMPASS timer on Frame 0x07, 500 ms TxBuffer poll, and 1500 ms OperatingQueue backpressure timer.
MMI3G_CLUSTER_DDP_REFERENCE.md — Side-by-side protocol reference mapping SH-4 binary addresses, MOST vs. CAN TP 2.0 handshakes, and exact wire schemas.
Key Architectural Takeaways for ESP32
Why CAN and MOST match 1:1 on DDP 1.0: MMI3GApplication only speaks MOST FBlock 0x90, and Gateway J533 translates MOST FuncID 0x03XX directly to CAN DDP opcode 0xXX (<opcode> <len> <payload...>), splitting 0x0332 (cmd=0/1) into CAN 0x32/0x34 and mapping 0x03DA/0x03DE to CAN DE 00 / DE 01.
DDP 2.0 CAN Caveat: On MOST clusters (MOSTKombiCoded == YES), DDP 2.0 runs natively over MOST Inst 0x04. If your target cluster is DDP 2.0 over CAN, verify the J533 Gateway address byte (0x3F vs 0x4D/0x48) and CAN framing with a short live bus capture.
Compile note: No C++ compiler (g++/clang++/xtensa-esp32-elf-g++) is installed on this host, so the headers were structurally audited (balanced brackets, C++17 std::min types, and ESP-IDF GCC-safe delegating constructors) rather than compiled locally.

If you also want to extract the exact DDP 2.0 Frame IDs and Cell IDs (from CombiElementConstantsDDP2 in lsd.jxe) or build an ESP32 TWAI example sketch on top of these headers, just let me know!

I have a log for ddp2 on cluster can

That log is gold — it directly confirms how DDP 2.0 runs over CAN TP 2.0 (0x490 / 0x491) and caught an important RX-opcode detail we just updated in the header!

Byte-by-Byte Decode of Your Trace

TP 2.0 Channel Setup & Keep-Alive (20.05s..33.24s)

0x490 → A0 0F 8A FF 4A FF / 0x491 ← A1 0F 8A FF 4A FF (identical to DDP 1.0).
0x490 actively polls A3 every ~1.01 s and 0x491 replies A1 0F 8A FF 4A FF within ~7–8 ms.

Autonomous DisplayStatus (0x33 = MOST 0x0333) — 100% Match to Disassembly!

At 26.478s:
text
0x491: 20 33 06 01 05 01 0D 00  +  11 00
0x490: B2 (ACK)
Reassembled payload: 33 06 01 05 01 0D 00 00
33 = DisplayStatus (0x0333 & 0xFF)
06 = payload length (6 bytes)
01 = context, 05 = reason, 01 = numVis (1 visible frame)
0D 00 00 = (frame=0x0D, focus=0x00, offset=0x00)
At 68.678s:
text
0x491: 20 33 09 02 05 02 0B 00  +  11 00 04 00 00
Reassembled payload: 33 09 02 05 02 0B 00 00 04 00 00
context=0x02, reason=0x05, numVis=0x02 → visible frames (0x0B, 0, 0) and (0x04, 0, 0).

DDP 2.0 Power Handshake (33.491s..33.947s)

text
0x490: 10 00 02 3F 02        (Power OFF: opcode 0x00, len 2, addr 0x3F, mode 0x02!)
0x491: B1                    (Cluster ACKs seq 0 -> expects seq 1)
0x491: 12 01 03 48 02 02     (Power Resp: opcode 0x01, len 3, cluster addr 0x48, old=02, new=02!)
Verified: DDP 2.0 on CAN sends 0x3F verbatim (exact match to MMI3GApplication at 0x083f76f8, unlike A8 4E DDP 1.0 which sent 0x4D).
Critical catch: The cluster responds with opcode 0x01 + 1-byte cluster address 0x48 + old + new (01 03 48 02 02), just like DDP 1.0!
Why the trace aborted at 33.94s and looped A0×11 + A8: The sender on 0x490 never sent B3 to ACK the cluster's 12 01 03 48 02 02, re-sent 10 00 02 3F 02 (still seq 0) 3 times every 150 ms, then gave up with A8 and entered a reconnect loop (11× A0 every 100 ms → A8 → wait 900 ms) ignoring 0x491.
Updated Files

I updated both files to reflect these live-verified CAN bytes:

mmi3g_cluster_ddp2.hpp — Updated Ddp2Client::on_can_rx to decode CAN Power responses (01 03 48 <old> <new>), strip the 0x48 cluster address on 0x01/0x03, handle fatal 0x09, and pass 0x33 (DisplayStatus) directly to decode_display_status.
MMI3G_CLUSTER_DDP_REFERENCE.md — Updated Section 2.3 and Section 5 with the live-verified DDP 2.0 CAN handshake and DisplayStatus examples.

If you have another capture that gets past 01 03 48 02 02 (with the B3 ACK → 00 02 3F 01 → Version 02/03 → drawing frames), paste it anytime and we can lock down the remaining CAN DDP 2.0 opcodes too!

# Audi A8 DIS (Instrument Cluster)

**Tested / observed on:** Audi A8 4E (D3) with MMI 2G / 2G High with PeakCan.

<img width="997" height="771" alt="cluster" src="https://github.com/user-attachments/assets/94657e35-08e7-4df5-9fb7-f312ba62fa5d" />

** Audi BAP DIS Protocol: The Instrument Cluster State Machine
Through extensive reverse engineering, we have decoded how the Audi Instrument Cluster (Tacho) manages its display memory. The cluster does not draw text directly to the screen when receiving a message. Instead, it operates on a VRAM (Video RAM) Pointer State Machine.

Understanding this concept is the key to creating fast, flicker-free, and bus-friendly custom interfaces without crashing the cluster.

**CAN Bus:** Cluster **500 kbps**

**CAN IDs used:**
- `0x490` → MMI / Injector → Cluster (sends data + ACKs)
- `0x491` → Cluster → MMI / Injector (sends ACKs + confirmations)

## 1. Packet Structure

Every CAN frame uses **8 bytes**:

- **Byte 0** = Protocol Header 
- **Bytes 1–7** = Payload
Only Open Request, Heartbeat / Keep-Alive and Ping-Pong doesn't have this specific Byte 0 Protocol Header
In the further documentation the Byte 0 is not added to the paiload for easier writing/reading. 

Byte 0 of the protocol consists of two parts:
* **High Nibble (4 bits):** Packet Type
* **Low Nibble (4 bits):** Sequence Counter / Transaction ID (0–15)


| Type   | Name       | Description                                                                                           | Example |
|--------|------------|-------------------------------------------------------------------------------------------------------|---------|
| `0x10` | DATA END   | Single frame **or** the last frame of a multi-frame message. Expects an immediate ACK.                | `0x15`  |
| `0x20` | DATA BODY  | Intermediate frame of a multi-frame message. Usually does not require an immediate ACK.               | `0x25`  |
| `0xB0` | ACK        | Acknowledgment. The lower nibble contains the sequence number the receiver expects *next*.            | `0xB5`  |

**Sequence Counter & Transaction ID Rules**
* **Standard Increment:** The sender generally increments the counter modulo 16: `next frame = (current + 1) % 16`.
* **seperate counter for rx/tx side** The MMI uses the clusters last counter to send `B0 ACK` and the cluster ueses MMIs counter to send matching `B0 ACK`
* **ACK Handling:** After receiving an `ACK(N)` (e.g., `0xB5`), the next transmitted frame must start with Sequence ID `N` (e.g., `5`).
* **The Transaction ID (ReqID) Concept:** The sequence counter is not just a packet counter; it acts as a logical Transaction ID. When the cluster sends an asynchronous logical response (such as a parameter response or a `3B` zone confirmation), it will stamp the response with the **exact same Sequence ID** that was used in your last send data block matching the zone. This allows the system to securely pair requests and responses, even if hundreds of `0xA3` Keep-Alive pings were exchanged in the meantime.

2. Sequence Counters & ACKs
The BAP transport layer is strictly sequential. Every message sent to the cluster includes a Sequence ID (0x00 to 0x0F / 0-15).
You must wait for the cluster to send an Acknowledge (ACK, starting 0xB0) containing your expected sequence number before sending the next frame.
If the cluster is busy rendering, it might reply with a 0x9X (Hardware Busy) ACK. You must wait (~50-100ms) and retry the same sequence.

### Heartbeat / Keep-Alive
Both sides must keep sending heartbeats or the channel dies after ~5 seconds silence from cluster (`0x491`). Usually the reciever of the `open request` sends A3.

- Ping: `A3` (are you stil there?)
- Pong: `A1 0F 8A FF 4A FF` (yes I am!)

Both sides work asyncron!

## 2. Handshake & Reconnection Sequence (Critical!)

This full sequence **must** be performed after power-on, after >5s silence, or after receiving error frame (e.g. `0xA8`).

### Step-by-step Handshake

1. **Open Request**
→ MMI:   A0 0F 8A FF 4A FF
← Cluster: A1 0F 8A FF 4A FF

The MMI takes the active part in opening the channel. The cluster will not do this. 

2. **Ping-Pong Stabilization** (~1 second)
← Cluster: A3 ...
→ MMI:     A1 0F 8A FF 4A FF
(repeat until stable)


3. **Parameter Exchange** (strictly sequential – wait for ACK after each!)

| Step | Direction | Payload (after header)         | Notes                                                |
|------|-----------|--------------------------------|------------------------------------------------------|
| 1    | → MMI     | 00 02 4D 02                    | Param Request 1 (Seq 0)                              |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 1)                             |
|      | ← Cluster | 01 03 48 02 02                 | Param Response (Seq 0) (changes with ignition on off)|
|      | → MMI     | BX                             | ACK from MMI (Seq 1)                                 |
| Delay| ← Cluster | A3                             | Cluster pauses to process. Keep responding to PINGs! |
| Delay| → MMI     | A1 0F 8A FF 4A FF              | send PONG                                            |
| 2    | → MMI     | 00 02 4D 02                    | Param Request 2 (Seq 1)                              |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 2)                             |
|      | ← Cluster | 01 03 48 02 02                 | Param Response (Seq 1)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 2)                                 |
| 3    | → MMI     | 00 02 4D 01                    | Param Request 3 (Seq 2)                              |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 3)                             |
|      | ← Cluster | 01 03 48 02 01                 | Param Response (Seq 2)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 3)                                 |
| 4    | → MMI     | 02 01 48                       | Param Request 4 (Seq 3)                              |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 4)                             |
|      | ← Cluster | 03 10 48 0B 50 08 0C           | Final Burst: BODY Frame 1 (Seq 3)                    |
|      | ← Cluster | 45 30 39 00 00 01 00           | Final Burst: BODY Frame 2 (Seq 4)                    |
|      | ← Cluster | 02 01 01 10                    | Final Burst: END Frame (Seq 5)                       | 
|      | → MMI     | BX                             | Final ACK from MMI (Seq 6)                           |
| 6    | → Cluster | A3                             | Channel Open PING                                    |
|      | → MMI     | A1 0F 8A FF 4A FF              | Channel Open PONG                                    |

It's important to tell the cluster which screen Display Options we want to write to

| Step | Direction | Payload (after header)         | Notes                                                |
|------|-----------|--------------------------------|------------------------------------------------------|
| 7    | → MMI     | 30 01 01                       | Claim Area 1 top line (Seq 4)                        |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 5)                             |
|      | ← Cluster | 31 03 01 01 04                 | Param Response (Seq 6)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 7)                                 |
|      | → MMI     | 30 01 02                       | Claim Area 2 middle part (Seq 5)                     |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 6)                             |
|      | ← Cluster | 31 03 02 01 04                 | Param Response (Seq 7)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 8)                                 |
|      | → MMI     | 30 01 03                       | Claim Area 3 navigation screen(Seq 6)                |
|      | ← Cluster | BX                             | ACK from Cluster (Seq 7)                             |
|      | ← Cluster | 31 03 03 01 04                 | Param Response (Seq 8)                               |
|      | → MMI     | BX                             | ACK from MMI (Seq 9)                                 |

* BX: the X is for the sequenz number
  
8. **Channel is now OPEN** – ready to write data

## 3. Messages
Claim Area:
36 01 01 -> Top Line of the cluster (where Radio Station is displayed)
36 01 02 -> To write to the middle section
36 01 03 -> To write to the Nav screen

###The Holy Trinity of Opcodes
36 01 XX (Claim / Focus Pointer):
This tells the cluster: "Set your internal memory pointer to Zone XX." It opens the context. You cannot write data unless the pointer is set to your target zone.

E0, E2, E4 (Write to RAM):
These commands write text, colors, or cursor positions into the background buffer of the currently focused zone. This does not update the physical screen yet!
E2 and E4 can only be used, when the pointer/claimed Zone is at 02. Otherwiese the cluster will simply ignore these opcodes. Pointer/Claim MUST Show to the Zone matching the 
desired line to send data to. Having pointer/claim at 36 01 01 (top line) and using `E0 AA 05` for middle part, will result in the cluster ignoring this data, or when pointer/Claim at 36 01 02 and sending data to line 01-04. 

32 01 XX (Release / Render):
This is the "Execute" command. It tells the cluster: "Take whatever is currently sitting in the VRAM buffer of Zone XX and push it to the physical LCD screen."
The advantage is, you can preload data to the desired area and release when you want to. When VRAM Buffer is released, it Shows its latest content. 

Write Data:
`E0 AA BB LL XX XX XX
XX XX XX XX XX XX XX`

`E0: command to write
AA: 02 + lenght for the Text to show
BB: Line to write to
XX: Data in ASCII`

Text can also be nested, instead of writing each line indiviually. But each line needs to prepared in the way described above. 
Usually it looks like this when the whole content is replaced:

| Dir     | Message                          | Description                              |
|---------|----------------------------------|------------------------------------------|
|→ MMI    | `36 01 01`                       | Claim top line                           |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA BB 00 XX XX XX`           | write top line                           |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `36 01 02`                       | Clear entire zone                        |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 05 00 XX XX XX`           | Middle header                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 06 00 XX XX XX`           | Middle body 1                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 07 00 XX XX XX`           | Middle body 2                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 08 00 XX XX XX`           | Middle body 3                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E0 AA 09 00 XX XX XX`           | Middle body 4                            |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `E4 02 01 02`                    | Menu/highlight control (when needed)     |
|← Cluster| `ACK`                            | ACK                                      |
|→ MMI    | `32 01 02`                       | commit to top line                       |
|← Cluster| `ACK`                            | ACK                                      |
|← Cluster| `3B 02 02 03`                    | cluster confirms that it shows middle    |
|→ MMI    | `ACK`                            | ACK                                      |
|→ MMI    | `32 01 01.`                      | comit to middle part                     |
|← Cluster| `ACK`                            | ACK                                      |
|← Cluster| `3B 02 01 03`                    | cluster confirms that it shows top line  |
|→ MMI    | `ACK`                            | ACK                                      |

Pro-Tip: Smart Tracking (Zero-Overhead Updates)
The pointer stays in the last claimed zone until someone else (like the OEM Radio) claims a different zone.
If you are already in Zone 02 (e.g., scrolling through a menu), you do not need to send 36 01 02 again! You simply send the new cursor position (E4) and the Render command (32 01 02). This cuts CAN bus traffic in half and makes your UI smooth.

## 4. Important Opcodes

| Opcode | Example                          | Description                                                 |
|--------|----------------------------------|-------------------------------------------------------------|
| `30`   | `30 01 AA`                       | Initialize / Subscribe to Zone                              |
| `31`   | `31 03 AA 01 04`                 | Answere to claim                                            |
| `32`   | `32 01 AA`                       | Release / Commit transaction                                |
| `34`   | `34 01 AA`                       | Stop displaying content                                     |
| `36`   | `36 01 AA`                       | Claim / Start transaction (Zone)                            |
| `E0`   | `E0 DD CC LL ...`                | Write text (Len + Line + Text color + data)                 |
| `E4`   | `E4 ...`                         | Menu/highlight control                                      |
| `E2`   | `E2 01 BB`                       | Force source (Phone=01, Media=06, ...)                      |
| `3B`   | `3B 02 AA EE`                    | Cluster confirmation after Release and Status Code          |
| `09`   | `09 ...`                         | BAP Error                                                   |
| `DC`   | `DC FF GG HH`                    | Draw Navigation Arrow (Length + Group + Data)               |
| `DE`   | `DE JJ KK.`                      | Draw Navigation Distance Bar (01 + Fill level, 00 hides)    |

- `AA` → Zone ID
- `BB` → Screen Display Option
- `CC` → Text Line ID
- `DD` → Text Length
- `EE` → Status Code
- `FF` → amount of following bytes
- `GG` → Group of Arrows
- `HH` → Arrow configuration
- `JJ` → 00 = status bar off | 01 = status bar on
- `KK` → FF - 00 full - empty
- `LL` → Text color 00 = 01 Color inversion
  
### AA Zone IDs
- `01` → Top line
- `02` → Middle area
- `03` → Nav screen

### BB Screen Display Option
- `01` → Telephone (Green)
- `02` → Radio (Red)
- `06` → Media (Red)

### CC Text Line IDs (for opcode `E0`)
- `01` Top line complete
- `02` Top line left
- `03` Top line middle
- `04` Top line right side
- `05` Middle header
- `06` Middle body 1
- `07` Middle body 2
- `08` Middle body 3
- `09` Middle body 4

### CC Navigation screen (Only for clamimed Screen Zone ID 03 wirh opcode `E0`)
- `0A` Headline (Street name)
- `0B` Top left (Distance/Turn info)
- `0C` Bottom left (Distance till Destination)
- `0D` Bottom right (Time at arrival)

### EE Status Code (for opcode `3B`)
- `00` → Back to Trip Computer
- `01` → Showing after Busy (Success) (Cluster screen is free again after showing a warning and displaying send data)
- `02` → Busy (Cluster is actively displaying a vehicle warning/info. Will show content automatically after sending status 01)
- `03` → Showing (Success)
- `04` → Stops showing (Success)
- `E0` → FATAL ERROR (needs Hardware Restart)

**Hardware Busy (`0x9X`)**
Receiving a `0x9X` response does **not** mean "wait X * 10 milliseconds". The `X` represents the **Sequence ID** the hardware is currently busy processing or the exact sequence where it lost synchronization.
* **Single-Frame Scenario:** If the cluster replies with `0x9X` after a single frame, it simply means "I am currently busy processing Sequence X." **Do not resend the frame.** Reset your timeout and continue listening until the cluster finishes and sends the actual `0xBX` ACK.
* **Multi-Frame Burst Scenario:** If the cluster replies with `0x9X` in the middle of a fast multi-frame transfer, it means "I lost sync starting at Sequence X." You must immediately abort the current transmission, wait for a short recovery delay, and **resend the entire multi-frame block** from the beginning.

**Fatal Error (`0x09`)**
If you receive a payload indicating a fatal error (e.g., `0x09 02 03 E0` inside a `0x1X` DATA END frame), you have violated the protocol's state machine. Common causes include trying to write to a zone without claiming it first, or failing to release a zone properly. This causes a crash in the cluster's internal parser. To recover, you must send a `0xA8` (Channel End / Reset) to clear the cluster's buffers and initiate a completely new `0xA0` handshake.

**Busy `02`/showing after busy `01`
When the zone is claimed, and the cluster needs it for itself: it sends lineID + 00. When the cluster is finishing shownig whatever it needed the screen for it will send LineID + 01 and showing the last screen content of the zone from VRAM. When trying to new data while cluster is using the zone itself, it will tell LineID + 02, when its done it will send LineID + ß1 and start showing the content. 

03 E0: "You sent payload E0 but I don't know where to put it!"
Cause: You tried to send data (E0/E4) without claiming a zone (36) first, or you previously released/stopped the zone and forgot to reclaim it.
Solution: Always ensure your state machine tracks the current_active_zone. If it doesn't match your target, send 36 first.

The A8 Command (TP_RESET / The Kill Switch)
A8 is the logical channel disconnect. The cluster will send A8 to you if:
- You ignore a 09 error and keep spamming data.
- You take too long to respond to a Ping (TP_PING).
- The car goes to sleep (Kl.15 / Ignition OFF).

The "Fail-Fast" Rule: If you receive an A8, your code must immediately stop sending data, flush all transmit queues, and mark tacho_connected = false. You must wait, and then initiate a completely fresh A0 -> A1 handshake. If you keep sending data after an A8, your messages will timeout indefinitely and the cluster will not to react.

Eviction Status for OPCODE`3B` (The Car Taking Over)
Sometimes, the car needs the screen (e.g., for a low-fuel warning or ice warning).
When you send a Render command (32), the cluster might reply with a confirm message ending in 00 or 02 instead of the successful 03 or 04.
This means Eviction. The cluster is denying your render request.
Protocol compliance: You must be a good guest. Send 34 01 XX (Stop/Abort Zone) immediately to hand control back to the car. Wait 2-3 seconds, then try to redraw your UI.

### DD Text Length Calculation
Len = following Payload of data, expt Byte 0

Example: `"Hello"` (LineID + Text color + 5 chars) → `E0 07 01 00 48 65 6C 6C 6F`

### LL Text color
Line ID 06-09:
Can be inverted between white 01 and Display Screen Option color 00

Line ID 01 - 05
Can be inverted between white 00 and red 01


### Indicator/Highlight (for opcode `E4`)
E4 AA BB CC
- `AA` Line 1-4 (00 for no line, 01 for line at 06, 02 for line at 07, ...)
- `BB` Arrow control (00 no arrow, 01 arrow up, 02 arrow down, 03 arrow up and down)
- `CC` unknown

## 5. Typical Transaction 

Just Top Line
```text
1. Claim     → 36 01 01    → wait ACK
2. Write     → E0 ...      → wait ACK (multi-frame: 20 → 20 → 10)
3. Release   → 32 01 01    → wait ACK
4. Confirm   ← 3B ...      → send ACK
````

Nested Update whole screen
```text
1. Claim     → 36 01 01    → wait ACK
2. Write     → E0 ...      → wait ACK (multi-frame: 20 → 20 → 10)
3. Claim     → 36 01 02    → wait ACK
4. Write     → E0 ...      → wait ACK (multi-frame: 20 → 20 → 10)
5. Indicator → E4 ...      → wait ACK
6. Release   → 32 01 02    → wait ACK
7. Confirm   ← 3B 02 02 03 → send ACK
8. Release   → 32 01 01    → wait ACK
9. Confirm   ← 3B 02 01 03 → send ACK
````

It's also possible to just replace one line or more in the middle part by sending `Write E0` for the wanted line and `Release` if you don't switch the screen between radio, telephone or gave it to the cluster before. This works as long as just the middle part content is update, when top part needs an update, for the next middle part write, it needs to be claimed again with `36`.
For example: The middle area was already claimed for the mode and the lines 05 - 09 need to be updated, just sending the lines that should be updated and release it.

Updating line or lines on the active middle part
```text
1. Write     → E0 ...      → wait ACK (multi-frame: 20 → 20 → 10)
2. Release   → 32 01 02    → wait ACK
3. Confirm   ← 3B 02 02 03 → send ACK
````

Updating just Indicator/Highlight
```text
1. Indicator → E4 ...      → wait ACK
2. Release   → 32 01 02    → wait ACK
3. Confirm   ← 3B 02 02 03 → send ACK
```
Just updating the `Indicator/Highlight` is possible, by sending the Opcode `E4` with needed configuration and after ACK from cluster, just send write command `32 01 02` and this will be confirmed by the cluster. 

If a line needs to be cleared, just send empty Data for it, otherwise the content stays there
till the line ID is used again.

## 6. Navigation Screen (Zone 0x03)

The Navigation screen is handled completely separately from the Media/Telephone views. It utilizes Zone 0x03 and introduces unique graphical opcodes for drawing turn arrows and distance bars.
Navigation Graphics

### Distance Bar (Opcode DE)
Draws the vertical progress bar on the right side of the screen (typically used for distance to next turn).
```text
Show Bar: DE 01 XX (Where XX ranges from 0x00 empty to 0xF9 full).
Hide Bar: DE 00
```

### Turn Arrows (Opcode DC)
Draws the graphical arrows. The structure is: DC AA BB CC CC...
```text
- AA = Length of following bytes
- BB = Arrow Group (Acts like a directory/category)
- CC = Data (Specific arrow modifier/angle. Can be multiple bytes)
```

### Known Arrow Groups (BB):
```text
- 0A: Standard turn arrows (Data 00 = Straight, 10 = 20° left, 80 = 180° U-turn left, etc.)
- 0B: Highway/Autobahn arrows (Data FF = Long straight from bottom)
- 0C: Highway Exits (Data C0 = Exit right, 40 = Exit left)
- 0D: Complex junctions / overlapping streets
- 0F: Lane merges (Data 00 = Merge right)
```

### Navigation Transaction Flows
The cluster state machine is very strict when transitioning between standard modes (Zone 02) and Nav mode (Zone 03). You must explicitly flush the active zone before claiming the other, otherwise the cluster will crash (0x09 E0).

Entering Nav Mode (From Media/Phone)
To enter Nav mode, you must first clear the middle section of the standard screen, release it, and then claim the Nav zone.
```text
1. Claim Standard   → 36 01 02       → wait ACK
2. Write Empty      → E0 02 05 00    → wait ACK (Clear headline)
3. Release Standard → 32 01 02       → wait ACK
4. Confirm Flush    ← 3B 02 02 00    → send ACK (Cluster acknowledges 02 is flushed)
5. Claim Nav        → 36 01 03       → wait ACK
6. Write Texts      → E0 ... 0A/0B/0C→ wait ACK
7. Draw Arrow       → DC ...         → wait ACK
8. Draw Bar         → DE ...         → wait ACK
9. Release Nav      → 32 01 03       → wait ACK
10. Confirm Show    ← 3B 02 03 03    → send ACK
```

### Updating Active Nav Mode
Once Zone `03` is active, you can update it just like Zone `02`.
```text
1. Claim Nav        → 36 01 03       → wait ACK
2. Write/Draw       → E0 / DC / DE   → wait ACK
3. Release Nav      → 32 01 03       → wait ACK
4. Confirm Show     ← 3B 02 03 03    → send ACK
```

### Exiting Nav Mode (Back to Media/Phone)
Just claiming Zone `02` is not enough to force the cluster to leave the Nav screen. You must send a source switch command `E2`, followed by a dummy Claim/Release of Zone `02` to force the UI to redraw.
```text
1. Force Source     → E2 01 06       → wait ACK (06 = Media, 01 = Phone)
2. Claim Standard   → 36 01 02       → wait ACK
3. Release Standard → 32 01 02       → wait ACK
4. Confirm Flush    ← 3B 02 03 00    → send ACK (Cluster acknowledges 03 is flushed)
5. Confirm Show     ← 3B 02 02 03    → send ACK (Cluster confirms 02 is now showing)
```

## 7. Phone Screen Option (E2 01 01)

Specialities of Phone screen option. It has some extra line options and signs.
In Top Line `36 01 01`, lets show an signal strenght indicator in top line with a second message for write to line 4 `E0 DD 04`. If Top line is split, the middle part is adressed with Text Line ID `03` and the right side with Text Line ID `04`

### Phone signal strenght handled for quick update

EE 80 8X

- `X` for filled signal bars 0-5

```text
1. Claim              → 36 01 01                → wait ACK
2. Write middle part  → E0 DD 03 00 ...         → wait ACK (multi-frame: 20 → 20 → 10)
3. Write right part   → E0 DD 04 00 EE 80 8X    → wait ACK 
4. Release            → 32 01 02                → wait ACK
5. Confirm            ← 3B 02 03 03             → send ACK
```

Signal strengh is handled like all other, it can be updated indivdually. 

## 9. Giving screen back to cluster (stop displaying)
If Trip Computer should be displayed again, the Opcode `34` is used for this. I have just seen it in combination with middle part (34 01 02) and after stopping navigation (34 01 03), so the Nav screen cant be reaced when not active. 
The cluster will confirm this with Opcode `3B` with matching zone ID and Status `04` at the end. (3B 02 AA EE).
It's important to keep Heartbeat / Keep-Alive active, so the screen can always be reclaimed. 

## GOOD TO KNOW:

### After using split Top Line
When split Top line (line ID `03` `04` was used and it should be used the whole top line (line ID `01`), the MMI sends claim `36 01 01`, sends empty data for line IDs `03` `04`, releases and after getting confirm `3B`, it claims top line `36 01 01` again and sends data to line ID `01`
Opposite when using split top line, `01` needs to be cleared.
If the previous content is not cleared, when switching, it shows old content underneath the new.

```text
1. Claim              → 36 01 01                → wait ACK
2. Clear Line ID 03   → E0 02 03 00             → wait ACK
3. Clear Line ID 04   → E0 02 04 00             → wait ACK
4. Release            → 32 01 01                → wait ACK
5. Confirm            ← 3B 02 03 03             → send ACK
6. Claim              → 36 01 01                → wait ACK
7. Writes Line ID 01  → E0 DD 01 00 ...         → wait ACK (multi-frame: 20 → 20 → 10)
8. Release            → 32 01 01                → wait ACK
9. Confirm            ← 3B 02 01 03             → send ACK
```
### Special letters

Are treated as letters. Here are the HEX data to send to show the special ones, Audi an own format
| Sign         | Hex Data      | Describtion             |
|--------------|---------------|-------------------------|
| `!`          | EE 80 21      |                         |
| `"`          | EE 80 22      |                         |
| `#`          | EE 80 23      |                         |
| `$`          | EE 80 24      |                         |
| `%`          | EE 80 25      |                         |
| `&`          | EE 80 26      |                         |
| `(`          | EE 80 28      |                         |
| `0`          | EE 80 30      |                         |
| `1`          | EE 80 31      |                         |
| `2`          | EE 80 32      |                         |
| `3`          | EE 80 33      |                         |
| `4`          | EE 80 34      |                         |
| `5`          | EE 80 35      |                         |
| `6`          | EE 80 36      |                         |
| `7`          | EE 80 37      |                         |
| `8`          | EE 80 38      |                         |
| `9`          | EE 80 39      |                         |
| `:`          | EE 80 3A      |                         |
| `;`          | EE 80 3B      |                         |
| `<`          | EE 80 3C      |                         |
| `=`          | EE 80 3D      |                         |
| `>`          | EE 80 3E      |                         |
| `?`          | EE 80 3F      |                         |
| `@`          | EE 80 40      |                         |
| `A`          | EE 80 40 - 5A | Big letters A to Z      |
| `[`          | EE 80 5B      |                         |
| `\`          | EE 80 5C      |                         |
| `]`          | EE 80 5D      |                         |
| `^`          | EE 80 5E      |                         |
| `_`          | EE 80 5F      |                         |
| `            | EE 80 60      |                         |
| `a`          | EE 80 61 - 7A | Small letters a to z    |
| `{`          | EE 80 7B      |                         |
| straight bar | EE 80 7C      |                         |
| `}`          | EE 80 7D      |                         |
| `~`          | EE 80 7E      |                         |
| `Signal 0/5` | EE 80 80      |                         |
| `Signal 1/5` | EE 80 81      |                         |
| `Signal 2/5` | EE 80 82      |                         |
| `Signal 3/5` | EE 80 83      |                         |
| `Signal 4/5` | EE 80 84      |                         |
| `Signal 5/5` | EE 80 85      |                         |
| Phone Pickup | EE 80 88      |                         |
| `...`        | EE 80 89      |                         |
|Antenna symbl | EE 80 9A      |                         |
|Speaker crossed| EE 80 9B      |                         |
| `→`          | EE 80 9C      |                         |
| Time AM Logo | EE 80 9D      |                         |
| Time PM Logo | EE 80 9E      |                         |
| Speaker      | EE 80 9F      |                         |
| Play logo    | EE 80 A0      |                         |
| TP logo      | EE 80 A1      |                         |
| TMC logo     | EE 80 A2      |                         |
|Speaker corssed| EE 80 A3      |                         |
| Factory symbol| EE 80 A4      |                         |
| House symbol | EE 80 A5      |                         |
| Phone symbol | EE 80 A6      |                         |
| Mobil symbol | EE 80 A7      |                         |
| Fax symbol   | EE 80 A8      |                         |
| Pager symbol | EE 80 A9      |                         |
| Car symbol   | EE 80 AA      |                         |
| thick `?`    | EE 80 AB      |                         |
| Simc. symbol | EE 80 AC      |                         |
| `▼`          | EE 80 AD      |                         |
| `►`          | EE 80 AE      |                         |
| Folder symbol| EE 80 AF      |                         |
| Big Space    | EE 80 BE      |                         |

Can you Update the new findings etc into my github doku and correct what was wrong?

I saved the updated, copy-paste-ready GitHub documentation to AUDI_DIS_DDP_GITHUB_README.md.

What Was Corrected from Your Original Doc
Protocol name ("BAP" → DDP over TP 2.0): Clarified that this is Audi DDP (Data Display Protocol) running over VW/Audi TP 2.0 (0x490/0x491), bridged by Gateway J533 from MOST FBlock 0x90 (Inst 0x01 = DDP 1.0, Inst 0x04 = DDP 2.0) — not BAP.
CAN frame length ("Every CAN frame uses 8 bytes"): Corrected to variable DLC (1–8 bytes) (A3/A8/BX/9X = DLC 1, A0/A1 = DLC 6, 1X = DLC 2–8).
Sequence counter vs. "Transaction ID / ReqID": Corrected — the low nibble is strictly an independent 4-bit TP 2.0 sequence counter per direction (0x490 and 0x491 advance independently, as visible in both your A8 4E table and your DDP 2.0 log).
Handshake "Param Request 1–4" decoded: Replaced with the exact firmware-verified meanings: Power OFF (00 02 4D 02 / 00 02 3F 02 → 01 03 48 02 02), Power ON (00 02 4D 01 → 01 03 48 02 01), and Version Fingerprint (02 01 48 → 03 10 48 ... containing "E09\0").
Opcode E4 ("E4 AA BB CC — CC unknown"): Fixed — the byte right after E4 is the standard payload length (02), so the real layout is E4 02 <LinePos 0..4> <Arrows bitmask 0..3> (01=Up, 02=Down, 03=Both). Same for DE 00 / DE 01 <fill> (0-byte vs. 1-byte payload length).
Zone ID / description typos in examples:
Full-screen update table: 36 01 02 is Claim Zone 02 (not "Clear entire zone"), and 32 01 02 / 32 01 01 had their "top line" and "middle part" descriptions swapped.
Phone screen & split top-line flows: fixed Release 32 01 02 → 32 01 01 and Confirm 3B 02 03 03 → 3B 02 01 03.
E2 styles expanded to the full firmware-verified set (01 Phone, 02 Radio, 03 Address Book, 04 Car, 05 Navi, 06 Media), and E0 max text length noted as 94 bytes.
Special characters table: fixed A..Z range (EE 80 41 - 5A, since 0x40 is @), fixed missing Section 8 numbering, and cleaned up spelling/markdown formatting.
What Was Added
PART B — DDP 2.0 (FBlock 0x90, Inst 0x04): Complete overview of how DDP 2.0 drops the 30/36/32 claim-release cycle in favor of explicit frameIds, Draw (0xA0..0xB3) vs. Update (0xC0..0xD3) pairs, SetFrameStatus (0x30), FrameUpdate (0x31), autonomous DisplayStatus (0x33), your live-CAN-verified Power (00 02 3F 02 → 01 03 48 02 02) and DisplayStatus (33 06 ... / 33 09 ...) frames, and the full 33-FuncID reference table.
(all agent edits)
# Audi DIS / FIS (Instrument Cluster) — DDP 1.0 & DDP 2.0 Protocol

**Tested / observed on:**
- **DDP 1.0 (CAN):** Audi A8 4E (D3) with MMI 2G / 2G High (PeakCAN)
- **DDP 2.0 (CAN):** Audi Instrument Cluster on Cluster CAN (`0x490` / `0x491`)
- **Firmware-verified against:** Audi MMI 3G `P1001` (`MMI3GApplication`, SH-4 LE — `CDataDisplayPresCtrl v1.08` & `CDataDisplayDDP2PresCtrl v3.18`)

<img width="997" height="771" alt="cluster" src="https://github.com/user-attachments/assets/94657e35-08e7-4df5-9fb7-f312ba62fa5d" />

---

## Architecture Overview: DDP over MOST & CAN TP 2.0

This protocol is **Audi DDP (Data Display Protocol)** — **not** VW/Audi BAP (though often mistaken for it).

Inside the MMI head unit, the display controller speaks **MOST Function Block `0x90` (`DataDisplay`)**:
- **DDP 1.0:** `FBlock 0x90`, `InstID 0x01` (MMI 2G & MMI 3G with CAN clusters such as A8 4E, A6 4F, Q7 4L, A4/A5 B8)
- **DDP 2.0:** `FBlock 0x90`, `InstID 0x04` (MMI 3G / 3G+ newer clusters, both CAN-bridged and native MOST)

On CAN-connected clusters, the **CAN Gateway (J533)** bridges MOST `FBlock 0x90` onto the **Cluster CAN bus (500 kbps)** using **VW/Audi TP 2.0** (`0x490` / `0x491`), mapping **`MOST FuncID 0x03XX ↔ CAN DDP Opcode 0xXX`** in the uniform format:

```text

<Opcode> <PayloadLength> <PayloadBytes...>

```

| Physical Bus | Speed | IDs / Addressing |
| --- | --- | --- |
| **Cluster CAN** | **500 kbps** | `0x490` (MMI / Gateway / Injector → Cluster)<br>`0x491` (Cluster → MMI / Gateway / Injector) |
| **MOST Bus** | MOST25 | `FBlock 0x90`, `Inst 0x01` (DDP 1.0) or `Inst 0x04` (DDP 2.0) |

---

## 1. Transport Layer: VW/Audi CAN TP 2.0 (`0x490` / `0x491`)

CAN frames use **variable DLC (1–8 bytes)** depending on the frame type:
- Control frames (`A3`, `A8`, `BX`, `9X`): **DLC 1**
- Channel parameter frames (`A0`, `A1`): **DLC 6**
- Data frames (`2X` body, `1X` end): **DLC 2–8** (Byte 0 = TP 2.0 header, Bytes 1..7 = up to 7 payload bytes)

> In the DDP opcode sections below, the TP 2.0 header byte (Byte 0) is omitted for readability.

### Byte 0 — TP 2.0 Frame Header

For data and ACK frames, Byte 0 splits into two 4-bit nibbles:
- **High Nibble (bits 7..4):** Packet Type
- **Low Nibble (bits 3..0):** 4-bit Sequence Counter (`0x0..0xF`, wraps modulo 16)

| Type | Name | DLC | Description | Example |
| --- | --- | --- | --- | --- |
| `0xA0` | `TP_OPEN` | 6 | Open channel + timing params (`A0 0F 8A FF 4A FF`) | `A0 0F 8A FF 4A FF` |
| `0xA1` | `TP_OPEN_RESP` / `PONG` | 6 | Channel open response & keep-alive reply (`A1 0F 8A FF 4A FF`) | `A1 0F 8A FF 4A FF` |
| `0xA3` | `TP_PING` | 1 | Keep-alive heartbeat ("Are you still there?") | `A3` |
| `0xA8` | `TP_DISCONNECT` | 1 | Logical channel reset / disconnect ("Kill Switch") | `A8` |
| `0x20` | `DATA BODY` | 8 | Intermediate frame of a multi-frame message (no immediate ACK) | `0x25` |
| `0x10` | `DATA END` | 2–8 | Single frame **or** last frame of a multi-frame message (expects ACK) | `0x15` |
| `0xB0` | `ACK` (Ready) | 1 | Acknowledgment; low nibble = **next sequence number** expected | `0xB5` |
| `0x90` | `ACK_BUSY` (RNR) | 1 | Receiver busy / sync lost; low nibble = sequence number `X` | `0x95` |

### Sequence Counter & ACK Rules
- **Independent TX/RX counters:** `0x490` (MMI → Cluster) and `0x491` (Cluster → MMI) each maintain their **own** 4-bit sequence counter (`0..15`, reset to `0` on `A0`/`A1`).
  - When `0x490` sends a frame with seq `N`, the cluster ACKs on `0x491` with `0xB0 | ((N + 1) & 0x0F)`.
  - When `0x491` sends a frame with seq `M`, the MMI ACKs on `0x490` with `0xB0 | ((M + 1) & 0x0F)`.
RNS-E Cluster TP Channel Analysis
rnse_output
Updated 1:44 AM
