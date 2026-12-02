#include "platform/system_info.h"

#include <cstdio>

int main() {
    const brp::next::SystemInfo info = brp::next::ProbeSystem();
    std::printf("gpu=%s\n", info.gpu.name.c_str());
    std::printf("driver=%s\n", info.gpu.driver.c_str());
    std::printf("dlss_sr=%d dlss_fg=%d dlss_fg_multi=%d\n", info.dlss_sr ? 1 : 0,
                info.dlss_fg ? 1 : 0, info.dlss_fg_multi ? 1 : 0);
    std::printf("proxy_present=%d proxy_valid=%d proxy_supported=%d dir=%ls\n",
                info.proxy_present ? 1 : 0, info.proxy_valid ? 1 : 0,
                info.proxy_supported ? 1 : 0, info.proxy_dir.c_str());
    std::printf("nr_present=%d nr_valid=%d dir=%ls\n", info.nr_worker ? 1 : 0,
                info.nr_runtime_valid ? 1 : 0, info.nr_dir.c_str());
    std::printf("proxy_error=%s\nnr_error=%s\n", info.proxy_error.c_str(),
                info.nr_error.c_str());
    return 0;
}
