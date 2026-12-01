#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace brp::media {

struct CpuFramePoolStats {
    std::uint64_t acquisitions = 0;
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    // Misses that the decoder turned into a normal allocation. A miss is not a
    // fallback until the frame actually acquires storage.
    std::uint64_t fallbacks = 0;
    std::uint64_t returns = 0;
    std::uint64_t drops = 0;
    std::uint64_t post_shutdown_returns = 0;
    std::size_t free_buffers = 0;
    std::size_t retained_bytes = 0;
    std::size_t peak_retained_bytes = 0;
    // Frames that currently own a CPU buffer, including allocation fallbacks.
    // This is the total live-frame lease count, not only pool hits.
    std::size_t outstanding = 0;
    std::size_t peak_outstanding = 0;
    std::size_t outstanding_bytes = 0;
    std::size_t peak_outstanding_bytes = 0;
    // Subset of outstanding frames handed to an asynchronous worker.
    std::size_t async_frames = 0;
    std::size_t peak_async_frames = 0;
};

// Bounded, per-decoder reuse pool for CPU RGBA frame vectors.
//
// The pool is deliberately not a generic allocator. A frame takes a vector out
// of the free list and owns it exclusively until the DecodedFrame is destroyed
// or moved into a consumer. If the free list is empty, the frame uses a normal
// vector allocation and can return that storage to the pool later. Nothing is
// overwritten while a frame owns the vector.
//
// The mutex is held only while moving a vector into or out of the free list,
// never while decoding, converting, copying pixels or running an AI stage.
class CpuFramePool {
public:
    static constexpr std::size_t kDefaultMaxBuffers = 12;
    static constexpr std::size_t kDefaultMaxBytes = 192u * 1024u * 1024u;

    explicit CpuFramePool(
        std::size_t max_buffers = kDefaultMaxBuffers,
        std::size_t max_bytes = kDefaultMaxBytes)
        : max_buffers_(max_buffers > 0 ? max_buffers : 1),
          max_bytes_(max_bytes > 0 ? max_bytes : 1) {}

    CpuFramePool(const CpuFramePool&) = delete;
    CpuFramePool& operator=(const CpuFramePool&) = delete;

    // Returns a vector with size >= bytes, or an empty vector when the pool has
    // no suitable free block. A miss is an allocation fallback, not an error.
    std::vector<std::uint8_t> Acquire(std::size_t bytes) {
        if (bytes == 0) {
            return {};
        }
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.acquisitions;
        if (shutdown_) {
            ++stats_.misses;
            return {};
        }
        for (auto it = free_.begin(); it != free_.end(); ++it) {
            if (it->size() >= bytes) {
                std::vector<std::uint8_t> out = std::move(*it);
                retained_bytes_ -= out.capacity();
                free_.erase(it);
                // Shrink only; capacity and uninitialized tail are retained.
                // Keeping the returned size exact makes Give()'s byte
                // accounting exact for every live frame.
                out.resize(bytes);
                ++stats_.hits;
                AddOutstandingLocked(out.size());
                stats_.free_buffers = free_.size();
                stats_.retained_bytes = retained_bytes_;
                return out;
            }
        }
        ++stats_.misses;
        return {};
    }

    // A frame that missed the free list but is about to allocate normally calls
    // this once. It keeps the application-level live-frame/byte counters exact
    // instead of reporting only pool hits.
    void NoteFallback(std::size_t bytes) {
        if (bytes == 0) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.fallbacks;
        AddOutstandingLocked(bytes);
    }

    // Marks an outstanding frame as owned by an asynchronous consumer. The
    // matching EndAsync() runs when that consumer returns the buffer.
    void BeginAsync() {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.async_frames;
        if (stats_.async_frames > stats_.peak_async_frames) {
            stats_.peak_async_frames = stats_.async_frames;
        }
    }

    void EndAsync() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stats_.async_frames > 0) {
            --stats_.async_frames;
        }
    }

    // Accepts a vector whose ownership has ended. The pool may reject it when
    // the count or byte budget is exhausted; the vector then frees normally.
    void Give(std::vector<std::uint8_t>&& buffer) {
        if (buffer.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.returns;
        if (stats_.outstanding > 0) {
            --stats_.outstanding;
        }
        const std::size_t bytes = buffer.size();
        stats_.outstanding_bytes =
            stats_.outstanding_bytes > bytes ? stats_.outstanding_bytes - bytes : 0;
        if (shutdown_) {
            ++stats_.post_shutdown_returns;
            ++stats_.drops;
            return;
        }
        if (free_.size() >= max_buffers_ ||
            retained_bytes_ + buffer.capacity() > max_bytes_) {
            ++stats_.drops;
            return;
        }
        retained_bytes_ += buffer.capacity();
        if (retained_bytes_ > stats_.peak_retained_bytes) {
            stats_.peak_retained_bytes = retained_bytes_;
        }
        free_.push_back(std::move(buffer));
        stats_.free_buffers = free_.size();
        stats_.retained_bytes = retained_bytes_;
    }

    void Shutdown() {
        std::lock_guard<std::mutex> lock(mutex_);
        shutdown_ = true;
        free_.clear();
        retained_bytes_ = 0;
        stats_.free_buffers = 0;
        stats_.retained_bytes = 0;
    }

    CpuFramePoolStats Stats() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return stats_;
    }

private:
    void AddOutstandingLocked(std::size_t bytes) {
        ++stats_.outstanding;
        stats_.outstanding_bytes += bytes;
        if (stats_.outstanding > stats_.peak_outstanding) {
            stats_.peak_outstanding = stats_.outstanding;
        }
        if (stats_.outstanding_bytes > stats_.peak_outstanding_bytes) {
            stats_.peak_outstanding_bytes = stats_.outstanding_bytes;
        }
    }

    const std::size_t max_buffers_;
    const std::size_t max_bytes_;
    mutable std::mutex mutex_;
    std::vector<std::vector<std::uint8_t>> free_;
    std::size_t retained_bytes_ = 0;
    bool shutdown_ = false;
    CpuFramePoolStats stats_{};
};

}  // namespace brp::media
