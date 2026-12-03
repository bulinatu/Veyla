#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

// Fixed-layout IPC between the main Veyla process and the disposable AI
// worker. Pixel data lives in a named shared-memory ring; this message carries
// only slot/frame identity and, at Ready, duplicated shared D3D12 handles.
// Every handle is explicitly owned: the worker keeps the local handle, the
// main process keeps the duplicated handle, and both close them on teardown.
namespace brp::media::aiipc {

constexpr std::uint32_t kMagic = 0x56414957u;  // VAIW
// Version 3 is the wire layout. Revision 4 is a capability-negotiated
// extension carried in Message::reserved; it does not change sizeof(Message),
// so v3 engines/workers keep working and simply ignore the extension.
constexpr std::uint16_t kVersion = 3;
constexpr std::int32_t kProtocolRevision = 4;
constexpr std::uint16_t kCapabilityFrameCorrelation = 1u << 0;
constexpr std::uint16_t kCapabilityWorkerStatus = 1u << 1;
constexpr std::uint16_t kCapabilityQpcTimestamps = 1u << 2;
constexpr std::uint16_t kCapabilityGeneratedIndex = 1u << 3;
constexpr std::uint16_t kAllCapabilities =
    kCapabilityFrameCorrelation | kCapabilityWorkerStatus |
    kCapabilityQpcTimestamps | kCapabilityGeneratedIndex;
// Explicit unavailable values for the revision-4 fields. Never use zero as a
// timestamp or identifier sentinel.
constexpr std::uint64_t kUnavailableU64 = 0xFFFFFFFFFFFFFFFFull;
constexpr std::int32_t kUnavailableI32 = -1;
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
    // Revision-4 live worker status. Older engines ignore unknown message
    // types in their poll loop; newer engines update worker-authoritative
    // multiplier/fallback state from this message.
    Status = 10,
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
    // Producer fence value for a GPU-input Frame message. The two handles are
    // carries in handles[0] (shared texture) and handles[1] (shared fence).
    std::uint64_t gpu_fence_value = 0;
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
    std::int32_t i28 = 0;
    float f0 = 0.0f;
    float f1 = 0.0f;
    float f2 = 0.0f;
    float f3 = 0.0f;
    float f4 = 0.0f;
    float f5 = 0.0f;
    std::uint64_t handles[kMaxHandles] = {};
    char text[256] = {};
};

// Frozen v3 wire ABI. Do not change these values without a new wire version.
static_assert(sizeof(Message) == 600, "v3 AI IPC message ABI size");
static_assert(offsetof(Message, magic) == 0, "v3 magic offset");
static_assert(offsetof(Message, version) == 4, "v3 version offset");
static_assert(offsetof(Message, type) == 6, "v3 type offset");
static_assert(offsetof(Message, size) == 8, "v3 size offset");
static_assert(offsetof(Message, reserved) == 12, "v3 reserved offset");
static_assert(offsetof(Message, session) == 16, "v3 session offset");
static_assert(offsetof(Message, frame_id) == 24, "v3 frame_id offset");
static_assert(offsetof(Message, gpu_fence_value) == 32,
              "v3 gpu_fence offset");
static_assert(offsetof(Message, i0) == 40, "v3 i0 offset");
static_assert(offsetof(Message, i28) == 152, "v3 i28 offset");
static_assert(offsetof(Message, f0) == 156, "v3 f0 offset");
static_assert(offsetof(Message, f5) == 176, "v3 f5 offset");
static_assert(offsetof(Message, handles) == 184, "v3 handles offset");
static_assert(offsetof(Message, text) == 344, "v3 text offset");
static_assert(sizeof(Message) <= 1024, "AI IPC message must stay small");

// Protocol revision/capabilities share Message::reserved. v3 peers leave this
// field zero and are treated as legacy; the wire size and layout stay v3.
inline std::uint16_t ProtocolRevision(const Message& message) {
    return static_cast<std::uint16_t>(message.reserved & 0xFFFFu);
}
inline std::uint16_t Capabilities(const Message& message) {
    return static_cast<std::uint16_t>((message.reserved >> 16) & 0xFFFFu);
}
inline void SetProtocol(Message& message, std::uint16_t revision,
                        std::uint16_t capabilities) {
    message.reserved = (static_cast<std::uint32_t>(revision) & 0xFFFFu) |
                       (static_cast<std::uint32_t>(capabilities) << 16);
}
inline bool HasCapability(const Message& message, std::uint16_t capability) {
    return (Capabilities(message) & capability) != 0;
}
inline bool CorrelationAvailable(const Message& message) {
    return ProtocolRevision(message) == kProtocolRevision &&
           HasCapability(message, kCapabilityFrameCorrelation);
}
inline bool StatusAvailable(const Message& message) {
    return ProtocolRevision(message) == kProtocolRevision &&
           HasCapability(message, kCapabilityWorkerStatus);
}

struct ProtocolNegotiation {
    std::uint16_t revision = 0;
    std::uint16_t capabilities = 0;
    bool legacy() const { return revision == 0; }
};

// Symmetric negotiation rule:
// - only the known revision (4) and its known capability mask are accepted;
// - any peer or local revision above kProtocolRevision is unknown, so both
//   sides fall back to legacy v3 fields instead of guessing a future layout;
// - v3 peers (revision 0) also use legacy;
// - capabilities are intersected and unknown bits are dropped.
inline ProtocolNegotiation NegotiateProtocol(
    std::uint16_t peer_revision, std::uint16_t peer_capabilities,
    std::uint16_t local_revision = kProtocolRevision,
    std::uint16_t local_capabilities = kAllCapabilities) {
    ProtocolNegotiation result;
    if (peer_revision != kProtocolRevision ||
        local_revision != kProtocolRevision) {
        return result;
    }
    result.revision = kProtocolRevision;
    result.capabilities = static_cast<std::uint16_t>(
        peer_capabilities & local_capabilities & kAllCapabilities);
    return result;
}

// Process-global pair identity. It is deliberately not reset when a worker is
// restarted or a session changes; a late Pair from an old worker can never
// collide with a new pair id.
inline std::uint64_t NextPairId() {
    static std::atomic<std::uint64_t> sequence{0};
    return sequence.fetch_add(1, std::memory_order_relaxed) + 1;
}

// Defined below; declared here for the revision-4 status field helpers.
inline void SetReadyField(Message& message, int index, std::int32_t value);

// Revision-4 field overlays. The v3 message layout already has free i-fields
// and handle slots for these message types, so no wire-size change is needed.
namespace corr {
constexpr int kFramePairIdHandle = 2;
constexpr int kFrameSourceSessionHandle = 3;
constexpr int kFrameSubmitQpcHandle = 4;
constexpr int kPairIdHandle = 0;
constexpr int kPairOutputSeqHandle = 1;
constexpr int kPairSourceSessionHandle = 2;
constexpr int kPairSubmitQpcHandle = 3;
constexpr int kPairReceiveQpcHandle = 4;
constexpr int kPairResultQpcHandle = 5;
constexpr int kPairStatusSeqHandle = 6;
constexpr int kPairStatusQpcHandle = 7;
constexpr int kPairGeneratedIndex = 5;   // i5
constexpr int kPairFlags = 6;            // i6
constexpr int kPairRequested = 7;        // i7
constexpr int kPairEffective = 8;        // i8
constexpr int kPairMax = 9;              // i9
constexpr int kPairActive = 10;          // i10
constexpr int kPairFallbackFlags = 11;   // i11
constexpr int kPairPipelineMode = 12;    // i12
}  // namespace corr

enum PairFlag : std::int32_t {
    kPairCorrelationValid = 1 << 0,
    kPairStatusValid = 1 << 1,
    kPairEffectiveValid = 1 << 2,
    kPairFallbackValid = 1 << 3,
};

namespace status {
constexpr int kRequested = 0;      // i0
constexpr int kEffective = 1;      // i1
constexpr int kMax = 2;            // i2
constexpr int kActive = 3;         // i3
constexpr int kFallbackFlags = 4;  // i4
constexpr int kWorkerReady = 5;    // i5
constexpr int kPipelineMode = 6;   // i6
constexpr int kReason = 7;         // i7
constexpr int kFlags = 8;          // i8
constexpr int kStatusSeqHandle = 0;
constexpr int kStatusQpcHandle = 1;
}  // namespace status

enum StatusFlag : std::int32_t {
    kStatusEffectiveValid = 1 << 0,
    kStatusFallbackValid = 1 << 1,
    kStatusGpuInput = 1 << 2,
    kStatusWorkerReady = 1 << 3,
};

enum FallbackFlag : std::int32_t {
    kFallbackActive = 1 << 0,
    kFallbackProxy = 1 << 1,
    kFallbackNr = 1 << 2,
    kFallbackGpuInput = 1 << 3,
};

inline void SetFrameCorrelation(Message& message, std::uint64_t pair_id,
                                std::uint64_t source_session,
                                std::uint64_t qpc_submit) {
    message.handles[corr::kFramePairIdHandle] = pair_id;
    message.handles[corr::kFrameSourceSessionHandle] = source_session;
    message.handles[corr::kFrameSubmitQpcHandle] = qpc_submit;
}

inline void SetPairCorrelation(Message& message, std::uint64_t pair_id,
                               std::uint64_t output_seq,
                               std::uint64_t source_session,
                               std::uint64_t qpc_submit,
                               std::uint64_t qpc_receive,
                               std::uint64_t qpc_result) {
    message.handles[corr::kPairIdHandle] = pair_id;
    message.handles[corr::kPairOutputSeqHandle] = output_seq;
    message.handles[corr::kPairSourceSessionHandle] = source_session;
    message.handles[corr::kPairSubmitQpcHandle] = qpc_submit;
    message.handles[corr::kPairReceiveQpcHandle] = qpc_receive;
    message.handles[corr::kPairResultQpcHandle] = qpc_result;
}

inline void SetPairStatus(Message& message, int requested, int effective,
                          int max_multiplier, int active, int fallback_flags,
                          int pipeline_mode, std::int32_t flags,
                          std::uint64_t status_seq, std::uint64_t qpc_status) {
    SetReadyField(message, corr::kPairFlags, flags);
    SetReadyField(message, corr::kPairRequested, requested);
    SetReadyField(message, corr::kPairEffective, effective);
    SetReadyField(message, corr::kPairMax, max_multiplier);
    SetReadyField(message, corr::kPairActive, active);
    SetReadyField(message, corr::kPairFallbackFlags, fallback_flags);
    SetReadyField(message, corr::kPairPipelineMode, pipeline_mode);
    message.handles[corr::kPairStatusSeqHandle] = status_seq;
    message.handles[corr::kPairStatusQpcHandle] = qpc_status;
}

inline void SetStatus(Message& message, int requested, int effective,
                      int max_multiplier, int active, int fallback_flags,
                      int worker_ready, int pipeline_mode, int reason,
                      std::int32_t flags, std::uint64_t status_seq,
                      std::uint64_t qpc_status) {
    SetReadyField(message, status::kRequested, requested);
    SetReadyField(message, status::kEffective, effective);
    SetReadyField(message, status::kMax, max_multiplier);
    SetReadyField(message, status::kActive, active);
    SetReadyField(message, status::kFallbackFlags, fallback_flags);
    SetReadyField(message, status::kWorkerReady, worker_ready);
    SetReadyField(message, status::kPipelineMode, pipeline_mode);
    SetReadyField(message, status::kReason, reason);
    SetReadyField(message, status::kFlags, flags);
    message.handles[status::kStatusSeqHandle] = status_seq;
    message.handles[status::kStatusQpcHandle] = qpc_status;
}

inline bool IsKnownType(std::uint16_t type) {
    return type >= static_cast<std::uint16_t>(MsgType::Init) &&
           type <= static_cast<std::uint16_t>(MsgType::Status);
}

// Validate identifiers and output-set ranges before indexing the local handle
// table. A malformed Pair must never cause an out-of-range handle read.
inline bool ValidPair(const Message& message) {
    if (message.type != static_cast<std::uint16_t>(MsgType::Pair)) {
        return false;
    }
    if (message.i0 < 0 || message.i0 >= kMaxSets) {
        return false;
    }
    if (message.i1 < 0 || message.i1 > kMaxGenerated) {
        return false;
    }
    // i5 is the zero-based ordinal of this Pair's output set, not the
    // generated-frame count (i1). -1 is the explicit unavailable sentinel.
    if (message.i5 < kUnavailableI32) {
        return false;
    }
    if (message.i2 != static_cast<std::int32_t>(PairKind::FrameGeneration) &&
        message.i2 != static_cast<std::int32_t>(PairKind::SuperResolution)) {
        return false;
    }
    if (message.i2 == static_cast<std::int32_t>(PairKind::SuperResolution) &&
        message.i0 >= kSrHandles) {
        return false;
    }
    return true;
}

inline std::uint32_t MarkOutputSetFree(std::uint32_t free_sets, int set,
                                       int output_set_count) {
    if (set < 0 || set >= output_set_count || set >= 32) {
        return free_sets;
    }
    return free_sets | (1u << set);
}

inline bool ValidStatus(const Message& message) {
    if (message.type != static_cast<std::uint16_t>(MsgType::Status)) {
        return false;
    }
    const auto in_range = [](int value) { return value >= 0 && value <= 6; };
    return in_range(message.i0) && in_range(message.i1) &&
           in_range(message.i2) && in_range(message.i3);
}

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
constexpr int kGpuInput = 28;          // i28 (worker accepts shared GPU input)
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
        case 28: return message.i28;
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
        case 28: message.i28 = value; break;
        default: break;
    }
}

inline Message Make(MsgType type, std::uint64_t session, std::uint64_t frame_id = 0) {
    Message message;
    message.type = static_cast<std::uint16_t>(type);
    message.session = session;
    message.frame_id = frame_id;
    SetProtocol(message, static_cast<std::uint16_t>(kProtocolRevision),
                kAllCapabilities);
    return message;
}

inline bool Valid(const Message& message) {
    // Structural validation only: an older peer must be able to receive and
    // ignore a newer message type instead of treating it as a broken pipe.
    return message.magic == kMagic && message.version == kVersion &&
           message.size == sizeof(Message);
}

}  // namespace brp::media::aiipc
