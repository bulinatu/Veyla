#include "media/ngx_state.h"

#include <atomic>
#include <cstdio>

namespace brp::media {
namespace {

std::atomic<ID3D12Device*> g_device{nullptr};
std::atomic<bool> g_initialized{false};
std::atomic<int> g_live_features{0};

}  // namespace

bool NgxInitialized() {
    return g_initialized.load();
}

ID3D12Device* NgxInitializedDevice() {
    return g_device.load();
}

void MarkNgxInitialized(ID3D12Device* device) {
    g_device.store(device);
    g_initialized.store(true);
}

void NgxFeatureCreated(const char* name) {
    const int live = g_live_features.fetch_add(1) + 1;
    std::fprintf(stderr, "[ngx] feature create %s live=%d\n",
                 name != nullptr ? name : "?", live);
}

void NgxFeatureReleased(const char* name) {
    const int live = g_live_features.fetch_sub(1) - 1;
    std::fprintf(stderr, "[ngx] feature release %s live=%d\n",
                 name != nullptr ? name : "?", live);
}

int NgxLiveFeatureCount() {
    return g_live_features.load();
}

}  // namespace brp::media
