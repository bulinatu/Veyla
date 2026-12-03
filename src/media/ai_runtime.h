#pragma once

#include <cstddef>
#include <string>
#include <vector>

namespace brp::media::runtime {

// The AI runtimes are user-supplied. Presence of a file is not proof that the
// runtime is loadable: the proxy and the NeuralScreen worker have different
// layouts and the proxy's backend must match its bundled 310.x runtime.
struct ProxyStatus {
    bool present = false;
    bool valid = false;
    // 0.4.x packages expose version.dll and support the newer-PTX route on
    // RTX 40. Older 0.3.x winmm-only packages do not.
    bool modern = false;
    std::wstring dir;
    std::string version;
    std::string error;
    int max_generated_frames = 0;
};

struct NrStatus {
    bool present = false;
    bool valid = false;
    std::wstring dir;
    std::string version;
    std::string error;
};

// One discovered proxy tree. Selection is capability-first, not directory
// order: a fully valid modern version.dll tree wins over a legacy winmm tree,
// and a legacy tree is used only when no modern tree is valid.
struct ProxyCandidate {
    bool layout_valid = false;
    bool valid = false;
    bool modern = false;
    std::wstring dir;
};

// Returns the index of the selected valid candidate, or ProxyCandidateNpos.
// Modern candidates are preferred; among equal capability the first candidate
// remains deterministic.
constexpr std::size_t ProxyCandidateNpos = static_cast<std::size_t>(-1);
std::size_t SelectProxyCandidate(const std::vector<ProxyCandidate>& candidates);

struct AiRuntimeStatus {
    std::wstring install_dir;
    ProxyStatus proxy;
    NrStatus nr;
    std::wstring dlssg_dir;
    std::wstring sr_dir;
    bool dlssg_present = false;
    bool dlss_sr_present = false;
    // Size-verified receipt written by ImportAiRuntime. Full SHA-256 values are
    // recorded in the manifest and checked during import/repair, not on every
    // launch (the NR DLL is ~165 MB).
    bool runtime_manifest_present = false;
    bool runtime_manifest_ok = false;
    std::string runtime_manifest_detail;
    std::string detail;
};

// Read-only discovery and validation. This never loads a runtime DLL into the
// process; it parses PE headers and export tables from a mapped file.
AiRuntimeStatus InspectAiRuntime(const std::wstring& install_dir,
                                 const std::wstring& nr_override = {});

bool ValidateProxyRuntime(const std::wstring& proxy_dir, std::string& detail);
bool ValidateNrRuntime(const std::wstring& nr_dir, std::string& detail);
bool ValidateAmd64Dll(const std::wstring& path, std::string& detail);
bool HasPeExport(const std::wstring& path, const char* name);

// Copies a user-provided runtime tree into <install>\nr\native. Existing files
// are preserved; only missing files are added. The source may be the extracted
// NeuralScreen folder itself, a folder containing native\, or nr\native.
bool ImportAiRuntime(const std::wstring& source_dir, const std::wstring& install_dir,
                     std::string& detail);

// Looks for a dropped-in runtime in the app's import folders and performs the
// same safe merge. This keeps users from hand-copying individual DLLs.
bool AutoImportAiRuntime(const std::wstring& install_dir, std::string& detail);

std::string RuntimeSummary(const AiRuntimeStatus& status);

}  // namespace brp::media::runtime
