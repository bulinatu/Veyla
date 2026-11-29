#pragma once

#include <algorithm>
#include <cstdint>

// Small, deterministic buffer policies shared by the session engine and the
// foundation tests. Keeping them pure makes the "does this adapt?" question
// testable without a PS5 or a specific network adapter.
namespace brp::session {

// Takion receive window and SO_RCVBUF. 160 ms of the requested bitrate is
// enough for a Wi-Fi jitter burst plus a scheduler delay; the 512 KB floor
// keeps low-bitrate sessions robust and the 4 MB cap stops a stalled decoder
// from accumulating seconds of buffered video.
inline std::uint32_t ReceiveWindowBytes(int bitrate_kbps) {
    const long long bytes = static_cast<long long>(bitrate_kbps) * 20;
    return static_cast<std::uint32_t>(
        std::clamp<long long>(bytes, 512LL * 1024LL, 4LL * 1024LL * 1024LL));
}

// Compressed-access-unit queue depth: ~300 ms of the stream. The decode thread
// drains this at a few milliseconds per frame, so the extra depth only matters
// during a burst; a fixed two-frame queue used to drop and request an IDR on
// every hiccup.
inline int EncodedQueueFrames(int fps, bool buffered) {
    const int rate = fps >= 50 ? 60 : 30;
    const int base = std::clamp(rate * 300 / 1000, 8, 40);
    return buffered ? std::min(48, base + base / 3) : base;
}

// "Frame buffer 0" still gets one frame of slack while NoteLoss recovery is in
// progress. It decays back to zero after the calm window.
inline int AdaptiveZeroBuffer(int target) {
    return std::clamp(target - 1, 0, 1);
}

}  // namespace brp::session
