#include "media/nr_async.h"

#include <algorithm>
#include <chrono>
#include <cstring>

namespace brp::media {
namespace {

double NowMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

AsyncNeural::~AsyncNeural() {
    Stop();
}

bool AsyncNeural::Start(const std::wstring& worker_exe, const std::wstring& working_dir,
                        int width, int height, const NvDlssnr::Options& options,
                        std::string& detail) {
    Stop();
    nr_ = std::make_unique<NvDlssnr>();
    if (!nr_->Start(worker_exe, working_dir, width, height, options, detail)) {
        nr_.reset();
        return false;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        run_ = true;
        ready_ = true;
        failed_ = false;
        stop_ = false;
        error_.clear();
        have_pending_ = false;
        have_completed_ = false;
        stats_ = Stats{};
    }
    thread_ = std::thread([this]() { ThreadMain(); });
    return true;
}

void AsyncNeural::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!run_ && !thread_.joinable()) {
            if (nr_) {
                nr_->Stop();
                nr_.reset();
            }
            ready_ = false;
            return;
        }
        run_ = false;
        stop_ = true;
        ready_ = false;
        have_pending_ = false;
        have_completed_ = false;
    }
    cv_.notify_all();
    // A worker can be blocked in the NR pipe. Terminating it wakes the read so
    // the thread observes stop instead of waiting for the 4 s protocol timeout.
    if (nr_) {
        nr_->TerminateWorker();
    }
    if (thread_.joinable()) {
        thread_.join();
    }
    if (nr_) {
        nr_->Stop();
        nr_.reset();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    stop_ = false;
}

void AsyncNeural::ThreadMain() {
    for (;;) {
        DecodedFrame frame;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return stop_ || have_pending_; });
            if (stop_) {
                return;
            }
            frame = std::move(pending_);
            have_pending_ = false;
        }

        const double started = NowMs();
        DecodedFrame out;
        out.id = frame.id;
        out.width = frame.width;
        out.height = frame.height;
        out.pq = frame.pq;
        out.source_ms = frame.source_ms;
        out.decoded_ms = frame.decoded_ms;
        out.duplicate = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (output_spare_.size() >= frame.rgba.size()) {
                out.rgba = std::move(output_spare_);
                out.rgba.resize(frame.rgba.size());
            } else {
                out.rgba.resize(frame.rgba.size());
            }
        }
        std::string detail;
        const bool ok =
            nr_ && nr_->Process(frame.rgba.data(), frame.width, frame.height, out.rgba,
                                detail);
        const double process_ms = NowMs() - started;
        if (!ok) {
            // Returning the input unchanged preserves presentation; NR is an
            // enhancement, not a frame source.
            out = std::move(frame);
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (ok) {
                ++stats_.completed;
                stats_.last_process_ms = process_ms;
            } else {
                ++stats_.failed;
                failed_ = true;
                stats_.last_process_ms = process_ms;
                if (error_.empty()) {
                    error_ = detail.empty() ? "NR worker failed" : detail;
                }
            }
            if (have_completed_) {
                // The consumer did not take the previous result before a new
                // one arrived. Keep the newest; return the old buffer.
                ReturnToSpareLocked(std::move(completed_), output_spare_);
                ++stats_.discarded_result;
            }
            completed_ = std::move(out);
            have_completed_ = true;
        }
    }
}

bool AsyncNeural::Submit(const DecodedFrame& frame) {
    if (!frame.width || !frame.height || frame.rgba.empty()) {
        return false;
    }
    const std::size_t bytes = frame.rgba.size();
    std::lock_guard<std::mutex> lock(mutex_);
    if (!run_ || !ready_) {
        return false;
    }
    DecodedFrame copy;
    copy.id = frame.id;
    copy.width = frame.width;
    copy.height = frame.height;
    copy.pq = frame.pq;
    copy.source_ms = frame.source_ms;
    copy.decoded_ms = frame.decoded_ms;
    copy.duplicate = false;
    if (input_spare_.size() >= bytes) {
        copy.rgba = std::move(input_spare_);
        copy.rgba.resize(bytes);
    } else {
        copy.rgba.resize(bytes);
    }
    std::memcpy(copy.rgba.data(), frame.rgba.data(), bytes);
    if (have_completed_) {
        // A late result belongs to a frame that is already gone. Never let it
        // occupy the result slot ahead of the new frame.
        ReturnToSpareLocked(std::move(completed_), output_spare_);
        have_completed_ = false;
        ++stats_.discarded_result;
    }
    if (have_pending_) {
        ReturnToSpareLocked(std::move(pending_), input_spare_);
        ++stats_.replaced_pending;
    }
    pending_ = std::move(copy);
    have_pending_ = true;
    ++stats_.submitted;
    cv_.notify_one();
    return true;
}

bool AsyncNeural::TryTake(DecodedFrame& out) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!have_completed_) {
        return false;
    }
    out = std::move(completed_);
    have_completed_ = false;
    return true;
}

void AsyncNeural::Recycle(std::vector<std::uint8_t>&& buffer) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (buffer.size() > output_spare_.size()) {
        output_spare_ = std::move(buffer);
    }
}

void AsyncNeural::Discard() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (have_pending_) {
        ReturnToSpareLocked(std::move(pending_), input_spare_);
        have_pending_ = false;
    }
    if (have_completed_) {
        ReturnToSpareLocked(std::move(completed_), output_spare_);
        have_completed_ = false;
    }
}

void AsyncNeural::ReturnToSpareLocked(DecodedFrame&& frame,
                                      std::vector<std::uint8_t>& spare) {
    if (!frame.rgba.empty() && spare.size() < frame.rgba.size()) {
        spare = std::move(frame.rgba);
    }
}

bool AsyncNeural::ready() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ready_;
}

bool AsyncNeural::failed() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return failed_;
}

std::string AsyncNeural::error() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return error_;
}

DWORD AsyncNeural::worker_pid() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return nr_ ? nr_->worker_pid() : 0;
}

AsyncNeural::Stats AsyncNeural::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

}  // namespace brp::media
