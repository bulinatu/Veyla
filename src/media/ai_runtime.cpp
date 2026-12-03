#include "media/ai_runtime.h"

#include "media/fg_proxy.h"

#include <windows.h>
#include <bcrypt.h>
#include <winver.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <system_error>
#include <utility>
#include <vector>

namespace brp::media::runtime {
namespace {

namespace fs = std::filesystem;

std::string Narrow(const std::wstring& value) {
    if (value.empty()) {
        return {};
    }
    const int bytes = ::WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, nullptr, 0,
                                            nullptr, nullptr);
    if (bytes <= 1) {
        return {};
    }
    std::string out(static_cast<std::size_t>(bytes - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, value.c_str(), -1, out.data(), bytes, nullptr,
                          nullptr);
    return out;
}

std::wstring NgxCoreDirectory() {
    wchar_t path[1024] = {};
    DWORD size = sizeof(path);
    if (::RegGetValueW(HKEY_LOCAL_MACHINE,
                       L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore",
                       L"FullPath", RRF_RT_REG_SZ, nullptr, path, &size) ==
            ERROR_SUCCESS &&
        path[0]) {
        return path;
    }
    return {};
}

std::string FileVersion(const fs::path& path) {
    DWORD ignored = 0;
    const DWORD bytes = ::GetFileVersionInfoSizeW(path.c_str(), &ignored);
    if (!bytes) {
        return {};
    }
    std::vector<BYTE> buffer(bytes);
    if (!::GetFileVersionInfoW(path.c_str(), 0, bytes, buffer.data())) {
        return {};
    }
    VS_FIXEDFILEINFO* info = nullptr;
    UINT info_bytes = 0;
    if (!::VerQueryValueW(buffer.data(), L"\\", reinterpret_cast<void**>(&info),
                          &info_bytes) ||
        !info || info_bytes < sizeof(VS_FIXEDFILEINFO)) {
        return {};
    }
    char text[64];
    std::snprintf(text, sizeof(text), "%u.%u.%u.%u",
                  HIWORD(info->dwFileVersionMS), LOWORD(info->dwFileVersionMS),
                  HIWORD(info->dwFileVersionLS), LOWORD(info->dwFileVersionLS));
    return text;
}

bool ReadPeHeaders(const fs::path& path, IMAGE_FILE_HEADER* file_header,
                   const IMAGE_SECTION_HEADER** sections, std::size_t* section_count,
                   void** mapping, HANDLE* file, HANDLE* map, std::uint64_t* size) {
    HANDLE local_file = ::CreateFileW(path.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                      OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (local_file == INVALID_HANDLE_VALUE) {
        return false;
    }
    LARGE_INTEGER length{};
    if (!::GetFileSizeEx(local_file, &length) || length.QuadPart < 64) {
        ::CloseHandle(local_file);
        return false;
    }
    HANDLE local_map = ::CreateFileMappingW(local_file, nullptr, PAGE_READONLY, 0, 0,
                                            nullptr);
    if (!local_map) {
        ::CloseHandle(local_file);
        return false;
    }
    void* local_view = ::MapViewOfFile(local_map, FILE_MAP_READ, 0, 0, 0);
    if (!local_view) {
        ::CloseHandle(local_map);
        ::CloseHandle(local_file);
        return false;
    }
    const auto total = static_cast<std::uint64_t>(length.QuadPart);
    if (total < sizeof(IMAGE_DOS_HEADER)) {
        ::UnmapViewOfFile(local_view);
        ::CloseHandle(local_map);
        ::CloseHandle(local_file);
        return false;
    }
    const auto* base = static_cast<const BYTE*>(local_view);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew < 0 ||
        static_cast<std::uint64_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > total) {
        ::UnmapViewOfFile(local_view);
        ::CloseHandle(local_map);
        ::CloseHandle(local_file);
        return false;
    }
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE ||
        nt->OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        ::UnmapViewOfFile(local_view);
        ::CloseHandle(local_map);
        ::CloseHandle(local_file);
        return false;
    }
    *file_header = nt->FileHeader;
    *sections = IMAGE_FIRST_SECTION(nt);
    *section_count = nt->FileHeader.NumberOfSections;
    *mapping = local_view;
    *file = local_file;
    *map = local_map;
    *size = total;
    return true;
}

bool RangeOk(std::uint64_t offset, std::uint64_t bytes, std::uint64_t size) {
    return offset <= size && bytes <= size - offset;
}

bool RvaToFileOffset(const IMAGE_SECTION_HEADER* sections, std::size_t count,
                     std::uint32_t rva, std::uint32_t* offset) {
    for (std::size_t i = 0; i < count; ++i) {
        const auto& section = sections[i];
        if (rva >= section.VirtualAddress &&
            rva < section.VirtualAddress + std::max(section.Misc.VirtualSize,
                                                    section.SizeOfRawData)) {
            *offset = section.PointerToRawData + (rva - section.VirtualAddress);
            return true;
        }
    }
    return false;
}

void ClosePe(void* mapping, HANDLE file, HANDLE map) {
    if (mapping) {
        ::UnmapViewOfFile(mapping);
    }
    if (map) {
        ::CloseHandle(map);
    }
    if (file && file != INVALID_HANDLE_VALUE) {
        ::CloseHandle(file);
    }
}

bool ReadIniInt(const fs::path& ini, const char* section, const char* key, int* out) {
    std::ifstream file(ini);
    if (!file) {
        return false;
    }
    std::string current;
    std::string line;
    while (std::getline(file, line)) {
        const std::size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos) {
            continue;
        }
        if (line[first] == ';' || line[first] == '#') {
            continue;
        }
        if (line[first] == '[') {
            const std::size_t close = line.find(']', first);
            current = close == std::string::npos
                          ? std::string()
                          : line.substr(first + 1, close - first - 1);
            continue;
        }
        if (current != section) {
            continue;
        }
        const std::size_t equals = line.find('=', first);
        if (equals == std::string::npos) {
            continue;
        }
        std::string name = line.substr(first, equals - first);
        name.erase(std::remove_if(name.begin(), name.end(),
                                  [](unsigned char c) { return std::isspace(c) != 0; }),
                   name.end());
        if (name != key) {
            continue;
        }
        const char* value = line.c_str() + equals + 1;
        while (*value == ' ' || *value == '\t') {
            ++value;
        }
        char* end = nullptr;
        const long parsed = std::strtol(value, &end, 10);
        if (end == value) {
            return false;
        }
        *out = static_cast<int>(parsed);
        return true;
    }
    return false;
}

std::vector<fs::path> Candidates(const fs::path& install_dir, const std::wstring& override_dir) {
    std::vector<fs::path> out;
    auto add = [&out](const fs::path& path) {
        if (path.empty()) {
            return;
        }
        std::error_code ec;
        const fs::path absolute = fs::absolute(path, ec);
        const fs::path normalized = (ec ? path : absolute).lexically_normal();
        for (const auto& existing : out) {
            if (_wcsicmp(existing.c_str(), normalized.c_str()) == 0) {
                return;
            }
        }
        out.push_back(normalized);
    };
    if (!override_dir.empty()) {
        add(override_dir);
    }
    if (const wchar_t* env = _wgetenv(L"BRP_NR_DIR")) {
        if (*env) {
            add(env);
        }
    }
    add(install_dir / L"nr" / L"native");
    add(install_dir / L"nr");
    add(install_dir / L"third_party" / L"neuralscreen" / L"native");
    add(install_dir);
    std::error_code ec;
    const fs::path cwd = fs::current_path(ec);
    if (!ec) {
        add(cwd / L"third_party" / L"neuralscreen" / L"native");
        add(cwd / L"nr" / L"native");
    }
    return out;
}

std::size_t SelectProxyCandidateInternal(
    const std::vector<ProxyCandidate>& candidates) {
    std::size_t modern = ProxyCandidateNpos;
    std::size_t legacy = ProxyCandidateNpos;
    for (std::size_t index = 0; index < candidates.size(); ++index) {
        const ProxyCandidate& candidate = candidates[index];
        if (!candidate.layout_valid || !candidate.valid) {
            continue;
        }
        if (candidate.modern && modern == ProxyCandidateNpos) {
            modern = index;
        } else if (!candidate.modern && legacy == ProxyCandidateNpos) {
            legacy = index;
        }
    }
    return modern != ProxyCandidateNpos ? modern : legacy;
}

std::wstring FindProxyDir(const std::vector<fs::path>& candidates, bool* present) {
    std::vector<ProxyCandidate> discovered;
    for (const auto& dir : candidates) {
        DlssgProxyLayout layout;
        if (!ResolveDlssgProxyLayout(dir.wstring(), &layout)) {
            continue;
        }
        ProxyCandidate candidate;
        candidate.layout_valid = true;
        candidate.modern =
            fs::path(layout.dll).filename().wstring() == L"version.dll";
        candidate.dir = dir.wstring();
        std::string detail;
        candidate.valid = ValidateProxyRuntime(candidate.dir, detail);
        discovered.push_back(std::move(candidate));
    }
    if (discovered.empty()) {
        return {};
    }
    std::size_t selected = SelectProxyCandidateInternal(discovered);
    if (selected == ProxyCandidateNpos) {
        // Keep the first layout-valid tree for actionable validation errors.
        selected = 0;
    }
    *present = true;
    return discovered[selected].dir;
}

std::wstring FindNrDir(const std::vector<fs::path>& candidates, bool* present) {
    std::error_code ec;
    for (const auto& dir : candidates) {
        if (fs::exists(dir / L"nvngx.dll", ec)) {
            *present = true;
            if (fs::exists(dir / L"nvngx_dlssnr.dll", ec)) {
                return dir.wstring();
            }
        }
    }
    return {};
}

std::wstring FindDlssgDir(const std::vector<fs::path>& candidates) {
    std::error_code ec;
    for (const auto& dir : candidates) {
        if (fs::exists(dir / L"nvngx_dlssg.dll", ec)) {
            return dir.wstring();
        }
    }
    const std::wstring core = NgxCoreDirectory();
    if (!core.empty() && fs::exists(fs::path(core) / L"nvngx_dlssg.dll", ec)) {
        return core;
    }
    return {};
}

bool CopyMissingFile(const fs::path& source, const fs::path& destination,
                     std::string& detail) {
    std::error_code ec;
    if (fs::exists(destination, ec)) {
        return true;
    }
    if (!fs::exists(source, ec)) {
        detail = "missing " + Narrow(source.wstring());
        return false;
    }
    fs::create_directories(destination.parent_path(), ec);
    if (ec) {
        detail = "cannot create " + Narrow(destination.parent_path().wstring()) +
                 ": " + ec.message();
        return false;
    }
    fs::copy_file(source, destination, fs::copy_options::none, ec);
    if (ec) {
        detail = "cannot copy " + Narrow(source.filename().wstring()) + ": " +
                 ec.message();
        return false;
    }
    return true;
}

bool Sha256File(const fs::path& path, std::string& hex, std::string& detail) {
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_READ,
                                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        detail = "cannot open " + Narrow(path.wstring()) + " (error " +
                 std::to_string(::GetLastError()) + ")";
        return false;
    }
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    std::vector<unsigned char> object;
    std::vector<unsigned char> digest;
    bool ok = false;
    do {
        if (!BCRYPT_SUCCESS(::BCryptOpenAlgorithmProvider(
                &alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
            detail = "cannot open SHA-256 provider";
            break;
        }
        DWORD object_bytes = 0;
        DWORD digest_bytes = 0;
        DWORD written = 0;
        if (!BCRYPT_SUCCESS(::BCryptGetProperty(
                alg, BCRYPT_OBJECT_LENGTH,
                reinterpret_cast<PUCHAR>(&object_bytes), sizeof(object_bytes),
                &written, 0)) ||
            !BCRYPT_SUCCESS(::BCryptGetProperty(
                alg, BCRYPT_HASH_LENGTH,
                reinterpret_cast<PUCHAR>(&digest_bytes), sizeof(digest_bytes),
                &written, 0))) {
            detail = "cannot query SHA-256 sizes";
            break;
        }
        object.resize(object_bytes);
        digest.resize(digest_bytes);
        if (!BCRYPT_SUCCESS(::BCryptCreateHash(alg, &hash, object.data(),
                                               object_bytes, nullptr, 0, 0))) {
            detail = "cannot create SHA-256 hash";
            break;
        }
        std::vector<unsigned char> buffer(1u << 20);
        for (;;) {
            DWORD read = 0;
            if (!::ReadFile(file, buffer.data(),
                            static_cast<DWORD>(buffer.size()), &read, nullptr)) {
                detail = "cannot read " + Narrow(path.wstring()) + " (error " +
                         std::to_string(::GetLastError()) + ")";
                break;
            }
            if (read == 0) {
                ok = true;
                break;
            }
            if (!BCRYPT_SUCCESS(::BCryptHashData(hash, buffer.data(), read, 0))) {
                detail = "cannot hash " + Narrow(path.wstring());
                break;
            }
        }
        if (!ok) {
            break;
        }
        if (!BCRYPT_SUCCESS(::BCryptFinishHash(hash, digest.data(), digest_bytes, 0))) {
            detail = "cannot finish SHA-256 hash";
            ok = false;
            break;
        }
        static const char* kHex = "0123456789abcdef";
        hex.resize(static_cast<std::size_t>(digest_bytes) * 2u);
        for (DWORD i = 0; i < digest_bytes; ++i) {
            hex[static_cast<std::size_t>(i) * 2u] = kHex[digest[i] >> 4];
            hex[static_cast<std::size_t>(i) * 2u + 1u] = kHex[digest[i] & 0x0F];
        }
        detail.clear();
    } while (false);
    if (hash) {
        ::BCryptDestroyHash(hash);
    }
    if (alg) {
        ::BCryptCloseAlgorithmProvider(alg, 0);
    }
    ::CloseHandle(file);
    return ok;
}

bool WriteRuntimeManifest(const fs::path& target, std::string& detail) {
    const fs::path manifest = target / L"veyla-runtime-manifest.txt";
    std::error_code ec;
    fs::create_directories(target, ec);
    if (ec) {
        detail = "cannot create " + Narrow(target.wstring()) + ": " + ec.message();
        return false;
    }
    const fs::path temp = target / L"veyla-runtime-manifest.tmp";
    std::ofstream out(temp, std::ios::trunc);
    if (!out) {
        detail = "cannot write " + Narrow(temp.wstring());
        return false;
    }
    out << "VEYLA-AI-RUNTIME-MANIFEST 1\n";
    for (fs::recursive_directory_iterator it(target, ec), end; it != end;
         it.increment(ec)) {
        if (ec) {
            detail = "cannot enumerate " + Narrow(target.wstring()) + ": " +
                     ec.message();
            return false;
        }
        if (!it->is_regular_file(ec)) {
            continue;
        }
        const fs::path relative = fs::relative(it->path(), target, ec);
        if (ec) {
            continue;
        }
        const std::wstring name = it->path().filename().wstring();
        if (name == L"veyla-runtime.txt" ||
            name == L"veyla-runtime-manifest.txt" ||
            name == L"veyla-runtime-manifest.tmp" ||
            name.ends_with(L".ini") || name.ends_with(L".log") ||
            name.ends_with(L".bak") ||
            it->path().parent_path().filename() == L"logs") {
            continue;
        }
        std::string hash;
        std::string hash_detail;
        if (!Sha256File(it->path(), hash, hash_detail)) {
            detail = hash_detail;
            return false;
        }
        out << "file " << hash << " " << fs::file_size(it->path(), ec) << " "
            << relative.generic_string() << "\n";
        if (ec) {
            detail = "cannot size " + Narrow(it->path().wstring()) + ": " +
                     ec.message();
            return false;
        }
    }
    out.close();
    if (!out) {
        detail = "cannot close " + Narrow(temp.wstring());
        return false;
    }
    if (!::MoveFileExW(temp.c_str(), manifest.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        detail = "cannot activate runtime manifest (error " +
                 std::to_string(::GetLastError()) + ")";
        return false;
    }
    detail.clear();
    return true;
}

bool VerifyRuntimeManifest(const fs::path& target, std::string& detail) {
    const fs::path manifest = target / L"veyla-runtime-manifest.txt";
    std::ifstream in(manifest);
    if (!in) {
        detail = "missing runtime manifest";
        return false;
    }
    std::string line;
    if (!std::getline(in, line) ||
        line != "VEYLA-AI-RUNTIME-MANIFEST 1") {
        detail = "unsupported runtime manifest header";
        return false;
    }
    std::size_t files = 0;
    while (std::getline(in, line)) {
        if (line.empty()) {
            continue;
        }
        if (line.rfind("file ", 0) != 0) {
            detail = "malformed runtime manifest line";
            return false;
        }
        std::istringstream stream(line.substr(5));
        std::string hash;
        std::uint64_t bytes = 0;
        std::string relative;
        if (!(stream >> hash >> bytes)) {
            detail = "malformed runtime manifest file entry";
            return false;
        }
        std::getline(stream, relative);
        if (!relative.empty() && relative.front() == ' ') {
            relative.erase(relative.begin());
        }
        const fs::path path = target / fs::path(relative);
        std::error_code ec;
        if (!fs::exists(path, ec) || !fs::is_regular_file(path, ec)) {
            detail = "runtime file missing: " + relative;
            return false;
        }
        if (fs::file_size(path, ec) != bytes || ec) {
            detail = "runtime file size changed: " + relative;
            return false;
        }
        ++files;
    }
    if (files == 0) {
        detail = "runtime manifest contains no files";
        return false;
    }
    detail.clear();
    return true;
}

bool CopyTreeMissing(const fs::path& source, const fs::path& destination,
                     std::string& detail, bool overwrite = false) {
    std::error_code ec;
    if (!fs::exists(source, ec)) {
        return true;
    }
    for (fs::recursive_directory_iterator it(source, ec), end; it != end;
         it.increment(ec)) {
        if (ec) {
            detail = "cannot enumerate " + Narrow(source.wstring()) + ": " +
                     ec.message();
            return false;
        }
        if (!it->is_regular_file(ec)) {
            continue;
        }
        const fs::path relative = fs::relative(it->path(), source, ec);
        if (ec) {
            continue;
        }
        const std::wstring name = it->path().filename().wstring();
        if (name.ends_with(L".bak") ||
            name.ends_with(L".log") ||
            name == L"nr-worker.log") {
            continue;
        }
        if (it->path().parent_path().filename() == L"logs") {
            continue;
        }
        const fs::path target = destination / relative;
        // A proxy upgrade must replace the backend, kernels and runtime; a
        // stale 310.2.1 runtime beside a 0.4.x proxy silently selects the
        // generation-A path. Preserve the user's INI so multiplier choices
        // survive, and preserve all NR files by default.
        if (overwrite && target.extension() != L".ini" &&
            fs::exists(target, ec)) {
            fs::copy_file(it->path(), target,
                          fs::copy_options::overwrite_existing, ec);
            if (ec) {
                detail = "cannot replace " + Narrow(target.wstring()) + ": " +
                         ec.message();
                return false;
            }
            continue;
        }
        if (!CopyMissingFile(it->path(), target, detail)) {
            return false;
        }
    }
    return true;
}

bool RuntimeSourceRoot(const fs::path& source, fs::path* root, std::string& detail) {
    std::error_code ec;
    const fs::path candidates[] = {
        source,
        source / L"native",
        source / L"nr" / L"native",
        source / L"Veyla" / L"nr" / L"native",
    };
    for (const auto& candidate : candidates) {
        DlssgProxyLayout layout;
        if (fs::exists(candidate / L"nvngx_dlssnr.dll", ec) ||
            ResolveDlssgProxyLayout(candidate.wstring(), &layout) ||
            fs::exists(candidate / L"nvngx.dll", ec)) {
            *root = candidate;
            return true;
        }
    }
    detail = "no NeuralScreen/Neural Rendering runtime found under " +
             Narrow(source.wstring());
    return false;
}

}  // namespace

std::size_t SelectProxyCandidate(const std::vector<ProxyCandidate>& candidates) {
    return SelectProxyCandidateInternal(candidates);
}

bool ValidateAmd64Dll(const std::wstring& path, std::string& detail) {
    IMAGE_FILE_HEADER header{};
    const IMAGE_SECTION_HEADER* sections = nullptr;
    std::size_t section_count = 0;
    void* mapping = nullptr;
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE map = nullptr;
    std::uint64_t size = 0;
    if (!ReadPeHeaders(path, &header, &sections, &section_count, &mapping, &file, &map,
                       &size)) {
        detail = "not a valid PE32+ image: " + Narrow(path);
        return false;
    }
    const bool amd64 = header.Machine == IMAGE_FILE_MACHINE_AMD64;
    ClosePe(mapping, file, map);
    if (!amd64) {
        detail = "not an x64 DLL: " + Narrow(path);
        return false;
    }
    return true;
}

bool HasPeExport(const std::wstring& path, const char* name) {
    if (!name || !*name) {
        return false;
    }
    IMAGE_FILE_HEADER header{};
    const IMAGE_SECTION_HEADER* sections = nullptr;
    std::size_t section_count = 0;
    void* mapping = nullptr;
    HANDLE file = INVALID_HANDLE_VALUE;
    HANDLE map = nullptr;
    std::uint64_t size = 0;
    if (!ReadPeHeaders(path, &header, &sections, &section_count, &mapping, &file, &map,
                       &size)) {
        return false;
    }
    const auto* base = static_cast<const BYTE*>(mapping);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    const auto& directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    bool found = false;
    std::uint32_t offset = 0;
    if (directory.VirtualAddress && directory.Size &&
        RvaToFileOffset(sections, section_count, directory.VirtualAddress, &offset) &&
        RangeOk(offset, sizeof(IMAGE_EXPORT_DIRECTORY), size)) {
        const auto* exports =
            reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + offset);
        std::uint32_t names_offset = 0;
        if (exports->NumberOfNames < 65536 &&
            RvaToFileOffset(sections, section_count, exports->AddressOfNames,
                            &names_offset) &&
            RangeOk(names_offset, static_cast<std::uint64_t>(exports->NumberOfNames) * 4,
                    size)) {
            const auto* names = reinterpret_cast<const DWORD*>(base + names_offset);
            for (DWORD i = 0; i < exports->NumberOfNames && !found; ++i) {
                std::uint32_t name_offset = 0;
                if (!RvaToFileOffset(sections, section_count, names[i], &name_offset) ||
                    !RangeOk(name_offset, 1, size)) {
                    continue;
                }
                const char* text = reinterpret_cast<const char*>(base + name_offset);
                const std::size_t remaining = static_cast<std::size_t>(size - name_offset);
                const std::size_t length = strnlen(text, remaining);
                if (length != remaining && std::strcmp(text, name) == 0) {
                    found = true;
                }
            }
        }
    }
    ClosePe(mapping, file, map);
    return found;
}

bool ValidateProxyRuntime(const std::wstring& proxy_dir, std::string& detail) {
    DlssgProxyLayout layout;
    if (!ResolveDlssgProxyLayout(proxy_dir, &layout)) {
        detail = "missing fg\\version.dll or fg\\winmm.dll proxy layout";
        return false;
    }
    const fs::path fg(layout.root);
    const fs::path winmm(layout.dll);
    const fs::path ini = fg / L"dlssg_sm86.ini";
    const fs::path backend = fg / L"dlssg_sm86" / L"backend" / L"sm86_backend.dll";
    const fs::path kernels = fg / L"dlssg_sm86" / L"kernels" / L"fg_kernels.dll";
    const fs::path runtime = fg / L"dlssg_sm86" / L"runtime" / L"nvngx_dlssg.dll";
    std::error_code ec;
    for (const auto& required : {winmm, ini, backend, kernels, runtime}) {
        if (!fs::exists(required, ec)) {
            detail = "missing " + Narrow(required.wstring());
            return false;
        }
    }
    if (!ValidateAmd64Dll(winmm.wstring(), detail) ||
        !ValidateAmd64Dll(backend.wstring(), detail) ||
        !ValidateAmd64Dll(kernels.wstring(), detail) ||
        !ValidateAmd64Dll(runtime.wstring(), detail)) {
        return false;
    }
    if (!HasPeExport(winmm.wstring(), "DlssgProxy_Role")) {
        detail = Narrow(winmm.wstring()) + " does not export DlssgProxy_Role";
        return false;
    }
    int max_generated = 0;
    if (!ReadIniInt(ini, "FrameGeneration", "MaxGeneratedFrames", &max_generated) ||
        max_generated < 1 || max_generated > 5) {
        detail = "dlssg_sm86.ini MaxGeneratedFrames must be 1..5";
        return false;
    }
    detail.clear();
    return true;
}

bool ValidateNrRuntime(const std::wstring& nr_dir, std::string& detail) {
    const fs::path dir(nr_dir);
    const fs::path worker = dir / L"nvngx.dll";
    const fs::path nr = dir / L"nvngx_dlssnr.dll";
    std::error_code ec;
    if (!fs::exists(worker, ec)) {
        detail = "missing nvngx.dll";
        return false;
    }
    if (!fs::exists(nr, ec)) {
        detail = "missing nvngx_dlssnr.dll";
        return false;
    }
    if (!ValidateAmd64Dll(worker.wstring(), detail) ||
        !ValidateAmd64Dll(nr.wstring(), detail)) {
        return false;
    }
    const auto worker_size = fs::file_size(worker, ec);
    if (ec || worker_size < 64u * 1024u) {
        detail = "nvngx.dll is too small for the NeuralScreen worker";
        return false;
    }
    const auto nr_size = fs::file_size(nr, ec);
    if (ec || nr_size < 1u * 1024u * 1024u) {
        detail = "nvngx_dlssnr.dll is too small for the Neural Rendering runtime";
        return false;
    }
    detail.clear();
    return true;
}

AiRuntimeStatus InspectAiRuntime(const std::wstring& install_dir,
                                 const std::wstring& nr_override) {
    AiRuntimeStatus status;
    status.install_dir = install_dir;
    const fs::path install(install_dir);
    const std::vector<fs::path> candidates = Candidates(install, nr_override);
    bool proxy_present = false;
    bool nr_present = false;
    status.proxy.dir = FindProxyDir(candidates, &proxy_present);
    status.nr.dir = FindNrDir(candidates, &nr_present);
    status.dlssg_dir = FindDlssgDir(candidates);
    status.dlssg_present = !status.dlssg_dir.empty();

    std::error_code ec;
    const fs::path sr = install / L"nvngx_dlss.dll";
    if (fs::exists(sr, ec)) {
        status.sr_dir = install.wstring();
        status.dlss_sr_present = true;
    }

    status.proxy.present = proxy_present;
    if (proxy_present) {
        DlssgProxyLayout layout;
        const bool has_layout =
            ResolveDlssgProxyLayout(status.proxy.dir, &layout);
        status.proxy.modern =
            has_layout &&
            fs::path(layout.dll).filename().wstring() == L"version.dll";
        std::string detail;
        status.proxy.valid = ValidateProxyRuntime(status.proxy.dir, detail);
        status.proxy.error = status.proxy.valid ? std::string() : detail;
        status.proxy.version =
            FileVersion(has_layout ? fs::path(layout.dll)
                                   : fs::path(status.proxy.dir) / L"fg" /
                                         L"winmm.dll");
        const fs::path proxy_root =
            has_layout ? fs::path(layout.root)
                       : fs::path(status.proxy.dir) / L"fg";
        int max_generated = 0;
        if (ReadIniInt(proxy_root / L"dlssg_sm86.ini", "FrameGeneration",
                       "MaxGeneratedFrames", &max_generated)) {
            status.proxy.max_generated_frames = max_generated;
        }
    }

    status.nr.present = nr_present;
    if (nr_present) {
        std::string detail;
        status.nr.valid = ValidateNrRuntime(status.nr.dir, detail);
        status.nr.error = status.nr.valid ? std::string() : detail;
        status.nr.version = FileVersion(fs::path(status.nr.dir) / L"nvngx_dlssnr.dll");
    }

    const fs::path manifest_dir = install / L"nr" / L"native";
    status.runtime_manifest_present =
        fs::exists(manifest_dir / L"veyla-runtime-manifest.txt", ec);
    if (status.runtime_manifest_present) {
        status.runtime_manifest_ok =
            VerifyRuntimeManifest(manifest_dir, status.runtime_manifest_detail);
    }
    if (proxy_present && !status.proxy.valid) {
        status.detail = "proxy: " + status.proxy.error;
    } else if (nr_present && !status.nr.valid) {
        status.detail = "neural rendering: " + status.nr.error;
    } else if (status.runtime_manifest_present && !status.runtime_manifest_ok) {
        status.detail = "runtime integrity: " + status.runtime_manifest_detail;
    } else {
        status.detail = "AI runtimes discovered";
    }
    return status;
}

bool ImportAiRuntime(const std::wstring& source_dir, const std::wstring& install_dir,
                     std::string& detail) {
    const fs::path source(source_dir);
    fs::path root;
    if (!RuntimeSourceRoot(source, &root, detail)) {
        return false;
    }
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        detail = "runtime source does not exist: " + Narrow(source.wstring());
        return false;
    }
    const fs::path target = fs::path(install_dir) / L"nr" / L"native";
    DlssgProxyLayout proxy_layout;
    const bool has_proxy =
        ResolveDlssgProxyLayout(root.wstring(), &proxy_layout);
    const fs::path source_nr = root / L"nvngx_dlssnr.dll";
    const bool has_nr = fs::exists(source_nr, ec) &&
                        fs::exists(root / L"nvngx.dll", ec);
    if (!has_proxy && !has_nr) {
        detail = "source contains neither the SM86 proxy nor nvngx_dlssnr.dll";
        return false;
    }
    if (has_proxy) {
        std::string proxy_detail;
        if (!ValidateProxyRuntime(root.wstring(), proxy_detail)) {
            detail = "proxy validation failed: " + proxy_detail;
            return false;
        }
    }
    if (has_nr) {
        std::string nr_detail;
        if (!ValidateNrRuntime(root.wstring(), nr_detail)) {
            detail = "neural rendering validation failed: " + nr_detail;
            return false;
        }
    }
    fs::create_directories(target, ec);
    if (ec) {
        detail = "cannot create " + Narrow(target.wstring()) + ": " + ec.message();
        return false;
    }
    if (has_proxy) {
        // Normalize either the upstream 0.4.x root layout or Veyla's fg\
        // layout into <install>\nr\native\fg. Replace proxy binaries on an
        // upgrade but keep the user's INI.
        if (!CopyTreeMissing(fs::path(proxy_layout.root), target / L"fg", detail,
                             true)) {
            return false;
        }
        // Newer 0.4.x proxies redirect the NGX core's app-relative
        // nvngx_dlssg.dll request. Stage the bundled runtime beside the
        // application executables as well; this is the user-supplied feature
        // runtime, never a Veyla-bundled file.
        const fs::path proxy_runtime = fs::path(proxy_layout.root) /
                                       L"dlssg_sm86" / L"runtime" /
                                       L"nvngx_dlssg.dll";
        const fs::path staged_runtime = fs::path(install_dir) / L"nvngx_dlssg.dll";
        fs::copy_file(proxy_runtime, staged_runtime,
                      fs::copy_options::overwrite_existing, ec);
        if (ec) {
            detail = "cannot stage " + Narrow(proxy_runtime.wstring()) + ": " +
                     ec.message();
            return false;
        }
    }
    if (has_nr) {
        for (const wchar_t* name : {L"nvngx.dll", L"nvngx_dlssnr.dll",
                                    L"nvngx.dll_ns-forwarder.dll", L"Spout.dll",
                                    L"SpoutDX.dll", L"neuralscreen.ico"}) {
            if (!CopyMissingFile(root / name, target / name, detail)) {
                // Optional files are exactly that: the two required files were
                // validated above, so absence of a forwarder is not fatal.
                if (std::wstring(name) == L"nvngx.dll" ||
                    std::wstring(name) == L"nvngx_dlssnr.dll") {
                    return false;
                }
                detail.clear();
            }
        }
        if (!CopyTreeMissing(root / L"libraries", target / L"libraries", detail)) {
            return false;
        }
    }
    {
        std::ofstream marker(target / L"veyla-runtime.txt", std::ios::trunc);
        marker << "VEYLA-AI-RUNTIME 1\n";
        marker << "source=" << Narrow(root.wstring()) << "\n";
        marker << "proxy=" << (has_proxy ? 1 : 0) << "\n";
        marker << "neural_rendering=" << (has_nr ? 1 : 0) << "\n";
        marker << "installed=true\n";
    }
    std::string manifest_detail;
    if (!WriteRuntimeManifest(target, manifest_detail)) {
        detail = "runtime copied but integrity manifest failed: " +
                 manifest_detail;
        return false;
    }
    detail = "runtime installed to " + Narrow(target.wstring());
    return true;
}

bool AutoImportAiRuntime(const std::wstring& install_dir, std::string& detail) {
    const fs::path install(install_dir);
    std::error_code ec;
    std::vector<fs::path> sources;
    if (const wchar_t* env = _wgetenv(L"BRP_AI_RUNTIME_DIR")) {
        if (*env) {
            sources.emplace_back(env);
        }
    }
    sources.push_back(install / L"runtime-import");
    if (const wchar_t* appdata = _wgetenv(L"APPDATA")) {
        sources.push_back(fs::path(appdata) / L"BetterRemotePlayNext" / L"runtime-import");
    }
    sources.push_back(install / L"nr" / L"import");
    for (const auto& source : sources) {
        if (!fs::exists(source, ec)) {
            continue;
        }
        std::string import_detail;
        if (ImportAiRuntime(source.wstring(), install_dir, import_detail)) {
            detail = import_detail;
            return true;
        }
        detail = import_detail;
    }
    detail = "no runtime-import folder found";
    return false;
}

std::string RuntimeSummary(const AiRuntimeStatus& status) {
    std::ostringstream out;
    out << "proxy=" << (status.proxy.present ? (status.proxy.valid ? "ready" : "invalid")
                                              : "missing");
    if (!status.proxy.error.empty()) {
        out << " (" << status.proxy.error << ")";
    }
    out << "; nr=" << (status.nr.present ? (status.nr.valid ? "ready" : "invalid")
                                          : "missing");
    if (!status.nr.error.empty()) {
        out << " (" << status.nr.error << ")";
    }
    out << "; dlssg=" << (status.dlssg_present ? "present" : "missing");
    return out.str();
}

}  // namespace brp::media::runtime
