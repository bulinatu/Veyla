// Fresh-profile lifecycle regression tests for StreamingService.
// No PS5, network, or GPU is required.

#include "streaming/streaming_service.h"

#include "app/app_host.h"
#include "session/streaming.h"
#include "config/settings.h"
#include "session/profile.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace brp::session {
struct StreamingTestPeer {
    static void AddFrame(Streaming& streaming, bool duplicate) {
        std::lock_guard<std::mutex> lock(streaming.frame_mutex_);
        media::DecodedFrame frame;
        frame.width = 1920;
        frame.height = 1080;
        frame.duplicate = duplicate;
        frame.decoded_ms = 1.0;
        streaming.frames_.push_back(std::move(frame));
    }

    static void SetCounters(Streaming& streaming, std::uint64_t received,
                            std::uint64_t submitted, std::uint64_t duplicates,
                            std::uint64_t unique_drops) {
        streaming.unique_received_total_.store(received);
        streaming.unique_submitted_total_.store(submitted);
        streaming.duplicate_drops_total_.store(static_cast<int>(duplicates));
        streaming.unique_drop_total_.store(unique_drops);
    }

    static void SetFailure(Streaming& streaming, const std::string& message) {
        std::lock_guard<std::mutex> lock(streaming.mutex_);
        streaming.state_.store(StreamState::Failed);
        streaming.message_ = message;
    }
};
}  // namespace brp::session

namespace brp::next {

class FakePairing final : public session::IPairing {
public:
    bool Start(const session::Profile& profile, uint32_t) override {
        started_profile_ = profile;
        state_ = session::PairState::Running;
        message_ = "Pairing...";
        credentials_ready_ = false;
        return start_ok_;
    }

    void Poll() override {}

    session::PairState state() const override { return state_; }
    std::string message() const override { return message_; }

    bool TakeCredentials(session::Credentials& out) override {
        if (!credentials_ready_) {
            return false;
        }
        out = credentials_;
        credentials_ready_ = false;
        return true;
    }

    void Cancel() override {
        state_ = session::PairState::Failed;
        message_ = "Registration cancelled";
        credentials_ready_ = false;
    }

    void CompleteSuccess(const session::Credentials& credentials) {
        credentials_ = credentials;
        credentials_ready_ = true;
        state_ = session::PairState::Success;
        message_ = "Paired successfully";
    }

    void CompleteFailure() {
        state_ = session::PairState::Failed;
        message_ = "Registration failed";
        credentials_ready_ = false;
    }

    const session::Profile& started_profile() const { return started_profile_; }
    void set_start_ok(bool ok) { start_ok_ = ok; }

private:
    session::PairState state_ = session::PairState::Idle;
    std::string message_;
    session::Credentials credentials_;
    session::Profile started_profile_;
    bool credentials_ready_ = false;
    bool start_ok_ = true;
};

// The production class intentionally keeps its transaction methods private.
// This peer exercises those paths without exposing them on the public API.
struct StreamingServiceTestPeer {
    static FakePairing* InstallFakePairing(StreamingService& service) {
        auto fake = std::make_unique<FakePairing>();
        FakePairing* raw = fake.get();
        std::lock_guard<std::mutex> lock(service.mutex_);
        service.pairing_ = std::move(fake);
        return raw;
    }

    static void SetPsnComplete(
        StreamingService& service,
        std::function<bool(const std::string&, session::PsnAccount&, std::string&)> fn) {
        service.psn_complete_ = std::move(fn);
    }

    static void SetHostProbe(
        StreamingService& service,
        std::function<bool(const std::string&, int)> fn) {
        service.host_probe_ = std::move(fn);
    }

    static void SetStartSession(
        StreamingService& service,
        std::function<bool(const session::Profile&, int, int, int, std::string&)> fn) {
        service.start_session_ = std::move(fn);
    }

    static void SetSessionCounters(StreamingService& service, long long q3_events,
                                   long long q3_fresh, long long q3_stale,
                                   long long q3_dup, int q3_peak) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        service.session_q3_events_ = q3_events;
        service.session_q3_fresh_ = q3_fresh;
        service.session_q3_stale_ = q3_stale;
        service.session_q3_duplicate_ = q3_dup;
        service.session_q3_peak_ = q3_peak;
    }

    static void SetSessionFailure(StreamingService& service,
                                  const std::string& message) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        brp::session::StreamingTestPeer::SetFailure(service.streaming_, message);
    }

    static void SetConnecting(StreamingService& service, bool connecting) {
        service.connecting_.store(connecting);
    }

    static void WaitConnect(StreamingService& service) {
        service.JoinConnect();
    }

    static std::uint64_t ConnectOperation(StreamingService& service) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        return service.connect_op_;
    }

    static void SetMessageForOperation(StreamingService& service,
                                       std::uint64_t operation,
                                       const std::string& text,
                                       const char* kind) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        if (service.connect_op_ == operation) {
            service.SetMessageLocked(text, kind);
        }
    }

    static bool BlocksConsoleChange(session::StreamState state, bool connecting) {
        return StreamingService::SessionBlocksConsoleChange(state, connecting);
    }

    static std::string PairingTarget(StreamingService& service) {
        std::lock_guard<std::mutex> lock(service.mutex_);
        return service.pairing_target_id_;
    }
};

}  // namespace brp::next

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

fs::path TempRoot() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = fs::temp_directory_path() /
                      ("veyla-streaming-profile-tests-" + std::to_string(stamp));
    fs::create_directories(root);
    return root;
}

brp::next::ConsoleCandidate Candidate(const std::string& address,
                                      const std::string& target_id,
                                      const std::string& name = "PS5 Test") {
    brp::next::ConsoleCandidate candidate;
    candidate.address = address;
    candidate.name = name;
    candidate.target_id = target_id;
    candidate.device_type = "PS5";
    return candidate;
}

brp::session::Credentials Credentials(std::uint8_t seed) {
    brp::session::Credentials credentials;
    credentials.rp_key[0] = seed;
    credentials.rp_key[15] = static_cast<std::uint8_t>(seed + 1);
    credentials.rp_regist_key[0] = static_cast<std::uint8_t>(seed + 2);
    credentials.rp_regist_key[15] = static_cast<std::uint8_t>(seed + 3);
    credentials.rp_key_type = 1;
    credentials.console_pin = 12345678;
    return credentials;
}

bool PairThroughPoll(brp::next::StreamingService& service,
                     const brp::session::Credentials& credentials) {
    auto* pairing =
        brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    if (!service.Pair(12345678).ok()) {
        return false;
    }
    pairing->CompleteSuccess(credentials);
    service.Poll();
    return service.Profile().credentials.present();
}

struct Paths {
    fs::path next;
    fs::path legacy;
};

Paths PathsFor(const fs::path& root, const std::string& name) {
    const fs::path dir = root / name;
    fs::create_directories(dir);
    return {dir / "session.json", dir / "legacy-session.json"};
}

void TestT01EmptyProfile(const fs::path& root) {
    std::cout << "T01 empty profile\n";
    const Paths paths = PathsFor(root, "t01");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(!service.profile_committed(), "empty profile is not committed");
    Expect(!service.ConnectReady(), "empty profile is not connect-ready");
    Expect(!service.Profile().has_console(), "empty profile has no console");
    Expect(!fs::exists(paths.next), "empty load does not create session.json");
}

void TestT02SuccessfulSelection(const fs::path& root) {
    std::cout << "T02 successful console selection\n";
    const Paths paths = PathsFor(root, "t02");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    const auto status =
        service.SetConsole(Candidate("192.0.2.10", "target-a", "PS5 A"));
    Expect(status.ok(), "SetConsole succeeds");
    Expect(service.profile_committed(), "selection commits the profile");
    Expect(service.Profile().host == "192.0.2.10", "host is active");
    Expect(service.Profile().target_id == "target-a", "target id is active");
    Expect(service.Profile().device_type == "PS5", "device type is active");
    Expect(!service.ConnectReady(), "selected but unpaired is not connect-ready");
    Expect(fs::exists(paths.next), "session.json exists after selection");

    brp::session::Profile persisted;
    std::string detail;
    Expect(brp::session::Load(paths.next.string(), persisted, detail),
           "committed profile reloads");
    Expect(persisted.host == "192.0.2.10", "persisted host matches");
    Expect(persisted.target_id == "target-a", "persisted target matches");
}

void TestT03FailedPersistence(const fs::path& root) {
    std::cout << "T03 failed selection persistence\n";
    const Paths paths = PathsFor(root, "t03");
    // A directory at the destination path makes the atomic replacement fail.
    fs::create_directory(paths.next);
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    const auto status =
        service.SetConsole(Candidate("192.0.2.11", "target-a", "PS5 A"));
    Expect(!status.ok(), "SetConsole reports save failure");
    Expect(!service.profile_committed(), "failed save does not commit");
    Expect(!service.Profile().has_console(), "failed save does not publish host");
    Expect(!service.ConnectReady(), "failed save is not connect-ready");
}

void TestT04PairingFailure(const fs::path& root) {
    std::cout << "T04 pairing failure\n";
    const Paths paths = PathsFor(root, "t04");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.12", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds before pairing");
    const auto status = service.Pair(1234);
    Expect(!status.ok(), "invalid/failed pairing is rejected");
    Expect(service.profile_committed(), "selection remains committed");
    Expect(!service.Profile().credentials.present(),
           "failed pairing leaves no credentials");
    Expect(!service.ConnectReady(), "failed pairing is not connect-ready");
}

void TestPairingFailureThroughPoll(const fs::path& root) {
    std::cout << "Pairing failure through Poll\n";
    const Paths paths = PathsFor(root, "pair-fail");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.13", "target-a", "PS5 A")).ok(),
           "selection succeeds");
    auto* pairing = brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    Expect(service.Pair(12345678).ok(), "pairing starts");
    const auto started = service.Snapshot();
    Expect(started.pairing_message == "Pairing...", "pairing progress is published");
    Expect(started.pairing_kind == "progress", "pairing progress is not a result");
    const std::uint64_t started_seq = started.pairing_seq;
    pairing->CompleteFailure();
    service.Poll();
    Expect(!service.Profile().credentials.present(),
           "failed pairing does not publish credentials");
    Expect(!service.ConnectReady(), "failed pairing is not connect-ready");
    const auto failed = service.Snapshot();
    Expect(failed.pairing_message == "Registration failed",
           "failed pairing message comes through Poll");
    Expect(failed.pairing_kind == "error", "failed pairing is marked error");
    Expect(failed.pairing_seq > started_seq,
           "failed pairing advances the operation sequence");
}

void TestT05PairingSuccess(const fs::path& root) {
    std::cout << "T05 pairing success\n";
    const Paths paths = PathsFor(root, "t05");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.13", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds before pairing");
    auto* pairing = brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    Expect(service.Pair(12345678).ok(), "pairing starts");
    const std::uint64_t started_seq = service.Snapshot().pairing_seq;
    pairing->CompleteSuccess(Credentials(10));
    service.Poll();
    Expect(service.profile_committed(), "profile stays committed");
    Expect(service.Profile().credentials.present(),
           "credentials are reflected in memory after Poll");
    Expect(service.ConnectReady(), "paired profile is connect-ready");
    const auto paired = service.Snapshot();
    Expect(paired.pairing_message == "Paired successfully",
           "successful pairing message is published");
    Expect(paired.pairing_kind == "success", "pairing success is marked success");
    Expect(paired.pairing_seq > started_seq,
           "pairing success advances the operation sequence");

    brp::session::Profile persisted;
    std::string detail;
    Expect(brp::session::Load(paths.next.string(), persisted, detail),
           "paired profile reloads");
    Expect(persisted.credentials.present(), "credentials persist");
    Expect(persisted.credentials.rp_key[0] == 10, "credential bytes persist");
}

void TestT06PairingPersistenceFailure(const fs::path& root) {
    std::cout << "T06 pairing persistence failure\n";
    const Paths paths = PathsFor(root, "t06");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.14", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds before pairing");
    auto* pairing = brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    Expect(service.Pair(12345678).ok(), "pairing starts");
    std::error_code ec;
    fs::remove(paths.next, ec);
    fs::create_directory(paths.next, ec);
    pairing->CompleteSuccess(Credentials(20));
    service.Poll();
    Expect(service.profile_committed(), "previous selection stays committed");
    Expect(!service.Profile().credentials.present(),
           "failed pairing save does not publish credentials");
    Expect(!service.ConnectReady(), "failed pairing save is not connect-ready");
}

void TestT07RestartReload(const fs::path& root) {
    std::cout << "T07 restart reload\n";
    const Paths paths = PathsFor(root, "t07");
    {
        brp::next::StreamingService service(paths.next, paths.legacy);
        service.Load();
        Expect(service
                   .SetConsole(Candidate("192.0.2.15", "target-a", "PS5 A"))
                   .ok(),
               "selection succeeds");
        auto* pairing =
            brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
        Expect(service.Pair(12345678).ok(), "pairing starts");
        pairing->CompleteSuccess(Credentials(30));
        service.Poll();
        Expect(service.Profile().credentials.present(), "pairing succeeds");
    }
    brp::next::StreamingService reloaded(paths.next, paths.legacy);
    reloaded.Load();
    Expect(reloaded.profile_committed(), "restart loads committed profile");
    Expect(reloaded.ConnectReady(), "restart profile is connect-ready");
    Expect(reloaded.Profile().host == "192.0.2.15", "restart keeps host");
    Expect(reloaded.Profile().target_id == "target-a", "restart keeps target");
    Expect(reloaded.Profile().credentials.present(), "restart keeps credentials");
}

void TestT08PsnCompletion(const fs::path& root) {
    std::cout << "T08 PSN completion\n";
    const Paths paths = PathsFor(root, "t08");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.16", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds");
    brp::next::StreamingServiceTestPeer::SetPsnComplete(
        service, [](const std::string&, brp::session::PsnAccount& account,
                    std::string&) {
            account.account_id = "account-id";
            account.numeric_id = "123456789";
            return true;
        });
    std::string detail;
    const auto status = service.CompletePsnLogin("redirect", detail);
    Expect(status.ok(), "PSN fields commit");
    Expect(service.Profile().psn_account_id == "account-id", "account id active");
    Expect(service.Profile().psn_numeric_id == "123456789", "numeric id active");

    brp::session::Profile persisted;
    std::string reload_detail;
    Expect(brp::session::Load(paths.next.string(), persisted, reload_detail),
           "PSN profile reloads");
    Expect(persisted.psn_account_id == "account-id", "account id persists");
    Expect(persisted.psn_numeric_id == "123456789", "numeric id persists");
}

void TestT09PsnPersistenceFailure(const fs::path& root) {
    std::cout << "T09 PSN persistence failure\n";
    const Paths paths = PathsFor(root, "t09");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.17", "target-a", "PS5 A"))
               .ok(),
           "selection succeeds");
    brp::next::StreamingServiceTestPeer::SetPsnComplete(
        service, [](const std::string&, brp::session::PsnAccount& account,
                    std::string&) {
            account.account_id = "account-id";
            account.numeric_id = "123456789";
            return true;
        });
    std::error_code ec;
    fs::remove(paths.next, ec);
    fs::create_directory(paths.next, ec);
    std::string detail;
    const auto status = service.CompletePsnLogin("redirect", detail);
    Expect(!status.ok(), "PSN save failure is reported");
    Expect(service.Profile().psn_account_id.empty(),
           "failed PSN save leaves old account id");
    Expect(service.Profile().psn_numeric_id.empty(),
           "failed PSN save leaves old numeric id");
}

void TestT10TargetChangeClearsCredentials(const fs::path& root) {
    std::cout << "T10 target change clears credentials\n";
    const Paths paths = PathsFor(root, "t10");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.18", "target-a", "PS5 A"))
               .ok(),
           "select console A");
    Expect(PairThroughPoll(service, Credentials(40)), "pair console A");
    Expect(service
               .SetConsole(Candidate("192.0.2.19", "target-b", "PS5 B"))
               .ok(),
           "select console B");
    Expect(service.Profile().host == "192.0.2.19", "host changes to B");
    Expect(service.Profile().target_id == "target-b", "target id changes to B");
    Expect(!service.Profile().credentials.present(),
           "A credentials are cleared");
    Expect(service.profile_committed(), "B selection is committed");
    Expect(!service.ConnectReady(), "B is not connect-ready until paired");
}

void TestT11SameTargetChangedIp(const fs::path& root) {
    std::cout << "T11 same target changed IP\n";
    const Paths paths = PathsFor(root, "t11");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.20", "target-a", "PS5 A"))
               .ok(),
           "select console A");
    Expect(PairThroughPoll(service, Credentials(50)), "pair console A");
    Expect(service
               .SetConsole(Candidate("192.0.2.21", "target-a", "PS5 A"))
               .ok(),
           "reselection at a new IP succeeds");
    Expect(service.Profile().host == "192.0.2.21", "host updates");
    Expect(service.Profile().credentials.present(),
           "credentials survive an IP-only change");
    Expect(service.ConnectReady(), "same paired target stays connect-ready");
}

void TestT12SelectionWhileConnecting(const fs::path& root) {
    std::cout << "T12 selection while connecting\n";
    const Paths paths = PathsFor(root, "t12");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.22", "target-a", "PS5 A"))
               .ok(),
           "initial selection succeeds");
    brp::next::StreamingServiceTestPeer::SetConnecting(service, true);
    const auto status =
        service.SetConsole(Candidate("192.0.2.23", "target-b", "PS5 B"));
    brp::next::StreamingServiceTestPeer::SetConnecting(service, false);
    Expect(!status.ok(), "selection while connecting is rejected");
    Expect(service.Profile().host == "192.0.2.22",
           "rejected selection leaves the committed console intact");
    Expect(brp::next::StreamingServiceTestPeer::BlocksConsoleChange(
               brp::session::StreamState::Connecting, false),
           "connecting state blocks console changes");
    Expect(brp::next::StreamingServiceTestPeer::BlocksConsoleChange(
               brp::session::StreamState::Streaming, false),
           "streaming state blocks console changes");
    Expect(!brp::next::StreamingServiceTestPeer::BlocksConsoleChange(
               brp::session::StreamState::Idle, false),
           "idle state allows console changes");
    Expect(brp::next::StreamingServiceTestPeer::BlocksConsoleChange(
               brp::session::StreamState::Idle, true),
           "connecting flag blocks console changes");
}

void TestT13PairingRace(const fs::path& root) {
    std::cout << "T13 pairing race\n";
    const Paths paths = PathsFor(root, "t13");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service
               .SetConsole(Candidate("192.0.2.24", "target-a", "PS5 A"))
               .ok(),
           "select console A");
    auto* pairing = brp::next::StreamingServiceTestPeer::InstallFakePairing(service);
    Expect(service.Pair(12345678).ok(), "pairing A starts");
    Expect(pairing->started_profile().host == "192.0.2.24",
           "pairing uses the selected host");
    Expect(service.SetConsole(Candidate("192.0.2.25", "target-b", "PS5 B")).ok(),
           "select console B while A pairing is pending");
    Expect(brp::next::StreamingServiceTestPeer::PairingTarget(service).empty(),
           "selection clears A's pending pairing target");
    // A late completion from the cancelled worker must not cross consoles.
    pairing->CompleteSuccess(Credentials(60));
    service.Poll();
    Expect(service.Profile().target_id == "target-b", "current target is still B");
    Expect(!service.Profile().credentials.present(),
           "A credentials are not applied to B");
    Expect(!service.ConnectReady(), "B remains unpaired");
}

void TestT14LegacyMigration(const fs::path& root) {
    std::cout << "T14 legacy migration\n";
    const Paths paths = PathsFor(root, "t14");
    brp::session::Profile legacy;
    legacy.name = "PS5 Legacy";
    legacy.device_type = "PS5";
    legacy.target_id = "target-legacy";
    legacy.host = "192.0.2.26";
    legacy.credentials = Credentials(70);
    std::string detail;
    Expect(brp::session::Save(legacy, paths.legacy.string(), detail),
           "legacy profile fixture saves");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.profile_committed(), "legacy profile loads committed");
    Expect(service.ConnectReady(), "legacy profile is connect-ready");
    Expect(service.Profile().host == "192.0.2.26", "legacy host loads");
    Expect(fs::exists(paths.next), "legacy profile is copied to next path");
}

void TestT15IncompleteProfile(const fs::path& root) {
    std::cout << "T15 incomplete profile\n";
    const Paths paths = PathsFor(root, "t15");
    {
        std::ofstream file(paths.next, std::ios::binary | std::ios::trunc);
    }
    {
        brp::next::StreamingService service(paths.next, paths.legacy);
        service.Load();
        Expect(!service.profile_committed(), "empty profile file is not committed");
        Expect(!service.ConnectReady(), "empty profile file is not connect-ready");
    }
    {
        std::ofstream file(paths.next, std::ios::binary | std::ios::trunc);
        file << "{ \"host\": \"192.0.2.99\"";
    }
    brp::next::StreamingService malformed(paths.next, paths.legacy);
    malformed.Load();
    Expect(!malformed.profile_committed(),
           "non-empty truncated profile is not committed");
    Expect(!malformed.ConnectReady(),
           "non-empty truncated profile is not connect-ready");
}

void TestConnectWithoutCredentials(const fs::path& root) {
    std::cout << "Connect without credentials\n";
    const Paths paths = PathsFor(root, "connect-empty");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.50", "target-a", "PS5 A")).ok(),
           "select unpaired console");
    int starts = 0;
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [&starts](const brp::session::Profile&, int, int, int, std::string&) {
            ++starts;
            return true;
        });
    brp::next::ConsoleSettings settings;
    const auto status = service.Connect(settings);
    Expect(!status.ok(), "connect without credentials is rejected");
    Expect(status.message().find("not paired") != std::string::npos,
           "connect reports the pairing requirement");
    Expect(starts == 0, "no session is attempted without credentials");
    const auto snapshot = service.Snapshot();
    Expect(!snapshot.connecting, "state stays idle");
    Expect(!snapshot.connected, "no connection is reported");
}

void TestConnectResultAndStaleMessage(const fs::path& root) {
    std::cout << "Connect result and stale message\n";
    const Paths paths = PathsFor(root, "connect-result");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.51", "target-a", "PS5 A")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(90)), "pair console");
    brp::next::StreamingServiceTestPeer::SetHostProbe(
        service, [](const std::string&, int) { return true; });
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [](const brp::session::Profile&, int, int, int, std::string& error) {
            error = "Remote Play on Console is already in use";
            return false;
        });
    brp::next::ConsoleSettings settings;
    Expect(service.Connect(settings).ok(), "connect request is accepted");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    auto snapshot = service.Snapshot();
    Expect(snapshot.message.find("already in use") != std::string::npos,
           "busy-console error is published");
    Expect(snapshot.message.find("releasing") != std::string::npos,
           "busy-console error includes an actionable retry hint");
    Expect(snapshot.retry_eligible, "busy console is marked retry-eligible");
    Expect(!snapshot.retry_hint.empty(), "retry hint is exposed separately");
    Expect(snapshot.message_kind == "error", "registration error is marked error");
    Expect(snapshot.message_seq > 0, "registration error has an ordering key");
    Expect(!snapshot.connecting, "failed registration leaves connecting false");
    Expect(!snapshot.connected, "failed registration is not a success");

    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [](const brp::session::Profile&, int, int, int, std::string&) {
            return true;
        });
    Expect(service.Connect(settings).ok(), "retry request is accepted");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    snapshot = service.Snapshot();
    Expect(!snapshot.retry_eligible, "successful retry clears retry eligibility");
    Expect(snapshot.retry_hint.empty(), "successful retry clears the retry hint");
    Expect(!snapshot.connected, "fake start still waits for a real stream");

    const std::uint64_t old_operation =
        brp::next::StreamingServiceTestPeer::ConnectOperation(service);
    brp::next::StreamingServiceTestPeer::SetMessageForOperation(
        service, old_operation, "Streaming 1920x1080@60", "success");
    snapshot = service.Snapshot();
    Expect(snapshot.message_kind == "success",
           "a later successful result is marked success");
    Expect(snapshot.message == "Streaming 1920x1080@60",
           "the success text is preserved");

    service.Disconnect();
    snapshot = service.Snapshot();
    Expect(snapshot.message == "Disconnected", "disconnect result is published");
    Expect(snapshot.message_kind == "info", "disconnect result is informational");
    const std::uint64_t disconnect_seq = snapshot.message_seq;
    brp::next::StreamingServiceTestPeer::SetMessageForOperation(
        service, old_operation, "stale failure from an older connect", "error");
    snapshot = service.Snapshot();
    Expect(snapshot.message == "Disconnected",
           "stale async result cannot overwrite the disconnect result");
    Expect(snapshot.message_seq == disconnect_seq,
           "stale async result does not advance the sequence");
}

void TestSettingsApplyFeedback(const fs::path& root) {
    std::cout << "Settings apply feedback\n";
    const auto dir = root / "settings-feedback";
    fs::create_directories(dir);
    brp::next::AppPaths paths;
    paths.settings_file = dir / "settings.json";
    paths.profiles_dir = dir / "profiles";
    paths.log_file = dir / "host.log";
    paths.legacy_settings = dir / "legacy.json";
    paths.session_file = dir / "session.json";

    brp::next::AppHost host(paths);
    brp::next::StartupReport report;
    Expect(host.Initialize(report).ok(), "app host initializes");
    const auto before = host.Settings();
    Expect(host.ApplySettings(before).ok(), "baseline settings save succeeds");

    auto changed = before;
    changed.general.theme = before.general.theme == brp::next::Theme::Dark
                                ? brp::next::Theme::Light
                                : brp::next::Theme::Dark;
    Expect(host.ApplySettings(changed).ok(), "settings apply succeeds");
    const auto committed = host.Settings();

#ifdef _WIN32
    const HANDLE lock = ::CreateFileW(paths.settings_file.wstring().c_str(),
                                      GENERIC_READ, 0, nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool locked = lock != INVALID_HANDLE_VALUE;
    Expect(locked, "settings file is held without sharing");
    auto rejected = committed;
    rejected.general.theme = committed.general.theme == brp::next::Theme::Dark
                                 ? brp::next::Theme::Light
                                 : brp::next::Theme::Dark;
    const auto failure = host.ApplySettings(rejected);
    if (locked) {
        ::CloseHandle(lock);
    }
    Expect(!failure.ok(), "locked settings save reports failure");
    Expect(host.Settings().general.theme == committed.general.theme,
           "failed apply keeps the previously committed settings");
    Expect(host.ApplySettings(rejected).ok(),
           "settings apply succeeds again after the lock is released");
    Expect(host.Settings().general.theme == rejected.general.theme,
           "the later apply is visible only after it commits");
#else
    (void)paths;
#endif
    host.Shutdown();
}

void TestManualHostOverride(const fs::path& root) {
    std::cout << "Manual host override\n";
    const Paths paths = PathsFor(root, "manual");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.40", "target-a", "PS5 A")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(80)), "pair console");

    Expect(service.SetManualHost("192.0.2.41").ok(), "manual host commits");
    Expect(service.Profile().host == "192.0.2.40",
           "manual host does not replace the selected host");
    Expect(service.Profile().use_manual_host, "manual host is explicit");
    Expect(service.ActiveHost() == "192.0.2.41", "active host is manual");
    Expect(service.ConnectReady(), "manual host remains connect-ready");
    const brp::next::ConsoleSettings mirror = service.ConsoleMirror();
    Expect(mirror.address == "192.0.2.41", "settings mirror uses active host");
    Expect(mirror.address_override, "settings mirror carries override flag");

    Expect(service.ClearManualHost().ok(), "clear manual host");
    Expect(service.ActiveHost() == "192.0.2.40",
           "clearing manual host returns to discovered host");
    Expect(!service.Profile().use_manual_host, "manual host flag clears");

    brp::next::ConsoleSettings saved_profile;
    saved_profile.name = "Saved profile";
    saved_profile.address = "198.51.100.77";
    saved_profile.manual_address = "198.51.100.77";
    saved_profile.address_override = true;
    brp::next::ApplyConsoleMirror(saved_profile, service.ConsoleMirror());
    Expect(saved_profile.address == "192.0.2.40",
           "applying a saved profile cannot change the active host");
    Expect(!saved_profile.address_override,
           "applying a saved profile clears a stale override mirror");
    Expect(saved_profile.manual_address == "198.51.100.77",
           "saved profile address remains only a candidate");

    std::error_code ec;
    fs::remove(paths.next, ec);
    fs::create_directory(paths.next, ec);
    Expect(!service.SetManualHost("192.0.2.99").ok(),
           "failed manual-host persistence is reported");
    Expect(service.ActiveHost() == "192.0.2.40",
           "failed manual-host persistence keeps the previous host");
    Expect(!service.Profile().use_manual_host,
           "failed manual-host persistence does not publish the candidate");
}

void TestMissingTargetIdentity(const fs::path& root) {
    std::cout << "Missing target identity\n";
    const Paths paths = PathsFor(root, "identity");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.42", "target-a", "PS5 A")).ok(),
           "select console A");
    Expect(PairThroughPoll(service, Credentials(81)), "pair console A");
    Expect(service.ConnectReady(), "console A starts connect-ready");

    Expect(service.SetConsole(Candidate("192.0.2.42", "", "PS5 unknown")).ok(),
           "selection without target id still commits");
    Expect(!service.Profile().credentials.present(),
           "uncertain identity does not inherit credentials");
    Expect(service.Profile().target_id.empty(),
           "uncertain identity clears the old target id");
    Expect(!service.ConnectReady(),
           "uncertain identity is not connect-ready");
}

void TestConnectUsesAuthoritativeHost(const fs::path& root) {
    std::cout << "Connect uses authoritative host\n";
    const Paths paths = PathsFor(root, "connect");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.43", "target-a", "PS5 A")).ok(),
           "select console A");
    Expect(PairThroughPoll(service, Credentials(82)), "pair console A");
    Expect(service.SetManualHost("192.0.2.44").ok(), "set manual host");

    std::string started_host;
    brp::next::StreamingServiceTestPeer::SetHostProbe(
        service, [](const std::string&, int) { return true; });
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [&started_host](const brp::session::Profile& profile, int, int, int,
                                 std::string& detail) {
            started_host = profile.host;
            detail = "fake start";
            return false;
        });

    brp::next::ConsoleSettings settings;
    settings.address = "198.51.100.9";
    settings.address_override = true;
    Expect(service.Connect(settings).ok(), "Connect accepts the committed profile");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    service.Disconnect();
    Expect(started_host == "192.0.2.44",
           "Connect uses the explicit manual host, not stale settings");
    Expect(service.Profile().host == "192.0.2.43",
           "manual override does not replace committed selection");

    Expect(service.ClearManualHost().ok(), "clear manual host");
    started_host.clear();
    Expect(service.Connect(settings).ok(), "Connect accepts discovered host");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    service.Disconnect();
    Expect(started_host == "192.0.2.43",
           "Connect uses the committed discovered host after clearing override");
}

void TestSavePreservesPreviousProfile(const fs::path& root) {
    std::cout << "Persistence replacement safety\n";
    const Paths paths = PathsFor(root, "persist");
    brp::session::Profile original;
    original.name = "PS5 Original";
    original.device_type = "PS5";
    original.target_id = "target-original";
    original.host = "192.0.2.30";
    std::string detail;
    Expect(brp::session::Save(original, paths.next.string(), detail),
           "original profile saves");

#ifdef _WIN32
    const HANDLE lock = ::CreateFileW(paths.next.wstring().c_str(), GENERIC_READ, 0,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                                      nullptr);
    const bool locked = lock != INVALID_HANDLE_VALUE;
    Expect(locked, "destination is held open without sharing");
    brp::session::Profile changed = original;
    changed.host = "192.0.2.31";
    const bool replaced = brp::session::Save(changed, paths.next.string(), detail);
    if (locked) {
        ::CloseHandle(lock);
    }
    Expect(!replaced, "replace fails while the destination is locked");

    brp::session::Profile reloaded;
    Expect(brp::session::Load(paths.next.string(), reloaded, detail),
           "original profile still loads");
    Expect(reloaded.host == "192.0.2.30", "failed replacement preserves the old profile");

    bool leftover = false;
    for (const auto& entry : fs::directory_iterator(paths.next.parent_path())) {
        if (entry.path().filename().string().rfind("session.json.tmp-", 0) == 0) {
            leftover = true;
        }
    }
    Expect(!leftover, "failed replacement cleans the temporary file");
#else
    (void)root;
#endif
}

void TestManualAddressOverrideSetting() {
    std::cout << "Manual address override setting\n";
    brp::next::AppSettings settings;
    settings.console.address = "192.0.2.27";
    settings.console.manual_address = "192.0.2.27";
    settings.console.address_override = true;
    const brp::next::FlatMap flat = brp::next::SettingsToFlat(settings);
    brp::next::AppSettings restored;
    brp::next::SettingsFromFlat(flat, restored);
    Expect(restored.console.address == "192.0.2.27",
           "active address persists");
    Expect(restored.console.manual_address == "192.0.2.27",
           "manual address candidate persists");
    Expect(restored.console.address_override,
           "manual override marker persists");

    // A pre-migration settings file has no manual_address or override key.
    // Its address must survive loading as a candidate, not be dropped.
    brp::next::FlatMap legacy;
    brp::next::FlatJson::PutString(legacy, "console.address", "192.0.2.28");
    brp::next::AppSettings old;
    brp::next::SettingsFromFlat(legacy, old);
    Expect(old.console.address == "192.0.2.28",
           "legacy console address survives loading");
    Expect(old.console.manual_address.empty(),
           "legacy address is not silently promoted to an override");
    Expect(!old.console.address_override,
           "legacy settings do not set a manual override");

    brp::next::ConsoleSettings migrated;
    migrated.address = "192.0.2.29";
    brp::next::MigrateConsoleSettings(migrated, "192.0.2.30", "", false);
    Expect(migrated.address == "192.0.2.30",
           "migration activates the committed host");
    Expect(migrated.manual_address == "192.0.2.29",
           "migration preserves the old address as a candidate");
    Expect(!migrated.address_override,
           "migration does not auto-enable the old address");

    brp::next::ConsoleSettings manual;
    manual.address = "192.0.2.31";
    brp::next::MigrateConsoleSettings(manual, "192.0.2.30", "192.0.2.32", true);
    Expect(manual.address == "192.0.2.32",
           "migration honors the committed manual host");
    Expect(manual.address_override,
           "migration mirrors the committed manual flag");
}

void TestTransportRecoveryCounters() {
    std::cout << "Transport recovery counters\n";
    brp::session::Streaming streaming;
    streaming.OnChiakiLog("FEC failed");
    streaming.OnChiakiLog("FEC failed, waiting for IDR frame");
    streaming.OnChiakiLog("still waiting for IDR frame, requested it again");
    const auto stats = streaming.ConsumeStats();
    Expect(stats.fec_failures == 2, "FEC failures are counted separately");
    Expect(stats.chiaki_idr_recoveries == 2,
           "chiaki IDR recovery is separate from Veyla IDR requests");
    Expect(stats.idr_requests == 0,
           "chiaki recovery does not become a Veyla IDR request");
}

}  // namespace

void TestSessionCountersReset(const fs::path& root) {
    std::cout << "Session counter reset\n";
    const Paths paths = PathsFor(root, "session-counter-reset");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.61", "reset", "PS5 Reset")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(60)), "pair console");
    brp::next::StreamingServiceTestPeer::SetHostProbe(
        service, [](const std::string&, int) { return true; });
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [](const brp::session::Profile&, int, int, int, std::string&) {
            return true;
        });
    brp::next::StreamingServiceTestPeer::SetSessionCounters(service, 91, 7, 5, 79, 8);
    brp::next::ConsoleSettings settings;
    Expect(service.Connect(settings).ok(), "connect request is accepted");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    const auto snapshot = service.Snapshot();
    Expect(snapshot.queue3_events == 0, "session q3 events reset on connect");
    Expect(snapshot.queue3_fresh_drops == 0, "session q3 fresh reset on connect");
    Expect(snapshot.queue3_stale_drops == 0, "session q3 stale reset on connect");
    Expect(snapshot.queue3_duplicate_drops == 0, "session q3 duplicate reset on connect");
    Expect(snapshot.queue_pressure_peak == 0, "session q3 peak reset on connect");
}

void TestAsyncBusyFailure(const fs::path& root) {
    std::cout << "Async busy-console failure\n";
    const Paths paths = PathsFor(root, "async-busy");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.62", "busy", "PS5 Busy")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(62)), "pair console");
    brp::next::StreamingServiceTestPeer::SetHostProbe(
        service, [](const std::string&, int) { return true; });
    brp::next::StreamingServiceTestPeer::SetStartSession(
        service, [](const brp::session::Profile&, int, int, int, std::string&) {
            return true;
        });
    brp::next::ConsoleSettings settings;
    Expect(service.Connect(settings).ok(), "connect request is accepted");
    brp::next::StreamingServiceTestPeer::WaitConnect(service);
    brp::next::StreamingServiceTestPeer::SetSessionFailure(
        service, "Session ended: Remote Play on Console is already in use");
    service.Poll();
    const auto snapshot = service.Snapshot();
    Expect(snapshot.state == "failed", "async IN_USE is reported as failed");
    Expect(snapshot.failure == "in_use", "async IN_USE has a stable failure kind");
    Expect(snapshot.retry_eligible, "async IN_USE allows a manual retry");
    Expect(!snapshot.auto_retry, "async IN_USE is not auto-retried");
    Expect(!snapshot.retry_hint.empty(), "async IN_USE exposes an actionable hint");
    service.Disconnect();
    const auto after = service.Snapshot();
    Expect(!after.retry_eligible && after.failure.empty(),
           "disconnect clears retry state");
}

void TestConnectWhileStarting(const fs::path& root) {
    std::cout << "Connect while starting is rejected\n";
    const Paths paths = PathsFor(root, "connect-starting");
    brp::next::StreamingService service(paths.next, paths.legacy);
    service.Load();
    Expect(service.SetConsole(Candidate("192.0.2.63", "starting", "PS5 Starting")).ok(),
           "select console");
    Expect(PairThroughPoll(service, Credentials(63)), "pair console");
    brp::next::StreamingServiceTestPeer::SetConnecting(service, true);
    brp::next::ConsoleSettings settings;
    const auto status = service.Connect(settings);
    Expect(!status.ok(), "second connect is rejected while worker is starting");
    Expect(status.message() == "session is already active",
           "second connect reports the active-session reason");
    brp::next::StreamingServiceTestPeer::SetConnecting(service, false);
}

void TestDiscardQueuedFrames() {
    std::cout << "Startup drain exclusion\n";
    brp::session::Streaming streaming;
    brp::session::StreamingTestPeer::SetCounters(streaming, 7, 4, 3, 2);
    brp::session::StreamingTestPeer::AddFrame(streaming, false);
    brp::session::StreamingTestPeer::AddFrame(streaming, true);
    brp::session::StreamingTestPeer::AddFrame(streaming, false);
    Expect(streaming.queue_depth() == 3, "pre-watch queue is populated");
    const std::uint64_t received = streaming.UniqueReceived();
    const std::uint64_t submitted = streaming.UniqueSubmitted();
    const std::uint64_t unique_drops = streaming.UniqueDrops();
    const int duplicates = streaming.DuplicateDrops();
    streaming.DiscardQueuedFrames();
    Expect(streaming.queue_depth() == 0, "pre-watch queue is discarded");
    Expect(streaming.UniqueDiscarded() == 2,
           "discard counts unique pre-watch frames separately");
    Expect(streaming.UniqueReceived() == received,
           "discard does not change unique-received totals");
    Expect(streaming.UniqueSubmitted() == submitted,
           "discard does not change unique-submitted totals");
    Expect(streaming.UniqueDrops() == unique_drops,
           "discard does not create unique rejects");
    Expect(streaming.DuplicateDrops() == duplicates,
           "discard does not create duplicate drops");
    streaming.DiscardQueuedFrames();
    Expect(streaming.queue_depth() == 0, "empty discard is idempotent");
}

int main() {
    const auto root = TempRoot();
    std::cout << "Veyla StreamingService profile transaction tests\n";
    TestT01EmptyProfile(root);
    TestT02SuccessfulSelection(root);
    TestT03FailedPersistence(root);
    TestT04PairingFailure(root);
    TestPairingFailureThroughPoll(root);
    TestT05PairingSuccess(root);
    TestT06PairingPersistenceFailure(root);
    TestT07RestartReload(root);
    TestT08PsnCompletion(root);
    TestT09PsnPersistenceFailure(root);
    TestT10TargetChangeClearsCredentials(root);
    TestT11SameTargetChangedIp(root);
    TestT12SelectionWhileConnecting(root);
    TestT13PairingRace(root);
    TestT14LegacyMigration(root);
    TestT15IncompleteProfile(root);
    TestManualHostOverride(root);
    TestMissingTargetIdentity(root);
    TestConnectUsesAuthoritativeHost(root);
    TestConnectWithoutCredentials(root);
    TestConnectResultAndStaleMessage(root);
    TestSettingsApplyFeedback(root);
    TestSavePreservesPreviousProfile(root);
    TestManualAddressOverrideSetting();
    TestTransportRecoveryCounters();
    TestSessionCountersReset(root);
    TestAsyncBusyFailure(root);
    TestConnectWhileStarting(root);
    TestDiscardQueuedFrames();

    std::error_code ec;
    fs::remove_all(root, ec);
    std::cout << (g_failures == 0 ? std::string("ALL PASS")
                                  : "FAILURES: " + std::to_string(g_failures))
              << "\n";
    return g_failures == 0 ? 0 : 1;
}
