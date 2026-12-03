#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

namespace brp::next {

// One worker output set currently owned by the engine's presentation layer.
// `kind` distinguishes the FG ring from the SR output sets.
struct FgSetRef {
    int set = 0;
    int kind = 0;
};

// Tracks worker output sets from the moment a Pair is accepted until the
// engine acknowledges it with Consume(). A reset must release every owned set
// exactly once, including sets whose frames are still queued or in flight.
class FgOwnershipLedger {
public:
    void Acquire(int set, int kind) {
        if (set < 0) {
            return;
        }
        for (const FgSetRef& ref : owned_) {
            if (ref.set == set && ref.kind == kind) {
                return;
            }
        }
        owned_.push_back({set, kind});
    }

    // Returns true only for a set that was actually owned. This is the guard
    // that prevents a double Consume after a stale/dropped frame path.
    bool Release(int set, int kind) {
        const auto it = std::find_if(
            owned_.begin(), owned_.end(), [set, kind](const FgSetRef& ref) {
                return ref.set == set && ref.kind == kind;
            });
        if (it == owned_.end()) {
            return false;
        }
        owned_.erase(it);
        return true;
    }

    // Used by presentation stop/reset. The caller must first wait for GPU
    // completion, then send Consume for each returned reference.
    std::vector<FgSetRef> ReleaseAll() {
        std::vector<FgSetRef> released;
        released.swap(owned_);
        return released;
    }

    // Used only when the worker is being torn down; no Consume is possible.
    void Clear() { owned_.clear(); }

    bool Owned(int set, int kind) const {
        return std::any_of(
            owned_.begin(), owned_.end(), [set, kind](const FgSetRef& ref) {
                return ref.set == set && ref.kind == kind;
            });
    }

    std::size_t size() const { return owned_.size(); }

private:
    std::vector<FgSetRef> owned_;
};

}  // namespace brp::next
