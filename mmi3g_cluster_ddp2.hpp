#pragma once

// ============================================================================
// Audi MMI 3G / 3G+ Cluster Protocol — DDP 2.0 (FBlock 0x90, Inst 0x04)
// + Dual Transport Support (MOST FBlock 0x90 Inst 0x04 & CAN TP 2.0)
//
// Reverse-engineered from MMI 3G P1001 firmware:
//   Binary:  MMI3GApplication (SH-4 little-endian, ELF base 0x08040000)
//   Classes: CDataDisplayDDP2PresCtrl v3.18 (0x083f026c..0x083fc200)
//            CDataDisplayDDP2FSM            (0x083fc200..0x08405fc0)
//            FBlock DataDisplay Inst 4      (0x087bc400..0x087c20be)
//
// Key differences vs. DDP 1.0:
//   - FBlock 0x90 Inst 0x04 (instead of Inst 0x01)
//   - No FrameRequest (0x30) / FrameStart (0x36) / FrameShow (0x32) cycle!
//     Instead, every drawing command carries an explicit `frame_id`, has BOTH
//     a `Draw` (0xA0..0xB3, write into frame buffer) and `Update` (0xC0..0xD3,
//     write & immediately refresh) variant, and visibility/focus is managed
//     via SetFrameStatus (0x30), FrameUpdate (0x31), and DisplayStatus (0x33).
//   - Adds dedicated system state broadcasts (HMI 0x40, Navi 0x41, Phone 0x42,
//     Media 0x43), Traffic Signs (0xA5/0xC5), Lane Guidance (0xA3/0xA4),
//     Compass (0xA1/0xC1), DeviationBar (0xA6/0xC6), Color (0xB2/0xD2),
//     TextStyle (0xB3/0xD3), and CodePage (0x34).
//   - Extended 21-field Version fingerprint (0x0302) incl. WindowCaching &
//     unsupported frame list.
//   - LIVE CAN TP 2.0 VERIFIED (0x490 TX / 0x491 RX):
//     - TP 2.0 open/keepalive/close: A0 0F 8A FF 4A FF <-> A1 0F 8A FF 4A FF,
//       0x490 polls A3 every ~1s <-> 0x491 replies A1 ..., A8 <-> A8 close.
//     - Frame format is `<opcode> <len> <payload...>` where TX opcode = func_id & 0xFF.
//     - Power TX (0x490):     `00 02 3F <mode>` (uses 0x3F verbatim from MMI3G!)
//     - Power RX (0x491):     `01 03 48 <old> <new>` (response opcode 0x01 + cluster addr 0x48!)
//     - DisplayStatus (0x491):`33 <len> <ctx> <reason> <numVis> [frame, focus, offset]...`
//       e.g. `33 06 01 05 01 0D 00 00` and `33 09 02 05 02 0B 00 00 04 00 00`!
//     - Note: Version RX (`0x03`) and Draw/Update opcodes over CAN should still
//       be confirmed on a completed live handshake trace.
//
// Designed for ESP32 (C++17, header-only, zero heap allocations).
// ============================================================================

#include "mmi3g_cluster_ddp1.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <utility>

namespace mmi3g {
namespace ddp2 {

// Verified MOST FBlock identifiers (MMI3GApplication 0x087bc400..0x087c20be)
constexpr uint8_t  kFBlockId           = 0x90u;
constexpr uint8_t  kInstId             = 0x04u;
constexpr uint8_t  kMostDeviceAddr     = 0x3Fu; // Verified in 0x083f76f8 & 0x083f7994
constexpr uint8_t  kMaxTextLenPresCtrl = 97u;   // 0x61 verified in 0x083f7c40
constexpr uint8_t  kMaxTextLenFBlock   = 100u;  // 0x64 verified in 0x087c0aee
constexpr uint32_t kTxBufferPollMs     = 500u;  // 0x1F4 verified in 0x083f2570
constexpr uint32_t kQueueTimeoutMs     = 1500u; // 0x5DC verified in 0x083f2352
constexpr uint32_t kCompassTimerMs     = 30000u;// 0x7530 verified in 0x083fa976

// All 33 DDP 2.0 MOST Function IDs (verified from accessors 0x087c1e2c..0x087c20be)
enum class FuncId : uint16_t {
    // Control, Handshake & Management
    Power                  = 0x0300u, // SetGet (addr=0x3F, mode: 1=ON, 2=OFF); Status (old, new)
    Version                = 0x0302u, // Get (addr=0x3F); Status (21 fields)
    SetFrameStatus         = 0x0330u, // Set (count/flags, Stream of [frame, status] pairs)
    FrameUpdate            = 0x0331u, // Set (count/flags, Stream of [frame, param] pairs)
    DisplayStatus          = 0x0333u, // Get (); Status (context, reason, numVis, Stream[<=54])
    SetCodePage            = 0x0334u, // Set (codePage)

    // System State Broadcasts
    DrawHmiState           = 0x0340u, // Set (mmiState, displayState, audioState)
    DrawNavigationState    = 0x0341u, // Set (naviState, rguideState)
    DrawTelephoneState     = 0x0342u, // Set (phoneState, callState, callType)
    DrawMediaState         = 0x0343u, // Set (mediaState)

    // Draw Commands (write into cluster frame cache/buffer)
    DrawRgi                = 0x03A0u, // Set (frame, mainElem, direction, Stream[<=20])
    DrawCompass            = 0x03A1u, // Set (frame, mode, signedAngle, Stream[<=4])
    DrawDistanceBar        = 0x03A2u, // Set (frame, Stream[0=hide | 1=fill])
    DrawLaneGuidanceHeader = 0x03A3u, // Set (frame, boxID, shift, numLanes, laneStructure)
    DrawLaneGuidanceData   = 0x03A4u, // Set (frame, boxID, laneRec, shape, Stream[<=3])
    DrawTrafficSign        = 0x03A5u, // Set (frame, cellNo, symbol, restriction)
    DrawHorizDistBar       = 0x03A6u, // Set (frame, Stream[0=hide | 1=deviation])
    DrawText               = 0x03B0u, // Set (frame, cellNo, style, String[<=97])
    DrawCursor             = 0x03B1u, // Set (frame, position, style, sl_length, sl_pos)
    DrawColor              = 0x03B2u, // Set (frame, cellNo, Stream[<=6])
    DrawTextStyle          = 0x03B3u, // Set (frame, cellNo, font, style)

    // Update Commands (write & immediately refresh visible frame)
    UpdateRgi                = 0x03C0u,
    UpdateCompass            = 0x03C1u,
    UpdateDistanceBar        = 0x03C2u,
    UpdateLaneGuidanceHeader = 0x03C3u, // NOTE: FBlock param order quirk verified at 0x087c0040!
    UpdateLaneGuidanceData   = 0x03C4u,
    UpdateTrafficSign        = 0x03C5u,
    UpdateHorizDistBar       = 0x03C6u,
    UpdateText               = 0x03D0u,
    UpdateCursor             = 0x03D1u,
    UpdateColor              = 0x03D2u,
    UpdateTextStyle          = 0x03D3u,

    // MOST Flow Control
    TxBufferStatus         = 0x0405u, // Get (idx: 1..255); Status (idx, free, ...)
};

// ============================================================================
// Verified Enum Ranges (from MMI3GApplication SH-4 conversion functions)
// ============================================================================

enum class PowerMode : uint8_t {
    NotifAck = 0x00u,
    On       = 0x01u,
    Off      = 0x02u,
};

// DrawHMIState (0x0340) — all 3 fields validated 0..2 (0x083f2484..0x083f24ee)
enum class HmiState : uint8_t { Unknown = 0u, Off = 1u, On = 2u };
enum class DisplayState : uint8_t { Unknown = 0u, Off = 1u, On = 2u };
enum class AudioState : uint8_t { Unknown = 0u, Mute = 1u, Unmute = 2u };

// DrawNavigationState (0x0341) — 0x083f2a64 (0..3) & 0x083f2a94 (0..6)
enum class NaviState : uint8_t { Unknown = 0u, Off = 1u, Init = 2u, Ready = 3u };
// rguideState valid range: 0..6 (0x083f2a94)

// DrawTelephoneState (0x0342) — 0x083f2f28 (0..3), 0x083f2f58 (0..4), 0x083f2f90 (0..3)
enum class PhoneState : uint8_t { Unknown = 0u, Off = 1u, Init = 2u, Ready = 3u };
// callState valid range: 0..4 (0x083f2f58)
// callType  valid range: 0..3 (0x083f2f90)

// DrawMediaState (0x0343) — 0x083f2d04 (0..3)
enum class MediaState : uint8_t { Unknown = 0u, Off = 1u, Init = 2u, Ready = 3u };

// Compass mode valid range: 0..4 (verified at 0x083f3cf4 / 0x083f3d2c)
// RGI MainElement valid range: 0..37 (0x00..0x25, verified at 0x083f3b10)
//   Special values logged in 0x083fa328..0x083fa378:
//   NoSymbol, NoInfo, OffRoad, OffMap, NoRoute; direction defaults to 0xFF (0x083fa468).

// Known DDP 2.0 Frame IDs observed in MMI3GApplication:
//   - Frame 0x05 & 0x06: reported to KoMo graphics bridge (0x083fbe0c)
//   - Frame 0x07: Offroad Compass (triggers 30s TIMERTYPE_KOMPASS in 0x083fa952)
namespace KnownFrameId {
    constexpr uint8_t KomoFrameA     = 0x05u; // Reported to KoMo (0x083fbe0c)
    constexpr uint8_t KomoFrameB     = 0x06u; // Reported to KoMo (0x083fbe0c)
    constexpr uint8_t OffroadCompass = 0x07u; // Starts/stops 30s TIMERTYPE_KOMPASS (0x083fa952)
} // namespace KnownFrameId

// ============================================================================
// Structured Data Types
// ============================================================================

struct FrameStatusEntry {
    uint8_t frame_id = 0u;
    uint8_t status   = 0u;
};

struct FrameUpdateEntry {
    uint8_t frame_id = 0u;
    uint8_t param    = 0u;
};

struct VisibleFrameEntry {
    uint8_t frame_id = 0u;
    uint8_t focus    = 0u;
    uint8_t offset   = 0u;
};

// Decoded DisplayStatus (0x0333 Status — verified at 0x083fba08..0x083fbf36)
struct DisplayStatusInfo {
    uint8_t context = 0u;
    uint8_t reason  = 0u;
    uint8_t num_visible = 0u;
    std::array<VisibleFrameEntry, 18> frames{}; // Max 54 bytes (0x36) / 3 = 18 entries
};

// Decoded 21-field DDP 2.0 Version Fingerprint (0x0302 Status — 0x087bc694 & 0x083fb248)
struct VersionInfo {
    uint8_t manufacturer    = 0u;  // +0x18c
    uint8_t ident           = 0u;  // +0x1a4
    char    sw_version[5]   = {};  // +0x1bc (4-char string)
    uint8_t window_caching  = 0u;  // +0x1ec (0=No, 1=Yes)
    uint8_t brand           = 0u;  // +0x204
    uint8_t vehicle_class   = 0u;  // +0x21c
    uint8_t generation      = 0u;  // +0x234
    uint8_t derivative      = 0u;  // +0x24c
    uint8_t info_flags      = 0u;  // +0x264
    uint8_t ddp_major       = 0u;  // +0x27c
    uint8_t ddp_minor       = 0u;  // +0x294
    uint8_t charset_ver     = 0u;  // +0x2ac
    uint8_t frame_ver       = 0u;  // +0x2c4
    uint8_t bitmap_ver      = 0u;  // +0x2dc
    uint8_t color_depth     = 0u;  // +0x2f4
    uint8_t menu_count_1    = 1u;  // +0x30c
    uint8_t menu_count_2    = 1u;  // +0x324
    uint8_t menu_count_3    = 1u;  // +0x33c
    uint8_t menu_count_4    = 0u;  // +0x354
    uint8_t menu_count_5    = 0u;  // +0x36c
    uint8_t unsupported_len = 0u;  // +0x384 (Stream max 18 = 0x12)
    std::array<uint8_t, 18> unsupported_frames{};
};

// ============================================================================
// MOST FBlock 0x90 Inst 0x04 Encoders (100% Verified from MMI3GApplication)
// ============================================================================
namespace most_codec {

inline MostMessage make_msg(FuncId fn, MostOpType op = MostOpType::Set) {
    MostMessage m{};
    m.fblock_id = kFBlockId;
    m.inst_id   = kInstId;
    m.func_id   = static_cast<uint16_t>(fn);
    m.op_type   = op;
    return m;
}

// 0x0300 SetGet (opType=2): (addr=0x3F, mode: 1=ON, 2=OFF) — 0x083f7684
inline MostMessage encode_power(PowerMode mode, uint8_t addr = kMostDeviceAddr) {
    MostMessage m = make_msg(FuncId::Power, MostOpType::SetGet);
    m.data[0] = addr;
    m.data[1] = static_cast<uint8_t>(mode);
    m.len = 2u;
    return m;
}

// 0x0302 Get (opType=1): (addr=0x3F) — 0x083f794a
inline MostMessage encode_version_get(uint8_t addr = kMostDeviceAddr) {
    MostMessage m = make_msg(FuncId::Version, MostOpType::Get);
    m.data[0] = addr;
    m.len = 1u;
    return m;
}

// 0x0330 Set: (header_byte, pairs of [frame_id, status]) — 0x083fa85e
inline MostMessage encode_frame_status(uint8_t header_byte,
                                       const FrameStatusEntry* entries,
                                       uint8_t count) {
    MostMessage m = make_msg(FuncId::SetFrameStatus, MostOpType::Set);
    const uint8_t n = std::min<uint8_t>(count, 60u);
    m.data[0] = header_byte;
    for (uint8_t i = 0u; i < n; ++i) {
        m.data[1u + i * 2u] = entries[i].frame_id;
        m.data[2u + i * 2u] = entries[i].status;
    }
    m.len = static_cast<uint16_t>(1u + n * 2u);
    return m;
}

// 0x0331 Set: (header_byte, pairs of [frame_id, param]) — 0x083facf4
inline MostMessage encode_frame_update(uint8_t header_byte,
                                       const FrameUpdateEntry* entries,
                                       uint8_t count) {
    MostMessage m = make_msg(FuncId::FrameUpdate, MostOpType::Set);
    const uint8_t n = std::min<uint8_t>(count, 60u);
    m.data[0] = header_byte;
    for (uint8_t i = 0u; i < n; ++i) {
        m.data[1u + i * 2u] = entries[i].frame_id;
        m.data[2u + i * 2u] = entries[i].param;
    }
    m.len = static_cast<uint16_t>(1u + n * 2u);
    return m;
}

// 0x0333 Get (opType=1): no payload — 0x083f4436
inline MostMessage encode_display_status_get() {
    return make_msg(FuncId::DisplayStatus, MostOpType::Get);
}

// 0x0334 Set: (codePage) — 0x083f4980
inline MostMessage encode_code_page(uint8_t code_page) {
    MostMessage m = make_msg(FuncId::SetCodePage, MostOpType::Set);
    m.data[0] = code_page;
    m.len = 1u;
    return m;
}

// 0x0340 Set: (mmiState, displayState, audioState) — 0x083f2816
inline MostMessage encode_hmi_state(HmiState mmi, DisplayState disp, AudioState audio) {
    MostMessage m = make_msg(FuncId::DrawHmiState, MostOpType::Set);
    m.data[0] = static_cast<uint8_t>(mmi);
    m.data[1] = static_cast<uint8_t>(disp);
    m.data[2] = static_cast<uint8_t>(audio);
    m.len = 3u;
    return m;
}

// 0x0341 Set: (naviState, rguideState) — 0x083f2af6
inline MostMessage encode_navi_state(NaviState navi, uint8_t rguide_state) {
    MostMessage m = make_msg(FuncId::DrawNavigationState, MostOpType::Set);
    m.data[0] = static_cast<uint8_t>(navi);
    m.data[1] = (rguide_state <= 6u) ? rguide_state : 0u;
    m.len = 2u;
    return m;
}

// 0x0342 Set: (phoneState, callState, callType) — 0x083f2fe2
inline MostMessage encode_phone_state(PhoneState phone, uint8_t call_state, uint8_t call_type) {
    MostMessage m = make_msg(FuncId::DrawTelephoneState, MostOpType::Set);
    m.data[0] = static_cast<uint8_t>(phone);
    m.data[1] = (call_state <= 4u) ? call_state : 0u;
    m.data[2] = (call_type <= 3u) ? call_type : 0u;
    m.len = 3u;
    return m;
}

// 0x0343 Set: (mediaState) — 0x083f2d54
inline MostMessage encode_media_state(MediaState media) {
    MostMessage m = make_msg(FuncId::DrawMediaState, MostOpType::Set);
    m.data[0] = static_cast<uint8_t>(media);
    m.len = 1u;
    return m;
}

// 0x03A0 / 0x03C0 Set: (frame, mainElement[0..37], direction[default 0xFF], sideStreets[<=20])
// Verified at 0x083fa22a..0x083fa600 & 0x087bdcb4/0x087bf8d0
inline MostMessage encode_rgi(uint8_t frame, uint8_t main_element, uint8_t direction,
                              const uint8_t* extra, uint8_t extra_len, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateRgi : FuncId::DrawRgi, MostOpType::Set);
    const uint8_t n = std::min<uint8_t>(extra_len, 20u);
    m.data[0] = frame;
    m.data[1] = (main_element <= 37u) ? main_element : 0u;
    m.data[2] = direction;
    if (n > 0u && extra != nullptr) {
        std::memcpy(m.data.data() + 3u, extra, n);
    }
    m.len = static_cast<uint16_t>(3u + n);
    return m;
}

// 0x03A1 / 0x03C1 Set: (frame, mode[0..4], angle[s16 BE or s8], extra[<=4])
// Verified at 0x083f9e88 & 0x087bdf50/0x087bfb6c (param 2 uses signed Int setter 0x0809f0b8)
inline MostMessage encode_compass(uint8_t frame, uint8_t mode, int16_t angle,
                                  const uint8_t* extra, uint8_t extra_len, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateCompass : FuncId::DrawCompass, MostOpType::Set);
    const uint8_t n = std::min<uint8_t>(extra_len, 4u);
    m.data[0] = frame;
    m.data[1] = (mode <= 4u) ? mode : 0u;
    m.data[2] = static_cast<uint8_t>((static_cast<uint16_t>(angle) >> 8u) & 0xFFu);
    m.data[3] = static_cast<uint8_t>(static_cast<uint16_t>(angle) & 0xFFu);
    if (n > 0u && extra != nullptr) {
        std::memcpy(m.data.data() + 4u, extra, n);
    }
    m.len = static_cast<uint16_t>(4u + n);
    return m;
}

// 0x03A2 / 0x03C2 Set: (frame, Stream[0 bytes = remove, 1 byte = distance])
// Verified at 0x083f3e50..0x083f3f50
inline MostMessage encode_distance_bar(uint8_t frame, bool show, uint8_t distance, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateDistanceBar : FuncId::DrawDistanceBar, MostOpType::Set);
    m.data[0] = frame;
    if (show) {
        m.data[1] = distance;
        m.len = 2u;
    } else {
        m.len = 1u;
    }
    return m;
}

// 0x03A3 / 0x03C3 Set: LaneGuidanceHeader
// Verified at 0x087be424 (Draw: frame, boxID, shift, numLanes, laneStructure)
//         and 0x087c0040 (Update: note FBlock binds +0x1ec before +0x1bc/+0x1d4!)
inline MostMessage encode_lane_guidance_header(uint8_t frame, uint8_t box_id, uint8_t shift,
                                               uint8_t num_lanes, uint8_t lane_structure, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateLaneGuidanceHeader : FuncId::DrawLaneGuidanceHeader,
                             MostOpType::Set);
    m.data[0] = frame;
    m.data[1] = box_id;
    m.data[2] = shift;
    m.data[3] = num_lanes;
    m.data[4] = lane_structure;
    m.len = 5u;
    return m;
}

// 0x03A4 / 0x03C4 Set: (frame, boxID, laneRec, shape, maneuverData[<=3])
// Verified at 0x087be6e8 & 0x087c0304
inline MostMessage encode_lane_guidance_data(uint8_t frame, uint8_t box_id, uint8_t lane_rec,
                                             uint8_t shape, const uint8_t* data, uint8_t data_len,
                                             bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateLaneGuidanceData : FuncId::DrawLaneGuidanceData,
                             MostOpType::Set);
    const uint8_t n = std::min<uint8_t>(data_len, 3u);
    m.data[0] = frame;
    m.data[1] = box_id;
    m.data[2] = lane_rec;
    m.data[3] = shape;
    if (n > 0u && data != nullptr) {
        std::memcpy(m.data.data() + 4u, data, n);
    }
    m.len = static_cast<uint16_t>(4u + n);
    return m;
}

// 0x03A5 / 0x03C5 Set: (frame, cellNo, symbol, restriction) — 0x083f4688
inline MostMessage encode_traffic_sign(uint8_t frame, uint8_t cell_no,
                                       uint8_t symbol, uint8_t restriction, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateTrafficSign : FuncId::DrawTrafficSign, MostOpType::Set);
    m.data[0] = frame;
    m.data[1] = cell_no;
    m.data[2] = symbol;
    m.data[3] = restriction;
    m.len = 4u;
    return m;
}

// 0x03A6 / 0x03C6 Set: (frame, Stream[0 bytes = remove, 1 byte = deviation])
// Verified at 0x083f4154..0x083f4256
inline MostMessage encode_deviation_bar(uint8_t frame, bool show, uint8_t deviation, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateHorizDistBar : FuncId::DrawHorizDistBar, MostOpType::Set);
    m.data[0] = frame;
    if (show) {
        m.data[1] = deviation;
        m.len = 2u;
    } else {
        m.len = 1u;
    }
    return m;
}

// 0x03B0 / 0x03D0 Set: (frame, cellNo, style, String[<=97])
// Verified at 0x083f7c0e..0x083f7da0 & 0x087bee6c/0x087c0a88
inline MostMessage encode_text(uint8_t frame, uint8_t cell_no, uint8_t style,
                               const uint8_t* text, uint8_t text_len, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateText : FuncId::DrawText, MostOpType::Set);
    const uint8_t n = std::min<uint8_t>(text_len, kMaxTextLenPresCtrl);
    m.data[0] = frame;
    m.data[1] = cell_no;
    m.data[2] = style;
    if (n > 0u && text != nullptr) {
        std::memcpy(m.data.data() + 3u, text, n);
    }
    m.len = static_cast<uint16_t>(3u + n);
    return m;
}

inline MostMessage encode_text_cstr(uint8_t frame, uint8_t cell_no, uint8_t style,
                                    const char* cstr, bool update) {
    const size_t raw_len = (cstr != nullptr) ? std::strlen(cstr) : 0u;
    const uint8_t n = static_cast<uint8_t>(std::min<size_t>(raw_len, kMaxTextLenPresCtrl));
    return encode_text(frame, cell_no, style, reinterpret_cast<const uint8_t*>(cstr), n, update);
}

// 0x03B1 / 0x03D1 Set: (frame, position, style, sl_length, sl_pos) — 0x083f37a4
inline MostMessage encode_cursor(uint8_t frame, uint8_t position, uint8_t style,
                                 uint8_t sl_length, uint8_t sl_pos, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateCursor : FuncId::DrawCursor, MostOpType::Set);
    m.data[0] = frame;
    m.data[1] = position;
    m.data[2] = style;
    m.data[3] = sl_length;
    m.data[4] = sl_pos;
    m.len = 5u;
    return m;
}

// 0x03B2 / 0x03D2 Set: (frame, cellNo, colorData[<=6]) — 0x083f9c0a
inline MostMessage encode_color(uint8_t frame, uint8_t cell_no,
                                const uint8_t* color_data, uint8_t color_len, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateColor : FuncId::DrawColor, MostOpType::Set);
    const uint8_t n = std::min<uint8_t>(color_len, 6u);
    m.data[0] = frame;
    m.data[1] = cell_no;
    if (n > 0u && color_data != nullptr) {
        std::memcpy(m.data.data() + 2u, color_data, n);
    }
    m.len = static_cast<uint16_t>(2u + n);
    return m;
}

// 0x03B3 / 0x03D3 Set: (frame, cellNo, font, style) — 0x083f3484
inline MostMessage encode_text_style(uint8_t frame, uint8_t cell_no,
                                     uint8_t font, uint8_t style, bool update) {
    MostMessage m = make_msg(update ? FuncId::UpdateTextStyle : FuncId::DrawTextStyle, MostOpType::Set);
    m.data[0] = frame;
    m.data[1] = cell_no;
    m.data[2] = font;
    m.data[3] = style;
    m.len = 4u;
    return m;
}

// 0x0405 Get (opType=1): (idx: 1..255) — 0x083f24fa
inline MostMessage encode_tx_buffer_get(uint8_t idx) {
    MostMessage m = make_msg(FuncId::TxBufferStatus, MostOpType::Get);
    m.data[0] = (idx == 0u) ? 1u : idx;
    m.len = 1u;
    return m;
}

// ----------------------------------------------------------------------------
// RX Decoders (DisplayStatus 0x0333 & Version 0x0302)
// ----------------------------------------------------------------------------
inline bool decode_display_status(const uint8_t* data, uint16_t len, DisplayStatusInfo& out) {
    if (len < 3u || data == nullptr) {
        return false;
    }
    out = DisplayStatusInfo{};
    out.context     = data[0];
    out.reason      = data[1];
    out.num_visible = data[2];
    const uint16_t stream_bytes = static_cast<uint16_t>(len - 3u);
    const uint8_t max_entries = static_cast<uint8_t>(
        std::min<uint16_t>(static_cast<uint16_t>(stream_bytes / 3u),
                           static_cast<uint16_t>(out.frames.size())));
    const uint8_t count = std::min(out.num_visible, max_entries);
    for (uint8_t i = 0u; i < count; ++i) {
        out.frames[i].frame_id = data[3u + i * 3u];
        out.frames[i].focus    = data[4u + i * 3u];
        out.frames[i].offset   = data[5u + i * 3u];
    }
    out.num_visible = count;
    return true;
}

inline bool decode_version(const uint8_t* data, uint16_t len, VersionInfo& out) {
    // 20 scalar/fixed fields = 23 bytes (4-byte SwVersion + 19 x u8) + optional unsupported_frames
    if (len < 23u || data == nullptr) {
        return false;
    }
    out = VersionInfo{};
    out.manufacturer   = data[0];
    out.ident          = data[1];
    std::memcpy(out.sw_version, data + 2u, 4u);
    out.sw_version[4]  = '\0';
    out.window_caching = data[6];
    out.brand          = data[7];
    out.vehicle_class  = data[8];
    out.generation     = data[9];
    out.derivative     = data[10];
    out.info_flags     = data[11];
    out.ddp_major      = data[12];
    out.ddp_minor      = data[13];
    out.charset_ver    = data[14];
    out.frame_ver      = data[15];
    out.bitmap_ver     = data[16];
    out.color_depth    = data[17];
    out.menu_count_1   = data[18];
    out.menu_count_2   = data[19];
    out.menu_count_3   = data[20];
    out.menu_count_4   = data[21];
    out.menu_count_5   = data[22];
    if (len > 23u) {
        out.unsupported_len = static_cast<uint8_t>(
            std::min<uint16_t>(static_cast<uint16_t>(len - 23u),
                               static_cast<uint16_t>(out.unsupported_frames.size())));
        std::memcpy(out.unsupported_frames.data(), data + 23u, out.unsupported_len);
    }
    return true;
}

} // namespace most_codec

// ============================================================================
// Gateway-Style CAN TP 2.0 Adapter for DDP 2.0 (0x490 TX / 0x491 RX)
// Live-verified on CAN:
//   - TX: `<opcode = func_id & 0xFF> <len> <payload...>`
//     e.g. Power OFF -> `00 02 3F 02`
//   - RX:
//     - `0x01 0x03 0x48 <old> <new>` -> Power Status (opcode 0x01 + 0x48 addr)
//     - `0x03 <len> [0x48] <fields>` -> Version Status (opcode 0x03, + 0x48 addr)
//     - `0x33 <len> <ctx> <reason> <numVis> [frame,focus,offset]...` -> DisplayStatus
// ============================================================================
namespace CanOpcode {
    constexpr uint8_t PowerReq      = 0x00u; // TX: 00 02 3F <1=ON|2=OFF> (live verified)
    constexpr uint8_t PowerResp     = 0x01u; // RX: 01 03 48 <old> <new>  (live verified)
    constexpr uint8_t VersionReq    = 0x02u; // TX: 02 01 3F (or 48)
    constexpr uint8_t VersionResp   = 0x03u; // RX: 03 <len> 48 <fields...>
    constexpr uint8_t FatalError    = 0x09u; // RX: DDP error
    constexpr uint8_t DisplayStatus = 0x33u; // RX: 33 <len> <ctx> <reason> <n> ... (live verified)
} // namespace CanOpcode

inline ddp1::Packet most_to_can_ddp2(const MostMessage& m) {
    ddp1::Packet p{};
    const uint8_t n = static_cast<uint8_t>(std::min<uint16_t>(m.len, 126u));
    p.bytes[0] = static_cast<uint8_t>(m.func_id & 0xFFu);
    p.bytes[1] = n;
    if (n > 0u) {
        std::memcpy(p.bytes.data() + 2u, m.data.data(), n);
    }
    p.len = static_cast<uint16_t>(2u + n);
    return p;
}

// ============================================================================
// DDP 2.0 Handshake & Presentation Controller (Reconstructs CDataDisplayDDP2FSM)
// ============================================================================
class Ddp2Client {
public:
    // Exact FSM states verified in MMI3GApplication (0x08914a3c..0x08917d50)
    enum class State : uint8_t {
        Undefined = 0,
        TpConnecting,     // CAN mode only: TP 2.0 A0->A1 + ping-pong stabilization
        Notifying,        // MOST mode: subscribe Power (0x300), Version (0x302), DisplayStatus (0x333)
        InitTxBuffer,     // MOST mode: poll TxBufferStatus (0x405)
        InitPowerOff,     // Power(0x3F, OFF=2) — retries up to 5x on mismatch
        InitPowerOn,      // Power(0x3F, ON=1)  — retries up to 5x on mismatch
        InitVersion,      // Version Get(0x3F)  — waits for 21-field fingerprint
        OperatingNormal,  // Normal direct TX
        OperatingQueue,   // Backpressure mode (1500 ms queue timer + 500 ms TxBuffer polls)
        InitFailed,       // Watchdog or retry limit hit
    };

    struct Config {
        TransportMode mode = TransportMode::MostFBlock;
        Tp20Channel::Config tp_cfg{};
        uint8_t  device_addr       = kMostDeviceAddr; // 0x3F on MOST; override if CAN GW needs 0x4D
        uint32_t tp_stabilize_ms   = 1000u;
        uint32_t retry_delay_ms    = 500u;
        uint32_t watchdog_ms       = 10000u;
        uint8_t  max_power_retries = 5u; // Verified: cmp/hi #5 in 0x083f4e60
    };

    using MostTxCallback        = std::function<void(const MostMessage&)>;
    using CanTxCallback         = std::function<void(const CanFrame&)>;
    using DisplayStatusCallback = std::function<void(const DisplayStatusInfo&)>;
    using CompassTimeoutCallback= std::function<void()>;

    explicit Ddp2Client(MostTxCallback most_tx)
        : Ddp2Client(std::move(most_tx), Config{}) {}

    Ddp2Client(MostTxCallback most_tx, Config cfg)
        : cfg_(cfg), tp_(nullptr, cfg.tp_cfg), most_tx_(std::move(most_tx)) {
        cfg_.mode = TransportMode::MostFBlock;
    }

    Ddp2Client(CanTxCallback can_tx, Config cfg)
        : cfg_(cfg), tp_(std::move(can_tx), cfg.tp_cfg) {
        cfg_.mode = TransportMode::CanTp20;
    }

    void set_display_status_callback(DisplayStatusCallback cb) { on_display_status_ = std::move(cb); }
    void set_compass_timeout_callback(CompassTimeoutCallback cb) { on_compass_timeout_ = std::move(cb); }

    void start(uint32_t now_ms) {
        reset_session();
        state_enter_ms_ = now_ms;
        init_start_ms_ = now_ms;
        if (cfg_.mode == TransportMode::CanTp20) {
            state_ = State::TpConnecting;
            tp_.open(now_ms);
        } else {
            state_ = State::Notifying;
            // Exact 3 notification subscriptions verified in DDP2_enterNotifying (0x083f1eb8)
            emit_most(most_codec::make_msg(FuncId::Power, MostOpType::SetNotification));
            emit_most(most_codec::make_msg(FuncId::Version, MostOpType::SetNotification));
            emit_most(most_codec::make_msg(FuncId::DisplayStatus, MostOpType::SetNotification));
        }
    }

    void stop() {
        if (cfg_.mode == TransportMode::CanTp20) {
            tp_.disconnect(true);
        }
        reset_session();
        state_ = State::Undefined;
    }

    void on_can_rx(const CanFrame& f, uint32_t now_ms) {
        if (cfg_.mode != TransportMode::CanTp20) {
            return;
        }
        tp_.on_can_rx(f, now_ms);
        if (tp_.poll_remote_disconnect()) {
            reset_session();
            state_ = State::Undefined;
            return;
        }
        if (tp_.has_rx_packet()) {
            uint8_t buf[128]{};
            const uint16_t n = tp_.read_rx_packet(buf, sizeof(buf));
            if (n >= 2u) {
                const uint8_t op = buf[0];
                const uint8_t plen = buf[1];
                const uint16_t avail = static_cast<uint16_t>(std::min<uint16_t>(plen, static_cast<uint16_t>(n - 2u)));
                const uint8_t* p = buf + 2u;

                MostMessage m{};
                m.fblock_id = kFBlockId;
                m.inst_id = kInstId;
                m.op_type = MostOpType::Status;

                if (op == CanOpcode::PowerResp && avail >= 3u) {
                    // Live-verified: 01 03 48 <old> <new> -> strip cluster addr (0x48)
                    m.func_id = static_cast<uint16_t>(FuncId::Power);
                    m.data[0] = p[1];
                    m.data[1] = p[2];
                    m.len = 2u;
                } else if (op == CanOpcode::VersionResp && avail >= 1u) {
                    // Expected by analogy to 0x01 & DDP 1.0: 03 <len> 48 <fields...>
                    m.func_id = static_cast<uint16_t>(FuncId::Version);
                    const uint16_t skip = (p[0] == 0x48u) ? 1u : 0u;
                    m.len = static_cast<uint16_t>(avail - skip);
                    if (m.len > 0u) {
                        std::memcpy(m.data.data(), p + skip, m.len);
                    }
                } else if (op == CanOpcode::FatalError) {
                    // Fail-fast on fatal DDP error
                    tp_.disconnect(true);
                    reset_session();
                    state_ = State::InitFailed;
                    return;
                } else {
                    // Direct mapping, e.g. DisplayStatus 0x33 (live-verified: 33 06 01 05 01 0D 00 00)
                    m.func_id = static_cast<uint16_t>(0x0300u | op);
                    m.len = avail;
                    if (m.len > 0u) {
                        std::memcpy(m.data.data(), p, m.len);
                    }
                }
                handle_most_rx(m, now_ms);
            }
        }
    }

    void on_most_rx(const MostMessage& m, uint32_t now_ms) {
        if (cfg_.mode != TransportMode::MostFBlock ||
            m.fblock_id != kFBlockId || m.inst_id != kInstId) {
            return;
        }
        handle_most_rx(m, now_ms);
    }

    void tick(uint32_t now_ms) {
        if (state_ == State::Undefined || state_ == State::InitFailed) {
            return;
        }

        if (cfg_.mode == TransportMode::CanTp20) {
            tp_.tick(now_ms);
            if (tp_.poll_remote_disconnect()) {
                reset_session();
                state_ = State::Undefined;
                return;
            }
            if (tp_.poll_tx_result() == Tp20Channel::TxResult::Failed) {
                tp_.disconnect(true);
                reset_session();
                state_ = State::InitFailed;
                return;
            }
            if (state_ == State::TpConnecting) {
                if (tp_.is_connected()) {
                    if (!tp_connected_noted_) {
                        tp_connected_noted_ = true;
                        state_enter_ms_ = now_ms;
                    }
                    if (now_ms - state_enter_ms_ >= cfg_.tp_stabilize_ms) {
                        enter_state(State::InitPowerOff, now_ms);
                        send_msg(most_codec::encode_power(PowerMode::Off, cfg_.device_addr), now_ms);
                    }
                }
                return;
            }
        }

        // Init watchdog
        if (is_initializing() && (now_ms - init_start_ms_ >= cfg_.watchdog_ms)) {
            enter_state(State::InitFailed, now_ms);
            return;
        }

        // Power retry timers
        if (state_ == State::InitPowerOff && retry_scheduled_ &&
            (now_ms - retry_ts_ms_ >= cfg_.retry_delay_ms)) {
            retry_scheduled_ = false;
            send_msg(most_codec::encode_power(PowerMode::Off, cfg_.device_addr), now_ms);
        } else if (state_ == State::InitPowerOn && retry_scheduled_ &&
                   (now_ms - retry_ts_ms_ >= cfg_.retry_delay_ms)) {
            retry_scheduled_ = false;
            send_msg(most_codec::encode_power(PowerMode::On, cfg_.device_addr), now_ms);
        }

        // 30s TIMERTYPE_KOMPASS watchdog (Frame 0x07, verified at 0x083fa976)
        if (compass_timer_active_ && (now_ms - compass_timer_start_ms_ >= kCompassTimerMs)) {
            compass_timer_active_ = false;
            if (on_compass_timeout_) {
                on_compass_timeout_();
            }
        }

        // MOST OperatingQueue backpressure polling (500 ms TxBuffer poll, 1500 ms queue timeout)
        if (state_ == State::OperatingQueue) {
            if (cfg_.mode == TransportMode::MostFBlock &&
                (now_ms - tx_buf_poll_ms_ >= kTxBufferPollMs)) {
                poll_tx_buffer(now_ms);
            }
            if (now_ms - queue_enter_ms_ >= kQueueTimeoutMs) {
                enter_state(State::OperatingNormal, now_ms);
            }
        }

        // Flush CAN TX queue when TP 2.0 channel is idle
        if (cfg_.mode == TransportMode::CanTp20 && !tp_.is_tx_busy() && tx_q_count_ > 0u) {
            const ddp1::Packet& pkt = tx_queue_[tx_q_head_];
            if (tp_.send(pkt.bytes.data(), pkt.len, now_ms)) {
                tx_q_head_ = static_cast<uint8_t>((tx_q_head_ + 1u) % tx_queue_.size());
                --tx_q_count_;
            }
        }
    }

    // ------------------------------------------------------------------------
    // High-Level DDP 2.0 Display API (All Verified FuncIDs)
    // ------------------------------------------------------------------------
    bool set_frame_status(uint8_t header_byte, const FrameStatusEntry* entries,
                          uint8_t count, uint32_t now_ms) {
        if (!is_operating() || count == 0u || entries == nullptr) {
            return false;
        }
        // Mirror TIMERTYPE_KOMPASS (30s) logic for Frame 0x07 (0x083fa952..0x083fa9c8)
        for (uint8_t i = 0u; i < count; ++i) {
            if (entries[i].frame_id == KnownFrameId::OffroadCompass) {
                if (entries[i].status != 0u) {
                    compass_timer_active_ = true;
                    compass_timer_start_ms_ = now_ms;
                } else {
                    compass_timer_active_ = false;
                }
            }
        }
        return send_msg(most_codec::encode_frame_status(header_byte, entries, count), now_ms);
    }

    bool frame_update(uint8_t header_byte, const FrameUpdateEntry* entries,
                      uint8_t count, uint32_t now_ms) {
        if (!is_operating() || count == 0u || entries == nullptr) {
            return false;
        }
        return send_msg(most_codec::encode_frame_update(header_byte, entries, count), now_ms);
    }

    bool get_display_status(uint32_t now_ms) {
        return is_operating() && send_msg(most_codec::encode_display_status_get(), now_ms);
    }

    bool set_code_page(uint8_t code_page, uint32_t now_ms) {
        return is_operating() && send_msg(most_codec::encode_code_page(code_page), now_ms);
    }

    bool set_hmi_state(HmiState mmi, DisplayState disp, AudioState audio, uint32_t now_ms) {
        return is_operating() && send_msg(most_codec::encode_hmi_state(mmi, disp, audio), now_ms);
    }

    bool set_navi_state(NaviState navi, uint8_t rguide_state, uint32_t now_ms) {
        return is_operating() && send_msg(most_codec::encode_navi_state(navi, rguide_state), now_ms);
    }

    bool set_phone_state(PhoneState phone, uint8_t call_state, uint8_t call_type, uint32_t now_ms) {
        return is_operating() && send_msg(most_codec::encode_phone_state(phone, call_state, call_type), now_ms);
    }

    bool set_media_state(MediaState media, uint32_t now_ms) {
        return is_operating() && send_msg(most_codec::encode_media_state(media), now_ms);
    }

    bool set_text(uint8_t frame, uint8_t cell_no, uint8_t style,
                  const char* cstr, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_text_cstr(frame, cell_no, style, cstr, update), now_ms);
    }

    bool set_text_style(uint8_t frame, uint8_t cell_no, uint8_t font,
                        uint8_t style, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_text_style(frame, cell_no, font, style, update), now_ms);
    }

    bool set_cursor(uint8_t frame, uint8_t position, uint8_t style,
                    uint8_t sl_length, uint8_t sl_pos, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_cursor(frame, position, style, sl_length, sl_pos, update), now_ms);
    }

    bool set_color(uint8_t frame, uint8_t cell_no, const uint8_t* color_data,
                   uint8_t color_len, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_color(frame, cell_no, color_data, color_len, update), now_ms);
    }

    bool set_rgi(uint8_t frame, uint8_t main_element, uint8_t direction,
                 const uint8_t* extra, uint8_t extra_len, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_rgi(frame, main_element, direction, extra, extra_len, update), now_ms);
    }

    bool set_compass(uint8_t frame, uint8_t mode, int16_t angle,
                     const uint8_t* extra, uint8_t extra_len, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_compass(frame, mode, angle, extra, extra_len, update), now_ms);
    }

    bool set_distance_bar(uint8_t frame, bool show, uint8_t distance, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_distance_bar(frame, show, distance, update), now_ms);
    }

    bool set_deviation_bar(uint8_t frame, bool show, uint8_t deviation, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_deviation_bar(frame, show, deviation, update), now_ms);
    }

    bool set_traffic_sign(uint8_t frame, uint8_t cell_no, uint8_t symbol,
                          uint8_t restriction, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_traffic_sign(frame, cell_no, symbol, restriction, update), now_ms);
    }

    bool set_lane_guidance_header(uint8_t frame, uint8_t box_id, uint8_t shift,
                                  uint8_t num_lanes, uint8_t lane_structure, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_lane_guidance_header(frame, box_id, shift, num_lanes, lane_structure, update), now_ms);
    }

    bool set_lane_guidance_data(uint8_t frame, uint8_t box_id, uint8_t lane_rec, uint8_t shape,
                                const uint8_t* data, uint8_t data_len, bool update, uint32_t now_ms) {
        return is_operating() &&
               send_msg(most_codec::encode_lane_guidance_data(frame, box_id, lane_rec, shape, data, data_len, update), now_ms);
    }

    // Enter queue/backpressure state (used if MOST TxBuffer reports low free slots)
    void enter_queue_mode(uint32_t now_ms) {
        if (state_ == State::OperatingNormal) {
            enter_state(State::OperatingQueue, now_ms);
            queue_enter_ms_ = now_ms;
            if (cfg_.mode == TransportMode::MostFBlock) {
                poll_tx_buffer(now_ms);
            }
        }
    }

    State state() const { return state_; }
    bool is_operating() const {
        return state_ == State::OperatingNormal || state_ == State::OperatingQueue;
    }
    bool is_initializing() const {
        return state_ >= State::Notifying && state_ <= State::InitVersion;
    }
    const VersionInfo& version() const { return version_; }
    const DisplayStatusInfo& last_display_status() const { return last_display_status_; }
    const Tp20Channel& tp_channel() const { return tp_; }

private:
    void reset_session() {
        tp_connected_noted_ = false;
        retry_scheduled_ = false;
        compass_timer_active_ = false;
        power_retries_ = 0u;
        notif_mask_ = 0u;
        tx_buf_idx_ = 0u;
        tx_q_head_ = 0u;
        tx_q_tail_ = 0u;
        tx_q_count_ = 0u;
        version_ = VersionInfo{};
        last_display_status_ = DisplayStatusInfo{};
    }

    void enter_state(State s, uint32_t now_ms) {
        state_ = s;
        state_enter_ms_ = now_ms;
    }

    void emit_most(const MostMessage& m) {
        if (most_tx_) {
            most_tx_(m);
        }
    }

    bool send_msg(const MostMessage& m, uint32_t now_ms) {
        if (cfg_.mode == TransportMode::MostFBlock) {
            emit_most(m);
            return true;
        }
        const ddp1::Packet p = most_to_can_ddp2(m);
        if (tx_q_count_ == 0u && !tp_.is_tx_busy()) {
            return tp_.send(p.bytes.data(), p.len, now_ms);
        }
        if (tx_q_count_ >= tx_queue_.size()) {
            return false;
        }
        tx_queue_[tx_q_tail_] = p;
        tx_q_tail_ = static_cast<uint8_t>((tx_q_tail_ + 1u) % tx_queue_.size());
        ++tx_q_count_;
        return true;
    }

    void poll_tx_buffer(uint32_t now_ms) {
        tx_buf_idx_ = (tx_buf_idx_ == 255u) ? 1u : static_cast<uint8_t>(tx_buf_idx_ + 1u);
        tx_buf_poll_ms_ = now_ms;
        emit_most(most_codec::encode_tx_buffer_get(tx_buf_idx_));
    }

    void schedule_power_retry(uint32_t now_ms) {
        if (++power_retries_ > cfg_.max_power_retries) {
            enter_state(State::InitFailed, now_ms);
            return;
        }
        retry_scheduled_ = true;
        retry_ts_ms_ = now_ms;
    }

    void mark_notif(uint8_t bit, uint32_t now_ms) {
        notif_mask_ = static_cast<uint8_t>(notif_mask_ | bit);
        // All 3 DDP 2.0 notifications arrived (Power=0x01, Version=0x02, DisplayStatus=0x04)
        if (state_ == State::Notifying && notif_mask_ == 0x07u) {
            enter_state(State::InitTxBuffer, now_ms);
            poll_tx_buffer(now_ms);
        }
    }

    void handle_most_rx(const MostMessage& m, uint32_t now_ms) {
        const auto fn = static_cast<FuncId>(m.func_id);

        // 0x0300 Power Status (mirrors DDP2_processStatusPower @ 0x083f4d38)
        if (fn == FuncId::Power && m.len >= 2u) {
            const uint8_t old_st = m.data[0];
            const uint8_t new_st = m.data[1];
            if (old_st == 0u && new_st == 0u) {
                mark_notif(0x01u, now_ms);
                return;
            }
            if (state_ == State::InitPowerOff) {
                if (new_st == static_cast<uint8_t>(PowerMode::Off)) {
                    power_retries_ = 0u;
                    enter_state(State::InitPowerOn, now_ms);
                    send_msg(most_codec::encode_power(PowerMode::On, cfg_.device_addr), now_ms);
                } else {
                    schedule_power_retry(now_ms);
                }
            } else if (state_ == State::InitPowerOn) {
                if (new_st == static_cast<uint8_t>(PowerMode::On)) {
                    power_retries_ = 0u;
                    enter_state(State::InitVersion, now_ms);
                    send_msg(most_codec::encode_version_get(cfg_.device_addr), now_ms);
                } else {
                    schedule_power_retry(now_ms);
                }
            }
            return;
        }

        // 0x0302 Version Status (mirrors DDP2_processStatusVersion @ 0x083fb248)
        if (fn == FuncId::Version && m.len >= 1u) {
            if (m.data[0] == 0xFFu || m.len == 1u) {
                mark_notif(0x02u, now_ms);
                return;
            }
            if (most_codec::decode_version(m.data.data(), m.len, version_)) {
                if (state_ == State::InitVersion) {
                    enter_state(State::OperatingNormal, now_ms);
                }
            }
            return;
        }

        // 0x0333 DisplayStatus (mirrors DDP2_processStatusDisplay @ 0x083fba08)
        if (fn == FuncId::DisplayStatus && m.len >= 1u) {
            if (state_ == State::Notifying && m.len <= 1u) {
                mark_notif(0x04u, now_ms);
                return;
            }
            if (most_codec::decode_display_status(m.data.data(), m.len, last_display_status_)) {
                if (on_display_status_) {
                    on_display_status_(last_display_status_);
                }
            }
            return;
        }

        // 0x0405 TxBufferStatus (mirrors DDP2_processStatusTxBuffer @ 0x083f5d68)
        if (fn == FuncId::TxBufferStatus && m.len >= 2u) {
            const uint8_t idx = m.data[0];
            const uint8_t free_slots = m.data[1];
            if (idx != tx_buf_idx_) {
                return;
            }
            if (state_ == State::InitTxBuffer) {
                enter_state(State::InitPowerOff, now_ms);
                send_msg(most_codec::encode_power(PowerMode::Off, cfg_.device_addr), now_ms);
            } else if (state_ == State::OperatingQueue && free_slots > 0u) {
                enter_state(State::OperatingNormal, now_ms);
            }
            return;
        }
    }

    Config cfg_{};
    Tp20Channel tp_;
    MostTxCallback most_tx_{};
    DisplayStatusCallback on_display_status_{};
    CompassTimeoutCallback on_compass_timeout_{};

    State state_ = State::Undefined;
    VersionInfo version_{};
    DisplayStatusInfo last_display_status_{};

    bool tp_connected_noted_ = false;
    bool retry_scheduled_ = false;
    bool compass_timer_active_ = false;
    uint8_t power_retries_ = 0u;
    uint8_t notif_mask_ = 0u;
    uint8_t tx_buf_idx_ = 0u;

    uint32_t state_enter_ms_ = 0u;
    uint32_t init_start_ms_ = 0u;
    uint32_t retry_ts_ms_ = 0u;
    uint32_t tx_buf_poll_ms_ = 0u;
    uint32_t queue_enter_ms_ = 0u;
    uint32_t compass_timer_start_ms_ = 0u;

    std::array<ddp1::Packet, 16> tx_queue_{};
    uint8_t tx_q_head_ = 0u;
    uint8_t tx_q_tail_ = 0u;
    uint8_t tx_q_count_ = 0u;
};

} // namespace ddp2
} // namespace mmi3g
