#pragma once

#include "media/decoder.h"
#include "media/nv_dlssnr.h"

#include <windows.h>

#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace brp::media {

// Bounded asynchronous owner for the standalone DLSS NR worker.
//
// The presentation thread only copies a frame into a single pending slot and
// polls for a completed result. A worker thread owns NvDlssnr and its blocking
// pipe wait. There is exactly one pending and one completed slot: a newer
// frame replaces an older one, and a result that is not consumed is discarded.
// The caller applies its own presentation deadline and simply stops polling;
// a late result can never enter a later frame because every result carries the
// source frame id.
class AsyncNeural {
public:
    struct Stats {
        std::uint64_t submitted = 0;
        std::uint64_t completed = 0;
        std::uint64_t failed = 0;
        std::uint64_t replaced_pending = 0;
        std::uint64_t discarded_result = 0;
        double last_process_ms = 0.0;
        double last_wait_ms = 0.0;
    };

    AsyncNeural() = default;
    ~AsyncNeural();

    AsyncNeural(const AsyncNeural&) = delete;
    AsyncNeural& operator=(const AsyncNeural&) = delete;

    bool Start(const std::wstring& worker_exe, const std::wstring& working_dir, int width,
               int height, const NvDlssnr::Options& options, std::string& detail);
    void Stop();

    bool ready() const;
    bool failed() const;
    std::string error() const;
    DWORD worker_pid() const;

    // Copies the frame into the bounded pending slot. Returns false when the
    // pipeline is not running or the frame is invalid. Never blocks on GPU or
    // on the worker process.
    bool Submit(const DecodedFrame& frame);

    // Moves a completed processed frame out. Non-blocking. The frame keeps the
    // source id and size; raw fallback frames are returned unchanged.
    bool TryTake(DecodedFrame& out);

    // Reuses a presentation-owned pixel vector as the next worker output
    // buffer. Ignored when a larger buffer is already held.
    void Recycle(std::vector<std::uint8_t>&& buffer);

    // Drop the pending frame and any completed result. An operation already
    // inside NvDlssnr::Process cannot be aborted; its result is discarded.
    void Discard();

    Stats stats() const;

private:
    void ThreadMain();
    static void ReturnToSpareLocked(DecodedFrame&& frame,
                                    std::vector<std::uint8_t>& spare);

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    bool run_ = false;
    bool ready_ = false;
    bool failed_ = false;
    bool stop_ = false;
    std::string error_;
    DecodedFrame pending_;
    bool have_pending_ = false;
    DecodedFrame completed_;
    bool have_completed_ = false;
    std::vector<std::uint8_t> input_spare_;
    std::vector<std::uint8_t> output_spare_;
    std::unique_ptr<NvDlssnr> nr_;
    std::thread thread_;
    Stats stats_;
};

}  // namespace brp::media
