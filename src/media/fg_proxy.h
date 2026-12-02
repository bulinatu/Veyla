// The bundled DLSSG-SM86 proxy raises the DLSS Frame Generation multiplier
// ceiling above 2x on Turing/Ampere/Ada and installs its SM75/SM86 kernels.
// It has to be mapped into the process before NGX is initialized, so the shell
// calls this during startup, before DLSS SR or DLSS-G touch the NGX core.
#pragma once

#include <string>

namespace brp::media {

// The proxy can be supplied in either Veyla's normalized layout
//   <dir>\fg\{version|winmm}.dll + dlssg_sm86.ini + dlssg_sm86\
// or the upstream 0.4.x layout
//   <dir>\{version|winmm}.dll + dlssg_sm86.ini + dlssg_sm86\
// ResolveProxyLayout validates that shape and returns the folder that owns
// the proxy DLL, INI, backend, kernels and runtime.
struct DlssgProxyLayout {
    bool valid = false;
    std::wstring root;
    std::wstring dll;
};

bool ResolveDlssgProxyLayout(const std::wstring& feature_dir,
                             DlssgProxyLayout* layout);

// feature_dir contains nvngx_dlssg.dll and the fg\winmm.dll proxy (usually
// <install>\nr\native). The engine already imports the system winmm.dll, and
// Windows de-duplicates modules by base name, so the proxy is loaded from a
// uniquely named copy in the same folder. Its INI, backend and runtime are
// resolved relative to that folder. Returns false with a printable reason when
// the proxy is absent or cannot be mapped; the caller should then keep the
// driver's 2x limit instead of offering 3x-6x.
bool LoadDlssgProxy(const std::wstring& feature_dir, std::string& detail);

// True after the proxy was mapped successfully in this process.
bool DlssgProxyLoaded();

// True once the proxy has actually loaded sm86_backend.dll (or written its
// per-process configuration log). Being mapped is not enough: the proxy's
// init-once can be left pending, in which case NGX Init would see an
// unpatched 310.9 runtime and return 0xBAD0000C.
bool DlssgProxyReady();

// Variant for callers that know the feature directory. Checks the proxy's
// per-process log beside fg\ as well as beside the executable.
bool DlssgProxyReadyIn(const std::wstring& feature_dir);

// Path of the module that was actually mapped (the original fg\winmm.dll, the
// renamed copy, or a writable cache copy).
const std::wstring& DlssgProxyPath();

// Last loader/readiness detail, retained so the worker can report it.
const std::string& DlssgProxyDetail();

// Wait up to timeout_ms for the backend handshake and report exactly what was
// found when it did not complete. Does not call winmm exports itself.
bool EnsureDlssgProxyReady(const std::wstring& feature_dir, int timeout_ms,
                           std::string& detail);

}  // namespace brp::media
