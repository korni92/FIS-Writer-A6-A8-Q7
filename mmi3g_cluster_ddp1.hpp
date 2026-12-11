#pragma once

// ============================================================================
// Audi MMI 3G Cluster Protocol — DDP 1.0 (DataDisplay FBlock 0x90, Inst 0x01)
// + VW/Audi CAN TP 2.0 Transport Layer (0x490 <-> 0x491)
//
// Reverse-engineered from MMI 3G P1001 firmware:
//   Binary:  MMI3GApplication (SH-4 little-endian, ELF base 0x08040000)
//   Classes: CDataDisplayPresCtrl v1.08 (0x083e1240..0x083ec000)
//            CDataDisplayDDP1FSM        (0x083ec000..0x083f0260)
//            FBlock DataDisplay Inst 1  (0x087b9960..0x087bbd5e)
//
// Architecture note:
//   MMI3GApplication speaks MOST FBlock 0x90 (Inst 0x01) to the cluster.
//   On CAN-based Audi clusters (A8 4E, A6 4F, Q7 4L, A4/A5 B8), the CAN
//   Gateway (J533) bridges MOST FBlock 0x90 onto CAN TP 2.0 (0x490/0x491),
//   mapping MOST FuncID 0x03XX <-> CAN DDP Opcode 0xXX (with 0x0332 Show/Hide
//   split into CAN 0x32/0x34 and 0x03DA/0x03DE mapped to CAN 0xDE 00 / DE 01).
//
// Designed for ESP32 (C++17, header-only, zero heap allocations).
// ============================================================================

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <utility>

namespace mmi3g {

// ============================================================================
// Basic Transport Frame Types (CAN 11-bit + MOST FBlock 0x90)
// ============================================================================
struct CanFrame {
    uint16_t id = 0;
    uint8_t dlc = 0;
    std::array<uint8_t, 8> data{};
};

enum class MostOpType : uint8_t {
    Set             = 0x00u, // MOST Set / Start          (MMI3G: opType=0)
    Get             = 0x01u, // MOST Get                  (MMI3G: opType=1)
    SetGet          = 0x02u, // MOST SetGet / StartResult (MMI3G: opType=2)
    Status          = 0x0Cu, // MOST Status (RX from cluster)
    Result          = 0x0Du, // MOST Result (RX from cluster)
    Error           = 0x0Fu, // MOST Error  (RX from cluster)
    SetNotification = 0xFEu, // Local/MOST Notification Matrix subscribe (0x084ff114)
};

struct MostMessage {
    uint8_t fblock_id = 0x90u;
    uint8_t inst_id   = 0x01u;
    uint16_t func_id  = 0x0000u;
    MostOpType op_type = MostOpType::Set;
    uint16_t len = 0;
    std::array<uint8_t, 128> data{};
};

enum class TransportMode : uint8_t {
    CanTp20    = 0, // ESP32 directly on Cluster CAN (0x490 TX / 0x491 RX)
    MostFBlock = 1, // Direct MOST FBlock 0x90 message framing
};

// ============================================================================
// VW/Audi CAN TP 2.0 Channel (0x490 MMI -> Cluster, 0x491 Cluster -> MMI)
//
// Implements the exact TP 2.0 state machine used on Audi DIS CAN channels:
//   - Channel Open:  A0 0F 8A FF 4A FF  <->  A1 0F 8A FF 4A FF
//   - Keep-Alive:    A3 (Ping)          <->  A1 0F 8A FF 4A FF (Pong)
//   - Kill Switch:   A8 (Fail-fast reset + queue flush)
//   - Data Frames:   0x2X (DATA BODY), 0x1X (DATA END, expects ACK)
//   - ACKs / Busy:   0xBX (ACK next seq X), 0x9X (HW Busy / sync lost at X)
// ============================================================================
class Tp20Channel {
public:
    struct Config {
        uint16_t tx_id = 0x0490u;           // MMI -> Cluster
        uint16_t rx_id = 0x0491u;           // Cluster -> MMI
        uint8_t  block_size = 0x0Fu;        // 15 frames per block
        uint8_t  t1_enc = 0x8Au;            // 100 ms ACK timeout (10 * 10ms)
        uint8_t  t3_enc = 0x4Au;            // 10 ms inter-frame gap (10 * 1ms)
        uint32_t open_retry_ms = 250u;      // Retry A0 interval
        uint32_t ack_timeout_ms = 250u;     // Wait for 0xBX ACK timeout
        uint32_t busy_retry_ms = 80u;       // Delay before resending burst after 0x9X
        uint32_t keepalive_timeout_ms = 5000u; // Channel dies after ~5s silence
        uint32_t tx_ping_interval_ms = 1000u;  // Optional proactive A3 keepalive
        uint8_t  max_retries = 5u;
    };

    enum class State : uint8_t {
        Closed = 0,
        WaitOpenResp, // Sent A0, waiting for A1
        Connected,    // Active TP 2.0 channel
    };

    enum class TxResult : uint8_t {
        Idle = 0,
        InProgress,
        Complete,
        Failed,
    };

    using CanTxCallback = std::function<void(const CanFrame&)>;

    explicit Tp20Channel(CanTxCallback tx_cb)
        : Tp20Channel(std::move(tx_cb), Config{}) {}

    Tp20Channel(CanTxCallback tx_cb, Config cfg)
        : cfg_(cfg), tx_cb_(std::move(tx_cb)) {}

    void open(uint32_t now_ms) {
        reset_internal();
        state_ = State::WaitOpenResp;
        last_rx_ms_ = now_ms;
        last_tx_ms_ = now_ms;
        send_open_req(now_ms);
    }

    // Send 0xA8 (TP_RESET / Kill Switch) and fail-fast flush all queues
    void disconnect(bool send_a8 = true) {
        if (send_a8 && state_ != State::Closed) {
            CanFrame f{};
            f.id = cfg_.tx_id;
            f.dlc = 1u;
            f.data[0] = 0xA8u;
            emit(f);
        }
        reset_internal();
        state_ = State::Closed;
    }

    // Queue a DDP payload for transmission (copied into internal buffer)
    bool send(const uint8_t* payload, uint16_t len, uint32_t now_ms) {
        if (state_ != State::Connected || tx_busy_ || payload == nullptr ||
            len == 0u || len > tx_buf_.size()) {
            return false;
        }
        std::memcpy(tx_buf_.data(), payload, len);
        tx_len_ = len;
        tx_offset_ = 0u;
        tx_start_seq_ = tx_seq_;
        tx_busy_ = true;
        tx_wait_ack_ = false;
        tx_busy_wait_ = false;
        tx_retries_ = 0u;
        tx_result_ = TxResult::InProgress;
        send_next_chunk(now_ms);
        return true;
    }

    void on_can_rx(const CanFrame& f, uint32_t now_ms) {
        if (f.id != cfg_.rx_id || f.dlc == 0u) {
            return;
        }
        last_rx_ms_ = now_ms;
        const uint8_t hdr = f.data[0];

        // 0xA8: Remote channel disconnect (Kill Switch) -> Fail-Fast!
        if (hdr == 0xA8u) {
            reset_internal();
            state_ = State::Closed;
            remote_disconnected_ = true;
            return;
        }

        // 0xA3: Heartbeat PING -> reply immediately with PONG (A1 0F 8A FF 4A FF)
        if (hdr == 0xA3u) {
            send_pong(now_ms);
            ++ping_count_;
            return;
        }

        // 0xA1: Channel open response OR Pong
        if (hdr == 0xA1u) {
            if (state_ == State::WaitOpenResp) {
                if (f.dlc >= 6u) {
                    remote_bs_ = (f.data[1] > 0u && f.data[1] <= 0x0Fu) ? f.data[1] : 0x0Fu;
                }
                state_ = State::Connected;
                tx_seq_ = 0u;
                rx_expected_seq_ = 0u;
                ping_count_ = 0u;
                last_ping_tx_ms_ = now_ms;
            }
            return;
        }

        if (state_ != State::Connected) {
            return;
        }

        const uint8_t ptype = static_cast<uint8_t>(hdr & 0xF0u);
        const uint8_t seq   = static_cast<uint8_t>(hdr & 0x0Fu);

        // 0xBX: ACK (seq = next sequence number expected by cluster)
        if (ptype == 0xB0u) {
            if (tx_busy_) {
                tx_seq_ = seq;
                tx_wait_ack_ = false;
                tx_busy_wait_ = false;
                if (tx_offset_ >= tx_len_) {
                    tx_busy_ = false;
                    tx_result_ = TxResult::Complete;
                } else {
                    tx_start_seq_ = tx_seq_;
                    send_next_chunk(now_ms);
                }
            }
            return;
        }

        // 0x9X: Hardware Busy / Sync Lost
        //   - Single-frame: cluster is busy processing seq X; wait for 0xBX ACK.
        //   - Multi-frame burst: lost sync at X; wait busy_retry_ms and resend entire block.
        if (ptype == 0x90u) {
            if (tx_busy_) {
                if (tx_len_ <= 7u) {
                    // Single-frame: reset ACK timeout and keep waiting for 0xBX
                    tx_timer_ms_ = now_ms;
                } else {
                    // Multi-frame burst: schedule full block resend
                    tx_wait_ack_ = false;
                    tx_busy_wait_ = true;
                    tx_timer_ms_ = now_ms;
                }
            }
            return;
        }

        // 0x2X (DATA BODY) or 0x1X (DATA END) — Cluster -> MMI
        if (ptype == 0x20u || ptype == 0x10u) {
            const uint8_t payload_bytes = static_cast<uint8_t>(f.dlc - 1u);
            if (!rx_in_progress_) {
                rx_len_ = 0u;
                rx_in_progress_ = true;
                rx_first_seq_ = seq;
            }
            if (rx_len_ + payload_bytes <= rx_buf_.size()) {
                std::memcpy(rx_buf_.data() + rx_len_, f.data.data() + 1u, payload_bytes);
                rx_len_ = static_cast<uint16_t>(rx_len_ + payload_bytes);
            }
            rx_expected_seq_ = static_cast<uint8_t>((seq + 1u) & 0x0Fu);

            if (ptype == 0x10u) {
                // DATA END: send immediate 0xBX ACK with next expected sequence
                send_ack(rx_expected_seq_, now_ms);
                rx_in_progress_ = false;
                rx_ready_ = true;
            }
        }
    }

    void tick(uint32_t now_ms) {
        if (state_ == State::Closed) {
            return;
        }

        if (state_ == State::WaitOpenResp) {
            if (now_ms - last_tx_ms_ >= cfg_.open_retry_ms) {
                send_open_req(now_ms);
            }
            return;
        }

        // Watchdog: channel dies after ~5s silence from cluster
        if (now_ms - last_rx_ms_ >= cfg_.keepalive_timeout_ms) {
            disconnect(true);
            remote_disconnected_ = true;
            return;
        }

        // Multi-frame HW Busy (0x9X) delayed resend
        if (tx_busy_ && tx_busy_wait_) {
            if (now_ms - tx_timer_ms_ >= cfg_.busy_retry_ms) {
                tx_busy_wait_ = false;
                if (++tx_retries_ > cfg_.max_retries) {
                    tx_busy_ = false;
                    tx_result_ = TxResult::Failed;
                    return;
                }
                tx_offset_ = 0u;
                tx_seq_ = tx_start_seq_;
                send_next_chunk(now_ms);
            }
            return;
        }

        // Inter-frame pacing (T3) during multi-frame burst
        if (tx_busy_ && !tx_wait_ack_ && tx_offset_ < tx_len_) {
            if (now_ms - last_tx_ms_ >= 10u) {
                send_next_chunk(now_ms);
            }
            return;
        }

        // ACK timeout retry
        if (tx_busy_ && tx_wait_ack_) {
            if (now_ms - tx_timer_ms_ >= cfg_.ack_timeout_ms) {
                if (++tx_retries_ > cfg_.max_retries) {
                    tx_busy_ = false;
                    tx_wait_ack_ = false;
                    tx_result_ = TxResult::Failed;
                    return;
                }
                tx_offset_ = 0u;
                tx_seq_ = tx_start_seq_;
                tx_wait_ack_ = false;
                send_next_chunk(now_ms);
            }
            return;
        }

        // Optional proactive keep-alive ping when idle
        if (cfg_.tx_ping_interval_ms > 0u && !tx_busy_ &&
            (now_ms - last_ping_tx_ms_ >= cfg_.tx_ping_interval_ms) &&
            (now_ms - last_tx_ms_ >= cfg_.tx_ping_interval_ms)) {
            CanFrame f{};
            f.id = cfg_.tx_id;
            f.dlc = 1u;
            f.data[0] = 0xA3u;
            emit(f);
            last_tx_ms_ = now_ms;
            last_ping_tx_ms_ = now_ms;
        }
    }

    State state() const { return state_; }
    bool is_connected() const { return state_ == State::Connected; }
    bool is_tx_busy() const { return tx_busy_; }
    uint32_t ping_count() const { return ping_count_; }

    TxResult poll_tx_result() {
        TxResult r = tx_result_;
        if (r == TxResult::Complete || r == TxResult::Failed) {
            tx_result_ = TxResult::Idle;
        }
        return r;
    }

    bool poll_remote_disconnect() {
        bool v = remote_disconnected_;
        remote_disconnected_ = false;
        return v;
    }

    bool has_rx_packet() const { return rx_ready_; }
    uint8_t last_rx_first_seq() const { return rx_first_seq_; }

    uint16_t read_rx_packet(uint8_t* out, uint16_t max_len) {
        if (!rx_ready_) {
            return 0u;
        }
        const uint16_t n = std::min(rx_len_, max_len);
        if (n > 0u && out != nullptr) {
            std::memcpy(out, rx_buf_.data(), n);
        }
        rx_len_ = 0u;
        rx_ready_ = false;
        return n;
    }

private:
    void reset_internal() {
        tx_busy_ = false;
        tx_wait_ack_ = false;
        tx_busy_wait_ = false;
        tx_len_ = 0u;
        tx_offset_ = 0u;
        tx_seq_ = 0u;
        tx_start_seq_ = 0u;
        tx_retries_ = 0u;
        tx_result_ = TxResult::Idle;
        rx_len_ = 0u;
        rx_expected_seq_ = 0u;
        rx_first_seq_ = 0u;
        rx_in_progress_ = false;
        rx_ready_ = false;
        remote_bs_ = cfg_.block_size;
        frames_in_block_ = 0u;
        ping_count_ = 0u;
    }

    void emit(const CanFrame& f) {
        if (tx_cb_) {
            tx_cb_(f);
        }
    }

    void send_open_req(uint32_t now_ms) {
        CanFrame f{};
        f.id = cfg_.tx_id;
        f.dlc = 6u;
        f.data[0] = 0xA0u;
        f.data[1] = cfg_.block_size;
        f.data[2] = cfg_.t1_enc;
        f.data[3] = 0xFFu;
        f.data[4] = cfg_.t3_enc;
        f.data[5] = 0xFFu;
        emit(f);
        last_tx_ms_ = now_ms;
    }

    void send_pong(uint32_t now_ms) {
        CanFrame f{};
        f.id = cfg_.tx_id;
        f.dlc = 6u;
        f.data[0] = 0xA1u;
        f.data[1] = cfg_.block_size;
        f.data[2] = cfg_.t1_enc;
        f.data[3] = 0xFFu;
        f.data[4] = cfg_.t3_enc;
        f.data[5] = 0xFFu;
        emit(f);
        last_tx_ms_ = now_ms;
    }

    void send_ack(uint8_t next_seq, uint32_t now_ms) {
        CanFrame f{};
        f.id = cfg_.tx_id;
        f.dlc = 1u;
        f.data[0] = static_cast<uint8_t>(0xB0u | (next_seq & 0x0Fu));
        emit(f);
        last_tx_ms_ = now_ms;
    }

    void send_next_chunk(uint32_t now_ms) {
        const uint16_t rem = static_cast<uint16_t>(tx_len_ - tx_offset_);
        const uint8_t chunk = static_cast<uint8_t>(std::min<uint16_t>(rem, 7u));
        const bool is_last = (tx_offset_ + chunk >= tx_len_);
        const bool block_end = (++frames_in_block_ >= remote_bs_);

        CanFrame f{};
        f.id = cfg_.tx_id;
        f.dlc = static_cast<uint8_t>(1u + chunk);
        // 0x1X = DATA END (expects ACK); 0x2X = DATA BODY (no immediate ACK)
        const uint8_t ptype = (is_last || block_end) ? 0x10u : 0x20u;
        f.data[0] = static_cast<uint8_t>(ptype | (tx_seq_ & 0x0Fu));
        std::memcpy(f.data.data() + 1u, tx_buf_.data() + tx_offset_, chunk);
        emit(f);

        tx_offset_ = static_cast<uint16_t>(tx_offset_ + chunk);
        tx_seq_ = static_cast<uint8_t>((tx_seq_ + 1u) & 0x0Fu);
        last_tx_ms_ = now_ms;

        if (is_last || block_end) {
            tx_wait_ack_ = true;
            tx_timer_ms_ = now_ms;
            frames_in_block_ = 0u;
        }
    }

    Config cfg_{};
    CanTxCallback tx_cb_{};
    State state_ = State::Closed;

    std::array<uint8_t, 128> tx_buf_{};
    uint16_t tx_len_ = 0u;
    uint16_t tx_offset_ = 0u;
    uint8_t  tx_seq_ = 0u;
    uint8_t  tx_start_seq_ = 0u;
    uint8_t  tx_retries_ = 0u;
    uint8_t  remote_bs_ = 0x0Fu;
    uint8_t  frames_in_block_ = 0u;
    bool     tx_busy_ = false;
    bool     tx_wait_ack_ = false;
    bool     tx_busy_wait_ = false;
    TxResult tx_result_ = TxResult::Idle;

    std::array<uint8_t, 128> rx_buf_{};
    uint16_t rx_len_ = 0u;
    uint8_t  rx_expected_seq_ = 0u;
    uint8_t  rx_first_seq_ = 0u;
    bool     rx_in_progress_ = false;
    bool     rx_ready_ = false;
    bool     remote_disconnected_ = false;

    uint32_t last_rx_ms_ = 0u;
    uint32_t last_tx_ms_ = 0u;
    uint32_t last_ping_tx_ms_ = 0u;
    uint32_t tx_timer_ms_ = 0u;
    uint32_t ping_count_ = 0u;
};

// ============================================================================
// DDP 1.0 Protocol Constants, Encoders, Parsers, and State Machine
// ============================================================================
namespace ddp1 {

// Verified MOST FBlock identifiers (MMI3GApplication 0x087b9960..0x087bbd5e)
constexpr uint8_t kFBlockId  = 0x90u;
constexpr uint8_t kInstId    = 0x01u;
constexpr uint8_t kMaxTextLen = 94u;   // 0x5E verified in 0x087bac8e

// All 14 DDP 1.0 MOST Function IDs (lower byte = CAN DDP 1.0 opcode!)
enum class FuncId : uint16_t {
    Power           = 0x0300u, // CAN TX 0x00 / RX 0x01
    Version         = 0x0302u, // CAN TX 0x02 / RX 0x03
    FrameRequest    = 0x0330u, // CAN TX 0x30 / RX 0x31
    Frame           = 0x0332u, // CAN TX 0x32 (Show) / 0x34 (Hide), RX 0x3B
    FrameStart      = 0x0336u, // CAN TX 0x36 (Claim / Focus Pointer)
    Legacy90        = 0x0390u, // Registered in FBlock, unused by MMI3GApplication
    Legacy94        = 0x0394u, // Registered in FBlock, unused by MMI3GApplication
    RemoveDistBar   = 0x03DAu, // CAN TX 0xDE 00 (Hide distance bar)
    DrawRgi         = 0x03DCu, // CAN TX 0xDC (Navigation maneuver arrow)
    DrawDistBar     = 0x03DEu, // CAN TX 0xDE 01 <val> (Show distance bar)
    DrawText        = 0x03E0u, // CAN TX 0xE0 (Write text line)
    SetStyle        = 0x03E2u, // CAN TX 0xE2 (Source / color scheme)
    DrawCursor      = 0x03E4u, // CAN TX 0xE4 (List cursor + scroll arrows)
    TxBufferStatus  = 0x0405u, // MOST local flow-control query (not on CAN)
};

// CAN DDP 1.0 Opcodes (Gateway-translated from MOST FuncIDs above)
namespace CanOpcode {
    constexpr uint8_t PowerReq       = 0x00u;
    constexpr uint8_t PowerResp      = 0x01u;
    constexpr uint8_t VersionReq     = 0x02u;
    constexpr uint8_t VersionResp    = 0x03u;
    constexpr uint8_t FatalError     = 0x09u;
    constexpr uint8_t FrameReq       = 0x30u;
    constexpr uint8_t FrameReqResp   = 0x31u;
    constexpr uint8_t FrameShow      = 0x32u; // Release / Render VRAM to LCD
    constexpr uint8_t FrameHide      = 0x34u; // Stop displaying / Return to BC
    constexpr uint8_t FrameStart     = 0x36u; // Claim / Focus Pointer
    constexpr uint8_t FrameConfirm   = 0x3Bu; // Cluster status confirmation
    constexpr uint8_t DrawRgi        = 0xDCu;
    constexpr uint8_t DrawDistBar    = 0xDEu;
    constexpr uint8_t DrawText       = 0xE0u;
    constexpr uint8_t SetStyle       = 0xE2u;
    constexpr uint8_t DrawCursor     = 0xE4u;
} // namespace CanOpcode

// Power states verified in DDP1_processStatusPower (0x083eb688)
enum class PowerMode : uint8_t {
    NotifAck = 0x00u,
    On       = 0x01u,
    Off      = 0x02u,
};

// Sender/Device address byte in Power/Version requests
// - On MOST FBlock 0x90: MMI3GApplication sends 0x3F (0x083e2ae8)
// - On CAN 0x490 (A8 4E): observed 0x4D (Power) / 0x48 (Version)
constexpr uint8_t kMostDeviceAddr    = 0x3Fu;
constexpr uint8_t kCanPowerAddr      = 0x4Du;
constexpr uint8_t kCanVersionAddr    = 0x48u;

// Verified Frame IDs (0x083e301c, 0x083e6200, 0x083e8b24)
enum class FrameId : uint8_t {
    None      = 0x00u,
    StateLine = 0x01u, // Top status line (STL)
    List      = 0x02u, // Middle list / media / phone area (LIST)
    Rgi       = 0x03u, // Navigation arrow / RGI screen (RGI)
};

// MOST FuncID 0x0332 command byte (verified in 0x083e960c, 0x083e9dbc, 0x083eaaae)
enum class FrameCmd : uint8_t {
    Show = 0x00u, // CAN 0x32
    Hide = 0x01u, // CAN 0x34
    New  = 0x03u, // Cluster requests full redraw (sendFrameDataNew)
};

// Verified Style / Display Source IDs (0x083e2e68 & 0x08910678..0x08910754)
enum class Style : uint8_t {
    Undefined   = 0x00u,
    Telephone   = 0x01u, // Green
    Radio       = 0x02u, // Red
    AddressBook = 0x03u,
    Car         = 0x04u,
    Navi        = 0x05u, // Dropped by MMI3GApplication
    Media       = 0x06u, // Red
};

// Verified Text Line IDs for DrawText 0x03E0 / CAN 0xE0
// (0x083e65ec, 0x083e6ed0, 0x083e7370, 0x083e7848..0x083e7bd0, 0x083e7f40..0x083e8750)
enum class LineId : uint8_t {
    // Frame 0x01 (StateLine / Top Line)
    TopComplete       = 0x01u,
    TopLeft           = 0x02u,
    TopMiddle         = 0x03u,
    TopRight          = 0x04u, // Also Phone signal strength (0x083e65ec)
    // Frame 0x02 (List / Middle Area)
    MiddleHeader      = 0x05u, // Title line
    MiddleBody1       = 0x06u,
    MiddleBody2       = 0x07u,
    MiddleBody3       = 0x08u,
    MiddleBody4       = 0x09u,
    // Frame 0x03 (RGI / Navigation Screen)
    NavStreetName     = 0x0Au, // Headline (0x083e8750)
    NavDistToManeuver = 0x0Bu, // Top left (0x083e84ae)
    NavDistToDest     = 0x0Cu, // Bottom left
    NavEta            = 0x0Du, // Bottom right
};

// Verified Cursor scroll arrow bitmask (getCursorByte @ 0x083e2f6c)
namespace CursorArrows {
    constexpr uint8_t None     = 0x00u;
    constexpr uint8_t Up       = 0x01u;
    constexpr uint8_t Down     = 0x02u;
    constexpr uint8_t UpAndDown= 0x03u;
} // namespace CursorArrows

// CAN 0x3B Confirmation Status Codes (observed on A8 4E + mapped in 0x083e3414/3434)
enum class CanFrameStatus : uint8_t {
    EvictedToBc      = 0x00u, // Back to Trip Computer
    ShowingAfterBusy = 0x01u, // Cluster free again, showing VRAM content
    Busy             = 0x02u, // Cluster showing vehicle warning
    Showing          = 0x03u, // Showing (Success)
    Stopped          = 0x04u, // Stopped showing (Success after 0x34)
    FatalError       = 0xE0u, // Protocol state-machine violation
};

// Known RGI Arrow Groups (Opcode 0xDC)
namespace RgiGroup {
    constexpr uint8_t StandardTurn = 0x0Au; // 0x00=Straight, 0x10=20deg L, 0x80=U-turn L
    constexpr uint8_t Highway      = 0x0Bu; // 0xFF=Long straight
    constexpr uint8_t HighwayExit  = 0x0Cu; // 0xC0=Exit R, 0x40=Exit L
    constexpr uint8_t ComplexJunc  = 0x0Du; // Complex junctions
    constexpr uint8_t LaneMerge    = 0x0Fu; // 0x00=Merge R
} // namespace RgiGroup

// Audi PUA Special Symbols (3-byte UTF-8 encoded U+E0XX -> EE 80 XX)
namespace Symbol {
    // Pass `bars` in 0..5 -> returns 3-byte UTF-8 sequence {0xEE, 0x80, 0x80 + bars}
    inline std::array<uint8_t, 3> signal_bars(uint8_t bars) {
        return {0xEEu, 0x80u, static_cast<uint8_t>(0x80u + std::min<uint8_t>(bars, 5u))};
    }
    constexpr std::array<uint8_t, 3> PhonePickup    = {0xEEu, 0x80u, 0x88u};
    constexpr std::array<uint8_t, 3> Ellipsis       = {0xEEu, 0x80u, 0x89u};
    constexpr std::array<uint8_t, 3> Antenna        = {0xEEu, 0x80u, 0x9Au};
    constexpr std::array<uint8_t, 3> SpeakerMute    = {0xEEu, 0x80u, 0x9Bu};
    constexpr std::array<uint8_t, 3> ArrowRight     = {0xEEu, 0x80u, 0x9Cu};
    constexpr std::array<uint8_t, 3> AmBadge        = {0xEEu, 0x80u, 0x9Du};
    constexpr std::array<uint8_t, 3> PmBadge        = {0xEEu, 0x80u, 0x9Eu};
    constexpr std::array<uint8_t, 3> Speaker        = {0xEEu, 0x80u, 0x9Fu};
    constexpr std::array<uint8_t, 3> Play           = {0xEEu, 0x80u, 0xA0u};
    constexpr std::array<uint8_t, 3> TpBadge        = {0xEEu, 0x80u, 0xA1u};
    constexpr std::array<uint8_t, 3> TmcBadge       = {0xEEu, 0x80u, 0xA2u};
    constexpr std::array<uint8_t, 3> Factory        = {0xEEu, 0x80u, 0xA4u};
    constexpr std::array<uint8_t, 3> Home           = {0xEEu, 0x80u, 0xA5u};
    constexpr std::array<uint8_t, 3> Phone          = {0xEEu, 0x80u, 0xA6u};
    constexpr std::array<uint8_t, 3> Mobile         = {0xEEu, 0x80u, 0xA7u};
    constexpr std::array<uint8_t, 3> Car            = {0xEEu, 0x80u, 0xAAu};
    constexpr std::array<uint8_t, 3> SimCard        = {0xEEu, 0x80u, 0xACu};
    constexpr std::array<uint8_t, 3> TriangleDown   = {0xEEu, 0x80u, 0xADu};
    constexpr std::array<uint8_t, 3> TriangleRight  = {0xEEu, 0x80u, 0xAEu};
    constexpr std::array<uint8_t, 3> Folder         = {0xEEu, 0x80u, 0xAFu};
    constexpr std::array<uint8_t, 3> WideSpace      = {0xEEu, 0x80u, 0xBEu};
} // namespace Symbol

// Decoded DDP 1.0 Version Fingerprint (0x0302 RX / CAN 0x03, 0x083eb2be)
struct VersionInfo {
    uint8_t manufacturer    = 0u;
    uint8_t sw_year         = 0u;
    uint8_t sw_week         = 0u;
    char    project_desc[5] = {}; // 4-char ASCII (e.g. "E09\0")
    uint8_t country_variant = 0u;
    uint8_t language        = 0u;
    uint8_t ddp_major       = 0u;
    uint8_t ddp_minor       = 0u;
    uint8_t frame_version   = 0u;
    uint8_t bitmap_version  = 0u;
    uint8_t color_depth     = 0u;
};

// ============================================================================
// Packet Encoders (CAN DDP 1.0 Wire Format: <opcode> <len> <payload...>)
// ============================================================================
struct Packet {
    std::array<uint8_t, 128> bytes{};
    uint16_t len = 0u;
};

namespace can_codec {

inline Packet encode_power(PowerMode mode, uint8_t addr = kCanPowerAddr) {
    Packet p{};
    p.bytes[0] = CanOpcode::PowerReq;
    p.bytes[1] = 0x02u;
    p.bytes[2] = addr;
    p.bytes[3] = static_cast<uint8_t>(mode);
    p.len = 4u;
    return p;
}

inline Packet encode_version_req(uint8_t addr = kCanVersionAddr) {
    Packet p{};
    p.bytes[0] = CanOpcode::VersionReq;
    p.bytes[1] = 0x01u;
    p.bytes[2] = addr;
    p.len = 3u;
    return p;
}

inline Packet encode_frame_request(FrameId frame) {
    Packet p{};
    p.bytes[0] = CanOpcode::FrameReq;
    p.bytes[1] = 0x01u;
    p.bytes[2] = static_cast<uint8_t>(frame);
    p.len = 3u;
    return p;
}

inline Packet encode_frame_start(FrameId frame) {
    Packet p{};
    p.bytes[0] = CanOpcode::FrameStart;
    p.bytes[1] = 0x01u;
    p.bytes[2] = static_cast<uint8_t>(frame);
    p.len = 3u;
    return p;
}

inline Packet encode_frame_show(FrameId frame) {
    Packet p{};
    p.bytes[0] = CanOpcode::FrameShow;
    p.bytes[1] = 0x01u;
    p.bytes[2] = static_cast<uint8_t>(frame);
    p.len = 3u;
    return p;
}

inline Packet encode_frame_hide(FrameId frame) {
    Packet p{};
    p.bytes[0] = CanOpcode::FrameHide;
    p.bytes[1] = 0x01u;
    p.bytes[2] = static_cast<uint8_t>(frame);
    p.len = 3u;
    return p;
}

inline Packet encode_set_style(Style style) {
    Packet p{};
    p.bytes[0] = CanOpcode::SetStyle;
    p.bytes[1] = 0x01u;
    p.bytes[2] = static_cast<uint8_t>(style);
    p.len = 3u;
    return p;
}

// E4 02 <line_pos: 0..4> <arrows: bit0=UP, bit1=DOWN>
inline Packet encode_draw_cursor(uint8_t line_pos, uint8_t arrows) {
    Packet p{};
    p.bytes[0] = CanOpcode::DrawCursor;
    p.bytes[1] = 0x02u;
    p.bytes[2] = (line_pos <= 4u) ? line_pos : 0u;
    p.bytes[3] = static_cast<uint8_t>(arrows & 0x03u);
    p.len = 4u;
    return p;
}

// E0 <2 + text_len> <line_id> <invert: 0|1> <text bytes...>
inline Packet encode_draw_text(LineId line, const uint8_t* text, uint8_t text_len, bool invert = false) {
    const uint8_t n = std::min<uint8_t>(text_len, kMaxTextLen);
    Packet p{};
    p.bytes[0] = CanOpcode::DrawText;
    p.bytes[1] = static_cast<uint8_t>(2u + n);
    p.bytes[2] = static_cast<uint8_t>(line);
    p.bytes[3] = invert ? 0x01u : 0x00u;
    if (n > 0u && text != nullptr) {
        std::memcpy(p.bytes.data() + 4u, text, n);
    }
    p.len = static_cast<uint16_t>(4u + n);
    return p;
}

inline Packet encode_draw_text_cstr(LineId line, const char* cstr, bool invert = false) {
    const size_t raw_len = (cstr != nullptr) ? std::strlen(cstr) : 0u;
    const uint8_t n = static_cast<uint8_t>(std::min<size_t>(raw_len, kMaxTextLen));
    return encode_draw_text(line, reinterpret_cast<const uint8_t*>(cstr), n, invert);
}

// DC <1 + data_len> <group> <data...>
inline Packet encode_draw_rgi(uint8_t group, const uint8_t* data, uint8_t data_len) {
    const uint8_t n = std::min<uint8_t>(data_len, 24u);
    Packet p{};
    p.bytes[0] = CanOpcode::DrawRgi;
    p.bytes[1] = static_cast<uint8_t>(1u + n);
    p.bytes[2] = group;
    if (n > 0u && data != nullptr) {
        std::memcpy(p.bytes.data() + 3u, data, n);
    }
    p.len = static_cast<uint16_t>(3u + n);
    return p;
}

// DE 01 <fill: 0x00..0xF9>  OR  DE 00 (hide)
inline Packet encode_distance_bar(bool show, uint8_t fill = 0u) {
    Packet p{};
    p.bytes[0] = CanOpcode::DrawDistBar;
    if (show) {
        p.bytes[1] = 0x01u;
        p.bytes[2] = fill;
        p.len = 3u;
    } else {
        p.bytes[1] = 0x00u;
        p.len = 2u;
    }
    return p;
}

} // namespace can_codec

// ============================================================================
// MOST FBlock 0x90 Inst 0x01 Encoders (Exact MMI3GApplication Wire Payloads)
// ============================================================================
namespace most_codec {

inline MostMessage make_msg(FuncId fn, MostOpType op) {
    MostMessage m{};
    m.fblock_id = kFBlockId;
    m.inst_id = kInstId;
    m.func_id = static_cast<uint16_t>(fn);
    m.op_type = op;
    return m;
}

// 0x0300 Set/SetGet: (addr=0x3F, mode: 1=On, 2=Off) — verified at 0x083e2ade
inline MostMessage encode_power(PowerMode mode, uint8_t addr = kMostDeviceAddr) {
    MostMessage m = make_msg(FuncId::Power, MostOpType::SetGet);
    m.data[0] = addr;
    m.data[1] = static_cast<uint8_t>(mode);
    m.len = 2u;
    return m;
}

// 0x0302 Get: no payload — verified at 0x083e29ba
inline MostMessage encode_version_get() {
    return make_msg(FuncId::Version, MostOpType::Get);
}

// 0x0330 StartResult: (frameId) — verified at 0x083e62ba
inline MostMessage encode_frame_request(FrameId frame) {
    MostMessage m = make_msg(FuncId::FrameRequest, MostOpType::SetGet);
    m.data[0] = static_cast<uint8_t>(frame);
    m.len = 1u;
    return m;
}

// 0x0332 Set: (frameId, cmd: 0=Show, 1=Hide, 3=New) — verified at 0x083e95fa/9da0
inline MostMessage encode_frame_cmd(FrameId frame, FrameCmd cmd) {
    MostMessage m = make_msg(FuncId::Frame, MostOpType::Set);
    m.data[0] = static_cast<uint8_t>(frame);
    m.data[1] = static_cast<uint8_t>(cmd);
    m.len = 2u;
    return m;
}

// 0x0336 Set: (frameId) — verified at 0x083e30d4
inline MostMessage encode_frame_start(FrameId frame) {
    MostMessage m = make_msg(FuncId::FrameStart, MostOpType::Set);
    m.data[0] = static_cast<uint8_t>(frame);
    m.len = 1u;
    return m;
}

// 0x03E2 Set: (style: 1..6) — verified at 0x083e9312
inline MostMessage encode_set_style(Style style) {
    MostMessage m = make_msg(FuncId::SetStyle, MostOpType::Set);
    m.data[0] = static_cast<uint8_t>(style);
    m.len = 1u;
    return m;
}

// 0x03E4 Set: (linePos: 0..4, arrows: bit0=UP, bit1=DOWN) — verified at 0x083e693a
inline MostMessage encode_draw_cursor(uint8_t line_pos, uint8_t arrows) {
    MostMessage m = make_msg(FuncId::DrawCursor, MostOpType::Set);
    m.data[0] = (line_pos <= 4u) ? line_pos : 0u;
    m.data[1] = static_cast<uint8_t>(arrows & 0x03u);
    m.len = 2u;
    return m;
}

// 0x03E0 Set: (len, lineId, invert, stringBytes...) — verified at 0x087bac28 & 0x083e8734
inline MostMessage encode_draw_text(LineId line, const uint8_t* text, uint8_t text_len, bool invert = false) {
    const uint8_t n = std::min<uint8_t>(text_len, kMaxTextLen);
    MostMessage m = make_msg(FuncId::DrawText, MostOpType::Set);
    m.data[0] = n;
    m.data[1] = static_cast<uint8_t>(line);
    m.data[2] = invert ? 0x01u : 0x00u;
    if (n > 0u && text != nullptr) {
        std::memcpy(m.data.data() + 3u, text, n);
    }
    m.len = static_cast<uint16_t>(3u + n);
    return m;
}

// 0x03DC Set: (group, rawStream...) — verified at 0x083e8e76..0x083e8f64
inline MostMessage encode_draw_rgi(uint8_t group, const uint8_t* data, uint8_t data_len) {
    const uint8_t n = std::min<uint8_t>(data_len, 24u);
    MostMessage m = make_msg(FuncId::DrawRgi, MostOpType::Set);
    m.data[0] = group;
    if (n > 0u && data != nullptr) {
        std::memcpy(m.data.data() + 1u, data, n);
    }
    m.len = static_cast<uint16_t>(1u + n);
    return m;
}

// 0x03DE Set (fill) vs 0x03DA Set (remove) — verified at 0x083e89c2..0x083e8a64
inline MostMessage encode_distance_bar(bool show, uint8_t fill = 0u) {
    if (!show) {
        return make_msg(FuncId::RemoveDistBar, MostOpType::Set);
    }
    MostMessage m = make_msg(FuncId::DrawDistBar, MostOpType::Set);
    m.data[0] = fill;
    m.len = 1u;
    return m;
}

// 0x0405 Get: (txBufferIndex: 1..255) — verified at 0x083e2892
inline MostMessage encode_tx_buffer_get(uint8_t idx) {
    MostMessage m = make_msg(FuncId::TxBufferStatus, MostOpType::Get);
    m.data[0] = (idx == 0u) ? 1u : idx;
    m.len = 1u;
    return m;
}

} // namespace most_codec

// ============================================================================
// DDP 1.0 Handshake & Presentation Controller (Reconstructs CDataDisplayDDP1FSM)
// ============================================================================
class Ddp1Client {
public:
    // Exact state sequence reconstructed from CDataDisplayDDP1FSM (0x08913b88..0x08913cd0)
    enum class State : uint8_t {
        Off = 0,
        TpConnecting,       // CAN mode: A0->A1 open + ping-pong stabilization
        MostNotifying,      // MOST mode: subscribe 0x0300, 0x0302, 0x0330, 0x0332
        InitTxBuffer,       // MOST mode: query 0x0405
        InitPowerOff1,      // Send Power OFF (matches A8 4E step 1)
        InitPowerOff2,      // Optional 2nd Power OFF (matches A8 4E step 2)
        InitPowerOn,        // Send Power ON  (matches A8 4E step 3)
        InitVersion,        // Get Version    (matches A8 4E step 4)
        InitStlFrame,       // FrameRequest(1 = STL)
        InitListFrame,      // FrameRequest(2 = LIST)
        InitRgiFrame,       // FrameRequest(3 = RGI)
        Operating,          // Channel open & all 3 zones subscribed
        InitFailed,         // Too many retries / watchdog expired
    };

    struct Config {
        TransportMode mode = TransportMode::CanTp20;
        Tp20Channel::Config tp_cfg{};
        uint32_t tp_stabilize_ms = 1000u; // Wait ~1s ping-pong after A1 before 0x00
        uint32_t retry_delay_ms  = 500u;  // Power retry delay
        uint32_t watchdog_ms     = 10000u;// Init watchdog timeout
        uint8_t  max_power_retries = 5u;  // Verified: cmp/hi #5 in 0x083eb7c2
        bool     send_double_power_off = true; // Matches A8 4E trace (2x 00 02 4D 02)
    };

    using CanTxCallback  = std::function<void(const CanFrame&)>;
    using MostTxCallback = std::function<void(const MostMessage&)>;
    using EventCallback  = std::function<void(FrameId, CanFrameStatus)>;
    using RedrawCallback = std::function<void(FrameId)>;

    explicit Ddp1Client(CanTxCallback can_tx)
        : Ddp1Client(std::move(can_tx), Config{}) {}

    Ddp1Client(CanTxCallback can_tx, Config cfg)
        : cfg_(cfg), tp_(std::move(can_tx), cfg.tp_cfg) {}

    Ddp1Client(MostTxCallback most_tx, Config cfg)
        : cfg_(cfg), tp_(nullptr, cfg.tp_cfg), most_tx_(std::move(most_tx)) {
        cfg_.mode = TransportMode::MostFBlock;
    }

    void set_frame_status_callback(EventCallback cb) { on_frame_status_ = std::move(cb); }
    void set_redraw_request_callback(RedrawCallback cb) { on_redraw_req_ = std::move(cb); }

    void start(uint32_t now_ms) {
        reset_session();
        state_enter_ms_ = now_ms;
        init_start_ms_ = now_ms;
        if (cfg_.mode == TransportMode::CanTp20) {
            state_ = State::TpConnecting;
            tp_.open(now_ms);
        } else {
            state_ = State::MostNotifying;
            // Subscribe notifications on the exact 4 DDP 1.0 properties
            emit_most(most_codec::make_msg(FuncId::Power, MostOpType::SetNotification));
            emit_most(most_codec::make_msg(FuncId::Version, MostOpType::SetNotification));
            emit_most(most_codec::make_msg(FuncId::FrameRequest, MostOpType::SetNotification));
            emit_most(most_codec::make_msg(FuncId::Frame, MostOpType::SetNotification));
        }
    }

    void stop() {
        if (cfg_.mode == TransportMode::CanTp20) {
            tp_.disconnect(true);
        }
        reset_session();
        state_ = State::Off;
    }

    // Feed incoming CAN frames (when mode == CanTp20)
    void on_can_rx(const CanFrame& f, uint32_t now_ms) {
        if (cfg_.mode != TransportMode::CanTp20) {
            return;
        }
        tp_.on_can_rx(f, now_ms);
        if (tp_.poll_remote_disconnect()) {
            reset_session();
            state_ = State::Off;
            return;
        }
        if (tp_.has_rx_packet()) {
            uint8_t buf[128]{};
            const uint16_t n = tp_.read_rx_packet(buf, sizeof(buf));
            if (n > 0u) {
                handle_can_ddp_rx(buf, n, now_ms);
            }
        }
    }

    // Feed incoming MOST messages (when mode == MostFBlock)
    void on_most_rx(const MostMessage& m, uint32_t now_ms) {
        if (cfg_.mode != TransportMode::MostFBlock ||
            m.fblock_id != kFBlockId || m.inst_id != kInstId) {
            return;
        }
        handle_most_ddp_rx(m, now_ms);
    }

    // Cyclic tick (call every 5-10 ms on ESP32)
    void tick(uint32_t now_ms) {
        if (state_ == State::Off || state_ == State::InitFailed) {
            return;
        }

        if (cfg_.mode == TransportMode::CanTp20) {
            tp_.tick(now_ms);
            if (tp_.poll_remote_disconnect()) {
                reset_session();
                state_ = State::Off;
                return;
            }
            const auto tx_res = tp_.poll_tx_result();
            if (tx_res == Tp20Channel::TxResult::Failed) {
                // Fail-fast on unrecoverable TP error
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
                    // Wait ~1s ping-pong stabilization before Param Exchange
                    if (now_ms - state_enter_ms_ >= cfg_.tp_stabilize_ms) {
                        enter_state(State::InitPowerOff1, now_ms);
                        send_power(PowerMode::Off, now_ms);
                    }
                }
                return;
            }
        }

        // Init watchdog (applies to all Init* states)
        if (is_initializing() && (now_ms - init_start_ms_ >= cfg_.watchdog_ms)) {
            enter_state(State::InitFailed, now_ms);
            return;
        }

        // Retry timers during power-off/on handshake
        if ((state_ == State::InitPowerOff1 || state_ == State::InitPowerOff2) &&
            retry_scheduled_ && (now_ms - retry_ts_ms_ >= cfg_.retry_delay_ms)) {
            retry_scheduled_ = false;
            send_power(PowerMode::Off, now_ms);
        } else if (state_ == State::InitPowerOn &&
                   retry_scheduled_ && (now_ms - retry_ts_ms_ >= cfg_.retry_delay_ms)) {
            retry_scheduled_ = false;
            send_power(PowerMode::On, now_ms);
        }

        // Flush queued CAN TX packets one at a time when TP channel is idle
        if (cfg_.mode == TransportMode::CanTp20 && !tp_.is_tx_busy() && tx_q_count_ > 0u) {
            const Packet& pkt = tx_queue_[tx_q_head_];
            if (tp_.send(pkt.bytes.data(), pkt.len, now_ms)) {
                tx_q_head_ = static_cast<uint8_t>((tx_q_head_ + 1u) % tx_queue_.size());
                --tx_q_count_;
            }
        }
    }

    // ------------------------------------------------------------------------
    // High-Level Display API (Smart Focus Pointer Tracking like 0x083e304c)
    // ------------------------------------------------------------------------

    // Claim / focus zone (36 01 <frame>) — skipped if already active!
    bool activate_frame(FrameId frame, uint32_t now_ms, bool force = false) {
        if (state_ != State::Operating) {
            return false;
        }
        if (!force && active_frame_ == frame) {
            return true; // Mirrors "[DD] activateFrame: already active" (0x083e3104)
        }
        active_frame_ = frame;
        if (cfg_.mode == TransportMode::CanTp20) {
            return enqueue_can(can_codec::encode_frame_start(frame), now_ms);
        }
        emit_most(most_codec::encode_frame_start(frame));
        return true;
    }

    // Release / Render zone VRAM to LCD (32 01 <frame>)
    bool show_frame(FrameId frame, uint32_t now_ms) {
        if (state_ != State::Operating) {
            return false;
        }
        if (cfg_.mode == TransportMode::CanTp20) {
            return enqueue_can(can_codec::encode_frame_show(frame), now_ms);
        }
        emit_most(most_codec::encode_frame_cmd(frame, FrameCmd::Show));
        return true;
    }

    // Hide zone / hand back to cluster Trip Computer (34 01 <frame>)
    bool hide_frame(FrameId frame, uint32_t now_ms) {
        if (state_ != State::Operating) {
            return false;
        }
        if (active_frame_ == frame) {
            active_frame_ = FrameId::None;
        }
        if (cfg_.mode == TransportMode::CanTp20) {
            return enqueue_can(can_codec::encode_frame_hide(frame), now_ms);
        }
        emit_most(most_codec::encode_frame_cmd(frame, FrameCmd::Hide));
        return true;
    }

    bool set_style(Style style, uint32_t now_ms) {
        if (state_ != State::Operating) {
            return false;
        }
        activate_frame(FrameId::List, now_ms);
        if (cfg_.mode == TransportMode::CanTp20) {
            return enqueue_can(can_codec::encode_set_style(style), now_ms);
        }
        emit_most(most_codec::encode_set_style(style));
        return true;
    }

    bool draw_text(FrameId frame, LineId line, const uint8_t* text, uint8_t len,
                   bool invert, uint32_t now_ms) {
        if (state_ != State::Operating) {
            return false;
        }
        if (!activate_frame(frame, now_ms)) {
            return false;
        }
        if (cfg_.mode == TransportMode::CanTp20) {
            return enqueue_can(can_codec::encode_draw_text(line, text, len, invert), now_ms);
        }
        emit_most(most_codec::encode_draw_text(line, text, len, invert));
        return true;
    }

    bool draw_text(FrameId frame, LineId line, const char* cstr,
                   bool invert, uint32_t now_ms) {
        const size_t n = (cstr != nullptr) ? std::strlen(cstr) : 0u;
        return draw_text(frame, line, reinterpret_cast<const uint8_t*>(cstr),
                         static_cast<uint8_t>(std::min<size_t>(n, kMaxTextLen)),
                         invert, now_ms);
    }

    bool draw_cursor(uint8_t line_pos, uint8_t arrows, uint32_t now_ms) {
        if (state_ != State::Operating) {
            return false;
        }
        if (!activate_frame(FrameId::List, now_ms)) {
            return false;
        }
        if (cfg_.mode == TransportMode::CanTp20) {
            return enqueue_can(can_codec::encode_draw_cursor(line_pos, arrows), now_ms);
        }
        emit_most(most_codec::encode_draw_cursor(line_pos, arrows));
        return true;
    }

    bool draw_rgi(uint8_t group, const uint8_t* data, uint8_t len, uint32_t now_ms) {
        if (state_ != State::Operating) {
            return false;
        }
        if (!activate_frame(FrameId::Rgi, now_ms)) {
            return false;
        }
        if (cfg_.mode == TransportMode::CanTp20) {
            return enqueue_can(can_codec::encode_draw_rgi(group, data, len), now_ms);
        }
        emit_most(most_codec::encode_draw_rgi(group, data, len));
        return true;
    }

    bool draw_distance_bar(bool show, uint8_t fill, uint32_t now_ms) {
        if (state_ != State::Operating) {
            return false;
        }
        if (!activate_frame(FrameId::Rgi, now_ms)) {
            return false;
        }
        if (cfg_.mode == TransportMode::CanTp20) {
            return enqueue_can(can_codec::encode_distance_bar(show, fill), now_ms);
        }
        emit_most(most_codec::encode_distance_bar(show, fill));
        return true;
    }

    State state() const { return state_; }
    bool is_operating() const { return state_ == State::Operating; }
    bool is_initializing() const {
        return state_ >= State::MostNotifying && state_ <= State::InitRgiFrame;
    }
    FrameId active_frame() const { return active_frame_; }
    const VersionInfo& version() const { return version_; }
    const Tp20Channel& tp_channel() const { return tp_; }

private:
    void reset_session() {
        active_frame_ = FrameId::None;
        tp_connected_noted_ = false;
        power_retries_ = 0u;
        retry_scheduled_ = false;
        tx_q_head_ = 0u;
        tx_q_tail_ = 0u;
        tx_q_count_ = 0u;
        notif_mask_ = 0u;
        tx_buf_idx_ = 0u;
        version_ = VersionInfo{};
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

    bool enqueue_can(const Packet& p, uint32_t now_ms) {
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

    void send_power(PowerMode mode, uint32_t now_ms) {
        if (cfg_.mode == TransportMode::CanTp20) {
            enqueue_can(can_codec::encode_power(mode), now_ms);
        } else {
            emit_most(most_codec::encode_power(mode));
        }
    }

    void send_version_req(uint32_t now_ms) {
        if (cfg_.mode == TransportMode::CanTp20) {
            enqueue_can(can_codec::encode_version_req(), now_ms);
        } else {
            emit_most(most_codec::encode_version_get());
        }
    }

    void send_frame_req(FrameId frame, uint32_t now_ms) {
        if (cfg_.mode == TransportMode::CanTp20) {
            enqueue_can(can_codec::encode_frame_request(frame), now_ms);
        } else {
            emit_most(most_codec::encode_frame_request(frame));
        }
    }

    // Shared power-response progression (mirrors 0x083eb688)
    void on_power_response(PowerMode new_state, uint32_t now_ms) {
        if (state_ == State::InitPowerOff1) {
            if (new_state == PowerMode::Off) {
                power_retries_ = 0u;
                if (cfg_.send_double_power_off && cfg_.mode == TransportMode::CanTp20) {
                    enter_state(State::InitPowerOff2, now_ms);
                    send_power(PowerMode::Off, now_ms);
                } else {
                    enter_state(State::InitPowerOn, now_ms);
                    send_power(PowerMode::On, now_ms);
                }
            } else {
                schedule_power_retry(now_ms);
            }
        } else if (state_ == State::InitPowerOff2) {
            if (new_state == PowerMode::Off) {
                power_retries_ = 0u;
                enter_state(State::InitPowerOn, now_ms);
                send_power(PowerMode::On, now_ms);
            } else {
                schedule_power_retry(now_ms);
            }
        } else if (state_ == State::InitPowerOn) {
            if (new_state == PowerMode::On) {
                power_retries_ = 0u;
                enter_state(State::InitVersion, now_ms);
                send_version_req(now_ms);
            } else {
                schedule_power_retry(now_ms);
            }
        }
    }

    void schedule_power_retry(uint32_t now_ms) {
        if (++power_retries_ > cfg_.max_power_retries) {
            enter_state(State::InitFailed, now_ms);
            return;
        }
        retry_scheduled_ = true;
        retry_ts_ms_ = now_ms;
    }

    void on_version_parsed(uint32_t now_ms) {
        if (state_ == State::InitVersion) {
            enter_state(State::InitStlFrame, now_ms);
            send_frame_req(FrameId::StateLine, now_ms);
        }
    }

    void on_frame_req_ack(FrameId fid, uint32_t now_ms) {
        if (state_ == State::InitStlFrame && fid == FrameId::StateLine) {
            enter_state(State::InitListFrame, now_ms);
            send_frame_req(FrameId::List, now_ms);
        } else if (state_ == State::InitListFrame && fid == FrameId::List) {
            enter_state(State::InitRgiFrame, now_ms);
            send_frame_req(FrameId::Rgi, now_ms);
        } else if (state_ == State::InitRgiFrame && fid == FrameId::Rgi) {
            enter_state(State::Operating, now_ms);
        }
    }

    // Parse CAN DDP 1.0 payload from 0x491
    void handle_can_ddp_rx(const uint8_t* buf, uint16_t len, uint32_t now_ms) {
        if (len < 2u) {
            return;
        }
        const uint8_t op = buf[0];
        const uint8_t plen = buf[1];
        const uint8_t* p = buf + 2u;
        if (len < static_cast<uint16_t>(2u + plen)) {
            return;
        }

        // 0x01: Power response (01 03 48 <old> <new>)
        if (op == CanOpcode::PowerResp && plen >= 3u) {
            on_power_response(static_cast<PowerMode>(p[2]), now_ms);
            return;
        }

        // 0x03: Version response (03 10 48 <mfr> <yr> <wk> <4B proj> <cv> <lang> <maj> <min> <frm> <bmp> <col>)
        if (op == CanOpcode::VersionResp && plen >= 15u) {
            version_.manufacturer = p[1];
            version_.sw_year = p[2];
            version_.sw_week = p[3];
            std::memcpy(version_.project_desc, p + 4u, 4u);
            version_.project_desc[4] = '\0';
            version_.country_variant = p[8];
            version_.language = p[9];
            version_.ddp_major = p[10];
            version_.ddp_minor = p[11];
            version_.frame_version = p[12];
            version_.bitmap_version = p[13];
            version_.color_depth = (plen >= 16u) ? p[14] : 0u;
            on_version_parsed(now_ms);
            return;
        }

        // 0x31: FrameRequest response (31 03 <frameId> <p1> <p2>)
        if (op == CanOpcode::FrameReqResp && plen >= 1u) {
            on_frame_req_ack(static_cast<FrameId>(p[0]), now_ms);
            return;
        }

        // 0x3B: Frame status / confirmation (3B 02 <frameId> <status>)
        if (op == CanOpcode::FrameConfirm && plen >= 2u) {
            const FrameId fid = static_cast<FrameId>(p[0]);
            const CanFrameStatus st = static_cast<CanFrameStatus>(p[1]);
            if (st == CanFrameStatus::EvictedToBc || st == CanFrameStatus::Busy) {
                if (active_frame_ == fid) {
                    active_frame_ = FrameId::None;
                }
            }
            if (on_frame_status_) {
                on_frame_status_(fid, st);
            }
            return;
        }

        // 0x09: Fatal DDP Error (e.g. 09 02 03 E0) -> send A8 & reset
        if (op == CanOpcode::FatalError) {
            active_frame_ = FrameId::None;
            if (on_frame_status_) {
                on_frame_status_(FrameId::None, CanFrameStatus::FatalError);
            }
            tp_.disconnect(true);
            reset_session();
            state_ = State::InitFailed;
            return;
        }
    }

    // Parse MOST FBlock 0x90 Inst 0x01 Status messages (mirrors 0x083ebb14)
    void handle_most_ddp_rx(const MostMessage& m, uint32_t now_ms) {
        const auto fn = static_cast<FuncId>(m.func_id);

        if (fn == FuncId::Power && m.len >= 2u) {
            if (m.data[0] == 0u && m.data[1] == 0u) {
                mark_most_notif(0x01u, now_ms);
            } else {
                on_power_response(static_cast<PowerMode>(m.data[1]), now_ms);
            }
            return;
        }

        if (fn == FuncId::Version && m.len >= 1u) {
            if (m.data[0] == 0xFFu) { // Verified: cmp/eq #0xFF in 0x083eb2f8
                mark_most_notif(0x02u, now_ms);
            } else if (m.len >= 14u) {
                version_.manufacturer = m.data[0];
                version_.sw_year = m.data[1];
                version_.sw_week = m.data[2];
                std::memcpy(version_.project_desc, m.data.data() + 3u, 4u);
                version_.project_desc[4] = '\0';
                version_.country_variant = m.data[7];
                version_.language = m.data[8];
                version_.ddp_major = m.data[9];
                version_.ddp_minor = m.data[10];
                version_.frame_version = m.data[11];
                version_.bitmap_version = m.data[12];
                version_.color_depth = m.data[13];
                on_version_parsed(now_ms);
            }
            return;
        }

        if (fn == FuncId::FrameRequest && m.len >= 1u) {
            if (m.data[0] == 0u) {
                mark_most_notif(0x04u, now_ms);
            } else {
                on_frame_req_ack(static_cast<FrameId>(m.data[0]), now_ms);
            }
            return;
        }

        if (fn == FuncId::Frame && m.len >= 2u) {
            if (m.data[0] == 0u) {
                mark_most_notif(0x08u, now_ms);
            } else {
                const FrameId fid = static_cast<FrameId>(m.data[0]);
                const uint8_t cmd = m.data[1];
                if (cmd == static_cast<uint8_t>(FrameCmd::New)) {
                    // Cluster asks MMI to re-populate frame (0x083eaaae)
                    emit_most(most_codec::encode_frame_cmd(fid, FrameCmd::New));
                    if (on_redraw_req_) {
                        on_redraw_req_(fid);
                    }
                } else if (on_frame_status_) {
                    const auto st = (cmd == 0u) ? CanFrameStatus::Showing : CanFrameStatus::Stopped;
                    on_frame_status_(fid, st);
                }
            }
            return;
        }

        if (fn == FuncId::TxBufferStatus && state_ == State::InitTxBuffer) {
            enter_state(State::InitPowerOff1, now_ms);
            send_power(PowerMode::Off, now_ms);
        }
    }

    void mark_most_notif(uint8_t bit, uint32_t now_ms) {
        notif_mask_ = static_cast<uint8_t>(notif_mask_ | bit);
        if (state_ == State::MostNotifying && notif_mask_ == 0x0Fu) {
            enter_state(State::InitTxBuffer, now_ms);
            tx_buf_idx_ = (tx_buf_idx_ == 255u) ? 1u : static_cast<uint8_t>(tx_buf_idx_ + 1u);
            emit_most(most_codec::encode_tx_buffer_get(tx_buf_idx_));
        }
    }

    Config cfg_{};
    Tp20Channel tp_;
    MostTxCallback most_tx_{};
    EventCallback on_frame_status_{};
    RedrawCallback on_redraw_req_{};

    State state_ = State::Off;
    FrameId active_frame_ = FrameId::None;
    VersionInfo version_{};

    bool tp_connected_noted_ = false;
    bool retry_scheduled_ = false;
    uint8_t power_retries_ = 0u;
    uint8_t notif_mask_ = 0u;
    uint8_t tx_buf_idx_ = 0u;

    uint32_t state_enter_ms_ = 0u;
    uint32_t init_start_ms_ = 0u;
    uint32_t retry_ts_ms_ = 0u;

    std::array<Packet, 16> tx_queue_{};
    uint8_t tx_q_head_ = 0u;
    uint8_t tx_q_tail_ = 0u;
    uint8_t tx_q_count_ = 0u;
};

} // namespace ddp1
} // namespace mmi3g
