#pragma once

#include <cstdint>

// Fixed-layout IPC between the main Veyla process and the disposable AI
// worker. Pixel data lives in a named shared-memory ring; this message carries
// only slot/frame identity and, at Ready, duplicated shared D3D12 handles.
// Every handle is explicitly owned: the worker keeps the local handle, the
// main process keeps the duplicated handle, and both close them on teardown.
namespace brp::media::aiipc {

constexpr std::uint32_t kMagic = 0x56414957u;  // VAIW
// Version 2 adds the authoritative Ready feature/proxy/NR status fields.
constexpr std::uint16_t kVersion = 2;
constexpr int kMaxSets = 3;
constexpr int kMaxGenerated = 5;
constexpr int kFgHandles = kMaxSets * (1 + kMaxGenerated);  // 18
constexpr int kSrHandles = 2;
constexpr int kMaxHandles = kFgHandles + kSrHandles;        // 20
constexpr int kInputSlots = 2;
constexpr std::uint32_t kShmMagic = 0x534D4956u;  // VIMS

enum class MsgType : std::uint16_t {
    Init = 1,
    Ready = 2,
    Frame = 3,
    InputDone = 4,
    Pair = 5,
    Consumed = 6,
    Shutdown = 7,
    Bye = 8,
    Error = 9,
};

enum class PairKind : std::int32_t {
    FrameGeneration = 0,
    SuperResolution = 1,
};

struct Message {
    std::uint32_t magic = kMagic;
    std::uint16_t version = kVersion;
    std::uint16_t type = 0;
    std::uint32_t size = sizeof(Message);
    std::uint32_t reserved = 0;
    std::uint64_t session = 0;
    std::uint64_t frame_id = 0;
    std::int32_t i0 = 0;
    std::int32_t i1 = 0;
    std::int32_t i2 = 0;
    std::int32_t i3 = 0;
    std::int32_t i4 = 0;
    std::int32_t i5 = 0;
    std::int32_t i6 = 0;
    std::int32_t i7 = 0;
    std::int32_t i8 = 0;
    std::int32_t i9 = 0;
    std::int32_t i10 = 0;
    std::int32_t i11 = 0;
    std::int32_t i12 = 0;
    std::int32_t i13 = 0;
    std::int32_t i14 = 0;
    std::int32_t i15 = 0;
    // Ready/status extension. The first 16 fields remain compatible with the
    // beta20 layout; kVersion is bumped so mismatched engine/worker pairs fail
    // the handshake instead of misreading the new fields.
    std::int32_t i16 = 0;
    std::int32_t i17 = 0;
    std::int32_t i18 = 0;
    std::int32_t i19 = 0;
    std::int32_t i20 = 0;
    std::int32_t i21 = 0;
    std::int32_t i22 = 0;
    std::int32_t i23 = 0;
    std::int32_t i24 = 0;
    std::int32_t i25 = 0;
    std::int32_t i26 = 0;
    std::int32_t i27 = 0;
    float f0 = 0.0f;
    float f1 = 0.0f;
    float f2 = 0.0f;
    float f3 = 0.0f;
    float f4 = 0.0f;
    float f5 = 0.0f;
    std::uint64_t handles[kMaxHandles] = {};
    char text[256] = {};
};

static_assert(sizeof(Message) <= 1024, "AI IPC message must stay small");

// Ready message field map. Keep in one place: the shell and the worker are
// separate executables and must agree even after the protocol version bump.
namespace ready {
constexpr int kSrWidth = 0;        // i0
constexpr int kSrHeight = 1;       // i1
constexpr int kGenerated = 2;      // i2
constexpr int kFgActive = 3;       // i3
constexpr int kWorkerReady = 4;    // i4
constexpr int kNrInitialized = 5;  // i5
constexpr int kOk = 6;             // i6
constexpr int kOutputSets = 7;     // i7
constexpr int kProxyPresent = 8;   // i8
constexpr int kProxyMapped = 9;    // i9
constexpr int kProxyReady = 10;    // i10
constexpr int kRequested = 11;     // i11
constexpr int kEffective = 12;     // i12
constexpr int kFsr = 13;           // i13
constexpr int kMax = 14;           // i14
constexpr int kNrActive = 15;      // i15
constexpr int kNrChildPid = 16;    // i16
constexpr int kNrProcessing = 17;  // i17
constexpr int kSrActive = 18;      // i18
constexpr int kDlaaActive = 19;    // i19
constexpr int kDlssgActive = 20;   // i20
constexpr int kMfgActive = 21;     // i21
constexpr int kPipelineMode = 22;  // i22 (bit 0 SR, bit 1 FG, bit 2 NR)
constexpr int kNrRuntimePresent = 23;  // i23
constexpr int kNrRuntimeValid = 24;    // i24
constexpr int kProxyError = 25;        // i25 (0/1, text carries detail)
constexpr int kNrError = 26;           // i26 (0/1, text carries detail)
constexpr int kFallback = 27;          // i27 (1 when requested > effective)
}  // namespace ready


struct ShmHeader {
    std::uint32_t magic = kShmMagic;
    std::uint32_t slots = kInputSlots;
    std::uint32_t slot_bytes = 0;
    std::uint32_t reserved = 0;
    std::uint64_t frame_id[kInputSlots] = {};
};
static_assert(sizeof(ShmHeader) == 32, "AI shared-memory header layout");

inline std::int32_t ReadyField(const Message& message, int index) {
    switch (index) {
        case 0: return message.i0;
        case 1: return message.i1;
        case 2: return message.i2;
        case 3: return message.i3;
        case 4: return message.i4;
        case 5: return message.i5;
        case 6: return message.i6;
        case 7: return message.i7;
        case 8: return message.i8;
        case 9: return message.i9;
        case 10: return message.i10;
        case 11: return message.i11;
        case 12: return message.i12;
        case 13: return message.i13;
        case 14: return message.i14;
        case 15: return message.i15;
        case 16: return message.i16;
        case 17: return message.i17;
        case 18: return message.i18;
        case 19: return message.i19;
        case 20: return message.i20;
        case 21: return message.i21;
        case 22: return message.i22;
        case 23: return message.i23;
        case 24: return message.i24;
        case 25: return message.i25;
        case 26: return message.i26;
        case 27: return message.i27;
        default: return 0;
    }
}

inline void SetReadyField(Message& message, int index, std::int32_t value) {
    switch (index) {
        case 0: message.i0 = value; break;
        case 1: message.i1 = value; break;
        case 2: message.i2 = value; break;
        case 3: message.i3 = value; break;
        case 4: message.i4 = value; break;
        case 5: message.i5 = value; break;
        case 6: message.i6 = value; break;
        case 7: message.i7 = value; break;
        case 8: message.i8 = value; break;
        case 9: message.i9 = value; break;
        case 10: message.i10 = value; break;
        case 11: message.i11 = value; break;
        case 12: message.i12 = value; break;
        case 13: message.i13 = value; break;
        case 14: message.i14 = value; break;
        case 15: message.i15 = value; break;
        case 16: message.i16 = value; break;
        case 17: message.i17 = value; break;
        case 18: message.i18 = value; break;
        case 19: message.i19 = value; break;
        case 20: message.i20 = value; break;
        case 21: message.i21 = value; break;
        case 22: message.i22 = value; break;
        case 23: message.i23 = value; break;
        case 24: message.i24 = value; break;
        case 25: message.i25 = value; break;
        case 26: message.i26 = value; break;
        case 27: message.i27 = value; break;
        default: break;
    }
}

inline Message Make(MsgType type, std::uint64_t session, std::uint64_t frame_id = 0) {
    Message message;
    message.type = static_cast<std::uint16_t>(type);
    message.session = session;
    message.frame_id = frame_id;
    return message;
}

inline bool Valid(const Message& message) {
    return message.magic == kMagic && message.version == kVersion &&
           message.size == sizeof(Message);
}

}  // namespace brp::media::aiipc
