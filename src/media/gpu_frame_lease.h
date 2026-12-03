#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <vector>

namespace brp::media {

// Slot lifetime for the GPU-only decoded-frame path.
//
// A lease is the sole authority to reuse a decoder texture slot. Consumers copy
// the shared_ptr while they still reference the pictured frame; the slot is
// reusable only when the last copy is destroyed. Acquisition is deliberately
// non-blocking: if every slot is leased, the decoder falls back to CPU pixels
// for that frame instead of stalling the decode thread or overwriting a texture.
struct GpuFrameLeaseState {
    explicit GpuFrameLeaseState(int slots) : refs(static_cast<std::size_t>(slots), 0) {}

    std::mutex mutex;
    std::vector<int> refs;
    int outstanding = 0;
    int peak_outstanding = 0;
    std::uint64_t acquisitions = 0;
    std::uint64_t releases = 0;
};

class GpuFrameLease {
public:
    GpuFrameLease(std::shared_ptr<GpuFrameLeaseState> state, int slot,
                  std::shared_ptr<void> owner)
        : state_(std::move(state)), owner_(std::move(owner)), slot_(slot) {}

    GpuFrameLease(const GpuFrameLease&) = delete;
    GpuFrameLease& operator=(const GpuFrameLease&) = delete;

    ~GpuFrameLease() {
        if (!state_) {
            return;
        }
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (slot_ >= 0 && static_cast<std::size_t>(slot_) < state_->refs.size() &&
            state_->refs[static_cast<std::size_t>(slot_)] > 0) {
            --state_->refs[static_cast<std::size_t>(slot_)];
            if (state_->outstanding > 0) {
                --state_->outstanding;
            }
            ++state_->releases;
        }
    }

    int slot() const { return slot_; }
    int owner_refs() const { return owner_ ? static_cast<int>(owner_.use_count()) : 0; }

private:
    std::shared_ptr<GpuFrameLeaseState> state_;
    // Keeps the texture ring (and its shared handles/fence) alive while a
    // queued or presented frame still points at one of its slots.
    std::shared_ptr<void> owner_;
    int slot_ = -1;
};

class GpuFrameLeasePool {
public:
    explicit GpuFrameLeasePool(int slots);

    // Returns the first free slot, or null when every slot is leased. Never
    // waits: the caller must have a safe CPU fallback.
    std::shared_ptr<GpuFrameLease> TryAcquire(std::shared_ptr<void> owner = {});

    int slot_count() const;
    int ref_count(int slot) const;
    int outstanding_total() const;
    int peak_outstanding() const;
    std::uint64_t acquisitions() const;
    std::uint64_t releases() const;

private:
    std::shared_ptr<GpuFrameLeaseState> state_;
};

inline GpuFrameLeasePool::GpuFrameLeasePool(int slots)
    : state_(std::make_shared<GpuFrameLeaseState>(slots > 0 ? slots : 1)) {}

inline std::shared_ptr<GpuFrameLease> GpuFrameLeasePool::TryAcquire(
    std::shared_ptr<void> owner) {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (std::size_t i = 0; i < state_->refs.size(); ++i) {
        if (state_->refs[i] == 0) {
            state_->refs[i] = 1;
            ++state_->outstanding;
            if (state_->outstanding > state_->peak_outstanding) {
                state_->peak_outstanding = state_->outstanding;
            }
            ++state_->acquisitions;
            return std::make_shared<GpuFrameLease>(state_, static_cast<int>(i),
                                                   std::move(owner));
        }
    }
    return {};
}

inline int GpuFrameLeasePool::slot_count() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return static_cast<int>(state_->refs.size());
}

inline int GpuFrameLeasePool::ref_count(int slot) const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (slot < 0 || static_cast<std::size_t>(slot) >= state_->refs.size()) {
        return 0;
    }
    return state_->refs[static_cast<std::size_t>(slot)];
}

inline int GpuFrameLeasePool::outstanding_total() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->outstanding;
}

inline int GpuFrameLeasePool::peak_outstanding() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->peak_outstanding;
}

inline std::uint64_t GpuFrameLeasePool::acquisitions() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->acquisitions;
}

inline std::uint64_t GpuFrameLeasePool::releases() const {
    std::lock_guard<std::mutex> lock(state_->mutex);
    return state_->releases;
}

}  // namespace brp::media
