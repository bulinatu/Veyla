#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace brp::media {

// Cheap content signature: 64 rows x 64 columns of RGB. This is enough to
// recognise a repeated console frame (a 30 fps game streamed at 60 fps), and
// it costs a few microseconds instead of reading 8 MB.
constexpr int kSampleSide = 64;
constexpr int kSampleCount = kSampleSide * kSampleSide;

inline void SampleFrameGray(const std::uint8_t* rgba, int width, int height,
                            std::vector<std::uint8_t>& out) {
    out.resize(kSampleCount);
    if (!rgba || width <= 0 || height <= 0) {
        std::fill(out.begin(), out.end(), 0);
        return;
    }
    // Ignore the outer 10%: HUD elements live there and many games animate the
    // HUD at 60 fps while the world renders at 30. The centre is what the
    // generator has to interpolate.
    const int margin_x = width / 10;
    const int margin_y = height / 10;
    const int span_x = (std::max)(1, width - 2 * margin_x);
    const int span_y = (std::max)(1, height - 2 * margin_y);
    for (int y = 0; y < kSampleSide; ++y) {
        const int sy = margin_y + y * span_y / kSampleSide;
        const std::uint8_t* row =
            rgba + static_cast<std::size_t>(sy) * width * 4;
        for (int x = 0; x < kSampleSide; ++x) {
            const int sx = margin_x + x * span_x / kSampleSide;
            const std::uint8_t* p = row + static_cast<std::size_t>(sx) * 4;
            out[static_cast<std::size_t>(y) * kSampleSide + x] =
                static_cast<std::uint8_t>((77 * p[0] + 150 * p[1] + 29 * p[2]) >> 8);
        }
    }
}

// Same grid as SampleFrameGray(), but reads an 8-bit luma plane directly. The
// GPU-input path can sample the NV12 Y plane before the video-processor blit,
// which avoids waiting for the full-frame colour conversion.
inline void SampleFrameLuma(const std::uint8_t* luma, int width, int height,
                            int stride, std::vector<std::uint8_t>& out) {
    out.resize(kSampleCount);
    if (!luma || width <= 0 || height <= 0) {
        std::fill(out.begin(), out.end(), 0);
        return;
    }
    if (stride <= 0) {
        stride = width;
    }
    const int margin_x = width / 10;
    const int margin_y = height / 10;
    const int span_x = (std::max)(1, width - 2 * margin_x);
    const int span_y = (std::max)(1, height - 2 * margin_y);
    for (int y = 0; y < kSampleSide; ++y) {
        const int sy = margin_y + y * span_y / kSampleSide;
        const std::uint8_t* row = luma + static_cast<std::size_t>(sy) * stride;
        for (int x = 0; x < kSampleSide; ++x) {
            const int sx = margin_x + x * span_x / kSampleSide;
            out[static_cast<std::size_t>(y) * kSampleSide + x] = row[sx];
        }
    }
}

inline double MonotonicMs() {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

namespace frame_content_detail {

inline long long SadMilli(const std::vector<std::uint8_t>& a,
                          const std::vector<std::uint8_t>& b, int dx, int dy) {
    int x0 = (std::max)(0, dx);
    int x1 = (std::min)(kSampleSide, kSampleSide + dx);
    int y0 = (std::max)(0, dy);
    int y1 = (std::min)(kSampleSide, kSampleSide + dy);
    if (x1 <= x0 || y1 <= y0) {
        return 1LL << 60;
    }
    long long sum = 0;
    int count = 0;
    for (int y = y0; y < y1; ++y) {
        const int py = y - dy;
        for (int x = x0; x < x1; ++x) {
            const int px = x - dx;
            sum += std::abs(static_cast<int>(
                                a[static_cast<std::size_t>(y) * kSampleSide + x]) -
                            static_cast<int>(
                                b[static_cast<std::size_t>(py) * kSampleSide + px]));
            ++count;
        }
    }
    return count > 0 ? (sum * 1000) / count : (1LL << 60);
}

inline int ChangedSamples(const std::vector<std::uint8_t>& a,
                          const std::vector<std::uint8_t>& b) {
    int changed = 0;
    for (int i = 0; i < kSampleCount; ++i) {
        if (std::abs(static_cast<int>(a[static_cast<std::size_t>(i)]) -
                     static_cast<int>(b[static_cast<std::size_t>(i)])) > 3) {
            ++changed;
        }
    }
    return changed;
}

inline bool SameContent(const std::vector<std::uint8_t>& current,
                        const std::vector<std::uint8_t>& previous,
                        long long& zero_out, int* changed_out = nullptr) {
    zero_out = 0;
    if (changed_out) {
        *changed_out = -1;
    }
    if (current.size() != kSampleCount || previous.size() != kSampleCount) {
        return false;
    }
    const long long zero = SadMilli(current, previous, 0, 0);
    zero_out = zero;
    if (zero >= 450) {
        return false;
    }
    long long best = zero;
    int best_dx = 0;
    int best_dy = 0;
    for (int dy = -2; dy <= 2; ++dy) {
        for (int dx = -2; dx <= 2; ++dx) {
            if (dx == 0 && dy == 0) {
                continue;
            }
            const long long score = SadMilli(current, previous, dx, dy);
            if (score < best) {
                best = score;
                best_dx = dx;
                best_dy = dy;
            }
        }
    }
    const bool shift_explains =
        (best_dx != 0 || best_dy != 0) && best * 2 < zero;
    const int changed = ChangedSamples(current, previous);
    if (changed_out) {
        *changed_out = changed;
    }
    static const bool debug = std::getenv("VEYLA_DUP_DEBUG") != nullptr;
    if (debug) {
        std::fprintf(stderr, "dup zero=%lld best=%lld shift=%d,%d changed=%d\n",
                     zero, best, best_dx, best_dy, changed);
    }
    if (shift_explains) {
        return false;
    }
    return changed * 50 < kSampleCount;
}

}  // namespace frame_content_detail

// Classifies a source frame from a 64x64 grey sample. A content match alone is
// not enough to drop a frame: the repeat must also arrive early relative to the
// last content change. This preserves a legitimate 60 fps static scene while
// still recognising the A A B B cadence of 30 fps content in a 60 fps
// container. The same classifier is used by the CPU and GPU paths.
class FrameContentClassifier {
public:
    void Reset() {
        last_sample_.clear();
        have_sample_ = false;
        last_distinct_zero_ = 0;
        last_was_duplicate_ = false;
        last_distinct_ms_ = 0.0;
        last_distinct_interval_ms_ = 0.0;
        have_distinct_ = false;
        last_zero_ = -1;
        last_changed_ = -1;
    }

    // Last comparison evidence. -1 means unavailable (first frame or a
    // comparison that returned before the changed-sample pass).
    int LastZero() const { return last_zero_; }
    int LastChanged() const { return last_changed_; }

    // strict_similarity is used by the NV12-luma path. Encoding noise keeps
    // genuine repeats close but not exact, while low-contrast new content can
    // also stay under the broad similarity threshold. The strict test is what
    // lets the classifier distinguish a repeat from new content on that path;
    // the CPU/RGBA paths keep the original broad behaviour.
    bool Classify(const std::vector<std::uint8_t>& sample, double now_ms,
                  bool& near_duplicate, bool strict_similarity = false) {
        near_duplicate = false;
        if (sample.size() != kSampleCount) {
            Reset();
            return false;
        }
        if (!have_sample_) {
            Accept(sample, now_ms, false);
            return false;
        }

        long long zero = 0;
        int changed = -1;
        const bool similar =
            frame_content_detail::SameContent(sample, last_sample_, zero,
                                              &changed);
        last_zero_ = static_cast<int>(zero);
        last_changed_ = changed;
        near_duplicate = similar;
        bool cadence_similar = similar;
        if (strict_similarity && similar) {
            cadence_similar = zero < 50 && changed >= 0 && changed < 8;
        }
        bool duplicate = false;
        if (cadence_similar && !last_was_duplicate_) {
            duplicate = last_distinct_zero_ >= 450 ||
                        zero * 3 < last_distinct_zero_ * 2;
        }
        if (duplicate) {
            // A 30 fps repeat arrives at roughly half the interval between
            // content changes. A static 60 fps stream does not have that
            // cadence, so it is kept even though every sample matches.
            const double since_distinct = now_ms - last_distinct_ms_;
            duplicate = have_distinct_ && last_distinct_interval_ms_ > 0.0 &&
                        since_distinct > 0.0 &&
                        since_distinct < last_distinct_interval_ms_ * 0.70;
        }
        if (!cadence_similar) {
            if (have_distinct_) {
                last_distinct_interval_ms_ = std::max(0.0, now_ms - last_distinct_ms_);
            }
            last_distinct_ms_ = now_ms;
            have_distinct_ = true;
        }
        if (!duplicate) {
            last_distinct_zero_ = zero;
        }
        last_was_duplicate_ = duplicate;
        last_sample_ = sample;
        have_sample_ = true;
        return duplicate;
    }

private:
    void Accept(const std::vector<std::uint8_t>& sample, double now_ms,
                bool near_duplicate) {
        (void)near_duplicate;
        last_sample_ = sample;
        have_sample_ = true;
        last_distinct_zero_ = 0;
        last_was_duplicate_ = false;
        last_distinct_ms_ = now_ms;
        last_distinct_interval_ms_ = 0.0;
        have_distinct_ = true;
        last_zero_ = -1;
        last_changed_ = -1;
    }

    std::vector<std::uint8_t> last_sample_;
    bool have_sample_ = false;
    long long last_distinct_zero_ = 0;
    bool last_was_duplicate_ = false;
    double last_distinct_ms_ = 0.0;
    double last_distinct_interval_ms_ = 0.0;
    bool have_distinct_ = false;
    int last_zero_ = -1;
    int last_changed_ = -1;
};

}  // namespace brp::media
