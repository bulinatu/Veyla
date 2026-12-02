#pragma once

#include <windows.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace brp::next {

struct GpuInfo {
    bool present = false;
    bool nvidia = false;
    bool amd = false;
    bool intel = false;
    std::string name;
    std::string driver;
    std::uint32_t vendor_id = 0;
    std::uint32_t device_id = 0;
    std::uint64_t vram_mb = 0;
};

struct DisplayInfo {
    std::wstring name;
    std::wstring device;
    int width = 0;
    int height = 0;
    int refresh_hz = 0;
    bool primary = false;
    RECT bounds{};
};

std::vector<std::string> EnumerateAdapterNames();

struct SystemInfo {
    std::string os;
    std::string cpu;
    int logical_cores = 0;
    std::uint64_t ram_mb = 0;
    GpuInfo gpu;
    std::vector<DisplayInfo> displays;
    bool dlss_sr = false;
    bool nr_worker = false;
    bool nr_runtime_valid = false;
    std::string nr_error;
    bool dlss_fg = false;
    bool dlss_fg_multi = false;
    bool proxy_present = false;
    bool proxy_valid = false;
    bool proxy_supported = false;
    std::string proxy_error;
    bool fsr_sr = false;
    bool fsr_fg = false;
    std::wstring fsr_dir;
    std::wstring nr_dir;
    std::wstring proxy_dir;
    // Folder that contains nvngx_dlssg.dll. Usually the NVIDIA driver's NGX
    // core directory; a packaged NeuralScreen runtime can override it.
    std::wstring dlssg_dir;
    std::wstring exe_dir;
};

SystemInfo ProbeSystem();

}  // namespace brp::next
