#pragma once

#include <cstdint>

// Fixed-layout IPC between the main Veyla process and the disposable AI
// worker. Pixel data lives in a named shared-memory ring; this message carries
// only slot/frame identity and, at Ready, duplicated shared D3D12 handles.
// Every handle is explicitly owned: the worker keeps the local handle, the
// main process keeps the duplicated handle, and both close them on teardown.
namespace brp::media::aiipc {

constexpr std::uint32_t kMagic = 0x56414957u;  // VAIW
constexpr std::uint16_t kVersion = 1;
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

struct ShmHeader {
    std::uint32_t magic = kShmMagic;
    std::uint32_t slots = kInputSlots;
    std::uint32_t slot_bytes = 0;
    std::uint32_t reserved = 0;
    std::uint64_t frame_id[kInputSlots] = {};
};
static_assert(sizeof(ShmHeader) == 32, "AI shared-memory header layout");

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
