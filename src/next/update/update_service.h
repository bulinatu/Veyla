#pragma once

#include <atomic>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>

namespace brp::next {

enum class UpdatePhase {
    Idle,
    Checking,
    Available,
    Downloading,
    Ready,
    UpToDate,
    Error,
};

struct UpdateStatus {
    UpdatePhase phase = UpdatePhase::Idle;
    std::string version;      // release tag without the leading v
    std::string notes;        // release body, truncated for the panel
    std::string page_url;     // html_url of the release
    std::string asset_path;   // downloaded signed setup.exe, when Ready
    std::string error;
    double progress = 0.0;    // 0..1 while downloading
};

// GitHub Releases updater. The release carries a single-file setup executable
// and its detached signature (Veyla-<version>-setup.exe and .exe.sig). The
// shell verifies the signed hash, then starts the same setup in update mode;
// the setup itself is the only installation/update engine.
class UpdateService {
public:
    UpdateService();
    ~UpdateService();

    UpdateService(const UpdateService&) = delete;
    UpdateService& operator=(const UpdateService&) = delete;

    // Starts a background check. repo is "owner/name"; an empty repo reports a
    // configuration error instead of touching the network.
    void Check(const std::string& repo, bool include_prerelease,
               const std::string& current_version);

    // Downloads the asset found by Check(). Only valid in Available phase.
    void Download();

    // Spawns the updater for app_dir and returns true when it started. The
    // caller exits the shell right after this.
    bool Install(const std::filesystem::path& app_dir, unsigned long pid,
                 std::string& error);

    UpdateStatus Snapshot() const;
    bool Busy() const;

private:
    void JoinWorker();
    void RunCheck(std::string repo, bool include_prerelease, std::string current);
    void RunDownload(const std::string& url, const std::string& signature_url,
                     const std::string& version, long long expected,
                     long long signature_size);

    mutable std::mutex mutex_;
    UpdateStatus status_;
    std::string asset_url_;
    std::string asset_signature_url_;
    long long asset_size_ = 0;
    long long asset_signature_size_ = 0;
    std::string asset_signature_path_;
    std::thread worker_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> busy_{false};
};

bool VerifySignedUpdatePackage(const std::filesystem::path& setup, const std::filesystem::path& signature, const std::string& version, std::string& error);

// Shared, side-effect-free guard used by the engine's install-update command.
// Keeping the condition in one place lets the foundation tests cover every
// combination without starting a stream or a console.
constexpr bool UpdateInstallBlockedByActiveStream(bool streaming_present,
                                                  bool watching,
                                                  bool connected) {
    return streaming_present && (watching || connected);
}

std::string AppVersion();
std::string UpdateStateName(UpdatePhase phase);

}  // namespace brp::next
