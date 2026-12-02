// Deterministic AI pipeline tests. These validate runtime discovery, PE/export
// checks and the worker IPC contract without initializing NGX or a GPU.
#include "media/ai_runtime.h"
#include "media/ai_worker_ipc.h"

#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Expect(bool condition, const std::string& message) {
    if (condition) {
        std::cout << "  ok   " << message << "\n";
    } else {
        std::cout << "  FAIL " << message << "\n";
        ++g_failures;
    }
}

std::filesystem::path RepoRuntime() {
    const std::filesystem::path cwd = std::filesystem::current_path();
    const std::filesystem::path candidates[] = {
        cwd / L"third_party" / L"neuralscreen" / L"native",
        cwd / L".." / L"third_party" / L"neuralscreen" / L"native",
        cwd / L".." / L".." / L"third_party" / L"neuralscreen" / L"native",
    };
    for (const auto& candidate : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(candidate / L"nvngx_dlssnr.dll", ec)) {
            return std::filesystem::weakly_canonical(candidate, ec);
        }
    }
    return {};
}

void TestIpc() {
    std::cout << "AI IPC\n";
    using namespace brp::media::aiipc;
    Expect(kVersion == 2, "IPC version is bumped for feature status");
    Expect(sizeof(Message) <= 1024, "IPC message stays bounded");
    Message ready = Make(MsgType::Ready, 42);
    SetReadyField(ready, ready::kProxyReady, 1);
    SetReadyField(ready, ready::kEffective, 4);
    SetReadyField(ready, ready::kGenerated, 3);
    Expect(Valid(ready), "Ready message validates");
    Expect(ReadyField(ready, ready::kProxyReady) == 1, "proxy field round-trips");
    Expect(ReadyField(ready, ready::kEffective) == 4, "effective multiplier round-trips");
    Expect(ReadyField(ready, ready::kGenerated) == 3, "generated count round-trips");
    Expect(ReadyField(ready, 99) == 0, "unknown Ready fields read as zero");
}

void TestInvalidFiles(const std::filesystem::path& root) {
    std::cout << "Invalid runtime rejection\n";
    const auto fake = root / "fake-runtime";
    std::filesystem::create_directories(fake);
    {
        std::ofstream file(fake / "nvngx.dll", std::ios::binary);
        file << "not a PE";
    }
    std::string detail;
    Expect(!brp::media::runtime::ValidateAmd64Dll((fake / "nvngx.dll").wstring(), detail),
           "text file is rejected as a DLL");
    Expect(!brp::media::runtime::ValidateNrRuntime(fake.wstring(), detail),
           "incomplete NR tree is rejected");
    Expect(!brp::media::runtime::ValidateProxyRuntime(fake.wstring(), detail),
           "incomplete proxy tree is rejected");
}

void TestRealRuntime(const std::filesystem::path& repo_runtime) {
    std::cout << "Real user-supplied runtime validation\n";
    if (repo_runtime.empty()) {
        std::cout << "  skip no local NeuralScreen runtime\n";
        return;
    }
    std::string detail;
    Expect(brp::media::runtime::ValidateProxyRuntime(repo_runtime.wstring(), detail),
           "proxy PE/export/INI validation passes: " + detail);
    if (!brp::media::runtime::HasPeExport(
            (repo_runtime / L"fg" / L"winmm.dll").wstring(), "DlssgProxy_Role")) {
        std::cout << "  FAIL proxy role export not found\n";
        ++g_failures;
    } else {
        std::cout << "  ok   proxy role export found\n";
    }
    Expect(brp::media::runtime::ValidateNrRuntime(repo_runtime.wstring(), detail),
           "NR worker/runtime validation passes: " + detail);
    const auto status = brp::media::runtime::InspectAiRuntime(
        std::filesystem::current_path().wstring());
    Expect(status.proxy.present && status.proxy.valid,
           "discovery finds a valid proxy in the repo runtime");
    Expect(status.nr.present && status.nr.valid,
           "discovery finds a valid NR runtime in the repo runtime");
    Expect(status.dlssg_present, "discovery finds the DLSS-G feature runtime");
    std::cout << "  info " << brp::media::runtime::RuntimeSummary(status) << "\n";
}

void TestAutoImport(const std::filesystem::path& root,
                    const std::filesystem::path& repo_runtime) {
    std::cout << "Automatic runtime import\n";
    if (repo_runtime.empty()) {
        std::cout << "  skip no local runtime\n";
        return;
    }
    const auto install = root / "install";
    const auto drop = install / "runtime-import";
    std::filesystem::create_directories(drop);
    std::error_code ec;
    std::filesystem::copy(repo_runtime / L"fg", drop / L"fg",
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                          ec);
    if (ec) {
        std::cout << "  skip cannot stage proxy tree: " << ec.message() << "\n";
        return;
    }
    std::string detail;
    Expect(brp::media::runtime::AutoImportAiRuntime(install.wstring(), detail),
           "runtime-import is merged automatically: " + detail);
    Expect(std::filesystem::exists(install / L"nr" / L"native" / L"fg" /
                                       L"winmm.dll"),
           "proxy files landed in nr\\native");
    Expect(std::filesystem::exists(install / L"nr" / L"native" / L"veyla-runtime.txt"),
           "runtime marker was written");
}

void TestImportFailure(const std::filesystem::path& root) {
    std::cout << "Import safety\n";
    const auto source = root / "import-source";
    std::filesystem::create_directories(source);
    {
        std::ofstream file(source / "README.txt");
        file << "not a runtime";
    }
    std::string detail;
    Expect(!brp::media::runtime::ImportAiRuntime(source.wstring(), root.wstring(), detail),
           "import rejects a source with no runtime");
    Expect(!std::filesystem::exists(root / L"nr" / L"native"),
           "rejected import creates no target tree");
}

}  // namespace

int main() {
    const auto root = std::filesystem::temp_directory_path() /
                      ("veyla-ai-pipeline-tests-" +
                       std::to_string(static_cast<unsigned long long>(::GetTickCount64())));
    std::filesystem::create_directories(root);
    std::cout << "AI pipeline tests (no GPU/NGX initialization)\n";
    TestIpc();
    TestInvalidFiles(root);
    TestImportFailure(root);
    const auto repo_runtime = RepoRuntime();
    TestAutoImport(root, repo_runtime);
    TestRealRuntime(repo_runtime);
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::cout << (g_failures == 0 ? "PASS\n" : "FAIL\n");
    return g_failures == 0 ? 0 : 1;
}
