// Deterministic AI pipeline tests. These validate runtime discovery, PE/export
// checks and the worker IPC contract without initializing NGX or a GPU.
#include "diagnostics/frame_telemetry.h"
#include "media/ai_runtime.h"
#include "media/ai_worker_client.h"
#include "media/ai_worker_ipc.h"

#include <windows.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <string>
#include <thread>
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

std::filesystem::path ProxyDll(const std::filesystem::path& root) {
    const auto modern = root / L"fg" / L"version.dll";
    if (std::filesystem::exists(modern)) {
        return modern;
    }
    return root / L"fg" / L"winmm.dll";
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

void TestProxySelection() {
    std::cout << "Proxy selection\n";
    using brp::media::runtime::ProxyCandidate;
    using brp::media::runtime::ProxyCandidateNpos;
    using brp::media::runtime::SelectProxyCandidate;

    const std::vector<ProxyCandidate> modern_and_legacy = {
        {true, true, false, L"legacy"},
        {true, true, true, L"modern"},
    };
    Expect(SelectProxyCandidate(modern_and_legacy) == 1,
           "valid modern proxy wins over an earlier valid legacy proxy");

    const std::vector<ProxyCandidate> legacy_only = {
        {true, true, false, L"legacy"},
    };
    Expect(SelectProxyCandidate(legacy_only) == 0,
           "legacy-only runtime remains selectable");

    const std::vector<ProxyCandidate> modern_only = {
        {true, true, true, L"modern"},
    };
    Expect(SelectProxyCandidate(modern_only) == 0,
           "modern-only runtime is selectable");

    const std::vector<ProxyCandidate> modern_invalid_legacy_valid = {
        {true, false, true, L"modern-invalid"},
        {true, true, false, L"legacy-valid"},
    };
    Expect(SelectProxyCandidate(modern_invalid_legacy_valid) == 1,
           "invalid modern tree does not shadow a valid legacy runtime");

    const std::vector<ProxyCandidate> all_invalid = {
        {true, false, true, L"modern-invalid"},
        {true, false, false, L"legacy-invalid"},
    };
    Expect(SelectProxyCandidate(all_invalid) == ProxyCandidateNpos,
           "invalid candidates never claim a supported runtime");

    const std::vector<ProxyCandidate> layout_invalid = {
        {false, true, true, L"not-a-proxy"},
    };
    Expect(SelectProxyCandidate(layout_invalid) == ProxyCandidateNpos,
           "a candidate without a valid layout is rejected");
}

void TestIpc() {
    std::cout << "AI IPC\n";
    using namespace brp::media::aiipc;
    Expect(kVersion == 3, "IPC version is bumped for GPU input");
    Expect(sizeof(Message) <= 1024, "IPC message stays bounded");
    Message ready = Make(MsgType::Ready, 42);
    SetReadyField(ready, ready::kProxyReady, 1);
    SetReadyField(ready, ready::kEffective, 4);
    SetReadyField(ready, ready::kGenerated, 3);
    SetReadyField(ready, ready::kGpuInput, 1);
    Expect(Valid(ready), "Ready message validates");
    Expect(ReadyField(ready, ready::kProxyReady) == 1, "proxy field round-trips");
    Expect(ReadyField(ready, ready::kEffective) == 4, "effective multiplier round-trips");
    Expect(ReadyField(ready, ready::kGenerated) == 3, "generated count round-trips");
    Expect(ReadyField(ready, ready::kGpuInput) == 1, "GPU input capability round-trips");
    Expect(ReadyField(ready, 99) == 0, "unknown Ready fields read as zero");
}

void TestRevisionNegotiation() {
    std::cout << "AI IPC revision negotiation\n";
    using namespace brp::media::aiipc;
    const auto all = NegotiateProtocol(kProtocolRevision, kAllCapabilities);
    Expect(all.revision == kProtocolRevision &&
               all.capabilities == kAllCapabilities,
           "v4 engine and v4 worker negotiate v4");
    Expect(NegotiateProtocol(3, kAllCapabilities).legacy(),
           "v3 peer falls back to legacy");
    Expect(NegotiateProtocol(4, kAllCapabilities, 3, kAllCapabilities).legacy(),
           "v3 local side falls back to legacy");
    Expect(NegotiateProtocol(5, kAllCapabilities).legacy(),
           "v5 peer is an unknown future revision and falls back");
    Expect(NegotiateProtocol(4, kAllCapabilities, 5, kAllCapabilities).legacy(),
           "v5 local revision falls back instead of guessing a layout");
    const auto subset = NegotiateProtocol(
        kProtocolRevision,
        static_cast<std::uint16_t>(kCapabilityFrameCorrelation | 0x8000u),
        kProtocolRevision,
        static_cast<std::uint16_t>(kCapabilityFrameCorrelation |
                                   kCapabilityWorkerStatus));
    Expect(subset.revision == kProtocolRevision &&
               subset.capabilities == kCapabilityFrameCorrelation,
           "capabilities intersect and unknown bits are dropped");

    Message v4 = Make(MsgType::Ready, 1);
    SetProtocol(v4, kProtocolRevision, kCapabilityFrameCorrelation);
    Expect(CorrelationAvailable(v4) && !StatusAvailable(v4),
           "only negotiated capabilities are interpreted");
    Expect(NegotiateProtocol(4, 0).revision == kProtocolRevision &&
               NegotiateProtocol(4, 0).capabilities == 0,
           "empty capability intersection keeps the revision but no features");

    Message v5 = Make(MsgType::Ready, 1);
    SetProtocol(v5, 5, kAllCapabilities);
    Expect(!CorrelationAvailable(v5) && !StatusAvailable(v5),
           "unknown future revision overlays are never interpreted");
    Message legacy;
    Expect(!CorrelationAvailable(legacy) && !StatusAvailable(legacy),
           "legacy messages expose no revision-4 overlays");
}

void TestV3WireAbi() {
    std::cout << "AI IPC v3 wire ABI\n";
    using namespace brp::media::aiipc;
    Expect(sizeof(Message) == 600, "v3 Message size is frozen at 600 bytes");
    Expect(offsetof(Message, magic) == 0 &&
               offsetof(Message, version) == 4 &&
               offsetof(Message, type) == 6 &&
               offsetof(Message, size) == 8 &&
               offsetof(Message, reserved) == 12 &&
               offsetof(Message, session) == 16 &&
               offsetof(Message, frame_id) == 24 &&
               offsetof(Message, gpu_fence_value) == 32 &&
               offsetof(Message, i0) == 40 &&
               offsetof(Message, i28) == 152 &&
               offsetof(Message, f0) == 156 &&
               offsetof(Message, f5) == 176 &&
               offsetof(Message, handles) == 184 &&
               offsetof(Message, text) == 344,
           "v3 field offsets are frozen");

    Message encoded{};
    encoded.magic = kMagic;
    encoded.version = kVersion;
    encoded.type = static_cast<std::uint16_t>(MsgType::Pair);
    encoded.size = sizeof(Message);
    encoded.session = 0x1122334455667788ull;
    encoded.frame_id = 0x99AABBCCDDEEFF00ull;
    encoded.i0 = 0x01020304;
    encoded.handles[0] = 0x0123456789ABCDEFull;
    encoded.text[0] = 'A';
    const auto* bytes = reinterpret_cast<const unsigned char*>(&encoded);
    auto read_u16 = [&](std::size_t offset) {
        std::uint16_t value = 0;
        std::memcpy(&value, bytes + offset, sizeof(value));
        return value;
    };
    auto read_u32 = [&](std::size_t offset) {
        std::uint32_t value = 0;
        std::memcpy(&value, bytes + offset, sizeof(value));
        return value;
    };
    auto read_u64 = [&](std::size_t offset) {
        std::uint64_t value = 0;
        std::memcpy(&value, bytes + offset, sizeof(value));
        return value;
    };
    Expect(read_u32(0) == kMagic && read_u16(4) == kVersion &&
               read_u16(6) == static_cast<std::uint16_t>(MsgType::Pair) &&
               read_u32(8) == sizeof(Message),
           "encoded v3 header bytes match the frozen layout");
    Expect(read_u64(16) == encoded.session &&
               read_u64(24) == encoded.frame_id &&
               read_u32(40) == static_cast<std::uint32_t>(encoded.i0),
           "encoded v3 identity/i-field bytes match the frozen layout");
    Expect(read_u64(184) == encoded.handles[0] && read_u32(344) == 'A',
           "encoded v3 handle/text bytes match the frozen layout");

    std::array<unsigned char, sizeof(Message)> fixture{};
    auto write_u16 = [&](std::size_t offset, std::uint16_t value) {
        std::memcpy(fixture.data() + offset, &value, sizeof(value));
    };
    auto write_u32 = [&](std::size_t offset, std::uint32_t value) {
        std::memcpy(fixture.data() + offset, &value, sizeof(value));
    };
    auto write_u64 = [&](std::size_t offset, std::uint64_t value) {
        std::memcpy(fixture.data() + offset, &value, sizeof(value));
    };
    write_u32(0, kMagic);
    write_u16(4, kVersion);
    write_u16(6, static_cast<std::uint16_t>(MsgType::Pair));
    write_u32(8, sizeof(Message));
    write_u64(16, 0x1122334455667788ull);
    write_u64(24, 0x99AABBCCDDEEFF00ull);
    write_u32(40, 0x01020304);
    write_u64(184, 0x0123456789ABCDEFull);
    fixture[344] = 'A';
    Message decoded{};
    std::memcpy(&decoded, fixture.data(), fixture.size());
    Expect(decoded.magic == kMagic && decoded.version == kVersion &&
               decoded.type == static_cast<std::uint16_t>(MsgType::Pair) &&
               decoded.size == sizeof(Message),
           "a byte fixture decodes as a valid v3 header");
    Expect(decoded.session == 0x1122334455667788ull &&
               decoded.frame_id == 0x99AABBCCDDEEFF00ull &&
               decoded.i0 == 0x01020304 && decoded.handles[0] ==
                   0x0123456789ABCDEFull &&
               decoded.text[0] == 'A',
           "a byte fixture decodes to the frozen v3 fields");
    Expect(Valid(decoded), "the v3 byte fixture passes structural validation");
}

void TestIpcCorrelation() {
    std::cout << "AI IPC correlation\n";
    using namespace brp::media::aiipc;
    Expect(kVersion == 3, "wire version stays v3 for compatibility");
    Expect(kProtocolRevision >= 4, "protocol revision is negotiated");
    Expect((kAllCapabilities & kCapabilityFrameCorrelation) != 0 &&
               (kAllCapabilities & kCapabilityWorkerStatus) != 0 &&
               (kAllCapabilities & kCapabilityQpcTimestamps) != 0,
           "correlation/status/QPC capabilities are declared");

    Message legacy;
    Expect(ProtocolRevision(legacy) == 0, "legacy peer has revision zero");
    Expect(!CorrelationAvailable(legacy), "legacy peer has no correlation");
    Expect(!StatusAvailable(legacy), "legacy peer has no live status");

    Message ready = Make(MsgType::Ready, 42);
    Expect(ProtocolRevision(ready) == kProtocolRevision,
           "new Ready carries the negotiated revision");
    Expect(CorrelationAvailable(ready) && StatusAvailable(ready),
           "new Ready advertises correlation and status");

    const std::uint64_t pair_one = NextPairId();
    const std::uint64_t pair_two = NextPairId();
    Expect(pair_one != pair_two && pair_two > pair_one,
           "pair ids are monotonic and unique across calls");

    Message frame = Make(MsgType::Frame, 42, 7);
    SetFrameCorrelation(frame, pair_one, 42, 1000);
    Expect(frame.handles[corr::kFramePairIdHandle] == pair_one &&
               frame.handles[corr::kFrameSourceSessionHandle] == 42 &&
               frame.handles[corr::kFrameSubmitQpcHandle] == 1000,
           "Frame correlation overlay round-trips");

    Message pair = Make(MsgType::Pair, 42, 7);
    pair.i0 = 1;
    pair.i1 = 3;
    pair.i2 = static_cast<std::int32_t>(PairKind::FrameGeneration);
    // i5 is a pair-output ordinal, deliberately different from the generated
    // count in i1, so the two identities cannot be confused.
    pair.i5 = 7;
    SetPairCorrelation(pair, pair_one, 9, 42, 1000, 1100, 1200);
    SetPairStatus(pair, 4, 3, 4, 3, 1, 6,
                  kPairCorrelationValid | kPairStatusValid |
                      kPairEffectiveValid | kPairFallbackValid,
                  7, 1300);
    Expect(ValidPair(pair), "valid Pair passes range validation");
    Expect(pair.handles[corr::kPairIdHandle] == pair_one &&
               pair.handles[corr::kPairOutputSeqHandle] == 9 &&
               pair.handles[corr::kPairSubmitQpcHandle] == 1000 &&
               pair.handles[corr::kPairReceiveQpcHandle] == 1100 &&
               pair.handles[corr::kPairResultQpcHandle] == 1200,
           "Pair correlation overlay round-trips");
    Expect(ReadyField(pair, corr::kPairRequested) == 4 &&
               ReadyField(pair, corr::kPairEffective) == 3 &&
               ReadyField(pair, corr::kPairMax) == 4 &&
               ReadyField(pair, corr::kPairActive) == 3,
           "Pair status fields round-trip");
    Expect(ReadyField(pair, corr::kPairGeneratedIndex) == 7 &&
               pair.i1 == 3,
           "Pair output ordinal is distinct from the generated count");
    Expect(pair.handles[corr::kPairSubmitQpcHandle] <=
               pair.handles[corr::kPairReceiveQpcHandle] &&
               pair.handles[corr::kPairReceiveQpcHandle] <=
                   pair.handles[corr::kPairResultQpcHandle],
           "Pair QPC ordering is submit <= receive <= result");

    Message bad_pair = pair;
    bad_pair.i0 = kMaxSets;
    Expect(!ValidPair(bad_pair), "out-of-range output set is rejected");
    bad_pair = pair;
    bad_pair.i1 = kMaxGenerated + 1;
    Expect(!ValidPair(bad_pair), "out-of-range generated count is rejected");
    bad_pair = pair;
    bad_pair.i2 = 99;
    Expect(!ValidPair(bad_pair), "unknown Pair kind is rejected");
    bad_pair = pair;
    bad_pair.i5 = kUnavailableI32 - 1;
    Expect(!ValidPair(bad_pair), "invalid pair-output ordinal is rejected");

    Message status = Make(MsgType::Status, 42);
    SetStatus(status, 4, 3, 4, 3, 1, 1, 6, 0,
              kStatusEffectiveValid | kStatusFallbackValid |
                  kStatusWorkerReady,
              7, 1400);
    Expect(ValidStatus(status), "valid Status passes range validation");
    Expect(ReadyField(status, status::kRequested) == 4 &&
               ReadyField(status, status::kEffective) == 3 &&
               ReadyField(status, status::kMax) == 4,
           "Status multiplier fields round-trip");
    Expect(ReadyField(status, status::kFallbackFlags) == 1 &&
               ReadyField(status, status::kWorkerReady) == 1,
           "Status fallback and readiness fields round-trip");
    Expect((ReadyField(status, status::kFlags) &
            kStatusEffectiveValid) != 0,
           "Status marks effective multiplier as worker-confirmed");
    Expect(MarkOutputSetFree(0, 1, 3) == (1u << 1),
           "a valid output set can be returned to the free mask");
    Expect(MarkOutputSetFree(0, 3, 3) == 0 &&
               MarkOutputSetFree(0, -1, 3) == 0,
           "invalid output sets cannot corrupt the free mask");
    Message bad_status = status;
    bad_status.i1 = 7;
    Expect(!ValidStatus(bad_status), "out-of-range Status multiplier is rejected");

    Message bad_message = Make(MsgType::Ready, 42);
    bad_message.version = 99;
    Expect(!Valid(bad_message), "unsupported wire version is rejected");
    bad_message = Make(MsgType::Ready, 42);
    bad_message.size = sizeof(Message) - 1;
    Expect(!Valid(bad_message), "truncated message layout is rejected");

    const std::uint64_t qpc_one = brp::diag::QpcNow();
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    const std::uint64_t qpc_two = brp::diag::QpcNow();
    Expect(qpc_one <= qpc_two, "QPC timestamps are monotonic");
    Expect(brp::diag::QpcDeltaUs(qpc_one, qpc_two) >= 500.0,
           "QPC duration is measured in microseconds");

    brp::media::AiWorkerClient client;
    client.SetFgMultiplier(4);
    Expect(client.status().requested_multiplier == 4,
           "engine request updates the requested multiplier");
    Expect(client.status().effective_multiplier == 2,
           "effective multiplier is not optimistically updated");
    Expect(!client.status().effective_confirmed,
           "effective multiplier stays unconfirmed until the worker reports");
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
    const auto proxy_dll = ProxyDll(repo_runtime);
    if (!brp::media::runtime::HasPeExport(proxy_dll.wstring(),
                                          "DlssgProxy_Role")) {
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
    Expect(status.proxy.modern ==
               std::filesystem::exists(repo_runtime / L"fg" / L"version.dll"),
           "discovery reports the 0.4.x version.dll layout");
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
    const bool modern =
        std::filesystem::exists(repo_runtime / L"fg" / L"version.dll");
    Expect(std::filesystem::exists(install / L"nr" / L"native" / L"fg" /
                                       (modern ? L"version.dll" : L"winmm.dll")),
           "proxy files landed in nr\\native");
    Expect(std::filesystem::exists(install / L"nvngx_dlssg.dll"),
           "proxy runtime was staged beside the application");
    Expect(std::filesystem::exists(install / L"nr" / L"native" / L"veyla-runtime.txt"),
           "runtime marker was written");
}

bool StageMinimalProxy(const std::filesystem::path& install,
                       const std::filesystem::path& repo_runtime, bool modern) {
    const std::filesystem::path fg = repo_runtime / L"fg";
    const std::filesystem::path target = install / L"fg";
    std::error_code ec;
    std::filesystem::create_directories(target / L"dlssg_sm86" / L"backend", ec);
    std::filesystem::create_directories(target / L"dlssg_sm86" / L"kernels", ec);
    std::filesystem::create_directories(target / L"dlssg_sm86" / L"runtime", ec);
    if (ec) {
        return false;
    }
    const auto copy = [&](const std::filesystem::path& source,
                          const std::filesystem::path& destination) {
        std::error_code copy_ec;
        std::filesystem::copy_file(source, destination,
                                   std::filesystem::copy_options::overwrite_existing,
                                   copy_ec);
        return !copy_ec;
    };
    if (!copy(fg / L"winmm.dll", target / (modern ? L"version.dll" : L"winmm.dll")) ||
        !copy(fg / L"dlssg_sm86.ini", target / L"dlssg_sm86.ini") ||
        !copy(fg / L"dlssg_sm86" / L"backend" / L"sm86_backend.dll",
              target / L"dlssg_sm86" / L"backend" / L"sm86_backend.dll") ||
        !copy(fg / L"dlssg_sm86" / L"kernels" / L"fg_kernels.dll",
              target / L"dlssg_sm86" / L"kernels" / L"fg_kernels.dll") ||
        !copy(fg / L"dlssg_sm86" / L"runtime" / L"nvngx_dlssg.dll",
              target / L"dlssg_sm86" / L"runtime" / L"nvngx_dlssg.dll")) {
        return false;
    }
    return true;
}

void TestProxyShadowing(const std::filesystem::path& root,
                        const std::filesystem::path& repo_runtime) {
    std::cout << "Proxy directory selection\n";
    if (repo_runtime.empty()) {
        std::cout << "  skip no local runtime\n";
        return;
    }
    const auto shadow = root / "proxy-shadow";
    if (!StageMinimalProxy(shadow / L"nr" / L"native", repo_runtime, false) ||
        !StageMinimalProxy(shadow / L"third_party" / L"neuralscreen" / L"native",
                           repo_runtime, true)) {
        std::cout << "  skip cannot stage proxy trees\n";
        return;
    }
    const auto selected = brp::media::runtime::InspectAiRuntime(shadow.wstring());
    Expect(selected.proxy.present && selected.proxy.valid && selected.proxy.modern,
           "modern proxy wins when a legacy tree appears first");
    Expect(selected.proxy.dir.find(L"third_party") != std::wstring::npos,
           "selection points at the modern candidate directory");

    const auto legacy = root / "proxy-legacy-only";
    if (StageMinimalProxy(legacy / L"nr" / L"native", repo_runtime, false)) {
        const auto legacy_status =
            brp::media::runtime::InspectAiRuntime(legacy.wstring());
        Expect(legacy_status.proxy.present && legacy_status.proxy.valid &&
                   !legacy_status.proxy.modern,
               "legacy-only runtime remains valid and selectable");
    }

    const auto modern = root / "proxy-modern-only";
    if (StageMinimalProxy(modern / L"nr" / L"native", repo_runtime, true)) {
        const auto modern_status =
            brp::media::runtime::InspectAiRuntime(modern.wstring());
        Expect(modern_status.proxy.present && modern_status.proxy.valid &&
                   modern_status.proxy.modern,
               "modern-only runtime is selected");
    }
}

void TestModernProxyLayout(const std::filesystem::path& root,
                           const std::filesystem::path& repo_runtime) {
    std::cout << "0.4.x proxy layout\n";
    if (repo_runtime.empty()) {
        std::cout << "  skip no local runtime\n";
        return;
    }
    const auto source = root / "modern-source";
    std::error_code ec;
    std::filesystem::create_directories(source / L"fg", ec);
    std::filesystem::copy(repo_runtime / L"fg", source / L"fg",
                          std::filesystem::copy_options::recursive |
                              std::filesystem::copy_options::overwrite_existing,
                          ec);
    if (ec) {
        std::cout << "  skip cannot stage proxy tree: " << ec.message() << "\n";
        return;
    }
    // The real 0.4.x package ships version.dll directly. Renaming the old
    // winmm proxy preserves the PE/export validation shape without depending
    // on the user-supplied package being present in the test tree.
    std::filesystem::rename(source / L"fg" / L"winmm.dll",
                            source / L"fg" / L"version.dll", ec);
    if (ec) {
        std::cout << "  skip cannot stage version.dll: " << ec.message() << "\n";
        return;
    }
    std::string detail;
    Expect(brp::media::runtime::ValidateProxyRuntime(source.wstring(), detail),
           "version.dll proxy layout validates: " + detail);
    const auto status = brp::media::runtime::InspectAiRuntime(source.wstring());
    Expect(status.proxy.present && status.proxy.valid && status.proxy.modern,
           "discovery marks the version.dll proxy as modern");
    const auto install = root / "modern-install";
    Expect(brp::media::runtime::ImportAiRuntime(source.wstring(),
                                                install.wstring(), detail),
           "modern proxy imports: " + detail);
    Expect(std::filesystem::exists(install / L"nvngx_dlssg.dll"),
           "modern proxy runtime is staged beside the application");
    {
        const auto installed = brp::media::runtime::InspectAiRuntime(
            install.wstring());
        Expect(installed.runtime_manifest_present &&
                   installed.runtime_manifest_ok,
               "import writes and verifies a per-file runtime manifest");
    }

    // Simulate an upgrade from a stale proxy: the runtime must be replaced,
    // while the user's INI (multiplier choice) must survive.
    const auto installed_runtime =
        install / L"nr" / L"native" / L"fg" / L"dlssg_sm86" / L"runtime" /
        L"nvngx_dlssg.dll";
    const auto installed_ini =
        install / L"nr" / L"native" / L"fg" / L"dlssg_sm86.ini";
    {
        std::ofstream file(installed_runtime, std::ios::binary | std::ios::trunc);
        file << "stale-runtime";
    }
    {
        std::ofstream file(installed_ini, std::ios::app);
        file << "\n; preserved-by-upgrade\n";
    }
    Expect(brp::media::runtime::ImportAiRuntime(source.wstring(),
                                                install.wstring(), detail),
           "proxy upgrade re-imports: " + detail);
    Expect(std::filesystem::file_size(installed_runtime) ==
               std::filesystem::file_size(
                   source / L"fg" / L"dlssg_sm86" / L"runtime" /
                   L"nvngx_dlssg.dll"),
           "proxy upgrade replaces the stale runtime");
    {
        std::ifstream file(installed_ini, std::ios::binary);
        const std::string text((std::istreambuf_iterator<char>(file)),
                               std::istreambuf_iterator<char>());
        Expect(text.find("preserved-by-upgrade") != std::string::npos,
               "proxy upgrade preserves the user's INI");
    }
    {
        std::ofstream file(installed_runtime, std::ios::binary | std::ios::app);
        file << 'x';
    }
    {
        const auto tampered = brp::media::runtime::InspectAiRuntime(
            install.wstring());
        Expect(tampered.runtime_manifest_present &&
                   !tampered.runtime_manifest_ok,
               "manifest detects a modified installed runtime");
    }

    const auto raw = root / "raw-source";
    std::filesystem::create_directories(raw, ec);
    for (const auto& entry :
         std::filesystem::directory_iterator(source / L"fg")) {
        std::filesystem::copy(entry.path(), raw / entry.path().filename(),
                              std::filesystem::copy_options::recursive |
                                  std::filesystem::copy_options::overwrite_existing,
                              ec);
        if (ec) {
            std::cout << "  skip cannot stage raw layout: " << ec.message() << "\n";
            return;
        }
    }
    Expect(brp::media::runtime::ValidateProxyRuntime(raw.wstring(), detail),
           "upstream 0.4.x root layout validates: " + detail);
    const auto raw_status = brp::media::runtime::InspectAiRuntime(raw.wstring());
    Expect(raw_status.proxy.present && raw_status.proxy.valid &&
               raw_status.proxy.modern,
           "discovery accepts the upstream 0.4.x root layout");
    Expect(raw_status.proxy.max_generated_frames >= 1 &&
               raw_status.proxy.max_generated_frames <= 5,
           "upstream INI is read from the root layout");
    const auto raw_install = root / "raw-install";
    Expect(brp::media::runtime::ImportAiRuntime(raw.wstring(),
                                                raw_install.wstring(), detail),
           "upstream 0.4.x layout imports: " + detail);
    Expect(std::filesystem::exists(raw_install / L"nr" / L"native" / L"fg" /
                                       L"version.dll"),
           "upstream layout is normalized into nr\\native\\fg");
    Expect(std::filesystem::exists(raw_install / L"nvngx_dlssg.dll"),
           "upstream proxy runtime is staged beside the application");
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
    TestProxySelection();
    TestIpc();
    TestRevisionNegotiation();
    TestV3WireAbi();
    TestIpcCorrelation();
    TestInvalidFiles(root);
    TestImportFailure(root);
    const auto repo_runtime = RepoRuntime();
    TestAutoImport(root, repo_runtime);
    TestProxyShadowing(root, repo_runtime);
    TestModernProxyLayout(root, repo_runtime);
    TestRealRuntime(repo_runtime);
    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::cout << (g_failures == 0 ? "PASS\n" : "FAIL\n");
    return g_failures == 0 ? 0 : 1;
}
