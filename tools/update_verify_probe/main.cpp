// Diagnostic: verifies the signed setup/hash metadata used by the in-app
// updater. This is not an installation engine; the setup owns installation.

#include "update/update_service.h"

#include <cstdio>
#include <filesystem>
#include <string>

int main(int argc, char** argv) {
    if (argc != 4) {
        std::printf("usage: update_verify_probe <setup.exe> <setup.exe.sig> <version>\n");
        return 2;
    }
    std::string error;
    if (!brp::next::VerifySignedUpdatePackage(
            std::filesystem::path(argv[1]), std::filesystem::path(argv[2]),
            argv[3], error)) {
        std::printf("failed: %s\n", error.c_str());
        return 1;
    }
    std::printf("verified\n");
    return 0;
}
