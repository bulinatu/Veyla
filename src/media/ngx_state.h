// Process-wide NGX state. NGX can be initialized only once per process; the
// DLSS SR and DLSS-G features must share that initialization and its D3D12
// device. Without this, the second Init returns OutOfDate and native DLSS-G is
// disabled for the whole session.
#pragma once

#include <d3d12.h>

namespace brp::media {

bool NgxInitialized();
ID3D12Device* NgxInitializedDevice();
void MarkNgxInitialized(ID3D12Device* device);

// Live NGX feature handles in this process. CreateFeature/ReleaseFeature do
// not return their driver-private memory to DXGI's accounting, so the count
// and the number of create/release transitions are the only cheap way to
// separate feature churn from Veyla-owned resources in the diagnostics.
void NgxFeatureCreated(const char* name);
void NgxFeatureReleased(const char* name);
int NgxLiveFeatureCount();

}  // namespace brp::media
