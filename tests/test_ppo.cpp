// Standalone unit tests for ppo core (no LeviLamina dependency).
// Build: xmake build ppo_tests ; run: xmake run ppo_tests (or run the exe).
// Exit code: 0 = all pass, 1 = any failure.

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include <miniz.h>

#include "core/Config.h"
#include "core/AssetProbe.h"
#include "core/ExperimentTrial.h"
#include "core/FullRestackTrial.h"
#include "core/GlobalPackPolicy.h"
#include "core/ReloadRequestTrial.h"
#include "core/Manifest.h"
#include "core/PackImporter.h"
#include "core/AddrDiag.h"
#include "core/Resolve.h"
#include "core/SetStackTrace.h"
#include "core/UiPanel.h"
#include "core/OverlayLayout.h"
#include "core/ServerUiPolicy.h"

#include <set>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

static int g_pass = 0;
static int g_fail = 0;
static std::string g_current;

#define CHECK(cond)                                                                                           \
    do {                                                                                                      \
        if (!(cond)) {                                                                                        \
            ++g_fail;                                                                                         \
            std::cout << "  FAIL [" << g_current << ":" << __LINE__ << "]: " #cond "\n";                       \
        }                                                                                                     \
    } while (0)

#define CHECK_EQ(a, b)                                                                                        \
    do {                                                                                                      \
        if (!((a) == (b))) {                                                                                  \
            ++g_fail;                                                                                         \
            std::cout << "  FAIL [" << g_current << ":" << __LINE__ << "]: " #a " == " #b "\n";                \
        }                                                                                                     \
    } while (0)

static int g_testCount = 0;
void runTest(std::string const& name, std::function<void()> fn) {
    g_current = name;
    ++g_testCount;
    int before = g_fail;
    try {
        fn();
    } catch (std::exception const& e) {
        ++g_fail;
        std::cout << "  FAIL [" << name << "]: exception: " << e.what() << "\n";
    } catch (...) {
        ++g_fail;
        std::cout << "  FAIL [" << name << "]: unknown exception\n";
    }
    if (g_fail == before) {
        ++g_pass;
        std::cout << "  ok: " << name << "\n";
    } else {
        std::cout << "  FAILED: " << name << "\n";
    }
}

// ---------- helpers ----------

static fs::path g_root;

fs::path freshDir(std::string const& name) {
    static int n = 0;
    fs::path   p = g_root / (name + "_" + std::to_string(n++));
    std::error_code ec;
    fs::remove_all(p, ec);
    fs::create_directories(p, ec);
    return p;
}

std::string manifestText(
    std::string const& uuid,
    std::string const& versionJson, // e.g. "[1, 0, 0]" or "\"1.0.0\""
    std::string const& name,
    std::string const& minEngine = "[1, 21, 0]",
    std::string const& modules    = "resources"
) {
    std::string mods;
    if (modules == "resources") {
        mods = R"([{"type": "resources", "uuid": "00000000-0000-0000-0000-000000000001", "version": [1, 0, 0]}])";
    } else if (modules == "data-only") {
        mods = R"([{"type": "data", "uuid": "00000000-0000-0000-0000-000000000001", "version": [1, 0, 0]}])";
    } else {
        mods = modules;
    }
    return std::string(R"({"format_version": 2, "header": {"name": ")") + name + R"(", "uuid": ")" + uuid
         + R"(", "version": )" + versionJson + R"(, "min_engine_version": )" + minEngine + R"(}, "modules": )"
         + mods + "}";
}

bool writeZip(fs::path const& zipPath, std::vector<std::pair<std::string, std::string>> const& files) {
    mz_zip_archive zip{};
    memset(&zip, 0, sizeof(zip));
    if (!mz_zip_writer_init_file(&zip, zipPath.string().c_str(), 0)) return false;
    bool ok = true;
    for (auto const& [name, data] : files) {
        if (!mz_zip_writer_add_mem(&zip, name.c_str(), data.data(), data.size(), MZ_DEFAULT_COMPRESSION)) {
            ok = false;
            break;
        }
    }
    if (ok) ok = mz_zip_writer_finalize_archive(&zip) != 0;
    mz_zip_writer_end(&zip);
    return ok;
}

// Patch a zip's central directory so the named entry looks like a unix symlink.
bool patchZipEntryAsSymlink(fs::path const& zipPath, std::string const& entryName) {
    std::FILE* f = nullptr;
#ifdef _WIN32
    _wfopen_s(&f, zipPath.c_str(), L"r+b");
#else
    f = std::fopen(zipPath.string().c_str(), "r+b");
#endif
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long size = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    std::vector<char> buf(static_cast<size_t>(size));
    if (std::fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        std::fclose(f);
        return false;
    }
    bool patched = false;
    for (size_t i = 0; i + 46 < buf.size(); ++i) {
        if (buf[i] == 'P' && buf[i + 1] == 'K' && buf[i + 2] == 1 && buf[i + 3] == 2) {
            unsigned fnLen = static_cast<unsigned char>(buf[i + 28])
                           | (static_cast<unsigned char>(buf[i + 29]) << 8);
            unsigned efLen = static_cast<unsigned char>(buf[i + 30])
                           | (static_cast<unsigned char>(buf[i + 31]) << 8);
            unsigned fcLen = static_cast<unsigned char>(buf[i + 32])
                           | (static_cast<unsigned char>(buf[i + 33]) << 8);
            std::string nm(buf.data() + i + 46, fnLen);
            if (nm == entryName) {
                // external attrs at +38 (4 bytes LE), version-made-by high byte at +5.
                buf[i + 38] = 0x00;
                buf[i + 39] = 0x00;
                buf[i + 40] = 0xFF;
                buf[i + 41] = static_cast<char>(0xA1); // (0120777 << 16) little-endian
                buf[i + 5]  = 3;                       // made by unix
                patched     = true;
                break;
            }
            (void)efLen;
            (void)fcLen;
        }
    }
    if (patched) {
        std::fseek(f, 0, SEEK_SET);
        patched = std::fwrite(buf.data(), 1, buf.size(), f) == buf.size();
    }
    std::fclose(f);
    return patched;
}

const char* kUuidA = "a1b2c3d4-e5f6-4a7b-8c9d-e0f1a2b3c4d5";
const char* kUuidB = "b1b2c3d4-e5f6-4a7b-8c9d-e0f1a2b3c4d5";

ppo::ImportLimits testLimits() {
    ppo::ImportLimits l;
    l.maxArchiveBytes      = 64ULL * 1024 * 1024;
    l.maxUncompressedBytes = 64ULL * 1024 * 1024;
    l.maxEntries           = 1000;
    l.maxEntryBytes        = 16ULL * 1024 * 1024;
    l.maxCompressionRatio  = 200;
    return l;
}

int main() {
    std::error_code ec;
    g_root = fs::temp_directory_path(ec) / "ppo_tests";
    fs::remove_all(g_root, ec);
    fs::create_directories(g_root, ec);

    // ---------------- config ----------------
    runTest("rebuild_preserves_global_managed_order", [] {
        std::set<std::string> managed{"global", "inactive", "active"};
        std::set<std::string> global{"global"};
        std::vector<std::string> composed{"server", "global", "inactive", "vanilla"};
        composed.erase(std::remove_if(composed.begin(), composed.end(), [&](auto const& id) {
            return ppo::removeManagedForRebuild(id, managed, global);
        }), composed.end());
        CHECK((composed == std::vector<std::string>{"server", "global", "vanilla"}));
        CHECK(ppo::removeManagedForRebuild("active", managed, global));
        CHECK(!ppo::removeManagedForRebuild("global", managed, global));
    });
    runTest("config_defaults", [] {
        auto r = ppo::parseConfig("{}");
        CHECK(r.errors.empty());
        CHECK(r.config.enabled);
        CHECK(!r.config.verboseLog);
        CHECK(!r.config.safeMode);
        CHECK(r.config.packs.empty());
        CHECK(r.config.servers.empty());
        CHECK_EQ(r.config.limits.maxArchiveBytes, 268435456ULL);
    });

    runTest("config_corrupt", [] {
        auto r = ppo::parseConfig("{not json");
        CHECK(r.parseFailed);
        CHECK(!r.errors.empty());
        CHECK(r.config.enabled); // defaults in use
    });

    runTest("config_wrong_types", [] {
        auto r = ppo::parseConfig(
            R"({"enabled": "yes", "verboseLog": 1, "packs": [{"enabled": true}], "limits": {"maxEntries": "many"}})"
        );
        CHECK(!r.errors.empty() || !r.warnings.empty());
        CHECK(r.config.enabled); // default restored
        CHECK(!r.config.verboseLog);
        CHECK(r.config.packs.empty()); // entry without source skipped
        CHECK_EQ(r.config.limits.maxEntries, 20000ULL);
    });

    runTest("config_server_match", [] {
        CHECK(ppo::serverPatternMatches("play.example.net", "play.example.net"));
        CHECK(ppo::serverPatternMatches("*.example.net", "play.example.net"));
        CHECK(ppo::serverPatternMatches("*", "anything"));
        CHECK(ppo::serverPatternMatches("PLAY.*", "play.example.net"));
        CHECK(!ppo::serverPatternMatches("play.example.net", "other.example.net"));
        CHECK(!ppo::serverPatternMatches("*.example.net", "example.net"));
        CHECK(ppo::serverPatternMatches("a*b*c", "axxbxxc"));
    });

    runTest("config_composeStrategy", [] {
        auto d = ppo::parseConfig("{}");
        CHECK(d.config.composeStrategy == ppo::ComposeStrategy::Auto);
        CHECK(d.warnings.empty());
        auto p = ppo::parseConfig(R"({"composeStrategy": "prepend"})");
        CHECK(p.errors.empty());
        CHECK(p.warnings.empty());
        CHECK(p.config.composeStrategy == ppo::ComposeStrategy::Prepend);
        auto r = ppo::parseConfig(R"({"composeStrategy": "rebuild"})");
        CHECK(r.errors.empty());
        CHECK(r.warnings.empty());
        CHECK(r.config.composeStrategy == ppo::ComposeStrategy::Rebuild);
        auto a = ppo::parseConfig(R"({"composeStrategy": "auto"})");
        CHECK(a.errors.empty());
        CHECK(a.warnings.empty());
        CHECK(a.config.composeStrategy == ppo::ComposeStrategy::Auto);
        auto ci = ppo::parseConfig(R"({"composeStrategy": "Prepend"})");
        CHECK(ci.config.composeStrategy == ppo::ComposeStrategy::Prepend);
        auto bad = ppo::parseConfig(R"({"composeStrategy": "bogus"})");
        CHECK(bad.config.composeStrategy == ppo::ComposeStrategy::Auto);
        CHECK(!bad.warnings.empty());
        auto num = ppo::parseConfig(R"({"composeStrategy": 42})");
        CHECK(num.config.composeStrategy == ppo::ComposeStrategy::Auto);
        CHECK(!num.warnings.empty());
    });

    runTest("composeStrategy_decision", [] {
        using CS = ppo::ComposeStrategy;
        CHECK(ppo::decideEffectiveStrategy(CS::Prepend, true, false) == CS::Prepend);
        CHECK(ppo::decideEffectiveStrategy(CS::Prepend, false, true) == CS::Prepend);
        CHECK(ppo::decideEffectiveStrategy(CS::Prepend, false, false) == CS::Prepend);
        CHECK(ppo::decideEffectiveStrategy(CS::Rebuild, true, false) == CS::Rebuild);
        CHECK(ppo::decideEffectiveStrategy(CS::Rebuild, false, true) == CS::Rebuild);
        CHECK(ppo::decideEffectiveStrategy(CS::Auto, true, false) == CS::Prepend);
        CHECK(ppo::decideEffectiveStrategy(CS::Auto, false, false) == CS::Rebuild);
        CHECK(ppo::decideEffectiveStrategy(CS::Auto, true, true) == CS::Rebuild);
        CHECK(ppo::decideEffectiveStrategy(CS::Auto, false, true) == CS::Rebuild);
    });

    runTest("config_servers_parsed", [] {
        auto r = ppo::parseConfig(
            R"({"servers": [{"match": "*.example.net", "enabled": false, "packs": ["A", "B"]}, {"match": "x"}]})"
        );
        CHECK(r.errors.empty());
        CHECK_EQ(r.config.servers.size(), 2u);
        CHECK(!r.config.servers[0].enabled);
        CHECK(r.config.servers[0].packs.has_value());
        CHECK_EQ(r.config.servers[0].packs->size(), 2u);
        CHECK(!r.config.servers[1].packs.has_value());
    });

    runTest("config_hotReload_defaults", [] {
        auto r = ppo::parseConfig("{}");
        CHECK(r.errors.empty());
        CHECK(r.warnings.empty());
        CHECK(r.config.hotReload.enabled);
        CHECK(r.config.hotReload.method == ppo::HotReloadMethod::Auto);
        CHECK(r.config.hotReload.watchConfig);
        CHECK_EQ(r.config.hotReload.minIntervalMs, 5000LL);
        CHECK(r.config.hotReload.rebuildChunks);
        CHECK(r.config.hotReload.allowRescan);
        CHECK_EQ(r.config.hotReload.atlasTimeoutMs, 15000LL);
        CHECK(r.config.hotReload.mode == ppo::HotReloadMode::Deferred);
        CHECK_EQ(r.config.hotReload.settleMs, 800LL);
        CHECK(r.config.hotReload.repairSteps.empty());
        CHECK(!r.config.hotReload.diagComposeTrace);
        CHECK(!r.config.hotReload.allowExternalRestack);
    });

    runTest("config_hotReload_parsed", [] {
        auto r = ppo::parseConfig(
            R"({"hotReload": {"enabled": false, "method": "notify", "watchConfig": false, "minIntervalMs": 1500, "rebuildChunks": false, "allowRescan": false, "atlasTimeoutMs": 20000}})"
        );
        CHECK(r.errors.empty());
        CHECK(r.warnings.empty());
        CHECK(!r.config.hotReload.enabled);
        CHECK(r.config.hotReload.method == ppo::HotReloadMethod::Notify);
        CHECK(!r.config.hotReload.watchConfig);
        CHECK_EQ(r.config.hotReload.minIntervalMs, 1500LL);
        CHECK(!r.config.hotReload.rebuildChunks);
        CHECK(!r.config.hotReload.allowRescan);
        CHECK_EQ(r.config.hotReload.atlasTimeoutMs, 20000LL);
        auto c = ppo::parseConfig(R"({"hotReload": {"method": "compose"}})");
        CHECK(c.config.hotReload.method == ppo::HotReloadMethod::Compose);
        CHECK(c.warnings.empty());
    });

    runTest("config_hotReload_invalid", [] {
        auto r = ppo::parseConfig(
            R"({"hotReload": {"method": "bogus", "minIntervalMs": -5, "enabled": "yes"}})"
        );
        CHECK(r.config.hotReload.method == ppo::HotReloadMethod::Auto);
        CHECK(r.config.hotReload.enabled); // wrong type -> default kept
        CHECK_EQ(r.config.hotReload.minIntervalMs, 5000LL);
        CHECK_EQ(r.warnings.size(), 3u);
        auto w = ppo::parseConfig(R"({"hotReload": 42})");
        CHECK(w.config.hotReload.enabled);
        CHECK(!w.warnings.empty());
        auto d = ppo::parseConfig(ppo::defaultConfigText());
        CHECK(d.errors.empty());
        CHECK(d.warnings.empty());
        CHECK(d.config.hotReload.method == ppo::HotReloadMethod::Auto);
        // No placeholder pack/server: a fresh install must not warn "not staged".
        CHECK(d.config.packs.empty());
        CHECK(d.config.servers.empty());
    });

    runTest("config_hotReload_atlasTimeout", [] {
        auto d = ppo::parseConfig("{}");
        CHECK_EQ(d.config.hotReload.atlasTimeoutMs, 15000LL);
        auto z = ppo::parseConfig(R"({"hotReload": {"atlasTimeoutMs": 0}})");
        CHECK(z.warnings.empty());
        CHECK_EQ(z.config.hotReload.atlasTimeoutMs, 0LL);
        auto n = ppo::parseConfig(R"({"hotReload": {"atlasTimeoutMs": -1}})");
        CHECK_EQ(n.config.hotReload.atlasTimeoutMs, 15000LL);
        CHECK(!n.warnings.empty());
        auto s = ppo::parseConfig(R"({"hotReload": {"atlasTimeoutMs": "soon"}})");
        CHECK_EQ(s.config.hotReload.atlasTimeoutMs, 15000LL);
        CHECK(!s.warnings.empty());
    });

    runTest("config_hotReload_mode", [] {
        auto d = ppo::parseConfig("{}");
        CHECK(d.config.hotReload.mode == ppo::HotReloadMode::Deferred);
        CHECK(d.warnings.empty());
        auto l = ppo::parseConfig(R"({"hotReload": {"mode": "live"}})");
        CHECK(l.warnings.empty());
        CHECK(l.config.hotReload.mode == ppo::HotReloadMode::Live);
        auto ci = ppo::parseConfig(R"({"hotReload": {"mode": "Live"}})");
        CHECK(ci.warnings.empty());
        CHECK(ci.config.hotReload.mode == ppo::HotReloadMode::Live);
        auto b = ppo::parseConfig(R"({"hotReload": {"mode": "bogus"}})");
        CHECK(b.config.hotReload.mode == ppo::HotReloadMode::Deferred);
        CHECK(!b.warnings.empty());
        auto n = ppo::parseConfig(R"({"hotReload": {"mode": 42}})");
        CHECK(n.config.hotReload.mode == ppo::HotReloadMode::Deferred);
        CHECK(!n.warnings.empty());
        // default document carries the new keys without warnings
        auto doc = ppo::parseConfig(ppo::defaultConfigText());
        CHECK(doc.errors.empty());
        CHECK(doc.warnings.empty());
        CHECK(doc.config.hotReload.mode == ppo::HotReloadMode::Deferred);
        CHECK_EQ(doc.config.hotReload.settleMs, 800LL);
        CHECK(doc.config.hotReload.repairSteps.empty());
    });

    runTest("config_hotReload_tickMath", [] {        // Mirrors ClientThreadExecutor::executeAfter: whole 1/20s ticks, rounded up.
        CHECK_EQ(ppo::hotReloadDelayTicks(0), 0LL);
        CHECK_EQ(ppo::hotReloadDelayTicks(-5), 0LL);
        CHECK_EQ(ppo::hotReloadDelayTicks(1), 1LL);
        CHECK_EQ(ppo::hotReloadDelayTicks(49), 1LL);
        CHECK_EQ(ppo::hotReloadDelayTicks(50), 1LL);
        CHECK_EQ(ppo::hotReloadDelayTicks(51), 2LL);
        CHECK_EQ(ppo::hotReloadDelayTicks(800), 16LL);
        CHECK_EQ(ppo::hotReloadDelayTicks(15000), 300LL);
    });

    runTest("config_hotReload_pickupGate", [] {
        CHECK(ppo::hotReloadShouldRunPostSteps(true, 3, 3, 800, 800));
        CHECK(ppo::hotReloadShouldRunPostSteps(true, 3, 3, 1500, 800));
        CHECK(!ppo::hotReloadShouldRunPostSteps(false, 3, 3, 1500, 800)); // not in flight
        CHECK(!ppo::hotReloadShouldRunPostSteps(true, 2, 3, 1500, 800)); // armed for another request
        CHECK(!ppo::hotReloadShouldRunPostSteps(true, -1, 3, 1500, 800)); // nothing armed
        CHECK(!ppo::hotReloadShouldRunPostSteps(true, 3, 3, 799, 800)); // settle not elapsed
        CHECK(ppo::hotReloadShouldRunPostSteps(true, 3, 3, 0, 0)); // zero settle runs immediately
    });

    runTest("config_external_restack_opt_in", [] {
        auto enabled = ppo::parseConfig(R"({"hotReload":{"allowExternalRestack":true}})");
        CHECK(enabled.config.hotReload.allowExternalRestack);
        auto invalid = ppo::parseConfig(R"({"hotReload":{"allowExternalRestack":"true"}})");
        CHECK(!invalid.config.hotReload.allowExternalRestack);
        CHECK(!invalid.warnings.empty());
    });
    runTest("config_hotReload_diagComposeTrace", [] {
        auto d = ppo::parseConfig("{}");
        CHECK(!d.config.hotReload.diagComposeTrace);
        CHECK(d.warnings.empty());
        auto t = ppo::parseConfig(R"({"hotReload": {"diagComposeTrace": true}})");
        CHECK(t.warnings.empty());
        CHECK(t.config.hotReload.diagComposeTrace);
        auto f = ppo::parseConfig(R"({"hotReload": {"diagComposeTrace": false}})");
        CHECK(f.warnings.empty());
        CHECK(!f.config.hotReload.diagComposeTrace);
        auto w = ppo::parseConfig(R"({"hotReload": {"diagComposeTrace": "yes"}})");
        CHECK(!w.config.hotReload.diagComposeTrace); // wrong type -> default
        CHECK(!w.warnings.empty());
        // default document carries the key without warnings
        auto doc = ppo::parseConfig(ppo::defaultConfigText());
        CHECK(doc.errors.empty());
        CHECK(doc.warnings.empty());
        CHECK(!doc.config.hotReload.diagComposeTrace);
    });

    runTest("config_hotReload_settleMs", [] {
        auto d = ppo::parseConfig("{}");
        CHECK_EQ(d.config.hotReload.settleMs, 800LL);
        auto v = ppo::parseConfig(R"({"hotReload": {"settleMs": 0}})");
        CHECK(v.warnings.empty());
        CHECK_EQ(v.config.hotReload.settleMs, 0LL);
        auto n = ppo::parseConfig(R"({"hotReload": {"settleMs": -5}})");
        CHECK_EQ(n.config.hotReload.settleMs, 800LL);
        CHECK(!n.warnings.empty());
        auto s = ppo::parseConfig(R"({"hotReload": {"settleMs": "fast"}})");
        CHECK_EQ(s.config.hotReload.settleMs, 800LL);
        CHECK(!s.warnings.empty());
    });

    runTest("config_hotReload_repairSteps", [] {
        auto d = ppo::parseConfig("{}");
        CHECK(d.config.hotReload.repairSteps.empty());
        CHECK(ppo::effectiveRepairSteps(d.config.hotReload).size() == 1u); // rebuildChunks default
        CHECK_EQ(ppo::effectiveRepairSteps(d.config.hotReload)[0], "rebuildChunksLate");
        auto r = ppo::parseConfig(
            R"({"hotReload": {"repairSteps": ["flagTrue", "BEGINFIRST", "cleanMaterials", "secondNotify", "rebuildChunksLate"]}})"
        );
        CHECK(r.errors.empty());
        CHECK(r.warnings.empty());
        CHECK_EQ(r.config.hotReload.repairSteps.size(), 5u);
        CHECK_EQ(r.config.hotReload.repairSteps[1], "beginFirst"); // normalized
        CHECK_EQ(ppo::effectiveRepairSteps(r.config.hotReload).size(), 5u);
        // unknown names dropped with a warning; order otherwise kept
        auto u = ppo::parseConfig(R"({"hotReload": {"repairSteps": ["deviceLost", "bogus", "deviceLostPlayer"]}})");
        CHECK_EQ(u.config.hotReload.repairSteps.size(), 2u);
        CHECK_EQ(u.config.hotReload.repairSteps[0], "deviceLost");
        CHECK_EQ(u.config.hotReload.repairSteps[1], "deviceLostPlayer");
        CHECK(!u.warnings.empty());
        // resumeReloadActors / gameDeviceLost / reloadBlockTextures are
        // recognized but disabled (unlinkable / unsafe) — dropped with warnings
        auto s = ppo::parseConfig(R"({"hotReload": {"repairSteps": ["resumeReloadActors", "reloadBlockTextures", "gameDeviceLost", "deviceLost"]}})");
        CHECK_EQ(s.config.hotReload.repairSteps.size(), 1u);
        CHECK_EQ(s.config.hotReload.repairSteps[0], "deviceLost");
        CHECK_EQ(s.warnings.size(), 3u);
        CHECK(ppo::isKnownRepairStep("deviceLost"));
        CHECK(!ppo::isKnownRepairStep("gameDeviceLost"));
        CHECK(!ppo::isKnownRepairStep("reloadBlockTextures"));
        CHECK(!ppo::isKnownRepairStep("resumeReloadActors"));
        CHECK(ppo::isUnsupportedRepairStep("resumeReloadActors"));
        CHECK(ppo::isUnsupportedRepairStep("gameDeviceLost"));
        CHECK(ppo::isUnsupportedRepairStep("reloadBlockTextures"));
        CHECK(
            std::string(ppo::unsupportedRepairStepReason("gameDeviceLost")).find("unsafe")
            != std::string::npos
        );
        CHECK(
            std::string(ppo::unsupportedRepairStepReason("reloadBlockTextures")).find("unsafe")
            != std::string::npos
        );
        CHECK(std::string(ppo::unsupportedRepairStepReason("deviceLost")).empty());
        // non-array / non-string entries
        auto w = ppo::parseConfig(R"({"hotReload": {"repairSteps": 42}})");
        CHECK(w.config.hotReload.repairSteps.empty());
        CHECK(!w.warnings.empty());
        auto w2 = ppo::parseConfig(R"({"hotReload": {"repairSteps": ["deviceLost", 7]}})");
        CHECK_EQ(w2.config.hotReload.repairSteps.size(), 1u);
        CHECK(!w2.warnings.empty());
        // legacy mapping off when rebuildChunks=false
        auto off = ppo::parseConfig(R"({"hotReload": {"rebuildChunks": false}})");
        CHECK(ppo::effectiveRepairSteps(off.config.hotReload).empty());
    });

    runTest("config_edit_target", [] {
        ppo::AppConfig cfg;
        ppo::ServerEntry se;
        se.match = "*.example.net";
        se.packs = std::vector<std::string>{"B.mcpack"};
        cfg.servers.push_back(se);
        auto t1 = ppo::resolveEditTarget(cfg, {"play.example.net"});
        CHECK(t1.perServer);
        CHECK_EQ(t1.profile, "*.example.net");
        auto t2 = ppo::resolveEditTarget(cfg, {"other.net"});
        CHECK(!t2.perServer);
        ppo::AppConfig cfg2; // profile without packs -> global
        ppo::ServerEntry se2;
        se2.match = "x.net";
        cfg2.servers.push_back(se2);
        auto t3 = ppo::resolveEditTarget(cfg2, {"x.net"});
        CHECK(!t3.perServer);
    });

    runTest("config_edit_toggle_global", [] {
        ppo::AppConfig cfg;
        cfg.packs = {{"A.mcpack", true}, {"B.mcpack", false}};
        ppo::EditTarget t;
        bool added = false;
        CHECK(ppo::configSetPackEnabled(cfg, t, "b.mcpack", true, true, added));
        CHECK(!added);
        CHECK(cfg.packs[1].enabled);
        CHECK(!ppo::configSetPackEnabled(cfg, t, "B.mcpack", true, true, added)); // no-op
        CHECK(ppo::configSetPackEnabled(cfg, t, "A.mcpack", false, false, added));
        CHECK(!cfg.packs[0].enabled);
        CHECK(ppo::configSetPackEnabled(cfg, t, "C.mcpack", true, true, added));
        CHECK(added);
        CHECK_EQ(cfg.packs.size(), 3u);
        CHECK_EQ(cfg.packs[2].source, "C.mcpack");
        CHECK(!ppo::configSetPackEnabled(cfg, t, "D.mcpack", false, true, added)); // disable missing
        CHECK(!added);
        CHECK_EQ(cfg.packs.size(), 3u);
    });

    runTest("config_edit_move_global", [] {
        auto mk = [] {
            ppo::AppConfig c;
            c.packs = {{"A", true}, {"B", true}, {"C", true}};
            return c;
        };
        ppo::EditTarget t;
        {
            auto c = mk();
            CHECK(ppo::configMovePack(c, t, "c", ppo::PackMove::Top));
            CHECK_EQ(c.packs[0].source, "C");
            CHECK_EQ(c.packs[1].source, "A");
        }
        {
            auto c = mk();
            CHECK(ppo::configMovePack(c, t, "C", ppo::PackMove::Up));
            CHECK_EQ(c.packs[1].source, "C");
            CHECK(!ppo::configMovePack(c, t, "A", ppo::PackMove::Up)); // edge
            CHECK(ppo::configMovePack(c, t, "C", ppo::PackMove::Top));
            CHECK_EQ(c.packs[0].source, "C");
        }
        {
            auto c = mk();
            CHECK(!ppo::configMovePack(c, t, "C", ppo::PackMove::Down)); // edge
            CHECK(ppo::configMovePack(c, t, "A", ppo::PackMove::Down));
            CHECK_EQ(c.packs[1].source, "A");
            CHECK(!ppo::configMovePack(c, t, "ZZZ", ppo::PackMove::Top)); // missing
        }
        {
            auto c = mk();
            CHECK(!ppo::configMovePack(c, t, "A", ppo::PackMove::Top)); // already top
        }
    });

    runTest("config_edit_perserver", [] {
        ppo::AppConfig cfg;
        cfg.packs = {{"A.mcpack", true}, {"B.mcpack", true}};
        ppo::ServerEntry se;
        se.match = "play.example.net";
        se.packs = std::vector<std::string>{"B.mcpack"};
        cfg.servers.push_back(se);
        ppo::EditTarget t{true, "play.example.net"};
        ppo::EditTarget g;
        CHECK(ppo::editTargetContains(cfg, t, "b.mcpack"));
        CHECK(!ppo::editTargetContains(cfg, t, "A.mcpack"));
        CHECK(ppo::editTargetContains(cfg, g, "A.mcpack"));
        CHECK(!ppo::editTargetContains(cfg, g, "zzz"));
        CHECK(!ppo::editTargetContains(cfg, ppo::EditTarget{true, "nope"}, "B.mcpack"));
        bool added = false;
        CHECK(ppo::configSetPackEnabled(cfg, t, "A.mcpack", true, true, added)); // append
        CHECK(added);
        CHECK_EQ(cfg.servers[0].packs->size(), 2u);
        CHECK(!ppo::configSetPackEnabled(cfg, t, "B.mcpack", true, true, added)); // no-op
        CHECK(ppo::configSetPackEnabled(cfg, t, "B.mcpack", false, false, added)); // erase
        CHECK_EQ(cfg.servers[0].packs->size(), 1u);
        CHECK_EQ((*cfg.servers[0].packs)[0], "A.mcpack");
        CHECK(!ppo::configMovePack(cfg, t, "A.mcpack", ppo::PackMove::Top)); // single: edge
        // global list untouched:
        CHECK_EQ(cfg.packs.size(), 2u);
        CHECK(cfg.packs[0].enabled);
    });

    runTest("config_edit_json_toggle", [] {
        std::string doc = "{\n  \"unknownKey\": [1, 2],\n  \"packs\": [{\"source\": \"A\", \"enabled\": true}],\n"
                          "  \"servers\": [{\"match\": \"s.net\", \"packs\": [\"B\"]}]\n}";
        ppo::EditTarget g;
        auto r1 = ppo::editConfigJsonToggle(doc, g, "a", false, false);
        CHECK(r1.changed);
        CHECK(r1.error.empty());
        CHECK(r1.text.find("\"unknownKey\"") != std::string::npos); // preserved
        CHECK(r1.text.find("\"enabled\": false") != std::string::npos);
        auto r2 = ppo::editConfigJsonToggle(r1.text, g, "A", false, false);
        CHECK(!r2.changed); // already disabled
        auto r3 = ppo::editConfigJsonToggle(doc, g, "New.mcpack", true, true);
        CHECK(r3.changed);
        CHECK(r3.text.find("New.mcpack") != std::string::npos);
        ppo::EditTarget s{true, "s.net"};
        auto r4 = ppo::editConfigJsonToggle(doc, s, "A", true, true);
        CHECK(r4.changed);
        // global list untouched (still exactly one "source" object key), profile gained "A"
        size_t nsrc = 0, pos = 0;
        while ((pos = r4.text.find("\"source\"", pos)) != std::string::npos) { ++nsrc; ++pos; }
        CHECK_EQ(nsrc, 1u);
        CHECK(r4.text.find("\"match\": \"s.net\"") != std::string::npos);
        auto r5 = ppo::editConfigJsonToggle(doc, s, "C", true, true);
        CHECK(r5.changed); // appended to the profile list (addIfMissing)
        CHECK(r5.text.find("\"B\", \"C\"") != std::string::npos || r5.text.find("C") != std::string::npos);
        auto bad = ppo::editConfigJsonToggle("{oops", g, "A", true, true);
        CHECK(!bad.changed);
        CHECK(!bad.error.empty());
    });

    runTest("config_edit_json_move", [] {
        std::string doc = "{\n  \"zzz\": 1,\n  \"packs\": [{\"source\": \"A\"}, {\"source\": \"B\"}, {\"source\": \"C\"}]\n}";
        ppo::EditTarget g;
        auto r1 = ppo::editConfigJsonMove(doc, g, "c", ppo::PackMove::Top);
        CHECK(r1.changed);
        CHECK(r1.text.find("\"zzz\"") != std::string::npos);
        // C first now
        CHECK(r1.text.find("\"C\"") < r1.text.find("\"A\""));
        auto r2 = ppo::editConfigJsonMove(r1.text, g, "C", ppo::PackMove::Top);
        CHECK(!r2.changed); // edge
        CHECK(!r2.error.empty());
        auto r3 = ppo::editConfigJsonMove(doc, g, "ZZZ", ppo::PackMove::Top);
        CHECK(!r3.changed); // missing
        CHECK(!r3.error.empty());
    });

    // ---------------- manifest ----------------
    runTest("manifest_valid", [] {
        auto r = ppo::parseManifest(manifestText(kUuidA, "[1, 0, 0]", "Red"));
        CHECK(r.ok);
        CHECK(r.errors.empty());
        CHECK_EQ(r.manifest.formatVersion, 2);
        CHECK_EQ(r.manifest.headerUuid, std::string(kUuidA));
        CHECK_EQ(r.manifest.headerVersion.asString(), "1.0.0");
        CHECK_EQ(r.manifest.name, "Red");
    });

    runTest("manifest_bad_uuid", [] {
        auto r = ppo::parseManifest(manifestText("not-a-uuid", "[1,0,0]", "X"));
        CHECK(!r.ok);
        CHECK(!r.errors.empty());
    });

    runTest("manifest_v3_string_versions", [] {
        std::string t = R"({"format_version": 3, "header": {"name": "S", "uuid": ")"
                      + std::string(kUuidA)
                      + R"(", "version": "2.3.4", "min_engine_version": "1.20.0"}, "modules": )"
                      + R"([{"type": "resources", "uuid": "00000000-0000-0000-0000-000000000001", "version": "1.0.0"}]})";
        auto r = ppo::parseManifest(t);
        CHECK(r.ok);
        CHECK_EQ(r.manifest.headerVersion.asString(), "2.3.4");
    });

    runTest("manifest_min_engine_too_new", [] {
        auto r = ppo::parseManifest(manifestText(kUuidA, "[1,0,0]", "X", "[1, 99, 0]"));
        CHECK(!r.ok);
    });

    runTest("manifest_no_resources_module", [] {
        auto r = ppo::parseManifest(manifestText(kUuidA, "[1,0,0]", "X", "[1, 21, 0]", "data-only"));
        CHECK(!r.ok);
    });

    // ---------------- zip import ----------------
    runTest("import_valid_mcpack", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(d / "PackA.mcpack", {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "Red")},
                                            {"texts/en_US.lang", "hello"}}));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r   = ppo::importPacks(o);
        for (auto const& error : r.errors) std::cout << "  import error: " << error << "\n";
        CHECK(r.errors.empty());
        CHECK_EQ(r.packs.size(), 1u);
        if (!r.packs.empty()) {
            CHECK_EQ(r.packs[0].uuid, std::string(kUuidA));
            CHECK(fs::exists(r.packs[0].stagedPath / "manifest.json"));
        }
    });

    runTest("import_nested_top_folder", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(
            d / "nested.zip",
            {{"MyPack/manifest.json", manifestText(kUuidB, "[2, 0, 1]", "Blue")},
             {"MyPack/stone.png", "fakepng"}}
        ));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r   = ppo::importPacks(o);
        CHECK(r.errors.empty());
        CHECK_EQ(r.packs.size(), 1u);
        if (!r.packs.empty()) {
            CHECK(fs::exists(r.packs[0].stagedPath / "manifest.json"));
            CHECK(fs::exists(r.packs[0].stagedPath / "stone.png"));
            CHECK(!fs::exists(r.packs[0].stagedPath / "MyPack"));
        }
    });

    runTest("import_deep_nested_single_pack", [] {
        fs::path d = freshDir("packs"), out = freshDir("staged");
        CHECK(writeZip(d / "deep.mcpack", {
            {"wrapper/inner/manifest.json", manifestText(kUuidA, "[1,0,0]", "Deep")},
            {"wrapper/inner/textures/stone.png", "texture"},
            {"wrapper/readme.txt", "outside"}
        }));
        ppo::ImportOptions o; o.srcDir = d; o.stageDir = out; o.limits = testLimits();
        auto r = ppo::importPacks(o);
        CHECK(r.errors.empty()); CHECK_EQ(r.packs.size(), 1u);
        CHECK(!r.warnings.empty());
        if (!r.packs.empty()) {
            CHECK(fs::exists(r.packs[0].stagedPath / "manifest.json"));
            CHECK(fs::exists(r.packs[0].stagedPath / "textures" / "stone.png"));
            CHECK(!fs::exists(r.packs[0].stagedPath / "readme.txt"));
        }
    });

    // Optional real-world fixture: the original remains untouched; copy it
    // into the test-owned directory before importing.
    if (char const* fixture = std::getenv("PPO_TEST_INPUT_PACK")) {
        runTest("import_external_fixture", [fixture] {
            fs::path d = freshDir("packs"), out = freshDir("staged");
            std::error_code ec;
            fs::copy_file(fs::u8path(fixture), d / "fixture.mcpack", ec);
            CHECK(!ec);
            if (ec) return;
            ppo::ImportOptions o; o.srcDir = d; o.stageDir = out;
            auto r = ppo::importPacks(o);
            for (auto const& error : r.errors) std::cout << "  fixture import error: " << error << "\n";
            CHECK(r.errors.empty()); CHECK_EQ(r.packs.size(), 1u);
            if (!r.packs.empty()) CHECK(fs::exists(r.packs[0].stagedPath / "manifest.json"));
        });
    }

    runTest("import_root_manifest_keeps_nested_data", [] {
        fs::path d = freshDir("packs"), out = freshDir("staged");
        CHECK(writeZip(d / "root.mcpack", {
            {"manifest.json", manifestText(kUuidA, "[1,0,0]", "Root")},
            {"sub/manifest.json", "nested data"}
        }));
        ppo::ImportOptions o; o.srcDir = d; o.stageDir = out; o.limits = testLimits();
        auto r = ppo::importPacks(o);
        CHECK(r.errors.empty()); CHECK_EQ(r.packs.size(), 1u);
        if (!r.packs.empty()) CHECK(fs::exists(r.packs[0].stagedPath / "sub" / "manifest.json"));
    });

    runTest("import_one_wrapper_with_nested_manifest", [] {
        fs::path d = freshDir("packs"), out = freshDir("staged");
        CHECK(writeZip(d / "wrapped.mcpack", {
            {"wrapper/manifest.json", manifestText(kUuidA, "[1,0,0]", "Root")},
            {"wrapper/sub/manifest.json", "nested data"}
        }));
        ppo::ImportOptions o; o.srcDir = d; o.stageDir = out; o.limits = testLimits();
        auto r = ppo::importPacks(o);
        CHECK(r.errors.empty()); CHECK_EQ(r.packs.size(), 1u);
        if (!r.packs.empty()) CHECK(fs::exists(r.packs[0].stagedPath / "sub" / "manifest.json"));
    });

    runTest("import_nested_multiple_manifests_rejected", [] {
        fs::path d = freshDir("packs"), out = freshDir("staged");
        CHECK(writeZip(d / "multiple.mcpack", {
            {"wrapper/a/manifest.json", manifestText(kUuidA, "[1,0,0]", "A")},
            {"wrapper/b/manifest.json", manifestText(kUuidB, "[1,0,0]", "B")}
        }));
        ppo::ImportOptions o; o.srcDir = d; o.stageDir = out; o.limits = testLimits();
        auto r = ppo::importPacks(o);
        CHECK(r.packs.empty()); CHECK(!r.errors.empty());
    });

    runTest("import_nested_outside_traversal_rejected", [] {
        fs::path d = freshDir("packs"), out = freshDir("staged");
        CHECK(writeZip(d / "unsafe.mcpack", {
            {"wrapper/inner/manifest.json", manifestText(kUuidA, "[1,0,0]", "A")},
            {"../outside.txt", "bad"}
        }));
        ppo::ImportOptions o; o.srcDir = d; o.stageDir = out; o.limits = testLimits();
        auto r = ppo::importPacks(o);
        CHECK(r.packs.empty()); CHECK(!r.errors.empty());
        CHECK(!fs::exists(out.parent_path() / "outside.txt"));
    });

    runTest("import_traversal_rejected", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(
            d / "evil.mcpack",
            {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "E")}, {"../evil.txt", "x"}}
        ));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r   = ppo::importPacks(o);
        CHECK(r.packs.empty());
        CHECK(!r.errors.empty());
    });

    runTest("import_absolute_rejected", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        // NOTE: miniz's own writer refuses absolute entry names, so craft one
        // by patching a same-length name in an otherwise valid zip.
        CHECK(writeZip(
            d / "abs.mcpack",
            {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "E")}, {"xabs.txt", "x"}}
        ));
        {
            // Rename "xabs.txt" -> "/abs.txt" in all headers (local + central).
            std::FILE* f = nullptr;
            _wfopen_s(&f, (d / "abs.mcpack").c_str(), L"r+b");
            CHECK(f != nullptr);
            if (f) {
                std::fseek(f, 0, SEEK_END);
                long n = std::ftell(f);
                std::fseek(f, 0, SEEK_SET);
                std::vector<char> buf(static_cast<size_t>(n));
                CHECK(std::fread(buf.data(), 1, buf.size(), f) == buf.size());
                const char from[] = "xabs.txt";
                int        hits   = 0;
                for (size_t i = 0; i + 8 < buf.size(); ++i) {
                    if (std::memcmp(buf.data() + i, from, 8) == 0) {
                        buf[i] = '/';
                        ++hits;
                    }
                }
                CHECK(hits >= 2);
                std::fseek(f, 0, SEEK_SET);
                CHECK(std::fwrite(buf.data(), 1, buf.size(), f) == buf.size());
                std::fclose(f);
            }
        }
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r   = ppo::importPacks(o);
        CHECK(r.packs.empty());
        CHECK(!r.errors.empty());
    });

    runTest("import_symlink_rejected", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(
            d / "link.mcpack",
            {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "E")}, {"evil_link", "target"}}
        ));
        CHECK(patchZipEntryAsSymlink(d / "link.mcpack", "evil_link"));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r   = ppo::importPacks(o);
        CHECK(r.packs.empty());
        CHECK(!r.errors.empty());
    });

    runTest("import_too_many_entries", [] {
        fs::path d = freshDir("packs");
        fs::path out = freshDir("staged");
        std::vector<std::pair<std::string, std::string>> files{
            {"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "E")}};
        for (int i = 0; i < 6; ++i) files.emplace_back("f" + std::to_string(i) + ".txt", "x");
        CHECK(writeZip(d / "many.mcpack", files));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        o.limits.maxEntries = 3;
        auto r              = ppo::importPacks(o);
        CHECK(r.packs.empty());
        CHECK(!r.errors.empty());
    });

    runTest("import_zipbomb_ratio", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        std::string big(1024 * 1024, '\0'); // 1 MiB of zeros compresses ~1000:1
        CHECK(writeZip(d / "bomb.mcpack",
                       {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "E")}, {"big.bin", big}}));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        o.limits.maxCompressionRatio = 50;
        auto r                       = ppo::importPacks(o);
        CHECK(r.packs.empty());
        CHECK(!r.errors.empty());
    });

    runTest("import_oversize_entry", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(
            d / "big.mcpack",
            {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "E")}, {"big.bin", std::string(4096, 'a')}}
        ));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        o.limits.maxEntryBytes = 100;
        auto r                 = ppo::importPacks(o);
        CHECK(r.packs.empty());
        CHECK(!r.errors.empty());
    });

    runTest("import_duplicate_uuid", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(d / "Low.mcpack", {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "Low")}}));
        CHECK(writeZip(d / "High.mcpack", {{"manifest.json", manifestText(kUuidA, "[1, 0, 1]", "High")}}));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        o.priorityOrder = {"High.mcpack", "Low.mcpack"};
        auto r          = ppo::importPacks(o);
        CHECK(r.errors.empty());
        CHECK(!r.warnings.empty());
        CHECK_EQ(r.packs.size(), 1u);
        if (!r.packs.empty()) {
            CHECK_EQ(r.packs[0].source, "High.mcpack");
            CHECK(!r.packs[0].aliases.empty());
        }
    });

    runTest("import_stale_cleanup_and_reuse", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(d / "A.mcpack", {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "A")}}));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r1  = ppo::importPacks(o);
        CHECK_EQ(r1.packs.size(), 1u);
        fs::path staged = r1.packs[0].stagedPath;
        auto     r2     = ppo::importPacks(o); // unchanged -> reuse
        CHECK(r2.errors.empty());
        CHECK_EQ(r2.packs.size(), 1u);
        CHECK(r2.packs[0].stagedPath == staged);
        // Remove source -> stale dir must be deleted.
        std::error_code ec2;
        fs::remove(d / "A.mcpack", ec2);
        auto r3 = ppo::importPacks(o);
        CHECK(r3.errors.empty());
        CHECK(r3.packs.empty());
        CHECK(!fs::exists(staged));
    });

    runTest("import_disabled_cleans_up", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(d / "A.mcpack", {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "A")}}));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r1  = ppo::importPacks(o);
        CHECK_EQ(r1.packs.size(), 1u);
        o.enabled = false;
        auto r2   = ppo::importPacks(o);
        CHECK(r2.packs.empty());
        CHECK(!fs::exists(r1.packs[0].stagedPath));
    });

    runTest("import_keepRemoved_defers_deletion", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(d / "A.mcpack", {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "A")}}));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r1  = ppo::importPacks(o);
        CHECK_EQ(r1.packs.size(), 1u);
        fs::path staged = r1.packs[0].stagedPath;
        CHECK(fs::exists(staged / "manifest.json"));
        // Remove the source: a normal import deletes the staged dir...
        std::error_code ec2;
        fs::remove(d / "A.mcpack", ec2);
        // ...but keepRemoved defers the deletion to the next startup.
        o.keepRemoved = true;
        auto r2       = ppo::importPacks(o);
        CHECK(r2.errors.empty());
        CHECK(r2.packs.empty()); // dropped from the plan all the same
        CHECK(fs::exists(staged / "manifest.json")); // but still on disk
        CHECK(!r2.warnings.empty()); // deferral is logged
        // A later normal import (next startup) finally cleans up.
        ppo::ImportOptions o2;
        o2.srcDir = d;
        o2.stageDir = out;
        o2.limits = testLimits();
        auto r3   = ppo::importPacks(o2);
        CHECK(r3.packs.empty());
        CHECK(!fs::exists(staged));
    });

    runTest("import_disabled_keepRemoved_keeps_staged", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        CHECK(writeZip(d / "A.mcpack", {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "A")}}));
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r1  = ppo::importPacks(o);
        CHECK_EQ(r1.packs.size(), 1u);
        fs::path staged = r1.packs[0].stagedPath;
        // enabled=false saved while in a world: the game may still use the dir.
        o.enabled     = false;
        o.keepRemoved = true;
        auto r2       = ppo::importPacks(o);
        CHECK(r2.packs.empty());
        CHECK(fs::exists(staged / "manifest.json"));
        // Next startup (no deferral) cleans up.
        o.keepRemoved = false;
        auto r3       = ppo::importPacks(o);
        CHECK(!fs::exists(staged));
    });

    runTest("import_folder_pack", [] {
        fs::path d   = freshDir("packs");
        fs::path out = freshDir("staged");
        std::error_code ec3;
        fs::create_directories(d / "FolderPack", ec3);
        {
            std::ofstream f(d / "FolderPack" / "manifest.json", std::ios::binary);
            f << manifestText(kUuidB, "[3, 2, 1]", "Folder");
        }
        {
            std::ofstream f(d / "FolderPack" / "data.txt", std::ios::binary);
            f << "hi";
        }
        ppo::ImportOptions o;
        o.srcDir = d;
        o.stageDir = out;
        o.limits = testLimits();
        auto r   = ppo::importPacks(o);
        CHECK(r.errors.empty());
        CHECK_EQ(r.packs.size(), 1u);
        if (!r.packs.empty()) CHECK_EQ(r.packs[0].version, "3.2.1");
    });

    // ---------------- resolve ----------------
    runTest("resolve_global_order", [] {
        ppo::AppConfig cfg;
        cfg.enabled = true;
        cfg.packs   = {{"B.mcpack", true}, {"A.mcpack", true}, {"off.mcpack", false}};
        ppo::StagedPack a, b;
        a.source = "A.mcpack";
        a.uuid = kUuidA;
        a.version = "1.0.0";
        b.source = "B.mcpack";
        b.uuid = kUuidB;
        b.version = "2.0.0";
        auto r = ppo::resolveActive(cfg, {a, b}, {"solo"});
        CHECK_EQ(r.active.size(), 2u);
        if (r.active.size() == 2) {
            CHECK_EQ(r.active[0].uuid, std::string(kUuidB));
            CHECK_EQ(r.active[1].uuid, std::string(kUuidA));
        }
        CHECK_EQ(r.managedUuids.size(), 2u);
    });

    runTest("resolve_server_override_and_disable", [] {
        ppo::AppConfig cfg;
        cfg.enabled = true;
        cfg.packs   = {{"A.mcpack", true}, {"B.mcpack", true}};
        ppo::ServerEntry se;
        se.match   = "play.example.net";
        se.enabled = true;
        se.packs   = std::vector<std::string>{"B.mcpack"};
        cfg.servers.push_back(se);
        ppo::ServerEntry off;
        off.match   = "nope.example.net";
        off.enabled = false;
        cfg.servers.push_back(off);
        ppo::StagedPack a, b;
        a.source = "A.mcpack";
        a.uuid = kUuidA;
        a.version = "1.0.0";
        b.source = "B.mcpack";
        b.uuid = kUuidB;
        b.version = "2.0.0";
        auto r1 = ppo::resolveActive(cfg, {a, b}, {"play.example.net"});
        CHECK_EQ(r1.active.size(), 1u);
        if (!r1.active.empty()) CHECK_EQ(r1.active[0].uuid, std::string(kUuidB));
        CHECK(r1.overridden);
        auto r2 = ppo::resolveActive(cfg, {a, b}, {"nope.example.net"});
        CHECK(r2.active.empty());
        auto r3 = ppo::resolveActive(cfg, {a, b}, {"other.net"});
        CHECK_EQ(r3.active.size(), 2u);
    });

    runTest("resolve_disabled_global", [] {
        ppo::AppConfig cfg;
        cfg.enabled = false;
        ppo::StagedPack a;
        a.source = "A.mcpack";
        a.uuid = kUuidA;
        a.version = "1.0.0";
        auto r = ppo::resolveActive(cfg, {a}, {"x"});
        CHECK(r.active.empty());
        CHECK_EQ(r.managedUuids.size(), 1u);
    });

    // ---- pause-screen panel (v0.3) ----

    runTest("ui_rows_global_list", [] {
        ppo::AppConfig cfg;
        cfg.packs.push_back({"B.mcpack", true});
        cfg.packs.push_back({"gone.mcpack", true});
        cfg.packs.push_back({kUuidA, false}); // listed by UUID, disabled
        ppo::StagedPack a, b, c;
        a.source = "A.mcpack";
        a.uuid   = kUuidA;
        a.name   = "Pack A";
        b.source = "B.mcpack";
        b.uuid   = kUuidB;
        c.source = "C.mcpack";
        c.uuid   = "cccccccc-cccc-cccc-cccc-cccccccccccc";
        auto rows = ppo::ui::buildPanelRows(cfg, {a, b, c}, ppo::EditTarget{});
        CHECK_EQ(rows.size(), 4u);
        if (rows.size() != 4u) return;
        CHECK_EQ(rows[0].source, std::string("B.mcpack"));
        CHECK(rows[0].listed && rows[0].enabled && rows[0].staged);
        CHECK(!rows[0].canUp() && rows[0].canDown());
        CHECK(!rows[1].staged); // missing file: shown, no actions
        CHECK(!rows[1].canToggle() && !rows[1].canUp() && !rows[1].canDown());
        CHECK_EQ(rows[2].source, std::string("A.mcpack"));
        CHECK_EQ(rows[2].name, std::string("Pack A"));
        CHECK(rows[2].listed && !rows[2].enabled);
        CHECK(rows[2].canUp() && !rows[2].canDown());
        CHECK_EQ(rows[3].source, std::string("C.mcpack"));
        CHECK(!rows[3].listed && !rows[3].enabled && rows[3].canToggle());
        CHECK(!rows[3].canUp() && !rows[3].canDown());
    });

    runTest("ui_rows_server_profile", [] {
        ppo::AppConfig cfg;
        cfg.packs.push_back({"B.mcpack", true});
        ppo::ServerEntry se;
        se.match = "play.example.net";
        se.packs = std::vector<std::string>{"A.mcpack"};
        cfg.servers.push_back(se);
        ppo::StagedPack a, b;
        a.source = "A.mcpack";
        a.uuid   = kUuidA;
        b.source = "B.mcpack";
        b.uuid   = kUuidB;
        auto target = ppo::resolveEditTarget(cfg, {"play.example.net"});
        CHECK(target.perServer);
        auto rows = ppo::ui::buildPanelRows(cfg, {a, b}, target);
        CHECK_EQ(rows.size(), 2u);
        if (rows.size() != 2u) return;
        CHECK(rows[0].listed && rows[0].enabled && rows[0].source == "A.mcpack");
        CHECK(!rows[0].canUp() && !rows[0].canDown()); // single entry
        CHECK(!rows[1].listed && rows[1].source == "B.mcpack");
    });

    runTest("ui_paging_and_truncate", [] {
        using namespace ppo::ui;
        CHECK_EQ(pageCount(0), 1);
        CHECK_EQ(pageCount(kRowsPerPage), 1);
        CHECK_EQ(pageCount(kRowsPerPage + 1), 2);
        CHECK_EQ(clampPage(-3, 12), 0);
        CHECK_EQ(clampPage(99, 12), pageCount(12) - 1);
        CHECK_EQ(truncateUtf8("abc", 5), std::string("abc"));
        CHECK_EQ(truncateUtf8("abcdef", 3), std::string("abc\xE2\x80\xA6"));
        // 3 codepoints of Japanese, cut to 2 (no split inside a codepoint).
        CHECK_EQ(truncateUtf8("\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86", 2), std::string("\xE3\x81\x82\xE3\x81\x84\xE2\x80\xA6"));
        ppo::AppConfig cfg;
        std::vector<ppo::StagedPack> many(static_cast<size_t>(kMaxRows) + 10);
        for (size_t i = 0; i < many.size(); ++i) {
            many[i].source = "p" + std::to_string(i);
            many[i].uuid   = "u" + std::to_string(i);
        }
        CHECK_EQ(buildPanelRows(cfg, many, ppo::EditTarget{}).size(), static_cast<size_t>(kMaxRows));
    });

    runTest("ui_display_text_sanitize", [] {
        using namespace ppo::ui;
        // Real manifest name seen in-game (fatcat pack): embedded newline.
        CHECK_EQ(sanitizeDisplayText("very round \nby looshy"), std::string("very round by looshy"));
        CHECK_EQ(sanitizeDisplayText("\r\n\t a \t\n b \r\n"), std::string("a b"));
        CHECK_EQ(sanitizeDisplayText("\x01x\x7Fy"), std::string("x y"));
        CHECK_EQ(sanitizeDisplayText("a\xC2\x85" "b"), std::string("a b"));       // C1 NEL
        CHECK_EQ(sanitizeDisplayText("a\xE2\x80\xA8" "b"), std::string("a b"));   // U+2028
        CHECK_EQ(sanitizeDisplayText("\xC2\xA7lBold\xC2\xA7r Pack"), std::string("Bold Pack")); // § codes
        CHECK_EQ(sanitizeDisplayText("end\xC2\xA7"), std::string("end"));          // dangling §
        CHECK_EQ(sanitizeDisplayText("a\xFF" "b"), std::string("a?b"));            // invalid byte
        CHECK_EQ(sanitizeDisplayText("\xC0\xAF"), std::string("??"));              // overlong
        CHECK_EQ(sanitizeDisplayText("\xE3\x81\x82"), std::string("\xE3\x81\x82")); // あ kept
        CHECK_EQ(sanitizeDisplayText(""), std::string());
        CHECK_EQ(sanitizeDisplayText("\n\n"), std::string());
    });

    runTest("ui_display_width_truncate", [] {
        using namespace ppo::ui;
        CHECK_EQ(displayWidth("abc"), 3);
        CHECK_EQ(displayWidth("\xE3\x81\x82\xE3\x81\x84"), 4);       // あい
        CHECK_EQ(displayWidth("\xEF\xBC\xA1"), 2);                   // full-width Ａ
        CHECK_EQ(truncateDisplay("abc", 3), std::string("abc"));
        CHECK_EQ(truncateDisplay("abcdefghij", 6), std::string("abcd\xE2\x80\xA6"));
        CHECK_EQ(truncateDisplay("ab   cdefgh", 7), std::string("ab\xE2\x80\xA6")); // no trailing space
        // あいうえ (8 units) into 6: 4 units of text + "…" (never split).
        CHECK_EQ(
            truncateDisplay("\xE3\x81\x82\xE3\x81\x84\xE3\x81\x86\xE3\x81\x88", 6),
            std::string("\xE3\x81\x82\xE3\x81\x84\xE2\x80\xA6")
        );
        CHECK_EQ(truncateDisplay("abc", 0), std::string());
    });

    runTest("ui_row_text_one_line", [] {
        using namespace ppo::ui;
        PanelRow r;
        r.name      = "very round \nby looshy";
        r.listed    = true;
        r.enabled   = true;
        r.staged    = true;
        r.listIndex = 0;
        r.listSize  = 1;
        CHECK_EQ(formatRowName(r), std::string("1. very round by looshy"));
        // Long / hostile names: always one line, within budget.
        std::vector<std::string> names = {
            std::string(200, 'W'),
            std::string(60, '\n'),
            "\xE3\x81\x82\n\xE3\x81\x84\r\n" + std::string(40, '\xE3') ,
        };
        std::string jp;
        for (int i = 0; i < 40; ++i) jp += "\xE6\x97\xA5"; // 日 x40
        names.push_back(jp);
        // Deterministic pseudo-random bytes.
        unsigned x = 12345;
        for (int n = 0; n < 200; ++n) {
            std::string s;
            for (int k = 0; k < 64; ++k) {
                x = x * 1103515245u + 12345u;
                s.push_back(static_cast<char>((x >> 16) & 0xFF));
            }
            names.push_back(s);
        }
        for (auto const& nm : names) {
            for (bool listed : {true, false}) {
                PanelRow q;
                q.name      = nm;
                q.listed    = listed;
                q.listIndex = listed ? 199 : -1;
                std::string t = formatRowName(q);
                CHECK(displayWidth(t) <= kNameWidthUnits);
                bool ctrl = false;
                for (unsigned char c : t) ctrl = ctrl || c < 0x20 || c == 0x7F;
                CHECK(!ctrl);
                CHECK_EQ(sanitizeDisplayText(t), t); // output is already clean/valid
            }
        }
        // Every state label fits its budget WITHOUT being cut (labels intact).
        for (bool amb : {false, true})
            for (bool staged : {false, true})
                for (bool listed : {false, true})
                    for (bool en : {false, true})
                        for (bool per : {false, true}) {
                            PanelRow q;
                            q.ambiguous = amb;
                            q.staged    = staged;
                            q.listed    = listed;
                            q.enabled   = en;
                            std::string t = formatRowState(q, per);
                            CHECK(!t.empty());
                            CHECK(displayWidth(t) <= kStateWidthUnits);
                            CHECK(t.find("\xE2\x80\xA6") == std::string::npos);
                        }
    });

    runTest("ui_row_layout_clipped", [] {
        using json = nlohmann::ordered_json;
        json doc;
        for (auto const& f : ppo::ui::uiPackFiles()) {
            if (f.path == "ui/pause_screen.json") doc = json::parse(f.content);
        }
        CHECK(doc.is_object());
        if (!doc.is_object()) return;
        CHECK_EQ(doc["ppo_dialog@pause.transparent_background"]["size"][0].get<int>(), 380);
        // Find the 5 row definitions inside the dialog stack.
        json const& list = doc["ppo_dialog@pause.transparent_background"]["controls"][0]["ppo_stack"]["controls"];
        int rowsFound = 0;
        for (auto const& item : list) {
            for (auto const& [key, row] : item.items()) {
                if (key.rfind("ppo_row_", 0) != 0) continue;
                ++rowsFound;
                int rowH = row["size"][1].get<int>();
                CHECK_EQ(rowH, 24);
                json const& text = row["controls"][0]["ppo_text"];
                CHECK(text.value("clips_children", false));
                json const& lines = text["controls"][0]["ppo_lines"];
                int sum = 0;
                for (auto const& slot : lines["controls"]) {
                    for (auto const& [sk, sv] : slot.items()) {
                        CHECK(sv.value("clips_children", false)); // each line clips itself
                        sum += sv["size"][1].get<int>();
                    }
                }
                CHECK_EQ(lines["size"][1].get<int>(), sum);
                CHECK(sum <= rowH);
            }
        }
        CHECK_EQ(rowsFound, ppo::ui::kRowsPerPage);
    });

    runTest("ui_pack_bindings_match_controller", [] {
        using json = nlohmann::ordered_json;
        auto files = ppo::ui::uiPackFiles();
        CHECK_EQ(files.size(), 3u);
        std::set<std::string> boolB, strB, buttons;
        for (auto const& n : ppo::ui::allBoolBindings()) boolB.insert(n);
        for (auto const& n : ppo::ui::allStringBindings()) strB.insert(n);
        for (auto const& n : ppo::ui::allButtons()) buttons.insert(n);
        std::set<std::string> usedB, usedButtons;
        int                   badOverride = 0, unknown = 0;
        std::function<void(json const&)> walk = [&](json const& j) {
            if (j.is_object()) {
                auto bn = j.find("binding_name");
                auto ov = j.find("binding_name_override");
                if (bn != j.end() && bn->is_string() && ov != j.end() && ov->is_string()) {
                    std::string o = ov->get<std::string>();
                    if ((o == "#visible" || o == "#enabled") && !boolB.count(bn->get<std::string>())) ++badOverride;
                }
                for (auto const& [k, v] : j.items()) walk(v);
            } else if (j.is_array()) {
                for (auto const& v : j) walk(v);
            } else if (j.is_string()) {
                std::string s = j.get<std::string>();
                if (s.rfind("#ppo_", 0) == 0) {
                    usedB.insert(s);
                    if (!boolB.count(s) && !strB.count(s)) ++unknown;
                } else if (s.rfind("button.ppo_", 0) == 0) {
                    usedButtons.insert(s);
                    if (!buttons.count(s)) ++unknown;
                }
            }
        };
        bool parsedAll = true;
        int  pauseFiles = 0;
        for (auto const& f : files) {
            CHECK(f.path != ppo::ui::kUiLegacyPauseScreenPath);
            try {
                json j = json::parse(f.content);
                if (f.path == "ui/pause_screen.json") {
                    ++pauseFiles;
                    CHECK_EQ(j.value("namespace", std::string()), std::string("pause"));
                    CHECK(j.contains("menu_background/button_panel"));
                    CHECK(j.contains("pause_screen_content"));
                    CHECK(ppo::ui::isGeneratedLegacyPauseFile(f.content)); // same generator output
                    walk(j);
                } else if (f.path == "ui/_ui_defs.json") {
                    // Must list exactly the vanilla pause path (same-path merge).
                    auto const& defs = j.at("ui_defs");
                    CHECK_EQ(defs.size(), 1u);
                    CHECK_EQ(defs.at(0).get<std::string>(), std::string("ui/pause_screen.json"));
                }
            } catch (...) {
                parsedAll = false;
            }
        }
        CHECK(parsedAll);
        CHECK_EQ(pauseFiles, 1);
        CHECK_EQ(unknown, 0);
        CHECK_EQ(badOverride, 0);
        // Every registered binding/button is used by a control (no orphan
        // handlers) and every control's id is registered (no dead controls).
        CHECK_EQ(usedB.size(), boolB.size() + strB.size());
        CHECK_EQ(usedButtons.size(), buttons.size());
        // Opt-in: write the generated pack for manual review.
        if (char const* dump = std::getenv("PPO_DUMP_UI_DIR")) {
            for (auto const& f : files) {
                fs::path p = fs::path(dump) / ppo::ui::kUiPackDir / f.path;
                fs::create_directories(p.parent_path());
                std::ofstream(p, std::ios::binary) << f.content;
            }
        }
    });

    runTest("ui_legacy_pause_file_detection", [] {
        // Only our own generated v0.3.0 file may be deleted.
        CHECK(!ppo::ui::isGeneratedLegacyPauseFile(""));
        CHECK(!ppo::ui::isGeneratedLegacyPauseFile("not json"));
        CHECK(!ppo::ui::isGeneratedLegacyPauseFile(R"({"namespace":"pause"})"));
        CHECK(!ppo::ui::isGeneratedLegacyPauseFile(
            R"({"namespace":"start","ppo_open_button@pause.pause_button_template":{}})"
        ));
        CHECK(!ppo::ui::isGeneratedLegacyPauseFile(R"(["namespace","pause"])"));
        CHECK(ppo::ui::isGeneratedLegacyPauseFile(
            R"({"namespace":"pause","ppo_open_button@pause.pause_button_template":{}})"
        ));
    });

    runTest("ui_duplicate_list_keys_ambiguous", [] {
        ppo::AppConfig cfg;
        cfg.packs.push_back({"A.mcpack", true});
        cfg.packs.push_back({"A.mcpack", false}); // exact duplicate
        cfg.packs.push_back({"a.MCPACK", true});  // case-insensitive duplicate
        ppo::StagedPack a;
        a.source = "A.mcpack";
        a.uuid   = kUuidA;
        a.name   = "Pack A";
        auto rows = ppo::ui::buildPanelRows(cfg, {a}, ppo::EditTarget{});
        CHECK_EQ(rows.size(), 3u);
        if (rows.size() != 3u) return;
        // First occurrence wins and keeps actions; later ones are ambiguous.
        CHECK(!rows[0].ambiguous);
        CHECK(rows[0].staged && rows[0].canToggle());
        CHECK(rows[1].ambiguous);
        CHECK(rows[2].ambiguous);
        CHECK(!rows[1].canToggle() && !rows[1].canUp() && !rows[1].canDown());
        CHECK(!rows[2].canToggle() && !rows[2].canUp() && !rows[2].canDown());
        // All duplicates resolve to the same canonical staged source.
        CHECK_EQ(rows[1].source, std::string("A.mcpack"));
        CHECK_EQ(rows[2].source, std::string("A.mcpack"));
    });

    runTest("ui_duplicate_alias_same_staged_ambiguous", [] {
        // Winner source + loser alias of one UUID (duplicate-UUID import):
        // both keys resolve to the same staged pack; the second row must not
        // be actionable (it would otherwise move/toggle the wrong entry).
        ppo::AppConfig cfg;
        cfg.packs.push_back({"High.mcpack", true});
        cfg.packs.push_back({"Low.mcpack", true}); // alias of the same UUID
        ppo::StagedPack h;
        h.source = "High.mcpack";
        h.uuid   = kUuidA;
        h.name   = "High";
        h.aliases.push_back("Low.mcpack");
        auto rows = ppo::ui::buildPanelRows(cfg, {h}, ppo::EditTarget{});
        CHECK_EQ(rows.size(), 2u);
        if (rows.size() != 2u) return;
        CHECK(!rows[0].ambiguous);
        CHECK(rows[0].staged);
        CHECK(rows[1].ambiguous);
        CHECK(!rows[1].canToggle() && !rows[1].canUp() && !rows[1].canDown());
        CHECK_EQ(rows[1].source, std::string("High.mcpack"));
    });

    runTest("ui_distinct_packs_not_ambiguous", [] {
        ppo::AppConfig cfg;
        cfg.packs.push_back({"A.mcpack", true});
        cfg.packs.push_back({"B.mcpack", true});
        ppo::StagedPack a, b;
        a.source = "A.mcpack";
        a.uuid   = kUuidA;
        b.source = "B.mcpack";
        b.uuid   = kUuidB;
        auto rows = ppo::ui::buildPanelRows(cfg, {a, b}, ppo::EditTarget{});
        CHECK_EQ(rows.size(), 2u);
        if (rows.size() != 2u) return;
        CHECK(!rows[0].ambiguous && !rows[1].ambiguous);
        CHECK(rows[0].canToggle() && rows[1].canToggle());
        // Order preserved, move guards intact.
        CHECK(!rows[0].canUp() && rows[0].canDown());
        CHECK(rows[1].canUp() && !rows[1].canDown());
    });

    runTest("atomic_replace_existing_without_delete_first", [] {
        // Mirrors writeFileAtomicSimple: tmp sibling + atomic replace, never
        // removing the destination first. Must work when the destination
        // already exists.
        fs::path dir = freshDir("atomic");
        fs::path dst = dir / "config.json";
        {
            std::ofstream f(dst, std::ios::binary | std::ios::trunc);
            f << R"({"v":1})";
        }
        CHECK(fs::exists(dst));
        fs::path tmp = dst;
        tmp += ".ppo-tmp";
        std::string next = R"({"v":2})";
        {
            std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
            CHECK(static_cast<bool>(f));
            f << next;
            f.flush();
            CHECK(static_cast<bool>(f));
        }
        bool replaced = false;
#ifdef _WIN32
        // Same call the mod uses on Windows (atomic, no delete-first).
        if (::MoveFileExW(tmp.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0) {
            replaced = true;
        } else {
            std::error_code ec;
            fs::rename(tmp, dst, ec);
            replaced = !ec;
        }
#else
        {
            std::error_code ec;
            fs::rename(tmp, dst, ec);
            replaced = !ec;
        }
#endif
        CHECK(replaced);
        CHECK(!fs::exists(tmp)); // no leftover tmp
        std::ifstream in(dst, std::ios::binary);
        std::string   got((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK_EQ(got, next);
        // A failed replace must leave the destination untouched (tmp cleaned).
        fs::path dst2 = dir / "keep.json";
        {
            std::ofstream f(dst2, std::ios::binary | std::ios::trunc);
            f << "original";
        }
        fs::path missingTmp = dir / "missing.ppo-tmp";
        {
            std::error_code ec;
            fs::rename(missingTmp, dst2, ec);
            CHECK(ec); // renaming a missing tmp must fail...
        }
        {
            std::ifstream in2(dst2, std::ios::binary);
            std::string   got2((std::istreambuf_iterator<char>(in2)), std::istreambuf_iterator<char>());
            CHECK_EQ(got2, std::string("original")); // ...and leave dst alone
        }
    });

    runTest("config_disabled_profile_edit_target_warning", [] {
        // Explorer finding: a matching servers[].enabled=false profile with
        // its own packs list is STILL the edit target (edits save there) even
        // though the override never applies. The panel must say so via
        // isEditTargetDisabled (state line) instead of silently accepting.
        ppo::AppConfig cfg;
        cfg.packs.push_back({"Global.mcpack", true});
        ppo::ServerEntry se;
        se.match   = "play.example.net";
        se.enabled = false;
        se.packs   = std::vector<std::string>{"Srv.mcpack"};
        cfg.servers.push_back(se);
        auto t = ppo::resolveEditTarget(cfg, {"play.example.net"});
        CHECK(t.perServer); // still the edit target: the trap
        CHECK(ppo::isEditTargetDisabled(cfg, t));
        // ...while resolveActive() disables the override for it.
        ppo::StagedPack a, b;
        a.source = "Global.mcpack";
        a.uuid   = kUuidA;
        b.source = "Srv.mcpack";
        b.uuid   = kUuidB;
        auto r = ppo::resolveActive(cfg, {a, b}, {"play.example.net"});
        CHECK(r.active.empty());
        CHECK(r.overridden);
        // Enabled profiles and the global list are not flagged.
        ppo::EditTarget g;
        CHECK(!ppo::isEditTargetDisabled(cfg, g));
        ppo::AppConfig cfg2;
        ppo::ServerEntry se2;
        se2.match   = "on.example.net";
        se2.enabled = true;
        se2.packs   = std::vector<std::string>{"Srv.mcpack"};
        cfg2.servers.push_back(se2);
        auto t2 = ppo::resolveEditTarget(cfg2, {"on.example.net"});
        CHECK(t2.perServer);
        CHECK(!ppo::isEditTargetDisabled(cfg2, t2));
        // Unknown profile name never flags.
        CHECK(!ppo::isEditTargetDisabled(cfg, ppo::EditTarget{true, "nope"}));
        // Rows for the disabled profile still build as actionable (hence the
        // need for the state-line warning, not a silent accept).
        auto rows = ppo::ui::buildPanelRows(cfg, {a, b}, t);
        CHECK(!rows.empty());
        CHECK(!rows[0].ambiguous);
    });

    runTest("config_serialized_writes_compose", [] {
        // What the in-process writer mutex guarantees: two writers that run
        // their full read -> parse -> edit -> write sequence one after another
        // (never interleaved) both survive in the final document. An
        // interleaved read-read / write-write without the mutex would lose
        // one of them (last-write-wins on a stale base).
        std::string base = "{\n  \"packs\": [{\"source\": \"A\", \"enabled\": true}, "
                           "{\"source\": \"B\", \"enabled\": true}]\n}";
        ppo::EditTarget g;
        // Writer 1: disable A.
        auto w1 = ppo::editConfigJsonToggle(base, g, "A", false, false);
        CHECK(w1.changed);
        // Writer 2 (serialized after writer 1): move B to top.
        auto w2 = ppo::editConfigJsonMove(w1.text, g, "B", ppo::PackMove::Top);
        CHECK(w2.changed);
        // Both effects present: B first, A disabled.
        CHECK(w2.text.find("\"B\"") < w2.text.find("\"A\""));
        CHECK(w2.text.find("\"enabled\": false") != std::string::npos);
        // And the reverse order composes too (move then toggle).
        auto m1 = ppo::editConfigJsonMove(base, g, "B", ppo::PackMove::Top);
        CHECK(m1.changed);
        auto m2 = ppo::editConfigJsonToggle(m1.text, g, "A", false, false);
        CHECK(m2.changed);
        CHECK(m2.text.find("\"B\"") < m2.text.find("\"A\""));
        CHECK(m2.text.find("\"enabled\": false") != std::string::npos);
    });

    runTest("diag_addr_basename", [] {
        CHECK_EQ(ppo::addrDiagBaseName("C:\\Games\\Minecraft\\Bedrock.exe"), std::string("Bedrock.exe"));
        CHECK_EQ(ppo::addrDiagBaseName("C:/Games/Minecraft/LeviLamina.dll"), std::string("LeviLamina.dll"));
        CHECK_EQ(ppo::addrDiagBaseName("mod.dll"), std::string("mod.dll"));
        CHECK_EQ(ppo::addrDiagBaseName(""), std::string(""));
        CHECK_EQ(ppo::addrDiagBaseName("C:\\path\\to\\"), std::string(""));
    });

    runTest("diag_addr_protect", [] {
        // Executable variants (guard/cache bits ignored by the mask).
        CHECK(ppo::addrDiagIsExecutableProtect(0x10)); // PAGE_EXECUTE
        CHECK(ppo::addrDiagIsExecutableProtect(0x20)); // PAGE_EXECUTE_READ
        CHECK(ppo::addrDiagIsExecutableProtect(0x40)); // PAGE_EXECUTE_READWRITE
        CHECK(ppo::addrDiagIsExecutableProtect(0x80)); // PAGE_EXECUTE_WRITECOPY
        CHECK(ppo::addrDiagIsExecutableProtect(0x120)); // EXECUTE_READ|GUARD
        // Non-executable / empty.
        CHECK(!ppo::addrDiagIsExecutableProtect(0x00));
        CHECK(!ppo::addrDiagIsExecutableProtect(0x01)); // NOACCESS
        CHECK(!ppo::addrDiagIsExecutableProtect(0x02)); // READONLY
        CHECK(!ppo::addrDiagIsExecutableProtect(0x04)); // READWRITE
        CHECK(!ppo::addrDiagIsExecutableProtect(0x08)); // WRITECOPY
        CHECK(!ppo::addrDiagIsExecutableProtect(0x101)); // NOACCESS|GUARD
    });

    runTest("diag_addr_format", [] {
        CHECK_EQ(ppo::addrDiagFormatRva(0), std::string("0x0"));
        CHECK_EQ(ppo::addrDiagFormatRva(0x1A2B3C), std::string("0x1A2B3C"));
        std::string r = ppo::addrDiagFormatResolved("myFunc", "mod.dll", 0x1234);
        CHECK(r.find("myFunc") != std::string::npos);
        CHECK(r.find("mod.dll") != std::string::npos);
        CHECK(r.find("0x1234") != std::string::npos);
        CHECK(r.find("resolved") != std::string::npos);
        std::string m = ppo::addrDiagFormatMiss("myFunc", "unresolved");
        CHECK(m.find("myFunc") != std::string::npos);
        CHECK(m.find("unresolved") != std::string::npos);
        CHECK(m.find("miss") != std::string::npos);
        CHECK(m.find("0x") == std::string::npos); // misses carry no addresses
    });

    runTest("diag_addr_region", [] {
        // Classification: image / private / mapped / free / reserved.
        CHECK_EQ(ppo::addrDiagClassifyRegion(0x1000, 0x1000000), std::string("image"));
        CHECK_EQ(ppo::addrDiagClassifyRegion(0x1000, 0x20000), std::string("private"));
        CHECK_EQ(ppo::addrDiagClassifyRegion(0x1000, 0x40000), std::string("mapped"));
        CHECK_EQ(ppo::addrDiagClassifyRegion(0x10000, 0), std::string("free"));
        CHECK_EQ(ppo::addrDiagClassifyRegion(0x2000, 0x20000), std::string("reserved"));
        CHECK_EQ(ppo::addrDiagClassifyRegion(0x9999, 0x8888), std::string("unknown"));
        // State / type / protect names.
        CHECK_EQ(ppo::addrDiagStateName(0x1000), std::string("COMMITTED"));
        CHECK_EQ(ppo::addrDiagStateName(0x2000), std::string("RESERVED"));
        CHECK_EQ(ppo::addrDiagStateName(0x10000), std::string("FREE"));
        CHECK_EQ(ppo::addrDiagTypeName(0x1000000), std::string("IMAGE"));
        CHECK_EQ(ppo::addrDiagTypeName(0x40000), std::string("MAPPED"));
        CHECK_EQ(ppo::addrDiagTypeName(0x20000), std::string("PRIVATE"));
        CHECK_EQ(ppo::addrDiagTypeName(0), std::string("NONE"));
        CHECK_EQ(ppo::addrDiagProtectName(0x20), std::string("EXECUTE_READ"));
        CHECK_EQ(ppo::addrDiagProtectName(0x02), std::string("READONLY"));
        CHECK_EQ(ppo::addrDiagProtectName(0x00), std::string("NONE"));
        CHECK(ppo::addrDiagIsExecutableProtect(0x120)); // EXECUTE_READ|GUARD
        // Region line carries metadata, never an address.
        std::string t = ppo::addrDiagFormatRegion("myFunc", 0x1000, 0x1000000, 0x20);
        CHECK(t.find("myFunc") != std::string::npos);
        CHECK(t.find("region=image") != std::string::npos);
        CHECK(t.find("state=COMMITTED") != std::string::npos);
        CHECK(t.find("type=IMAGE") != std::string::npos);
        CHECK(t.find("protect=EXECUTE_READ") != std::string::npos);
        CHECK(t.find("0x") == std::string::npos);
        std::string f = ppo::addrDiagFormatRegion("myFunc", 0x10000, 0, 0);
        CHECK(f.find("region=free") != std::string::npos);
        CHECK(f.find("state=FREE") != std::string::npos);
    });

    runTest("diag_addr_pipeline", [] {
        // Regression test for the real control flow: query must run and a
        // region line must be emitted for a non-null module-unknown address,
        // before/without any module outcome.
        int queryCalls  = 0;
        int moduleCalls = 0;
        auto queryOk = [&]() -> ppo::AddrDiagQueryResult {
            ++queryCalls;
            ppo::AddrDiagQueryResult q{};
            q.queried = true;
            q.state   = 0x1000;    // COMMITTED
            q.type    = 0x1000000; // IMAGE
            q.protect = 0x20;      // EXECUTE_READ
            return q;
        };
        auto moduleUnknown = [&]() -> ppo::AddrDiagModuleResult {
            ++moduleCalls;
            ppo::AddrDiagModuleResult m{};
            m.missReason = "module-unknown";
            return m;
        };
        auto rep = ppo::addrDiagRunCandidate("myFunc", true, queryOk, moduleUnknown);
        CHECK_EQ(queryCalls, 1);
        CHECK_EQ(moduleCalls, 1);
        CHECK(!rep.regionLine.empty());
        CHECK(rep.regionLine.find("region=image") != std::string::npos);
        CHECK(!rep.resolved);
        CHECK(rep.finalLine.find("module-unknown") != std::string::npos);
        CHECK(rep.finalLine.find("0x") == std::string::npos);
        // Null address: query must NOT run, miss without region.
        int queryCalls2 = 0;
        auto rep2       = ppo::addrDiagRunCandidate(
            "myFunc",
            false,
            [&]() -> ppo::AddrDiagQueryResult {
                ++queryCalls2;
                return {};
            },
            moduleUnknown
        );
        CHECK_EQ(queryCalls2, 0);
        CHECK(rep2.regionLine.empty());
        CHECK(!rep2.resolved);
        CHECK(rep2.finalLine.find("unresolved") != std::string::npos);
        // Query failure: no region, query-failed miss, module must NOT run.
        int moduleCalls3 = 0;
        auto rep3        = ppo::addrDiagRunCandidate(
            "myFunc",
            true,
            []() -> ppo::AddrDiagQueryResult { return {}; },
            [&]() -> ppo::AddrDiagModuleResult {
                ++moduleCalls3;
                return {};
            }
        );
        CHECK_EQ(moduleCalls3, 0);
        CHECK(rep3.regionLine.empty());
        CHECK(rep3.finalLine.find("query-failed") != std::string::npos);
        // Resolved path still works end to end.
        auto rep4 = ppo::addrDiagRunCandidate(
            "myFunc",
            true,
            queryOk,
            []() -> ppo::AddrDiagModuleResult {
                ppo::AddrDiagModuleResult m{};
                m.known  = true;
                m.module = "mod.dll";
                m.rva    = 0x1234;
                return m;
            }
        );
        CHECK(rep4.resolved);
        CHECK(rep4.regionLine.find("region=image") != std::string::npos);
        CHECK(rep4.finalLine.find("rva=0x1234") != std::string::npos);
    });

    // ---- one-shot local-only live trial guard (v0.3.x, core/ExperimentTrial.h) ----
    // Fail-closed: every condition must hold; each violation refuses with a reason.

    runTest("trial_gate_allows_local_only", [] {
        ppo::TrialGateState s;
        s.modLoaded = s.modEnabled = s.hooksInstalled = true;
        s.inWorld = s.localWorld = s.hasActivePacks = true;
        s.configParseOk = s.hasLocalPlayer = s.managerIsClient = true;
        std::string why;
        CHECK(ppo::experimentTrialScheduleAllowed(s, why));
        CHECK(why.empty());
        CHECK(ppo::experimentTrialAllowed(s, why));
        CHECK(why.empty());
    });

    runTest("trial_gate_rejects_each", [] {
        auto good = [] {
            ppo::TrialGateState s;
            s.modLoaded = s.modEnabled = s.hooksInstalled = true;
            s.inWorld = s.localWorld = s.hasActivePacks = true;
            s.configParseOk = s.hasLocalPlayer = s.managerIsClient = true;
            return s;
        };
        // Each schedule-gate violation refuses both gates with a reason.
        auto expectScheduleRefusal = [&](ppo::TrialGateState s, const char* wantWord) {
            std::string why;
            CHECK(!ppo::experimentTrialScheduleAllowed(s, why));
            CHECK(!why.empty());
            CHECK(why.find(wantWord) != std::string::npos);
            CHECK(!ppo::experimentTrialAllowed(s, why));
            CHECK(!why.empty());
        };
        { auto s = good(); s.modLoaded = false; expectScheduleRefusal(s, "not loaded"); }
        { auto s = good(); s.modEnabled = false; expectScheduleRefusal(s, "disabled"); }
        { auto s = good(); s.safeMode = true; expectScheduleRefusal(s, "safe"); }
        { auto s = good(); s.hooksInstalled = false; expectScheduleRefusal(s, "hooks"); }
        { auto s = good(); s.hotFailed = true; expectScheduleRefusal(s, "latched"); }
        { auto s = good(); s.hotInProgress = true; expectScheduleRefusal(s, "progress"); }
        { auto s = good(); s.trialInProgress = true; expectScheduleRefusal(s, "recursion"); }
        { auto s = good(); s.cooldownActive = true; expectScheduleRefusal(s, "cooling"); }
        { auto s = good(); s.inWorld = false; expectScheduleRefusal(s, "local"); }
        { auto s = good(); s.localWorld = false; expectScheduleRefusal(s, "local"); }
        // Empty resolved plan: this trial tests activation only; empty/
        // disable experiments are intentionally unsupported (fail closed).
        { auto s = good(); s.hasActivePacks = false; expectScheduleRefusal(s, "activation"); }
        // Execution-only fields: schedule passes, full refuses.
        auto expectExecOnlyRefusal = [&](ppo::TrialGateState s, const char* wantWord) {
            std::string why;
            CHECK(ppo::experimentTrialScheduleAllowed(s, why));
            CHECK(!ppo::experimentTrialAllowed(s, why));
            CHECK(!why.empty());
            CHECK(why.find(wantWord) != std::string::npos);
        };
        { auto s = good(); s.configParseOk = false; expectExecOnlyRefusal(s, "config"); }
        { auto s = good(); s.hasLocalPlayer = false; expectExecOnlyRefusal(s, "player"); }
        { auto s = good(); s.managerIsClient = false; expectExecOnlyRefusal(s, "client"); }
    });

    runTest("trial_cooldown_math", [] {
        CHECK(!ppo::experimentTrialCooldownActive(5000, 5000));
        CHECK(!ppo::experimentTrialCooldownActive(9000, 5000));
        CHECK(ppo::experimentTrialCooldownActive(4999, 5000));
        CHECK(ppo::experimentTrialCooldownActive(0, 5000));
        CHECK(!ppo::experimentTrialCooldownActive(0, 0)); // no interval configured: no wait
        CHECK(ppo::experimentTrialCooldownActive(-3, 5000)); // clock skew: fail closed
    });

    runTest("trial_command_name_distinct", [] {
        std::string name = ppo::kExperimentTrialCommand;
        CHECK(!name.empty());
        for (auto const* verb : {"list", "status", "enable", "disable", "top", "up", "down",
                                 "reload", "apply", "rescan"}) {
            CHECK(name != verb);
        }
        CHECK(name != ppo::kReloadRequestTrialCommand);
        CHECK(name != ppo::kAssetProbeCommand);
    });

    // ---- read-only asset probe (v0.3.x, core/AssetProbe.h) ----

    runTest("probe_fnv1a64_vectors", [] {
        // Definitional checks for 64-bit FNV-1a (non-cryptographic, stability only):
        // empty input yields the offset basis, and a single octet goes through
        // xor-then-multiply (this order is what distinguishes FNV-1a from FNV-1).
        CHECK_EQ(ppo::fnv1a64(std::string()), 14695981039346656037ULL); // offset basis
        CHECK_EQ(
            ppo::fnv1a64(std::string("a")),
            (14695981039346656037ULL ^ 0x61ULL) * 1099511628211ULL
        );
        // Sanity: distinct inputs hash distinctly; same input is stable.
        CHECK(ppo::fnv1a64(std::string("a")) != ppo::fnv1a64(std::string("b")));
        CHECK_EQ(ppo::fnv1a64(std::string("stone")), ppo::fnv1a64(std::string("stone")));
        CHECK_EQ(
            ppo::fnv1a64(std::string("textures/blocks/stone.png")),
            ppo::fnv1a64("textures/blocks/stone.png", 25)
        );
    });

    runTest("probe_keys_sane", [] {
        auto keys = ppo::assetProbeKeys();
        CHECK(!keys.empty());
        CHECK(keys.size() <= 8u); // bounded: one synchronous read per key on the client thread
        bool hasStone = false;
        for (auto const& k : keys) {
            CHECK(!k.empty());
            if (k.find("stone") != std::string::npos) hasStone = true;
            // Logical asset keys only: no filesystem paths leak into logs.
            CHECK(k.find('\\') == std::string::npos);
            CHECK(k.find("..") == std::string::npos);
            CHECK(k.front() != '/');
            CHECK(k.find(':') == std::string::npos);
        }
        CHECK(hasStone);
        CHECK(std::find(keys.begin(), keys.end(), "textures/items/wooden_spear_in_hand.png") != keys.end());
        CHECK(std::find(keys.begin(), keys.end(), "textures/items/spear/wood_spear.png") != keys.end());
        CHECK(std::find(keys.begin(), keys.end(), "entity/player.entity.json") != keys.end());
    });

    runTest("probe_gate_local_only", [] {
        ppo::AssetProbeGateState s;
        s.modLoaded = true;
        s.inWorld = s.localWorld = true;
        s.hasLocalPlayer = s.managerValid = true;
        std::string why;
        CHECK(ppo::assetProbeScheduleAllowed(s, why));
        CHECK(why.empty());
        CHECK(ppo::assetProbeAllowed(s, why));
        CHECK(why.empty());
        // Non-local or busy states refuse...
        { auto b = s; b.inWorld = false; CHECK(!ppo::assetProbeAllowed(b, why)); CHECK(!why.empty()); }
        { auto b = s; b.localWorld = false; CHECK(!ppo::assetProbeAllowed(b, why)); CHECK(!why.empty()); }
        { auto b = s; b.hotInProgress = true; CHECK(!ppo::assetProbeAllowed(b, why)); CHECK(!why.empty()); }
        { auto b = s; b.trialActive = true; CHECK(!ppo::assetProbeAllowed(b, why)); CHECK(!why.empty()); }
        { auto b = s; b.modLoaded = false; CHECK(!ppo::assetProbeAllowed(b, why)); CHECK(!why.empty()); }
        // ...and execution-only fields gate the full check but not scheduling.
        { auto b = s; b.hasLocalPlayer = false; CHECK(ppo::assetProbeScheduleAllowed(b, why)); CHECK(!ppo::assetProbeAllowed(b, why)); }
        { auto b = s; b.managerValid = false; CHECK(ppo::assetProbeScheduleAllowed(b, why)); CHECK(!ppo::assetProbeAllowed(b, why)); }
    });

    runTest("probe_command_name_distinct", [] {
        std::string name = ppo::kAssetProbeCommand;
        CHECK(!name.empty());
        CHECK(name != ppo::kExperimentTrialCommand);
        CHECK(name != ppo::kReloadRequestTrialCommand);
        for (auto const* verb : {"list", "status", "enable", "disable", "top", "up", "down",
                                 "reload", "apply", "rescan",
                                 "tryvirtualnotify", "tryreloadrequest"}) {
            CHECK(name != verb);
        }
    });

    runTest("reload_request_disabled", [] {
        // Fail-closed pending ABI/lifecycle verification (oracle follow-up:
        // binary vtable unverified, executor lifecycle TOCTOU open): the
        // command is unregistered and the back-end refuses unconditionally.
        CHECK(!ppo::kReloadRequestTrialCommandEnabled);
    });

    runTest("reload_request_command_name_distinct", [] {
        std::string name = ppo::kReloadRequestTrialCommand;
        CHECK(!name.empty());
        CHECK_EQ(name, std::string("tryreloadrequest"));
        CHECK(name != ppo::kExperimentTrialCommand);
        CHECK(name != ppo::kAssetProbeCommand);
        for (auto const* verb : {"list", "status", "enable", "disable", "top", "up", "down",
                                 "reload", "apply", "rescan",
                                 "tryvirtualnotify", "probeassets"}) {
            CHECK(name != verb);
        }
    });

    runTest("reload_request_gate_allows_local_only", [] {
        ppo::ReloadRequestGateState s;
        s.modLoaded = s.modEnabled = s.hooksInstalled = true;
        s.inWorld = s.localWorld = s.hasActivePacks = true;
        s.hasLocalPlayer = s.managerIsClient = true;
        std::string why;
        CHECK(ppo::reloadRequestScheduleAllowed(s, why));
        CHECK(why.empty());
        CHECK(ppo::reloadRequestAllowed(s, why));
        CHECK(why.empty());
    });

    runTest("reload_request_gate_rejects_each", [] {
        auto good = [] {
            ppo::ReloadRequestGateState s;
            s.modLoaded = s.modEnabled = s.hooksInstalled = true;
            s.inWorld = s.localWorld = s.hasActivePacks = true;
            s.hasLocalPlayer = s.managerIsClient = true;
            return s;
        };
        // Each schedule-gate violation refuses both gates with a reason.
        auto expectScheduleRefusal = [&](ppo::ReloadRequestGateState s, const char* wantWord) {
            std::string why;
            CHECK(!ppo::reloadRequestScheduleAllowed(s, why));
            CHECK(!why.empty());
            CHECK(why.find(wantWord) != std::string::npos);
            CHECK(!ppo::reloadRequestAllowed(s, why));
            CHECK(!why.empty());
        };
        { auto s = good(); s.modLoaded = false; expectScheduleRefusal(s, "not loaded"); }
        { auto s = good(); s.modEnabled = false; expectScheduleRefusal(s, "disabled"); }
        { auto s = good(); s.safeMode = true; expectScheduleRefusal(s, "safe"); }
        { auto s = good(); s.hooksInstalled = false; expectScheduleRefusal(s, "hooks"); }
        { auto s = good(); s.hotFailed = true; expectScheduleRefusal(s, "latched"); }
        { auto s = good(); s.hotInProgress = true; expectScheduleRefusal(s, "progress"); }
        { auto s = good(); s.trialInProgress = true; expectScheduleRefusal(s, "sibling"); }
        { auto s = good(); s.reloadInProgress = true; expectScheduleRefusal(s, "recursion"); }
        { auto s = good(); s.cooldownActive = true; expectScheduleRefusal(s, "cooling"); }
        { auto s = good(); s.probeActive = true; expectScheduleRefusal(s, "probe"); }
        { auto s = good(); s.inWorld = false; expectScheduleRefusal(s, "local"); }
        { auto s = good(); s.localWorld = false; expectScheduleRefusal(s, "local"); }
        // The join-time locality flag proves only a local start, never the
        // absence of later LAN guests: the reason must say so explicitly.
        {
            auto        s = good();
            s.localWorld = false;
            std::string why;
            CHECK(!ppo::reloadRequestScheduleAllowed(s, why));
            CHECK(why.find("LAN guests") != std::string::npos);
        }
        // Same plan requirement as the sibling trial: empty/disable
        // experiments are intentionally unsupported (fail closed).
        { auto s = good(); s.hasActivePacks = false; expectScheduleRefusal(s, "activation"); }
        // Execution-only fields: schedule passes, full refuses.
        auto expectExecOnlyRefusal = [&](ppo::ReloadRequestGateState s, const char* wantWord) {
            std::string why;
            CHECK(ppo::reloadRequestScheduleAllowed(s, why));
            CHECK(!ppo::reloadRequestAllowed(s, why));
            CHECK(!why.empty());
            CHECK(why.find(wantWord) != std::string::npos);
        };
        { auto s = good(); s.hasLocalPlayer = false; expectExecOnlyRefusal(s, "player"); }
        { auto s = good(); s.managerIsClient = false; expectExecOnlyRefusal(s, "client"); }
    });

    runTest("reload_request_cooldown_math", [] {
        CHECK(!ppo::reloadRequestCooldownActive(5000, 5000));
        CHECK(!ppo::reloadRequestCooldownActive(9000, 5000));
        CHECK(ppo::reloadRequestCooldownActive(4999, 5000));
        CHECK(ppo::reloadRequestCooldownActive(0, 5000));
        CHECK(!ppo::reloadRequestCooldownActive(0, 0)); // no interval configured: no wait
        CHECK(ppo::reloadRequestCooldownActive(-3, 5000)); // clock skew: fail closed
    });

    runTest("setstack_trace_format", [] {
        // ResourcePackStackType values (LL 26.60.7): Level=0, Global=1,
        // Treatment=2, BaseGame=3, Size=4 sentinel.
        CHECK(std::string(ppo::setStackTypeName(0)) == "Level");
        CHECK(std::string(ppo::setStackTypeName(1)) == "Global");
        CHECK(std::string(ppo::setStackTypeName(2)) == "Treatment");
        CHECK(std::string(ppo::setStackTypeName(3)) == "BaseGame");
        CHECK(std::string(ppo::setStackTypeName(4)) == "Size");
        CHECK(std::string(ppo::setStackTypeName(-1)) == "Unknown");
        CHECK(std::string(ppo::setStackTypeName(99)) == "Unknown");
        CHECK(ppo::setStackTypeLabel(0) == "Level(0)");
        CHECK(ppo::setStackTypeLabel(1) == "Global(1)");
        CHECK(ppo::setStackTypeLabel(3) == "BaseGame(3)");
        CHECK(ppo::setStackTypeLabel(99) == "Unknown(99)");
        CHECK(ppo::setStackTypeLabel(-1) == "Unknown(-1)");
        CHECK(ppo::setStackPayloadLabel(-1, {}) == "n/a");
        CHECK(ppo::setStackPayloadLabel(-1, {"a", "b"}) == "n/a");
        CHECK(ppo::setStackPayloadLabel(0, {}) == "count=0 first=[]");
        CHECK(ppo::setStackPayloadLabel(1, {"abc"}) == "count=1 first=[abc]");
        CHECK(ppo::setStackPayloadLabel(3, {"a", "b", "c"}) == "count=3 first=[a,b,c]");
        CHECK(ppo::setStackPayloadLabel(5, {"a", "b", "c", "d"}) == "count=5 first=[a,b,c]");
        CHECK(ppo::setStackPayloadLabel(2, {"?", "abc"}) == "count=2 first=[?,abc]");
    });

    runTest("trial_disabled", [] {
        // Fail-closed: LL 26.60.7 MinecraftGame header has an 8-byte
        // multiple-inheritance offset mismatch (+0xB0 LevelListener vs real
        // +0xB8 ResourcePackListener). Unregistered and refused unconditionally.
        CHECK(!ppo::kExperimentTrialCommandEnabled);
    });

    runTest("full_restack_command_name_distinct", [] {
        std::string name = ppo::kFullRestackTrialCommand;
        CHECK(!name.empty());
        CHECK_EQ(name, std::string("tryfullrestack"));
        CHECK(name != ppo::kExperimentTrialCommand);
        CHECK(name != ppo::kReloadRequestTrialCommand);
        CHECK(name != ppo::kAssetProbeCommand);
        for (auto const* verb : {"list", "status", "enable", "disable", "top", "up", "down",
                                 "reload", "apply", "rescan",
                                 "tryvirtualnotify", "tryreloadrequest", "probeassets"}) {
            CHECK(name != verb);
        }
    });

    runTest("full_restack_gate_allows_local_only", [] {
        ppo::FullRestackGateState s;
        s.modLoaded = s.modEnabled = s.hooksInstalled = true;
        s.inWorld = s.localWorld = true;
        s.configParseOk = s.hasLocalPlayer = s.managerIsClient = true;
        std::string why;
        CHECK(ppo::fullRestackScheduleAllowed(s, why));
        CHECK(why.empty());
        CHECK(ppo::fullRestackAllowed(s, why));
        CHECK(why.empty());
    });

    runTest("full_restack_gate_rejects_each", [] {
        auto good = [] {
            ppo::FullRestackGateState s;
            s.modLoaded = s.modEnabled = s.hooksInstalled = true;
            s.inWorld = s.localWorld = true;
            s.configParseOk = s.hasLocalPlayer = s.managerIsClient = true;
            return s;
        };
        auto expectScheduleRefusal = [&](ppo::FullRestackGateState s, const char* wantWord) {
            std::string why;
            CHECK(!ppo::fullRestackScheduleAllowed(s, why));
            CHECK(!why.empty());
            CHECK(why.find(wantWord) != std::string::npos);
            CHECK(!ppo::fullRestackAllowed(s, why));
            CHECK(!why.empty());
        };
        { auto s = good(); s.modLoaded = false; expectScheduleRefusal(s, "not loaded"); }
        { auto s = good(); s.modEnabled = false; expectScheduleRefusal(s, "disabled"); }
        { auto s = good(); s.safeMode = true; expectScheduleRefusal(s, "safe"); }
        { auto s = good(); s.hooksInstalled = false; expectScheduleRefusal(s, "hooks"); }
        { auto s = good(); s.hotFailed = true; expectScheduleRefusal(s, "latched"); }
        { auto s = good(); s.hotInProgress = true; expectScheduleRefusal(s, "progress"); }
        { auto s = good(); s.otherTrialInProgress = true; expectScheduleRefusal(s, "sibling"); }
        { auto s = good(); s.restackInProgress = true; expectScheduleRefusal(s, "recursion"); }
        { auto s = good(); s.cooldownActive = true; expectScheduleRefusal(s, "cooling"); }
        { auto s = good(); s.probeActive = true; expectScheduleRefusal(s, "probe"); }
        { auto s = good(); s.inWorld = false; expectScheduleRefusal(s, "local"); }
        { auto s = good(); s.localWorld = false; expectScheduleRefusal(s, "LAN guests"); }
        auto expectExecOnlyRefusal = [&](ppo::FullRestackGateState s, const char* wantWord) {
            std::string why;
            CHECK(ppo::fullRestackScheduleAllowed(s, why));
            CHECK(!ppo::fullRestackAllowed(s, why));
            CHECK(!why.empty());
            CHECK(why.find(wantWord) != std::string::npos);
        };
        { auto s = good(); s.configParseOk = false; expectExecOnlyRefusal(s, "config"); }
        { auto s = good(); s.hasLocalPlayer = false; expectExecOnlyRefusal(s, "player"); }
        { auto s = good(); s.managerIsClient = false; expectExecOnlyRefusal(s, "client"); }
    });

    runTest("full_restack_cooldown_math", [] {
        CHECK(!ppo::fullRestackCooldownActive(5000, 5000));
        CHECK(!ppo::fullRestackCooldownActive(9000, 5000));
        CHECK(ppo::fullRestackCooldownActive(4999, 5000));
        CHECK(ppo::fullRestackCooldownActive(0, 5000));
        CHECK(!ppo::fullRestackCooldownActive(0, 0));
        CHECK(ppo::fullRestackCooldownActive(-3, 5000));
    });

    runTest("full_restack_gate_allows_remote_when_opted_in", [] {
        ppo::FullRestackGateState s;
        s.modLoaded = s.modEnabled = s.hooksInstalled = true;
        s.inWorld = true;
        s.localWorld = false;
        s.allowRemote = true;
        s.configParseOk = s.hasLocalPlayer = s.managerIsClient = true;
        std::string why;
        CHECK(ppo::fullRestackScheduleAllowed(s, why));
        CHECK(why.empty());
        CHECK(ppo::fullRestackAllowed(s, why));
        CHECK(why.empty());
        // Other safety gates still apply even when allowRemote is true.
        {
            auto t = s;
            t.inWorld = false;
            CHECK(!ppo::fullRestackScheduleAllowed(t, why));
        }
        {
            auto t = s;
            t.managerIsClient = false;
            CHECK(!ppo::fullRestackAllowed(t, why));
        }
    });

    // ---- review regression tests ----

    runTest("manifest_string_format_version", [] {
        std::string good =
            R"({"format_version": "2", "header": {"name": "StrVer", "uuid": ")" + std::string(kUuidA)
            + R"(", "version": [1, 0, 0], "min_engine_version": [1, 21, 0]}, "modules": [{"type": "resources", "uuid": "00000000-0000-0000-0000-000000000001", "version": [1, 0, 0]}]})";
        auto r = ppo::parseManifest(good);
        CHECK(r.ok);
        CHECK_EQ(r.manifest.formatVersion, 2);

        std::string badTrailing =
            R"({"format_version": "2abc", "header": {"name": "Bad", "uuid": ")" + std::string(kUuidA)
            + R"(", "version": [1, 0, 0]}, "modules": [{"type": "resources", "uuid": "00000000-0000-0000-0000-000000000001", "version": [1, 0, 0]}]})";
        auto r2 = ppo::parseManifest(badTrailing);
        CHECK(!r2.ok);
    });

    runTest("import_ignores_readme_without_warning", [] {
        fs::path root  = freshDir("readme_ignore");
        fs::path src   = root / "packs";
        fs::path stage = root / "stage";
        fs::create_directories(src);
        {
            std::ofstream f(src / "README.txt", std::ios::binary);
            f << "Put resource packs here.\n";
        }
        ppo::ImportOptions opts;
        opts.srcDir   = src;
        opts.stageDir = stage;
        opts.limits   = testLimits();
        auto res      = ppo::importPacks(opts);
        CHECK(res.errors.empty());
        CHECK(res.warnings.empty());
        CHECK(res.packs.empty());
    });

    runTest("import_rejects_windows_dangerous_paths", [] {
        auto checkRejected = [](std::string const& badEntry) {
            fs::path root  = freshDir("win_bad_path");
            fs::path src   = root / "packs";
            fs::path stage = root / "stage";
            fs::create_directories(src);
            CHECK(writeZip(
                src / "evil.mcpack",
                {
                    {"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "Evil")},
                    {badEntry, "payload"},
                }
            ));
            ppo::ImportOptions opts;
            opts.srcDir   = src;
            opts.stageDir = stage;
            opts.limits   = testLimits();
            auto res      = ppo::importPacks(opts);
            CHECK(res.packs.empty());
            CHECK(!res.errors.empty());
        };
        checkRejected("textures/foo.png:ads");
        checkRejected("CON");
        checkRejected("textures/NUL.json");
        checkRejected("textures/COM1.png");
        checkRejected("textures/trailing_dot.");
        checkRejected("textures/trailing_space ");
    });

    runTest("import_japanese_utf8_paths", [] {
        fs::path root  = freshDir("jp_utf8");
        fs::path src   = root / "packs";
        fs::path stage = root / "stage";
        fs::create_directories(src);

        std::u8string u8ZipName   = u8"テストパック.mcpack";
        std::u8string u8EntryName = u8"textures/日本語テスト.txt";
        fs::path      zipPath     = src / fs::path(u8ZipName);
        std::string   entryUtf8(reinterpret_cast<char const*>(u8EntryName.data()), u8EntryName.size());

        // Write zip via wide FILE* so non-ASCII Windows path works regardless of ANSI codepage.
        std::FILE* zf = nullptr;
#ifdef _WIN32
        _wfopen_s(&zf, zipPath.c_str(), L"wb");
#else
        zf = std::fopen(zipPath.string().c_str(), "wb");
#endif
        CHECK(zf != nullptr);
        if (!zf) return;
        mz_zip_archive zip{};
        CHECK(mz_zip_writer_init_cfile(&zip, zf, 0) != 0);
        std::string man = manifestText(kUuidA, "[1, 0, 0]", "JP Pack");
        CHECK(mz_zip_writer_add_mem(&zip, "manifest.json", man.data(), man.size(), MZ_DEFAULT_COMPRESSION) != 0);
        std::string body = "hello utf8";
        CHECK(mz_zip_writer_add_mem(&zip, entryUtf8.c_str(), body.data(), body.size(), MZ_DEFAULT_COMPRESSION) != 0);
        CHECK(mz_zip_writer_finalize_archive(&zip) != 0);
        mz_zip_writer_end(&zip);
        std::fclose(zf);

        ppo::ImportOptions opts;
        opts.srcDir   = src;
        opts.stageDir = stage;
        opts.limits   = testLimits();
        auto res      = ppo::importPacks(opts);
        CHECK(res.errors.empty());
        CHECK_EQ(res.packs.size(), 1u);
        if (res.packs.size() == 1u) {
            fs::path extracted = res.packs[0].stagedPath / fs::path(u8EntryName);
            CHECK(fs::exists(extracted));
        }
    });

    runTest("import_streaming_zipbomb_aborts_over_limit", [] {
        // Forge a zip whose central directory + local header claim a tiny
        // uncompressed size, while the actual deflate stream expands beyond
        // limits.maxEntryBytes. Streaming extraction must abort mid-stream.
        fs::path root    = freshDir("forged_bomb");
        fs::path src     = root / "packs";
        fs::path stage   = root / "stage";
        fs::path zipPath = src / "bomb.mcpack";
        fs::create_directories(src);

        std::string bigPayload(64 * 1024, 'A'); // 64 KiB of zeros/As (highly compressible)
        CHECK(writeZip(
            zipPath,
            {
                {"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "Bomb")},
                {"payload.bin", bigPayload},
            }
        ));

        // Patch uncompressed size in both local header (PK\3\4 +22) and central dir (PK\1\2 +24) to 16 bytes
        std::FILE* f = nullptr;
#ifdef _WIN32
        _wfopen_s(&f, zipPath.c_str(), L"r+b");
#else
        f = std::fopen(zipPath.string().c_str(), "r+b");
#endif
        CHECK(f != nullptr);
        if (!f) return;
        std::fseek(f, 0, SEEK_END);
        long sz = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        std::vector<unsigned char> buf(static_cast<size_t>(sz));
        CHECK_EQ(std::fread(buf.data(), 1, buf.size(), f), buf.size());
        auto patchU32 = [&](size_t off, uint32_t v) {
            buf[off + 0] = static_cast<unsigned char>(v & 0xFF);
            buf[off + 1] = static_cast<unsigned char>((v >> 8) & 0xFF);
            buf[off + 2] = static_cast<unsigned char>((v >> 16) & 0xFF);
            buf[off + 3] = static_cast<unsigned char>((v >> 24) & 0xFF);
        };
        for (size_t i = 0; i + 46 < buf.size(); ++i) {
            if (buf[i] == 'P' && buf[i + 1] == 'K' && buf[i + 2] == 3 && buf[i + 3] == 4) {
                unsigned fnLen = buf[i + 26] | (buf[i + 27] << 8);
                if (i + 30 + fnLen <= buf.size()) {
                    std::string nm(reinterpret_cast<char const*>(buf.data() + i + 30), fnLen);
                    if (nm == "payload.bin") patchU32(i + 22, 16);
                }
            } else if (buf[i] == 'P' && buf[i + 1] == 'K' && buf[i + 2] == 1 && buf[i + 3] == 2) {
                unsigned fnLen = buf[i + 28] | (buf[i + 29] << 8);
                if (i + 46 + fnLen <= buf.size()) {
                    std::string nm(reinterpret_cast<char const*>(buf.data() + i + 46), fnLen);
                    if (nm == "payload.bin") patchU32(i + 24, 16);
                }
            }
        }
        std::fseek(f, 0, SEEK_SET);
        CHECK_EQ(std::fwrite(buf.data(), 1, buf.size(), f), buf.size());
        std::fclose(f);

        ppo::ImportOptions opts;
        opts.srcDir                      = src;
        opts.stageDir                    = stage;
        opts.limits                      = testLimits();
        opts.limits.maxEntryBytes        = 4096; // 4 KiB cap; actual stream is 64 KiB
        opts.limits.maxUncompressedBytes = 8192;
        auto res                         = ppo::importPacks(opts);
        CHECK(res.packs.empty());
        CHECK(!res.errors.empty());
    });

    runTest("import_reuse_duplicate_uuid_winner_cleanup", [] {
        fs::path root  = freshDir("reuse_dup_winner");
        fs::path src   = root / "packs";
        fs::path stage = root / "stage";
        fs::create_directories(src);

        // First import: only z_low.mcpack exists and gets staged.
        CHECK(writeZip(src / "z_low.mcpack", {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "Low")}}));
        ppo::ImportOptions opts;
        opts.srcDir        = src;
        opts.stageDir      = stage;
        opts.limits        = testLimits();
        opts.priorityOrder = {"a_high.mcpack", "z_low.mcpack"};
        auto r1            = ppo::importPacks(opts);
        CHECK(r1.errors.empty());
        CHECK_EQ(r1.packs.size(), 1u);

        // Second import: a_high.mcpack (same UUID, higher priority) arrives while z_low is reused.
        // Force a_high to be sorted AFTER z_low alphabetically so z_low is processed (reused) first,
        // then replaced by higher-priority w_high!
        fs::remove(src / "z_low.mcpack");
        fs::remove_all(stage);
        CHECK(writeZip(src / "a_low.mcpack", {{"manifest.json", manifestText(kUuidA, "[1, 0, 0]", "Low")}}));
        opts.priorityOrder = {"z_high.mcpack", "a_low.mcpack"};
        auto r2            = ppo::importPacks(opts);
        CHECK_EQ(r2.packs.size(), 1u);
        fs::path oldDir = r2.packs[0].stagedPath;

        CHECK(writeZip(src / "z_high.mcpack", {{"manifest.json", manifestText(kUuidA, "[2, 0, 0]", "High")}}));
        auto r3 = ppo::importPacks(opts);
        CHECK(r3.errors.empty());
        CHECK_EQ(r3.packs.size(), 1u);
        if (r3.packs.size() == 1u) {
            CHECK_EQ(r3.packs[0].source, std::string("z_high.mcpack"));
            CHECK(!fs::exists(oldDir));
            CHECK(fs::exists(r3.packs[0].stagedPath));
        }
    });

    runTest("config_drag_move_preserves_pack_data", [] {
        using namespace ppo;
        std::string const global = R"({"other":42,"packs":[{"source":"a","enabled":true,"extra":"keep"},{"source":"b","enabled":false},{"source":"c","enabled":true}]})";
        auto r = editConfigJsonMoveTo(global, {}, "c", "a");
        CHECK(r.changed); CHECK(r.error.empty());
        auto doc = nlohmann::ordered_json::parse(r.text);
        CHECK_EQ(doc["packs"][0]["source"].get<std::string>(), "c");
        CHECK_EQ(doc["packs"][1]["extra"].get<std::string>(), "keep");
        CHECK_EQ(doc["other"].get<int>(), 42);
        auto down = editConfigJsonMoveTo(global, {}, "a", "c");
        CHECK(down.changed);
        CHECK_EQ(nlohmann::ordered_json::parse(down.text)["packs"][2]["source"].get<std::string>(), "a");
        auto stale = editConfigJsonMoveTo(global, {}, "a", "missing");
        CHECK(!stale.changed); CHECK(!stale.error.empty()); CHECK_EQ(stale.text, global);
        std::string const server = R"({"packs":[{"source":"x"}],"servers":[{"match":"local","packs":["a","b","c"],"other":3}]})";
        auto sr = editConfigJsonMoveTo(server, EditTarget{true,"local"}, "c", "a");
        CHECK(sr.changed);
        auto sd = nlohmann::ordered_json::parse(sr.text);
        CHECK_EQ(sd["servers"][0]["packs"][0].get<std::string>(), "c");
        CHECK_EQ(sd["servers"][0]["other"].get<int>(), 3);
        CHECK_EQ(sd["packs"][0]["source"].get<std::string>(), "x");
    });
    runTest("server_ui_priority_config_and_paths", [] {
        auto def = ppo::parseConfig("{}");
        CHECK(def.config.serverUiPriority);
        auto off = ppo::parseConfig(R"({"serverUiPriority":false})");
        CHECK(!off.config.serverUiPriority);
        auto on = ppo::parseConfig(R"({"serverUiPriority":true})");
        CHECK(on.config.serverUiPriority);
        CHECK(ppo::isServerUiAsset("textures/ui/button.png"));
        CHECK(ppo::isServerUiAsset("./TEXTURES\\GUI\\icon.png"));
        CHECK(ppo::isServerUiAsset("font/default8.png"));
        CHECK(ppo::isServerUiAsset("ui/hud_screen.json"));
        CHECK(!ppo::isServerUiAsset("textures/blocks/stone.png"));
        CHECK(!ppo::isServerUiAsset("textures/uistuff/test.png"));
    });
    runTest("server_packs_display_order_and_read_only", [] {
        using namespace ppo::ui;
        ServerDisplayInfo matched{"ab", "1", "", -1, false};
        matchServerStack(matched, {"x", "AB"}, {"other", "Server Name"}, false);
        CHECK_EQ(matched.appliedIndex, 1); CHECK_EQ(matched.name, "Server Name");
        matchServerStack(matched, {"ab", "AB"}, {"one", "two"}, false);
        CHECK_EQ(matched.appliedIndex, -1); CHECK(matched.name.empty());
        matchServerStack(matched, {"ab"}, {"local copy"}, true);
        CHECK_EQ(matched.appliedIndex, -1); CHECK(matched.name.empty());
        matchServerStack(matched, {"other"}, {"Other"}, false);
        CHECK_EQ(matched.appliedIndex, -1);
        std::vector<PanelRow> rows(1);
        rows[0].name = "local";
        appendServerRows(rows, {{"unresolved", "1", "", -1, true}, {"b", "2", "Second", 8, true}, {"a", "1", "First", 3, false}});
        CHECK_EQ(rows.size(), 4u);
        CHECK_EQ(rows[1].name, "First"); CHECK_EQ(rows[1].appliedIndex, 3);
        CHECK_EQ(rows[2].name, "Second"); CHECK(rows[2].serverRequired);
        CHECK_EQ(rows[3].name, "unresolved"); CHECK_EQ(rows[3].appliedIndex, -1);
        for (size_t i=1; i<rows.size(); ++i) { CHECK(rows[i].serverPack); CHECK(!rows[i].canToggle()); CHECK(!rows[i].canUp()); CHECK(!rows[i].canDown()); }
        std::vector<PanelRow> current(2);
        current[0].name = "inactive"; current[0].source = "inactive"; current[0].staged = true; current[0].listed = true;
        current[1].name = "local"; current[1].source = "local"; current[1].staged = true; current[1].listed = true; current[1].enabled = true;
        std::vector<ppo::StagedPack> staged(2);
        staged[0].source = "inactive"; staged[0].uuid = "unused";
        staged[1].source = "local"; staged[1].uuid = "local-uuid";
        appendServerRows(current, {{"server", "1", "Server", 0, true}});
        orderRowsByApplied(current, staged, {"server", "local-uuid"}, false);
        CHECK(current[0].serverPack); CHECK_EQ(current[1].source, "local"); CHECK_EQ(current[2].source, "inactive");
        std::swap(current[1], current[2]); // rebuild in config order, as the UI does
        current[2].enabled = false;
        orderRowsByApplied(current, staged, {"server", "local-uuid"}, true);
        CHECK_EQ(current[0].source, "inactive"); CHECK_EQ(current[1].source, "local"); CHECK(current[2].serverPack);
        current[0].listIndex = 1; current[1].listIndex = 0;
        std::swap(current[0], current[1]);
        orderRowsByApplied(current, staged, {"server", "local-uuid"}, true);
        CHECK_EQ(current[0].source, "local"); CHECK_EQ(current[1].source, "inactive"); CHECK(current[2].serverPack);
    });
    runTest("overlay_rows_single_priority_list", [] {
        using namespace ppo::ui;
        ppo::AppConfig cfg;
        cfg.packs = {{"a.mcpack", false}, {"b.mcpack", true}};
        std::vector<ppo::StagedPack> staged(3);
        staged[0].source = "a.mcpack"; staged[0].uuid = "ua"; staged[0].name = "A";
        staged[1].source = "b.mcpack"; staged[1].uuid = "ub"; staged[1].name = "B";
        staged[2].source = "c.mcpack"; staged[2].uuid = "uc"; staged[2].name = "C";
        ppo::EditTarget target;
        auto rows = buildOverlayRows(cfg, staged, target, {{"srv", "1", "Server", 1, true}}, {"ub", "srv"});
        CHECK_EQ(rows.size(), 4u);
        // Disabled "a" keeps its config position (regression: it must not move to applied order).
        CHECK_EQ(rows[0].source, "a.mcpack"); CHECK_EQ(overlaySection(rows[0]), 0);
        CHECK_EQ(rows[1].source, "b.mcpack"); CHECK_EQ(rows[1].appliedIndex, 0);
        CHECK(rows[2].serverPack); CHECK_EQ(overlaySection(rows[2]), 1);
        CHECK_EQ(rows[3].source, "c.mcpack"); CHECK_EQ(overlaySection(rows[3]), 2);
        CHECK_EQ(overlayRowStatus(rows[0], true).text, "無効");
        CHECK(overlayRowStatus(rows[1], true).tone == RowTone::Active);
        CHECK_EQ(overlayRowStatus(rows[2], true).text, "適用中 2位");
        CHECK_EQ(overlayRowStatus(rows[3], true).text, "未使用");
        auto pendingOn = rows[0]; pendingOn.enabled = true;
        CHECK_EQ(overlayRowStatus(pendingOn, true).text, "再参加で適用");
        auto pendingOff = rows[1]; pendingOff.enabled = false;
        CHECK_EQ(overlayRowStatus(pendingOff, true).text, "再参加で解除");
        CHECK_EQ(overlayRowStatus(pendingOff, false).text, "無効");
    });
    runTest("overlay_layout_sections_scroll_and_hits", [] {
        using namespace ppo::ui;
        std::vector<int> sections = {0, 0, 0, 1, 2, 2};
        auto l = overlayLayout(640.0f, 400.0f, sections, 0);
        CHECK_EQ(l.items.size(), 9u); // 3 headers + 6 rows
        CHECK_EQ(l.items[0].row, -1); CHECK_EQ(l.items[1].row, 0); CHECK_EQ(l.items[4].row, -1);
        CHECK_EQ(l.maxFirstItem, 0);
        CHECK(l.x >= 0 && l.y >= 0 && l.listBottom <= l.footerTop);
        float rowY = l.itemY(2) + 5;
        auto body = overlayHitTest(l, l.x + 40, rowY);
        CHECK(body.zone == OverlayZone::RowBody); CHECK_EQ(body.row, 1);
        auto tog = overlayHitTest(l, l.toggleLeft() + 5, rowY);
        CHECK(tog.zone == OverlayZone::RowToggle); CHECK_EQ(tog.row, 1);
        CHECK(overlayHitTest(l, l.x + 40, l.itemY(0) + 3).row == -1); // header
        CHECK(overlayHitTest(l, l.x - 2, rowY).zone == OverlayZone::Outside);
        auto cr = overlayCloseRect(l);
        CHECK(overlayHitTest(l, cr.x0 + 1, cr.y0 + 1).zone == OverlayZone::Close);
        auto rr = overlayReloadRect(l);
        CHECK(overlayHitTest(l, rr.x0 + 1, rr.y0 + 1).zone == OverlayZone::Reload);
        // Drop gaps among local rows only.
        CHECK_EQ(overlayDropGap(l, l.itemY(1) + 2), 0);
        CHECK_EQ(overlayDropGap(l, l.itemY(1) + 15), 1);
        CHECK_EQ(overlayDropGap(l, l.itemY(3) + 15), 3);
        CHECK_EQ(overlayDropGap(l, l.itemY(8)), 3);
        CHECK_EQ(overlayDropIndex(0, 3), 2);
        CHECK_EQ(overlayDropIndex(2, 0), 0);
        CHECK_EQ(overlayDropIndex(1, 1), 1);
        CHECK_EQ(overlayDropIndex(1, 2), 1);
        CHECK_EQ(overlayDropGap(overlayLayout(640.0f, 400.0f, {1, 2}, 0), 100.0f), -1);
        // Small screens: scrolling keeps the requested row inside the viewport.
        std::vector<int> many(30, 0);
        for (float h : {186.0f, 240.0f, 400.0f}) {
            auto s = overlayLayout(640.0f, h, many, 0);
            CHECK(s.maxFirstItem > 0);
            for (int row : {0, 10, 29, 3}) {
                auto t = overlayLayout(640.0f, h, many, overlayScrollToRow(s, row));
                CHECK(t.itemVisible(overlayItemOfRow(t, row)));
                s = t;
            }
            auto end = overlayLayout(640.0f, h, many, 999);
            CHECK_EQ(end.firstItem, end.maxFirstItem);
            CHECK(end.itemVisible(static_cast<int>(end.items.size()) - 1));
        }
        auto top = overlayLayout(640.0f, 240.0f, many, 0);
        CHECK_EQ(overlayScrollToRow(top, 0), 0); // keeps the section header
    });
    std::cout << "\n" << g_pass << " passed, " << g_fail << " failed (" << g_testCount << " tests)\n";
    return g_fail == 0 ? 0 : 1;
}
