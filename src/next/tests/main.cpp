// Deterministic foundation tests. No framework: exit code 0 on success.
// Build target: brp_next_tests.

#include "app/app_host.h"
#include "app/navigation.h"
#include "app/runtime_settings.h"
#include "config/flat_json.h"
#include "config/profiles.h"
#include "config/settings.h"
#include "core/models.h"
#include "core/ai_selection.h"
#include "core/fg_ownership.h"
#include "diagnostics/metrics.h"
#include "../../diagnostics/frame_diag.h"
#include "../../media/ai_worker_ipc.h"
#include "../../media/cpu_frame_pool.h"
#include "../../media/decoder.h"
#include "../../media/gpu_frame_lease.h"
#include "../../session/adaptive.h"
#include "ui/theme.h"
#include "update/update_service.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <future>
#include <iostream>
#include <iterator>
#include <limits>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

bool saved_id_valid(const std::string& id);

void Expect(bool condition, const std::string& message) {
    if (condition) {
        std::cout << "  ok   " << message << "\n";
    } else {
        std::cout << "  FAIL " << message << "\n";
        ++g_failures;
    }
}

bool Near(double a, double b, double tolerance = 1e-6) {
    return std::abs(a - b) <= tolerance;
}

std::filesystem::path TempRoot() {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto root = std::filesystem::temp_directory_path() /
                      ("brp-next-tests-" + std::to_string(stamp));
    std::filesystem::create_directories(root);
    return root;
}

void TestFlatJson() {
    std::cout << "FlatJson\n";
    brp::next::FlatMap map;
    brp::next::FlatJson::PutString(map, "name", "PS5 \"Living Room\"\\den");
    brp::next::FlatJson::PutInt(map, "fps", 120);
    brp::next::FlatJson::PutBool(map, "hdr", true);
    brp::next::FlatJson::PutDouble(map, "opacity", 0.75);

    const std::string text = brp::next::FlatJson::Serialize(map);
    brp::next::FlatMap parsed;
    std::string error;
    Expect(brp::next::FlatJson::Parse(text, parsed, error), "serialize/parse succeeds");
    Expect(brp::next::FlatJson::GetString(parsed, "name", "") == "PS5 \"Living Room\"\\den",
           "string escaping round-trips");
    Expect(brp::next::FlatJson::GetInt(parsed, "fps", 0) == 120, "int round-trips");
    Expect(brp::next::FlatJson::GetBool(parsed, "hdr", false), "bool round-trips");
    Expect(Near(brp::next::FlatJson::GetDouble(parsed, "opacity", 0.0), 0.75, 1e-9),
           "double round-trips");

    brp::next::FlatMap legacy;
    const std::string json =
        "{ \"name\": \"PS5\", \"nested\": {\"a\": 1}, \"arr\": [1,2], \"fps\": 30 }";
    Expect(brp::next::FlatJson::Parse(json, legacy, error), "nested values are skipped");
    Expect(brp::next::FlatJson::GetInt(legacy, "fps", 0) == 30,
           "scalar after nested values is read");
}

void TestSettings() {
    std::cout << "Settings\n";
    brp::next::AppSettings settings;
    std::vector<std::string> warnings;
    std::vector<std::string> errors;
    settings.Validate(warnings, errors);
    Expect(errors.empty(), "defaults validate");

    // Logging is an explicit user choice; Debug/All (Trace) must survive load,
    // and the shell's "warn" value must map to Warning.
    brp::next::AppSettings log_settings;
    brp::next::FlatMap log_flat = brp::next::SettingsToFlat(log_settings);
    log_flat["advanced.log_level"] = brp::next::FlatValue{"debug", false};
    brp::next::SettingsFromFlat(log_flat, log_settings);
    Expect(log_settings.advanced.log_level == brp::next::LogLevel::Debug,
           "debug log level is honoured");
    log_flat["advanced.log_level"] = brp::next::FlatValue{"trace", false};
    brp::next::SettingsFromFlat(log_flat, log_settings);
    Expect(log_settings.advanced.log_level == brp::next::LogLevel::Trace,
           "trace log level is honoured");
    log_flat["advanced.log_level"] = brp::next::FlatValue{"warn", false};
    brp::next::SettingsFromFlat(log_flat, log_settings);
    Expect(log_settings.advanced.log_level == brp::next::LogLevel::Warning,
           "shell warn maps to warning");

    settings.streaming.fps = 10;
    settings.overlay.opacity = 2.0f;
    settings.Validate(warnings, errors);
    Expect(errors.size() >= 2, "invalid fps/opacity are errors");

    settings = brp::next::AppSettings{};
    settings.streaming.fps = 30;
    settings.ai.frame_generation = true;
    settings.ai.fg_backend = brp::next::AiBackend::DlssFg;
    warnings.clear();
    errors.clear();
    settings.Validate(warnings, errors);
    Expect(errors.empty(), "DLSS-G settings validate without a target");

    brp::next::FlatMap flat = brp::next::SettingsToFlat(settings);
    brp::next::AppSettings restored;
    brp::next::SettingsFromFlat(flat, restored);
    Expect(restored.streaming.fps == 30, "fps round-trips");
    Expect(restored.ai.fg_backend == brp::next::AiBackend::DlssFg,
           "backend round-trips");
    settings.ai.fg_multiplier = 4;
    brp::next::FlatMap mult_flat = brp::next::SettingsToFlat(settings);
    brp::next::AppSettings mult_restored;
    brp::next::SettingsFromFlat(mult_flat, mult_restored);
    Expect(mult_restored.ai.fg_multiplier == 4, "DLSS-G multiplier round-trips");
    mult_flat["ai.fg_multiplier"] = brp::next::FlatValue{"9", false};
    brp::next::SettingsFromFlat(mult_flat, mult_restored);
    Expect(mult_restored.ai.fg_multiplier == 6, "DLSS-G multiplier clamps to 6");
    settings.ai.fg_multiplier = 0;
    warnings.clear();
    errors.clear();
    settings.Validate(warnings, errors);
    Expect(errors.empty(), "DLSS-G auto multiplier validates");
    brp::next::FlatMap auto_flat = brp::next::SettingsToFlat(settings);
    brp::next::AppSettings auto_restored;
    brp::next::SettingsFromFlat(auto_flat, auto_restored);
    Expect(auto_restored.ai.fg_multiplier == 0,
           "DLSS-G auto multiplier round-trips");

    // Frame generation is paired with its own upscaler. A mixed pair is
    // dropped while loading, not handed to the engine.
    brp::next::AppSettings mixed;
    mixed.ai.sr_model = "fsr4";
    mixed.ai.frame_generation = true;
    mixed.ai.fg_backend = brp::next::AiBackend::DlssFg;
    warnings.clear();
    errors.clear();
    mixed.Validate(warnings, errors);
    Expect(!warnings.empty(), "mixed FG/SR pair warns");
    brp::next::FlatMap mixed_flat = brp::next::SettingsToFlat(mixed);
    brp::next::AppSettings mixed_restored;
    brp::next::SettingsFromFlat(mixed_flat, mixed_restored);
    Expect(mixed_restored.ai.fg_backend == brp::next::AiBackend::None,
           "DLSS-G is dropped on FSR SR");
    Expect(!mixed_restored.ai.frame_generation,
           "frame generation is off after the mixed pair is dropped");

    brp::next::AiSettings pair;
    pair.sr_model = "fsr4";
    pair.fg_backend = brp::next::AiBackend::FsrFg;
    Expect(pair.FgMatchesSr(false), "FSR-G matches FSR SR");
    pair.fg_backend = brp::next::AiBackend::DlssFg;
    Expect(!pair.FgMatchesSr(false), "DLSS-G is rejected on FSR SR");
    pair.sr_model = "auto";
    Expect(!pair.FgMatchesSr(false), "auto on AMD resolves to FSR and rejects DLSS-G");
    Expect(pair.FgMatchesSr(true), "auto on NVIDIA resolves to DLSS");

    brp::next::AppSettings fs;
    fs.display.fullscreen_on_play = false;
    brp::next::FlatMap fs_flat = brp::next::SettingsToFlat(fs);
    brp::next::AppSettings fs_restored;
    brp::next::SettingsFromFlat(fs_flat, fs_restored);
    Expect(!fs_restored.display.fullscreen_on_play,
           "fullscreen-on-play round-trips");
    Expect(restored.general.theme == brp::next::Theme::Dark, "theme default is dark");

    flat["streaming.fps"] = brp::next::FlatValue{"999", false};
    flat["overlay.opacity"] = brp::next::FlatValue{"5.0", false};
    brp::next::SettingsFromFlat(flat, restored);
    Expect(restored.streaming.fps == 240, "fps clamps to 240");
    Expect(Near(restored.overlay.opacity, 1.0, 1e-6), "opacity clamps to 1.0");
}

void TestVideoSettings() {
    std::cout << "Video settings\n";
    using namespace brp::next;

    const VideoSettings defaults;
    Expect(defaults.render_target == 0, "render target defaults to the window");
    Expect(defaults.sharpening == 10, "sharpening default is 10%");
    Expect(defaults.reflex == 0, "Reflex defaults to off");

    Expect(IsSupportedRenderTarget(0) && IsSupportedRenderTarget(1080) &&
               IsSupportedRenderTarget(1440) && IsSupportedRenderTarget(2160),
           "the four render targets are supported");
    Expect(!IsSupportedRenderTarget(720) && !IsSupportedRenderTarget(-1) &&
               !IsSupportedRenderTarget(123),
           "unsupported render targets are rejected");
    Expect(RenderTargetWidth(0) == 0 && RenderTargetHeight(0) == 0,
           "window target has no fixed pixel size");
    Expect(RenderTargetWidth(1080) == 1920 && RenderTargetHeight(1080) == 1080,
           "1080 target maps to 1920x1080");
    Expect(RenderTargetWidth(1440) == 2560 && RenderTargetHeight(1440) == 1440,
           "1440 target maps to 2560x1440");
    Expect(RenderTargetWidth(2160) == 3840 && RenderTargetHeight(2160) == 2160,
           "2160 target maps to 3840x2160");
    Expect(IsSupportedRenderTargetSize(0, 0) &&
               IsSupportedRenderTargetSize(1920, 1080) &&
               IsSupportedRenderTargetSize(2560, 1440) &&
               IsSupportedRenderTargetSize(3840, 2160),
           "supported target sizes are explicit");
    Expect(!IsSupportedRenderTargetSize(1280, 720) &&
               !IsSupportedRenderTargetSize(1920, 1440),
           "mismatched or unsupported target sizes are rejected");
    Expect(RenderTargetForResolution(Resolution::R1440) == 1440 &&
               RenderTargetForResolution(Resolution::Native) == 0,
           "legacy resolution maps to the same target ladder");

    AppSettings settings;
    settings.video.render_target = 1440;
    settings.video.sharpening = 37;
    settings.video.reflex = 2;
    FlatMap flat = SettingsToFlat(settings);
    Expect(flat.find("video.render_target") != flat.end(),
           "render target is persisted");
    Expect(flat.find("video.sharpening") != flat.end(),
           "sharpening is persisted");
    Expect(flat.find("video.reflex") != flat.end(), "Reflex mode is persisted");
    Expect(flat.find("video.output") == flat.end(),
           "the retired video.output key is not written");

    AppSettings restored;
    SettingsFromFlat(flat, restored);
    Expect(restored.video.render_target == 1440,
           "render target round-trips");
    Expect(restored.video.sharpening == 37, "sharpening round-trips");
    Expect(restored.video.reflex == 2, "Reflex mode round-trips");

    flat["video.render_target"] = FlatValue{"2", false};
    SettingsFromFlat(flat, restored);
    Expect(restored.video.render_target == 1440,
           "legacy render target index 2 maps to 1440p");
    flat["video.render_target"] = FlatValue{"720", false};
    SettingsFromFlat(flat, restored);
    Expect(restored.video.render_target == 0,
           "an unsupported persisted target falls back to the window");
    flat["video.sharpening"] = FlatValue{"900", false};
    flat["video.reflex"] = FlatValue{"9", false};
    SettingsFromFlat(flat, restored);
    Expect(restored.video.sharpening == 100, "sharpening clamps to 100");
    Expect(restored.video.reflex == 2, "Reflex clamps to the highest mode");
    flat["video.sharpening"] = FlatValue{"-5", false};
    flat["video.reflex"] = FlatValue{"-1", false};
    SettingsFromFlat(flat, restored);
    Expect(restored.video.sharpening == 0, "sharpening clamps to 0");
    Expect(restored.video.reflex == 0, "Reflex clamps to off");

    // The old output key is deliberately ignored: it had no renderer
    // consumer, and keeping it as an alias would silently change the AI
    // GPU-input decision at 2160p.
    flat["video.render_target"] = FlatValue{"0", false};
    flat["video.output"] = FlatValue{"2160p", false};
    SettingsFromFlat(flat, restored);
    Expect(restored.video.render_target == 0,
           "the retired output key cannot change the render target");
    Expect(restored.streaming.input == Resolution::Native,
           "video settings do not change the stream input resolution");
    Expect(!restored.ai.super_resolution,
           "video settings do not enable or disable SR");
    Expect(!restored.ai.frame_generation,
           "video settings do not enable or disable frame generation");

    AppSettings before;
    AppSettings after = before;
    after.video.sharpening = 50;
    Expect(ClassifySettingsChange(before, after) == ApplyScope::PipelineReconfiguration,
           "sharpening is a live pipeline reconfiguration");
    after = before;
    after.video.render_target = 1440;
    Expect(ClassifySettingsChange(before, after) == ApplyScope::PipelineReconfiguration,
           "render target is a live pipeline reconfiguration");
    after = before;
    after.video.reflex = 1;
    Expect(ClassifySettingsChange(before, after) == ApplyScope::PipelineReconfiguration,
           "Reflex mode is a live pipeline reconfiguration");
    Expect(ClassifySettingsChange(before, before) == ApplyScope::Immediate,
           "an unchanged video configuration is immediate");

    AppSettings invalid = before;
    invalid.video.render_target = 123;
    std::vector<std::string> warnings;
    std::vector<std::string> errors;
    invalid.Validate(warnings, errors);
    Expect(!errors.empty(), "an unsupported render target is rejected");
    invalid.video.render_target = 1440;
    errors.clear();
    invalid.Validate(warnings, errors);
    Expect(errors.empty(), "a supported render target validates");
}

void TestSettingsStore(const std::filesystem::path& root) {
    std::cout << "SettingsStore\n";
    const auto path = root / "settings.json";
    brp::next::SettingsStore store(path);
    brp::next::AppSettings settings;
    std::vector<std::string> warnings;
    Expect(store.Load(settings, warnings).ok(), "missing file loads defaults");
    settings.console.address = "192.168.1.21";
    settings.streaming.fps = 60;
    settings.video.render_target = 1440;
    settings.video.sharpening = 37;
    settings.video.reflex = 2;
    Expect(store.Save(settings).ok(), "save succeeds");

    brp::next::AppSettings loaded;
    warnings.clear();
    Expect(store.Load(loaded, warnings).ok(), "load succeeds");
    Expect(loaded.console.address == "192.168.1.21", "address persists");
    Expect(loaded.streaming.fps == 60, "fps persists");
    Expect(loaded.video.render_target == 1440,
           "render target survives a save/reload");
    Expect(loaded.video.sharpening == 37,
           "sharpening survives a save/reload");
    Expect(loaded.video.reflex == 2, "Reflex mode survives a save/reload");

    {
        std::ofstream broken(path, std::ios::trunc);
        broken << "{ not json";
    }
    const auto status = store.Load(loaded, warnings);
    Expect(!status.ok(), "broken JSON is reported");
}

void TestLegacyImport(const std::filesystem::path& root) {
    std::cout << "Legacy import\n";
    const auto path = root / "session.json";
    {
        std::ofstream file(path, std::ios::trunc);
        file << "{\n"
                "  \"name\": \"PS5\",\n"
                "  \"host\": \"192.168.1.21\",\n"
                "  \"width\": 1920,\n"
                "  \"height\": 1080,\n"
                "  \"fps\": 60,\n"
                "  \"neural_sr\": 1,\n"
                "  \"dlss_mode\": 5,\n"
                "  \"dlss_fg\": 2,\n"
                "  \"fg_engine\": 1,\n"
                "  \"fg_target\": 120,\n"
                "  \"rife_model\": 1,\n"
                "  \"rife_blend\": 20,\n"
                "  \"rife_safe_motion\": 0,\n"
                "  \"testing_log\": 1\n"
                "}\n";
    }
    brp::next::AppSettings imported;
    std::vector<std::string> warnings;
    const auto status = brp::next::ImportLegacySettings(path, imported, warnings);
    Expect(status.ok(), "legacy file imports");
    Expect(imported.console.address == "192.168.1.21", "host mapped");
    Expect(imported.streaming.input == brp::next::Resolution::R1080, "resolution mapped");
    Expect(imported.ai.super_resolution, "SR flag mapped");
    Expect(imported.ai.frame_generation, "FG flag mapped");
    Expect(imported.ai.fg_backend == brp::next::AiBackend::DlssFg,
           "legacy engine falls back to DLSS-G");
    Expect(imported.ai.fg_multiplier == 2, "DLSS-G multiplier mapped");
    Expect(imported.advanced.debug_log, "testing log mapped");
    Expect(!warnings.empty(), "import reports warnings");
}

void TestProfiles(const std::filesystem::path& root) {
    std::cout << "Profiles\n";
    brp::next::ProfileStore store(root / "profiles");
    brp::next::AppSettings settings;
    settings.streaming.fps = 60;
    settings.ai.super_resolution = true;

    brp::next::Profile created;
    Expect(store.Create("AI Ultra 4K", settings, created).ok(), "create profile");
    Expect(saved_id_valid(created.id), "profile id is safe");
    Expect(created.name == "AI Ultra 4K", "profile name kept");

    std::vector<brp::next::Profile> list;
    Expect(store.List(list).ok() && list.size() == 1, "list returns one profile");

    brp::next::Profile duplicate;
    Expect(store.Duplicate(created.id, "AI Ultra copy", duplicate).ok(),
           "duplicate profile");
    Expect(store.List(list).ok() && list.size() == 2, "duplicate is listed");
    Expect(duplicate.settings.ai.super_resolution, "duplicate carries settings");

    Expect(store.SetDefault(created.id).ok(), "set default");
    Expect(store.Get(created.id, duplicate).ok() && duplicate.is_default,
           "default flag persists");

    const auto export_path = root / "exported-profile.json";
    Expect(store.Export(created.id, export_path.string()).ok(), "export profile");
    brp::next::Profile imported;
    Expect(store.Import(export_path.string(), imported).ok(), "import profile");
    Expect(imported.name == "AI Ultra 4K", "import keeps name");
    Expect(store.Save(imported).ok(), "imported profile saves");

    Expect(store.Delete(created.id).ok(), "delete profile");
    Expect(store.List(list).ok() && list.size() == 2, "delete leaves imported + copy");
    bool has_default = false;
    for (const auto& profile : list) {
        has_default = has_default || profile.is_default;
    }
    Expect(has_default, "a default is reassigned after delete");
}

bool saved_id_valid(const std::string& id) {
    if (id.empty()) {
        return false;
    }
    for (const char c : id) {
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-')) {
            return false;
        }
    }
    return true;
}

void TestNavigation() {
    std::cout << "Navigation\n";
    brp::next::NavigationModel nav;
    Expect(nav.Current() == brp::next::Page::Home, "starts at Home");
    Expect(nav.Select(brp::next::Page::AiVideo), "select AI page");
    Expect(nav.Current() == brp::next::Page::AiVideo, "AI is current");
    Expect(nav.CanGoBack(), "history has Home");
    Expect(nav.Back() && nav.Current() == brp::next::Page::Home, "back returns Home");
    Expect(!nav.Select(brp::next::Page::Home), "selecting current is a no-op");
    nav.SetCollapsed(true);
    Expect(nav.Collapsed(), "collapsed state");
    Expect(nav.Find(brp::next::Page::Diagnostics) != nullptr, "page metadata exists");
}

void TestMetrics(const std::filesystem::path& root) {
    std::cout << "Metrics\n";
    brp::next::DiagnosticsCollector diagnostics;
    for (int i = 1; i <= 100; ++i) {
        diagnostics.AddFrame(static_cast<double>(i), 1.0, 2.0, 3.0, 4.0);
    }
    diagnostics.Tick(10.0);
    diagnostics.AddDropped(2);
    const auto snapshot = diagnostics.Snapshot();
    Expect(Near(snapshot.frame_p50_ms, 50.0, 1.0), "p50 is ~50");
    Expect(Near(snapshot.frame_p99_ms, 99.0, 1.0), "p99 is ~99");
    Expect(Near(snapshot.decode_ms, 1.0, 1e-9), "decode mean");
    Expect(snapshot.dropped_frames == 2, "dropped counter");

    const auto report = root / "report.txt";
    Expect(diagnostics.WriteReport(report.string()).ok(), "write report");
    std::ifstream file(report);
    std::string contents((std::istreambuf_iterator<char>(file)),
                         std::istreambuf_iterator<char>());
    Expect(contents.find("frame_p99_ms=") != std::string::npos, "report has p99");
}

void TestTheme() {
    std::cout << "Theme\n";
    const auto& dark = brp::next::ThemeFor(brp::next::Theme::Dark);
    const auto& light = brp::next::ThemeFor(brp::next::Theme::Light);
    Expect(dark.accent.r == 0xB0 && dark.accent.g == 0x72 && dark.accent.b == 0xFF,
           "dark accent is the PS5 purple");
    Expect(dark.background.r < dark.surface.r, "dark background is darker than surface");
    Expect(light.background.r > light.text.r, "light background is lighter than text");
    Expect(dark.sidebar_width > dark.sidebar_collapsed, "sidebar collapse is narrower");
    Expect(dark.space_xs < dark.space_sm && dark.space_sm < dark.space_md,
           "spacing scale is monotonic");
}

void TestHost(const std::filesystem::path& root) {
    std::cout << "AppHost\n";
    const auto dir = root / "host";
    std::filesystem::create_directories(dir);
    {
        std::ofstream legacy(dir / "legacy.json", std::ios::trunc);
        legacy << "{ \"name\": \"PS5\", \"host\": \"192.168.1.21\", \"fps\": 60, "
                  "\"neural_sr\": 1, \"dlss_fg\": 2, \"fg_engine\": 0 }";
    }
    brp::next::AppPaths paths;
    paths.settings_file = dir / "settings.json";
    paths.profiles_dir = dir / "profiles";
    paths.log_file = dir / "host.log";
    paths.legacy_settings = dir / "legacy.json";

    brp::next::AppHost host(paths);
    brp::next::StartupReport report;
    const auto status = host.Initialize(report);
    Expect(status.ok(), "host initializes");
    Expect(report.legacy_imported, "legacy profile imported on first run");
    Expect(host.Settings().console.address == "192.168.1.21", "legacy address available");
    Expect(host.Services().Get<brp::next::IConfigStore>() != nullptr,
           "config service registered");
    Expect(host.Services().Get<brp::next::ILogger>() != nullptr,
           "logger service registered");
    Expect(host.Navigation().Current() == brp::next::Page::Home, "navigation starts Home");

    auto bad = host.Settings();
    bad.streaming.fps = 10;
    Expect(!host.ApplySettings(bad).ok(), "invalid settings are rejected");

    auto good = host.Settings();
    good.general.theme = brp::next::Theme::Light;
    Expect(host.ApplySettings(good).ok(), "valid settings apply");
    Expect(host.Settings().general.theme == brp::next::Theme::Light, "theme applied");

    Expect(host.ResetSettings().ok(), "reset to defaults");
    Expect(host.Settings().general.theme == brp::next::Theme::Dark, "reset restores dark");

    host.Shutdown();
    Expect(std::filesystem::exists(paths.log_file), "log file created");
}

void TestAdaptiveBuffers() {
    using namespace brp::session;
    std::cout << "Adaptive buffers\n";
    Expect(ReceiveWindowBytes(10000) == 512u * 1024u,
           "low bitrate uses the 512 KB Wi-Fi floor");
    Expect(ReceiveWindowBytes(30000) == 600000u,
           "30 Mbps sizes to ~160 ms");
    Expect(ReceiveWindowBytes(75000) == 1500000u,
           "75 Mbps sizes to ~160 ms");
    Expect(ReceiveWindowBytes(1000000) == 4u * 1024u * 1024u,
           "pathological bitrate caps at 4 MB");
    Expect(ReceiveWindowBytes(0) == 512u * 1024u,
           "unknown/zero bitrate still gets the floor");
    const int rates[] = {10000, 30000, 50000, 75000, 100000, 200000};
    bool monotonic = true;
    for (int i = 1; i < 6; ++i) {
        monotonic = monotonic &&
                    ReceiveWindowBytes(rates[i]) >= ReceiveWindowBytes(rates[i - 1]);
    }
    Expect(monotonic, "window never shrinks as bitrate grows");
    Expect(EncodedQueueFrames(60, false) == 18,
           "60 fps keeps ~300 ms of compressed frames");
    Expect(EncodedQueueFrames(30, false) == 9,
           "30 fps keeps ~300 ms of compressed frames");
    Expect(EncodedQueueFrames(120, false) == 18,
           "120 fps follows the console's 60 fps stream cap");
    Expect(EncodedQueueFrames(24, false) == 9,
           "very low fps keeps the 30 fps queue");
    Expect(EncodedQueueFrames(60, true) == 24,
           "buffered mode adds headroom");
    Expect(AdaptiveZeroBuffer(1) == 0,
           "buffer 0 stays zero while the link is calm");
    Expect(AdaptiveZeroBuffer(2) == 1,
           "buffer 0 grows one frame after a loss/stall");
    Expect(BufferedQueueTarget(0, 1, 0) == 0,
           "buffer 0 keeps no steady-state spare");
    Expect(BufferedQueueTarget(0, 2, 0) == 1,
           "buffer 0 buys one temporary spare after a loss");
    Expect(BufferedQueueTarget(1, 1, 1) == 1,
           "buffer 1 keeps a one-frame target");
    Expect(BufferedQueueTarget(2, 1, 2) == 2,
           "a configured buffer is a floor for the target");
    Expect(std::abs(StaleDropThresholdMs(60) - 33.3333) < 0.01,
           "60 fps unique frames stay fresh for two intervals");
    Expect(std::abs(StaleDropThresholdMs(30) - 66.6666) < 0.01,
           "30 fps unique frames get the longer freshness window");
    Expect(IsFreshUniqueDrop(30.0, 60),
           "a 30 ms unique frame is still fresh at 60 fps");
    Expect(!IsFreshUniqueDrop(40.0, 60),
           "a 40 ms unique frame is stale at 60 fps");
    struct RepeatFrame {
        bool duplicate = false;
        bool near_duplicate = false;
    };
    const std::vector<RepeatFrame> mixed = {
        {false, false}, {true, false}, {false, false}, {false, true}};
    const auto exact_repeat = [](const RepeatFrame& frame) { return frame.duplicate; };
    const auto any_repeat = [](const RepeatFrame& frame) {
        return frame.duplicate || frame.near_duplicate;
    };
    Expect(FindRepeatedFrameIndex(mixed, exact_repeat) == 1,
           "a duplicate behind a unique frame is selected before the unique");
    Expect(FindRepeatedFrameIndex(mixed, any_repeat) == 1,
           "near-duplicate preference includes exact repeats");
    const std::vector<RepeatFrame> unique_only = {
        {false, false}, {false, false}, {false, false}};
    Expect(FindRepeatedFrameIndex(unique_only, any_repeat) == -1,
           "all-unique queues do not invent a repeat");
    const std::vector<RepeatFrame> burst = {
        {false, false}, {false, false}, {true, false}, {false, false}};
    Expect(FindRepeatedFrameIndex(burst, exact_repeat) == 2,
           "a burst trims the duplicate instead of the oldest unique");

    bool vp_failed = true;
    bool vp_logged = true;
    brp::media::ResetVideoProcessorAttempt(vp_failed, vp_logged);
    Expect(!vp_failed && !vp_logged,
           "decoder restart clears the video-processor failure latch");

    double phase = 0.0;
    Expect(!PacerFrameDue(phase, 0.010, 60.0),
           "a 10 ms tick is before the first 60 fps source slot");
    Expect(PacerFrameDue(phase, 0.010, 60.0),
           "the next tick releases one source frame");
    Expect(std::abs(phase - 0.2) < 1e-9,
           "pacer phase advances by real elapsed time");
    phase = 3.0;
    Expect(PacerFrameDue(phase, 0.0, 60.0),
           "a missed deadline still releases at most one frame");
    Expect(phase <= 1.0, "a long stall cannot build a catch-up burst");

    EncodedBufferPool pool(2);
    Expect(pool.Take().empty(), "empty encoded pool hands out no buffer");
    std::vector<std::uint8_t> first;
    first.resize(4096);
    const std::size_t capacity = first.capacity();
    pool.Give(std::move(first));
    std::vector<std::uint8_t> reused = pool.Take();
    Expect(reused.capacity() >= capacity, "encoded buffer capacity is reused");
    Expect(pool.reused() == 1, "encoded buffer reuse is counted");
    pool.Give(std::move(reused));
    for (int i = 0; i < 4; ++i) {
        std::vector<std::uint8_t> extra;
        extra.resize(128);
        pool.Give(std::move(extra));
    }
    Expect(pool.free_count() <= 2, "encoded buffer pool stays bounded");
}

}  // namespace

void TestFrameDiag() {
    using namespace brp::session;
    std::cout << "Frame delivery diagnostics\n";
    Expect(QueuePressureObserved(2) == false,
           "two-frame queue is below the pressure threshold");
    Expect(QueuePressureObserved(3) == true,
           "three-frame queue is a pressure event");
    Expect(FrameAgeMs(100.0, 140.0) == 40.0, "frame age is now minus decode time");
    Expect(FrameAgeMs(140.0, 100.0) == 0.0, "future timestamps clamp to zero");

    brp::diag::Histogram histogram;
    Expect(histogram.Percentile(0.95) == 0.0 && histogram.Count() == 0,
           "empty histogram reports zero");
    for (int i = 1; i <= 100; ++i) {
        histogram.Add(static_cast<double>(i));
    }
    Expect(histogram.Count() == 100, "histogram counts every sample");
    Expect(Near(histogram.Mean(), 50.5, 0.001), "histogram mean is exact");
    Expect(histogram.Max() == 100.0, "histogram keeps the exact maximum");
    Expect(histogram.Percentile(0.50) >= 49.0 && histogram.Percentile(0.50) <= 52.0,
           "p50 lands on the median bin");
    Expect(histogram.Percentile(0.95) >= 94.0 && histogram.Percentile(0.95) <= 96.0,
           "p95 lands on the 95th sample");
    histogram.Add(500.0);
    Expect(histogram.Max() == 500.0 && histogram.Overflow() == 1,
           "overflow keeps the maximum without widening the bins");
    histogram.Add(std::numeric_limits<double>::max());
    Expect(histogram.Overflow() == 2,
           "extreme samples go to overflow without an out-of-range cast");
    histogram.Reset();
    Expect(histogram.Count() == 0 && histogram.Max() == 0.0,
           "histogram reset clears session state");

    brp::diag::Histogram zeros;
    zeros.Add(0.0);
    zeros.Add(0.0);
    Expect(zeros.Percentile(0.50) == 0.0 && zeros.Percentile(0.95) == 0.0 &&
               zeros.Max() == 0.0,
           "zero-sample percentiles never exceed the exact maximum");
    brp::diag::Histogram tiny;
    tiny.Add(0.01);
    tiny.Add(0.02);
    Expect(tiny.Percentile(0.95) <= tiny.Max(),
           "percentiles are bounded by the exact maximum");

    brp::diag::PresenterDiag presenter;
    presenter.wait_gpu.Add(1.5);
    presenter.wait_gpu.Add(3.5);
    presenter.last_wait_gpu_ms = 3.5;
    Expect(presenter.wait_gpu.Count() == 2 && presenter.last_wait_gpu_ms == 3.5,
           "presenter diagnostic keeps stage samples and last wait");
    presenter.Reset();
    Expect(presenter.wait_gpu.Count() == 0 && presenter.present_calls == 0,
           "presenter diagnostic reset clears counters");
}

void TestFgPacerTiming() {
    using namespace brp::session;
    std::cout << "FG pacer timing\n";

    Expect(Near(FgPairContentFps(30.0, 33.333), 30.0, 0.01),
           "stable 30 fps keeps the 30 fps pair grid");
    Expect(Near(FgPairContentFps(30.0, 16.667), 60.0, 0.01),
           "a 60 fps unique interval raises the pair rate");
    Expect(Near(FgPairContentFps(60.0, 33.333), 60.0, 0.01),
           "a measured 60 fps average is not lowered by one slow interval");
    Expect(Near(FgPairContentFps(30.0, 0.0), 30.0, 0.01),
           "an invalid interval keeps the average");
    Expect(Near(FgPairContentFps(30.0, 100.0), 30.0, 0.01),
           "a long pause does not slow the pair grid");
    Expect(Near(FgPairIntervalSeconds(30.0, 16.667), 1.0 / 60.0, 0.0001),
           "pair interval is the inverse of the burst content rate");
    Expect(Near(FgStepMs(31.94, 2), 15.97, 0.001),
           "pair step formatting converts milliseconds once, not twice");
    Expect(Near(FgStepMs(1000.0 / 30.0, 4), 8.333, 0.001),
           "four-slot pair step is one quarter of the pair interval");
    Expect(Near(FgStepMs(31.94, 4) * 3.0, 23.955, 0.001),
           "last real offset for a 4-slot pair uses slots-1");
    Expect(Near(FgStepMs(0.0, 2), 0.0, 0.001),
           "an idle pair step is zero");

    Expect(Near(PacerBurstFps(30.0, 33.333), 30.0, 0.01),
           "stable 30 fps keeps the source phase on 30 fps");
    Expect(Near(PacerBurstFps(30.0, 16.667), 60.0, 0.01),
           "a 60 fps unique interval lifts the source phase");
    Expect(Near(PacerBurstFps(45.0, 22.222), 45.0, 0.01),
           "a 45 fps source is not held on the 30 fps phase grid");
    Expect(Near(PacerBurstFps(60.0, 33.333), 60.0, 0.01),
           "the source phase is never lowered below its base rate");

    FgBurstRate burst_rate;
    Expect(Near(burst_rate.Update(33.333, 30.0), 30.0, 0.01),
           "stable 30 fps does not trigger a burst");
    Expect(Near(burst_rate.Update(16.667, 30.0), 60.0, 0.01),
           "a short interval triggers a 60 fps burst");
    Expect(Near(burst_rate.Update(33.333, 30.0), 60.0, 0.01),
           "the burst survives the first slower interval");
    Expect(Near(burst_rate.Update(33.333, 30.0), 60.0, 0.01),
           "the burst survives the second slower interval");
    Expect(Near(burst_rate.Update(33.333, 30.0), 30.0, 0.01),
           "the burst releases after the hold window");
    Expect(Near(burst_rate.Update(16.667, 30.0), 60.0, 0.01),
           "a new short interval re-arms the burst");
    Expect(Near(burst_rate.Update(0.0, 30.0), 30.0, 0.01),
           "a pause or timestamp discontinuity clears the burst");

    Expect(SourceIntervalMs(0.0, 16.667) == 0.0,
           "source interval needs a previous decoded timestamp");
    Expect(Near(SourceIntervalMs(100.0, 116.667), 16.667, 0.001),
           "source interval is current minus previous decode time");
    Expect(SourceIntervalMs(100.0, 99.0) == 0.0,
           "a backward timestamp discontinuity is ignored");
    Expect(SourceIntervalMs(100.0, 1000.0) == 0.0,
           "a long timestamp gap is ignored");

    Expect(Near(FgOutputBase(-1.0, 10.0), 10.001, 0.0001),
           "first pair starts one ready-lead ahead");
    Expect(Near(FgOutputBase(10.004, 10.0), 10.004, 0.0001),
           "an on-time pair keeps the phase-locked base");
    Expect(Near(FgOutputBase(9.0, 10.0), 10.001, 0.0001),
           "a pair late by more than 5 ms re-anchors instead of accumulating debt");

    // Deterministic pacer model: arrivals are unique source frames. The queue
    // holds at most two frames, matching TakeFrameOrdered's emergency spare.
    auto simulate = [](const std::vector<double>& arrivals, double nominal_fps,
                       bool adapt, double completion_ms = 0.0) {
        struct Result {
            int submitted = 0;
            int rejected = 0;
            int max_queue = 0;
        } result;
        std::deque<double> queue;
        double next_pull = 0.0;
        double output_due = -1.0;
        double last_submitted = -1.0;
        double last_interval = 0.0;
        FgBurstRate burst_rate;
        std::size_t index = 0;
        const double end = arrivals.empty() ? 0.0 : arrivals.back() + 500.0;
        for (double t = 0.0; t <= end; t += 0.25) {
            while (index < arrivals.size() && arrivals[index] <= t + 1e-9) {
                queue.push_back(arrivals[index++]);
            }
            result.max_queue = std::max(result.max_queue,
                                        static_cast<int>(queue.size()));
            if (t + 1e-9 < next_pull || queue.empty()) {
                continue;
            }
            while (queue.size() > 2) {
                queue.pop_front();
                ++result.rejected;
            }
            const double decoded = queue.front();
            queue.pop_front();
            ++result.submitted;
            last_interval = SourceIntervalMs(last_submitted, decoded);
            last_submitted = decoded;
            const double content =
                adapt ? burst_rate.Update(last_interval, nominal_fps) : nominal_fps;
            const double interval = 1000.0 / content;
            output_due = FgOutputBase(output_due, t);
            // The real frame is the last item of a two-slot pair. The next
            // source pull happens when that real frame is presented, not at
            // the next pair's base.
            const double step = interval / 2.0;
            next_pull = std::max(t + 0.25, output_due + step + completion_ms);
            output_due = output_due + interval;
        }
        return result;
    };

    std::vector<double> stable30;
    std::vector<double> stable60;
    for (int i = 0; i < 120; ++i) {
        stable30.push_back(i * (1000.0 / 30.0));
    }
    for (int i = 0; i < 240; ++i) {
        stable60.push_back(i * (1000.0 / 60.0));
    }
    const auto s30 = simulate(stable30, 30.0, true);
    Expect(s30.rejected == 0 && s30.max_queue <= 2,
           "stable 30 fps source is presented without unique drops");
    const auto fixed60 = simulate(stable60, 30.0, false);
    const auto adapted60 = simulate(stable60, 30.0, true);
    Expect(fixed60.rejected > 0,
           "fixed 30 fps grid rejects unique frames from a 60 fps source");
    Expect(adapted60.rejected == 0 && adapted60.max_queue <= 2,
           "source-interval adaptation consumes a 60 fps source without drops");

    std::vector<double> burst;
    for (int i = 0; i < 18; ++i) {
        burst.push_back(i * (1000.0 / 30.0));
    }
    const double burst_start = burst.back() + 1000.0 / 60.0;
    for (int i = 1; i <= 18; ++i) {
        burst.push_back(burst_start + i * (1000.0 / 60.0));
    }
    double tail = burst.back();
    for (int i = 0; i < 18; ++i) {
        tail += 1000.0 / 30.0;
        burst.push_back(tail);
    }
    const auto fixed_burst = simulate(burst, 30.0, false);
    const auto adapted_burst = simulate(burst, 30.0, true);
    Expect(adapted_burst.rejected < fixed_burst.rejected,
           "a 30 fps stream with a 60 fps burst rejects fewer unique frames");
    Expect(adapted_burst.rejected <= 1 && adapted_burst.max_queue <= 2,
           "the burst transition costs at most one frame and the queue stays bounded");

    const auto delayed = simulate(stable60, 30.0, true, 8.0);
    Expect(delayed.submitted + delayed.rejected == static_cast<int>(stable60.size()),
           "delayed pair completion accounts for every unique source frame");
    Expect(delayed.max_queue <= 3,
           "delayed pair completion cannot grow the queue without bound");

    std::vector<double> variable;
    double variable_t = 0.0;
    for (int i = 0; i < 90; ++i) {
        variable_t += (i % 3 == 0) ? (1000.0 / 60.0) : (1000.0 / 30.0);
        variable.push_back(variable_t);
    }
    const auto variable_result = simulate(variable, 30.0, true);
    Expect(variable_result.submitted + variable_result.rejected ==
               static_cast<int>(variable.size()),
           "variable source intervals account for every unique frame");
    Expect(variable_result.max_queue <= 3,
           "variable source intervals keep the queue bounded");

    std::vector<double> late_decoder = stable30;
    late_decoder[10] += 10.0;
    const auto late_result = simulate(late_decoder, 30.0, true);
    Expect(late_result.submitted + late_result.rejected ==
               static_cast<int>(late_decoder.size()),
           "delayed decoder completion preserves frame accounting");
}

void TestCpuFramePool() {
    std::cout << "CpuFramePool\n";
    brp::media::CpuFramePool pool(2, 64);
    std::vector<std::uint8_t> initial(16, 0xAB);
    pool.Give(std::move(initial));

    auto held = pool.Acquire(16);
    Expect(held.size() == 16 && held[0] == 0xAB,
           "pool returns a reusable full-size frame buffer");
    auto missing = pool.Acquire(16);
    Expect(missing.empty(), "a buffer cannot be acquired twice");

    std::vector<std::uint8_t> fallback(16, 0xCD);
    pool.Give(std::move(fallback));
    auto second = pool.Acquire(16);
    Expect(second.size() == 16, "allocation fallback can be returned to the pool");
    held[0] = 0x11;
    second[0] = 0x22;
    pool.Give(std::move(held));
    pool.Give(std::move(second));

    auto x = pool.Acquire(16);
    auto y = pool.Acquire(16);
    Expect(x.size() == 16 && y.size() == 16, "two frames fit the bounded pool");
    auto stats = pool.Stats();
    Expect(stats.hits >= 4 && stats.misses >= 1, "pool hit and miss counters move");
    Expect(stats.retained_bytes <= 64, "retained pool bytes stay bounded");
    Expect(stats.free_buffers <= 2, "free-list count stays bounded");

    // A different logical size must not reuse a smaller buffer.
    auto wrong_size = pool.Acquire(32);
    Expect(wrong_size.empty(), "size change falls back instead of zero-filling a smaller block");

    // A one-slot pool under pressure must return empty rather than overwrite.
    brp::media::CpuFramePool tight(1, 16);
    tight.Give(std::vector<std::uint8_t>(16, 0x7));
    auto tight_a = tight.Acquire(16);
    auto tight_b = tight.Acquire(16);
    Expect(!tight_a.empty() && tight_b.empty(), "exhausted pool uses allocation fallback");
    std::vector<std::uint8_t> normal_allocation(16, 0x9);
    tight.Give(std::move(normal_allocation));
    tight.Give(std::move(tight_a));
    Expect(tight.Stats().free_buffers <= 1, "exhaustion cannot grow the free list");

    // Deterministic concurrent decoder/consumer access: no sleeps.
    brp::media::CpuFramePool concurrent(1, 64);
    concurrent.Give(std::vector<std::uint8_t>(16, 0x5A));
    std::promise<void> acquired;
    std::promise<void> release;
    auto acquired_future = acquired.get_future();
    auto release_future = release.get_future();
    std::thread worker([&]() {
        auto buffer = concurrent.Acquire(16);
        acquired.set_value();
        release_future.wait();
        concurrent.Give(std::move(buffer));
    });
    acquired_future.wait();
    auto blocked = concurrent.Acquire(16);
    Expect(blocked.empty(), "a concurrent holder prevents reuse");
    release.set_value();
    worker.join();
    auto after_release = concurrent.Acquire(16);
    Expect(!after_release.empty(), "the concurrent buffer is reusable after release");

    // Frame destruction and replacement return the vector to the pool.
    auto frame_pool = std::make_shared<brp::media::CpuFramePool>(2, 64);
    frame_pool->Give(std::vector<std::uint8_t>(16, 0x33));
    brp::media::DecodedFrame first;
    first.cpu_pool = frame_pool;
    first.rgba = frame_pool->Acquire(16);
    Expect(first.rgba.size() == 16, "decoded frame takes a pooled buffer");
    brp::media::DecodedFrame moved_frame = std::move(first);
    Expect(moved_frame.rgba.size() == 16 && first.rgba.empty(),
           "moving a decoded frame transfers the buffer");
    brp::media::DecodedFrame third;
    third = std::move(moved_frame);
    Expect(third.rgba.size() == 16, "move assignment preserves the buffer");
    third = brp::media::DecodedFrame{};
    Expect(frame_pool->Stats().free_buffers == 1,
           "frame replacement returns the buffer to the pool");

    // Queue trimming and shutdown both release without retaining active data.
    frame_pool->Give(std::vector<std::uint8_t>(16, 0x44));
    brp::media::DecodedFrame queued;
    queued.cpu_pool = frame_pool;
    queued.rgba = frame_pool->Acquire(16);
    std::deque<brp::media::DecodedFrame> queue;
    queue.push_back(std::move(queued));
    queue.pop_front();
    Expect(frame_pool->Stats().free_buffers >= 1, "queue trim returns its frame buffer");

    auto retained_before = frame_pool->Stats().free_buffers;
    frame_pool->Give(std::vector<std::uint8_t>(16, 0x66));
    auto outstanding = frame_pool->Acquire(16);
    frame_pool->Shutdown();
    Expect(frame_pool->Stats().free_buffers == 0,
           "shutdown releases the retained free list");
    Expect(retained_before > 0, "shutdown test had a retained buffer");
    frame_pool->Give(std::move(outstanding));
    Expect(frame_pool->Stats().free_buffers == 0 && frame_pool->Stats().drops >= 1,
           "a buffer returned after shutdown is freed, not retained");

    // A fresh pool after disconnect starts empty and is independent of the old
    // pool; no old vector can be reused by the new session.
    brp::media::CpuFramePool reconnected(1, 64);
    auto fresh = reconnected.Acquire(16);
    Expect(fresh.empty(), "reconnect starts with no borrowed buffers");

    // Application-level ownership accounting: a miss that the decoder fills by
    // allocating is a real live frame, not an invisible fallback.
    brp::media::CpuFramePool counted(2, 64);
    auto miss = counted.Acquire(16);
    Expect(miss.empty() && counted.Stats().misses == 1,
           "empty pool reports a miss");
    Expect(counted.Stats().outstanding == 0,
           "a miss alone is not yet a live frame");
    counted.NoteFallback(16);
    Expect(counted.Stats().fallbacks == 1 && counted.Stats().outstanding == 1 &&
               counted.Stats().outstanding_bytes == 16,
           "fallback allocation is counted as a live frame and bytes");
    counted.Give(std::vector<std::uint8_t>(16, 0x11));
    Expect(counted.Stats().outstanding == 0 && counted.Stats().outstanding_bytes == 0,
           "fallback storage returns to the pool");
    counted.Give(std::vector<std::uint8_t>(16, 0x22));
    auto hit = counted.Acquire(16);
    Expect(!hit.empty() && counted.Stats().hits == 1,
           "seeded pool provides a hit");
    Expect(counted.Stats().outstanding == 1 &&
               counted.Stats().peak_outstanding == 1 &&
               counted.Stats().peak_outstanding_bytes >= 16,
           "pool hit is counted in live and peak frames/bytes");
    counted.BeginAsync();
    Expect(counted.Stats().async_frames == 1 &&
               counted.Stats().peak_async_frames == 1,
           "async consumer ownership is counted separately");
    counted.Give(std::move(hit));
    counted.EndAsync();
    Expect(counted.Stats().outstanding == 0 && counted.Stats().async_frames == 0,
           "async completion returns the frame and clears async ownership");
    counted.Shutdown();
    counted.Give(std::vector<std::uint8_t>(16, 0x33));
    Expect(counted.Stats().post_shutdown_returns >= 1,
           "a buffer released after shutdown is recorded");
}

void TestAiWorkerIpc() {
    std::cout << "AiWorkerIpc\n";
    using namespace brp::media::aiipc;
    Message init = Make(MsgType::Init, 42, 7);
    Expect(Valid(init), "AI IPC message round-trips as valid");
    Expect(init.type == static_cast<std::uint16_t>(MsgType::Init),
           "AI IPC message type is preserved");
    Expect(init.session == 42 && init.frame_id == 7,
           "AI IPC session and frame identity are preserved");
    Expect(kMaxHandles == kFgHandles + kSrHandles,
           "AI IPC handle table covers FG and SR outputs");
    init.magic = 0;
    Expect(!Valid(init), "AI IPC rejects a wrong magic");
    init = Make(MsgType::Ready, 42);
    init.version = static_cast<std::uint16_t>(kVersion + 1);
    Expect(!Valid(init), "AI IPC rejects an unknown protocol version");
    init = Make(MsgType::Frame, 42, 9);
    init.i0 = kInputSlots - 1;
    init.i1 = 1920;
    init.i2 = 1080;
    Expect(init.i0 >= 0 && init.i0 < kInputSlots,
           "AI IPC frame slot stays inside the bounded ring");
}

void TestGpuFrameLeases() {
    std::cout << "GpuFrameLeases\n";
    brp::media::GpuFrameLeasePool pool(2);
    auto first = pool.TryAcquire();
    auto second = pool.TryAcquire();
    Expect(first && second, "two slots can be leased");
    Expect(!pool.TryAcquire(), "a third frame falls back instead of overwriting a slot");
    const int first_slot = first ? first->slot() : -1;
    const int second_slot = second ? second->slot() : -1;
    Expect(pool.outstanding_total() == 2, "both leases are counted");
    Expect(pool.peak_outstanding() == 2, "peak outstanding is measured");

    // Queue retention and presenter retention are separate shared_ptr copies.
    auto queued = first;
    first.reset();
    Expect(pool.ref_count(first_slot) == 1,
           "queue copy keeps the first slot leased");
    auto presented = queued;
    queued.reset();
    Expect(pool.ref_count(first_slot) == 1,
           "presenter copy still keeps the first slot leased");
    presented.reset();
    Expect(pool.ref_count(first_slot) == 0,
           "the slot becomes reusable only after the last consumer releases it");

    // Out-of-order release: the second slot can be reclaimed while the first
    // is still held by a presenter.
    auto third = pool.TryAcquire();
    Expect(third && third->slot() == first_slot,
           "the free slot is selected deterministically");
    second.reset();
    auto fourth = pool.TryAcquire();
    Expect(fourth && fourth->slot() == second_slot,
           "an out-of-order release frees its own slot");
    third.reset();
    fourth.reset();
    Expect(pool.outstanding_total() == 0, "all leases eventually release");

    // The lease owner keeps the texture ring alive beyond the decoder's own
    // reference, which is what makes disconnect/reconnect safe.
    auto owner = std::make_shared<int>(7);
    std::weak_ptr<int> weak_owner = owner;
    auto owner_lease = pool.TryAcquire(owner);
    owner.reset();
    Expect(!weak_owner.expired(),
           "the ring cannot be destroyed while a frame lease exists");
    owner_lease.reset();
    Expect(weak_owner.expired(), "the ring is destroyed after the final lease");
    Expect(pool.outstanding_total() == 0, "shutdown drain leaves no outstanding leases");
    Expect(pool.acquisitions() == pool.releases(),
           "every acquired lease has a matching release");
}

void TestAiSelection() {
    std::cout << "AI selection\n";
    using namespace brp::next;

    AiSettings ai;
    ai.super_resolution = true;
    ai.frame_generation = true;
    ai.fg_backend = AiBackend::DlssFg;

    Expect(GpuInputBackendEligible(ai, true, true, true, 0, false),
           "Auto resolves to DLSS and is GPU-input eligible on NVIDIA");
    ai.sr_model = "dlss";
    Expect(GpuInputBackendEligible(ai, true, true, true, 0, false),
           "explicit DLSS is GPU-input eligible on NVIDIA");
    ai.sr_model = "auto";
    Expect(!GpuInputBackendEligible(ai, false, true, true, 0, false),
           "Auto on non-NVIDIA does not force GPU input");
    ai.sr_model = "fsr4";
    Expect(!GpuInputBackendEligible(ai, true, true, true, 0, false),
           "FSR does not select the DLSS GPU-input path");
    ai.sr_model = "auto";
    ai.neural_render = true;
    Expect(!GpuInputBackendEligible(ai, true, true, true, 0, false),
           "NR keeps the CPU transport");
    ai.neural_render = false;
    Expect(!GpuInputBackendEligible(ai, true, true, true, 2160, false),
           "4K render target keeps the CPU transport");
    Expect(!GpuInputBackendEligible(ai, true, true, true, 0, true),
           "BRP_AI_GPU_INPUT=0 forces CPU fallback");
    Expect(!GpuInputBackendEligible(ai, true, false, true, 0, false),
           "missing DLSS SR runtime forces CPU fallback");
    Expect(!GpuInputBackendEligible(ai, true, true, false, 0, false),
           "missing DLSS-G runtime forces CPU fallback");

    Expect(GpuInputGeometryEligible(1920, 1080, 1920, 1080, 2560, 1440),
           "native SR input and 1440p output satisfy the GPU-input geometry");
    Expect(!GpuInputGeometryEligible(1280, 720, 1920, 1080, 2560, 1440),
           "downscaled SR input cannot use the decoder texture directly");
    Expect(!GpuInputGeometryEligible(1920, 1080, 1920, 1080, 3840, 2160),
           "4K output cannot use the 1440p GPU-input contract");
    Expect(!GpuInputGeometryEligible(0, 0, 1920, 1080, 2560, 1440),
           "invalid geometry is rejected");

    Expect(AiNeedsCpuPixels(ai, false), "CPU fallback requests CPU pixels");
    Expect(!AiNeedsCpuPixels(ai, true), "GPU input avoids the CPU pixel copy");

    Expect(!NrRuntimeUsable(false, false), "missing NR runtime is not usable");
    Expect(!NrRuntimeUsable(true, false), "present-but-invalid NR runtime is not usable");
    Expect(NrRuntimeUsable(true, true), "valid NR runtime is usable");

    AiSettings before;
    before.fg_multiplier = 2;
    AiSettings after = before;
    after.fg_multiplier = 4;
    Expect(!AiWorkerRestartRequired(before, after),
           "multiplier-only change does not restart the worker");
    after = before;
    after.sr_quality = 3;
    Expect(AiWorkerRestartRequired(before, after),
           "SR quality change still restarts the worker");
    after = before;
    after.neural_render = true;
    Expect(AiWorkerRestartRequired(before, after),
           "NR change still restarts the worker");
    after = before;
    after.fg_multiplier = 4;
    after.fg_backend = AiBackend::FsrFg;
    Expect(AiWorkerRestartRequired(before, after),
           "multiplier plus backend change still restarts the worker");
}

void TestFgOwnership() {
    std::cout << "FG output ownership\n";
    using brp::next::FgOwnershipLedger;
    const int fg = static_cast<int>(brp::media::aiipc::PairKind::FrameGeneration);
    const int sr = static_cast<int>(brp::media::aiipc::PairKind::SuperResolution);

    FgOwnershipLedger ledger;
    ledger.Acquire(0, fg);
    ledger.Acquire(0, fg);  // duplicate acquisition is idempotent
    ledger.Acquire(1, fg);
    Expect(ledger.size() == 2, "a repeated set acquisition is not double-counted");
    Expect(ledger.Owned(0, fg) && ledger.Owned(1, fg),
           "pending worker sets are tracked");

    const auto released = ledger.ReleaseAll();
    Expect(released.size() == 2, "reset releases every owned worker set");
    Expect(ledger.size() == 0 && !ledger.Owned(0, fg) && !ledger.Owned(1, fg),
           "reset leaves no owned worker sets");
    Expect(ledger.ReleaseAll().empty(), "a second reset cannot double-consume");

    ledger.Acquire(2, fg);
    Expect(ledger.Release(2, fg), "a specific set can be released once");
    Expect(!ledger.Release(2, fg), "a second release of the same set is rejected");

    // A live multiplier transition can reset more than once. Each acquisition
    // must be returned exactly once, and the same slot must be reusable after
    // the worker acknowledges it.
    for (int i = 0; i < 3; ++i) {
        ledger.Acquire(0, fg);
        const auto transition = ledger.ReleaseAll();
        Expect(transition.size() == 1, "consecutive transitions release one set");
        Expect(ledger.size() == 0, "consecutive transitions leave no leak");
    }
    ledger.Acquire(0, fg);
    Expect(ledger.Owned(0, fg), "a released output slot is reusable");

    // The FG and SR rings use different handle tables; the same numeric set
    // id must remain distinguishable.
    ledger.Acquire(0, fg);
    ledger.Acquire(0, sr);
    const auto both = ledger.ReleaseAll();
    Expect(both.size() == 2, "FG and SR ownership are tracked independently");

    // A reset with an in-flight output and pending frames must release the
    // union once; this mirrors the engine's delayed-fence reset ordering.
    ledger.Acquire(1, fg);
    ledger.Acquire(1, fg);
    const auto in_flight = ledger.ReleaseAll();
    Expect(in_flight.size() == 1, "in-flight and pending ownership are one set");
    Expect(ledger.size() == 0, "delayed reset leaves no unavailable output slot");
}

void TestUpdateStreamGuard() {
    using brp::next::UpdateInstallBlockedByActiveStream;
    Expect(!UpdateInstallBlockedByActiveStream(false, false, false),
           "update install is allowed when no stream exists");
    Expect(!UpdateInstallBlockedByActiveStream(false, true, false),
           "watching without a stream service cannot block an update");
    Expect(!UpdateInstallBlockedByActiveStream(false, false, true),
           "a disconnected stream service cannot block an update");
    Expect(!UpdateInstallBlockedByActiveStream(true, false, false),
           "update install is allowed while connected but not watching");
    Expect(UpdateInstallBlockedByActiveStream(true, true, false),
           "watching an active stream blocks update install");
    Expect(UpdateInstallBlockedByActiveStream(true, false, true),
           "a connected Remote Play session blocks update install");
    Expect(UpdateInstallBlockedByActiveStream(true, true, true),
           "watching a connected session blocks update install");
}

int main() {
    const auto root = TempRoot();
    std::cout << "Veyla foundation tests\n";
    TestFlatJson();
    TestSettings();
    TestVideoSettings();
    TestSettingsStore(root);
    TestLegacyImport(root);
    TestProfiles(root);
    TestNavigation();
    TestTheme();
    TestHost(root);
    TestMetrics(root);
    TestAdaptiveBuffers();
    TestFrameDiag();
    TestCpuFramePool();
    TestAiWorkerIpc();
    TestGpuFrameLeases();
    TestFgPacerTiming();
    TestAiSelection();
    TestFgOwnership();
    TestUpdateStreamGuard();

    std::error_code ec;
    std::filesystem::remove_all(root, ec);
    std::cout << (g_failures == 0 ? std::string("ALL PASS")
                                  : "FAILURES: " + std::to_string(g_failures))
              << "\n";
    return g_failures == 0 ? 0 : 1;
}
