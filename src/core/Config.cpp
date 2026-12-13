// Tolerant config parsing: unknown keys ignored, wrong-typed values replaced
// by defaults with a warning, syntax errors produce defaults + error list.

#include "Config.h"

#include <cctype>
#include <utility>

#include <nlohmann/json.hpp>

namespace ppo {
namespace {

using nlohmann::json;

bool isBool(json const& j) { return j.is_boolean(); }
bool isStr(json const& j) { return j.is_string(); }

bool getBool(json const& obj, char const* key, bool def, std::vector<std::string>& warnings) {
    auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) return def;
    if (!isBool(*it)) {
        warnings.emplace_back(std::string("config: '") + key + "' should be a boolean, using default");
        return def;
    }
    return it->get<bool>();
}

std::uint64_t
getU64(json const& obj, char const* key, std::uint64_t def, std::vector<std::string>& warnings) {
    auto it = obj.find(key);
    if (it == obj.end() || it->is_null()) return def;
    if (!it->is_number_unsigned() && !it->is_number_integer()) {
        warnings.emplace_back(std::string("config: limits.") + key + " should be a number, using default");
        return def;
    }
    long long v = it->get<long long>();
    if (v <= 0) {
        warnings.emplace_back(std::string("config: limits.") + key + " must be positive, using default");
        return def;
    }
    return static_cast<std::uint64_t>(v);
}

} // namespace

std::string toLower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) out.push_back(static_cast<char>(std::tolower(c)));
    return out;
}

bool serverPatternMatches(std::string_view pattern, std::string_view key) {
    // Case-insensitive glob with '*' only. Classic two-pointer matcher.
    std::string p = toLower(pattern);
    std::string k = toLower(key);
    size_t pi = 0, ki = 0, star = std::string::npos, mark = 0;
    while (ki < k.size()) {
        if (pi < p.size() && (p[pi] == k[ki])) {
            ++pi;
            ++ki;
        } else if (pi < p.size() && p[pi] == '*') {
            star = pi++;
            mark = ki;
        } else if (star != std::string::npos) {
            pi = star + 1;
            ki = ++mark;
        } else {
            return false;
        }
    }
    while (pi < p.size() && p[pi] == '*') ++pi;
    return pi == p.size();
}

std::string defaultConfigText() {
    return R"({
  "version": 1,
  "enabled": true,
  "verboseLog": false,
  "safeMode": false,
  "serverUiPriority": true,
  "composeStrategy": "auto",
  "hotReload": {
    "enabled": true,
    "method": "auto",
    "watchConfig": true,
    "minIntervalMs": 5000,
    "rebuildChunks": true,
    "allowRescan": true,
    "atlasTimeoutMs": 15000,
    "settleMs": 800,
    "mode": "deferred",
    "repairSteps": [],
    "diagComposeTrace": false,
    "allowExternalRestack": false
  },
  "packs": [],
  "servers": [],
  "limits": {
    "maxArchiveBytes": 268435456,
    "maxUncompressedBytes": 1073741824,
    "maxEntries": 20000,
    "maxEntryBytes": 268435456,
    "maxCompressionRatio": 200
  }
}
)";
}

ComposeStrategy composeStrategyFromString(std::string_view s, bool& ok) {
    std::string v = toLower(s);
    ok            = true;
    if (v == "auto") return ComposeStrategy::Auto;
    if (v == "prepend") return ComposeStrategy::Prepend;
    if (v == "rebuild") return ComposeStrategy::Rebuild;
    ok = false;
    return ComposeStrategy::Auto;
}

const char* composeStrategyName(ComposeStrategy s) {
    switch (s) {
    case ComposeStrategy::Prepend: return "prepend";
    case ComposeStrategy::Rebuild: return "rebuild";
    case ComposeStrategy::Auto:
    default:                       return "auto";
    }
}

ComposeStrategy decideEffectiveStrategy(
    ComposeStrategy cfg,
    bool            pinned,
    bool            hasManagedInactive
) {
    if (cfg == ComposeStrategy::Prepend) return ComposeStrategy::Prepend;
    if (cfg == ComposeStrategy::Rebuild) return ComposeStrategy::Rebuild;
    if (pinned && !hasManagedInactive) return ComposeStrategy::Prepend;
    return ComposeStrategy::Rebuild;
}

HotReloadMethod hotReloadMethodFromString(std::string_view s, bool& ok) {
    std::string v = toLower(s);
    ok            = true;
    if (v == "auto") return HotReloadMethod::Auto;
    if (v == "compose") return HotReloadMethod::Compose;
    if (v == "notify") return HotReloadMethod::Notify;
    ok = false;
    return HotReloadMethod::Auto;
}

const char* hotReloadMethodName(HotReloadMethod m) {
    switch (m) {
    case HotReloadMethod::Compose: return "compose";
    case HotReloadMethod::Notify:   return "notify";
    case HotReloadMethod::Auto:
    default:                        return "auto";
    }
}

HotReloadMode hotReloadModeFromString(std::string_view s, bool& ok) {
    std::string v = toLower(s);
    ok            = true;
    if (v == "live") return HotReloadMode::Live;
    if (v == "deferred") return HotReloadMode::Deferred;
    ok = false;
    return HotReloadMode::Deferred;
}

const char* hotReloadModeName(HotReloadMode m) {
    switch (m) {
    case HotReloadMode::Live: return "live";
    case HotReloadMode::Deferred:
    default:                   return "deferred";
    }
}

namespace {

struct RepairStepAlias {
    const char* canonical;
};
const RepairStepAlias kKnownRepairSteps[] = {
    {"flagTrue"},
    {"beginFirst"},
    {"cleanMaterials"},
    {"deviceLost"},
    {"deviceLostPlayer"},
    {"secondNotify"},
    {"rebuildChunksLate"},
};

} // namespace

bool isKnownRepairStep(std::string_view s) {
    std::string v = toLower(s);
    for (auto const& k : kKnownRepairSteps) {
        if (v == toLower(k.canonical)) return true;
    }
    return false;
}

bool isUnsupportedRepairStep(std::string_view s) {
    return toLower(s) == "resumereloadactors" || toLower(s) == "gamedevicelost"
        || toLower(s) == "reloadblocktextures";
}

const char* unsupportedRepairStepReason(std::string_view s) {
    std::string v = toLower(s);
    if (v == "resumereloadactors") return "MCNAPI target, unlinkable in this build";
    if (v == "gamedevicelost") {
        return "unsafe: whole-game device loss without a proven restore path";
    }
    if (v == "reloadblocktextures") {
        return "unsafe: level Experiments lifetime cannot be established from headers";
    }
    return "";
}

std::string canonicalRepairStepName(std::string_view s) {
    std::string v = toLower(s);
    for (auto const& k : kKnownRepairSteps) {
        if (v == toLower(k.canonical)) return k.canonical;
    }
    return {};
}

std::vector<std::string> effectiveRepairSteps(HotReloadConfig const& hr) {
    if (!hr.repairSteps.empty()) return hr.repairSteps;
    if (hr.rebuildChunks) return {"rebuildChunksLate"};
    return {};
}

ConfigLoadResult parseConfig(std::string_view text) {
    ConfigLoadResult result; // starts as defaults
    json             doc;
    try {
        doc = json::parse(text.begin(), text.end());
    } catch (std::exception const& e) {
        result.parseFailed = true;
        result.errors.emplace_back(std::string("config: JSON parse error: ") + e.what());
        return result;
    }
    if (!doc.is_object()) {
        result.parseFailed = true;
        result.errors.emplace_back("config: root must be a JSON object");
        return result;
    }

    if (auto it = doc.find("version"); it != doc.end() && !it->is_null()) {
        if (it->is_number_integer()) {
            result.config.version = it->get<int>();
        } else {
            result.warnings.emplace_back("config: 'version' should be an integer, using default");
        }
    }

    result.config.enabled    = getBool(doc, "enabled", true, result.warnings);
    result.config.verboseLog = getBool(doc, "verboseLog", false, result.warnings);
    result.config.safeMode   = getBool(doc, "safeMode", false, result.warnings);
    result.config.serverUiPriority = getBool(doc, "serverUiPriority", true, result.warnings);

    if (auto it = doc.find("composeStrategy"); it != doc.end() && !it->is_null()) {
        if (!it->is_string()) {
            result.warnings.emplace_back("config: 'composeStrategy' should be a string, using default \"auto\"");
        } else {
            bool            ok = false;
            ComposeStrategy s  = composeStrategyFromString(it->get<std::string>(), ok);
            if (!ok) {
                result.warnings.emplace_back(
                    "config: unknown composeStrategy '" + it->get<std::string>() + "', using default \"auto\""
                );
            } else {
                result.config.composeStrategy = s;
            }
        }
    }

    if (auto it = doc.find("hotReload"); it != doc.end() && !it->is_null()) {
        if (!it->is_object()) {
            result.warnings.emplace_back("config: 'hotReload' should be an object, using defaults");
        } else {
            json const& hr                                 = *it;
            result.config.hotReload.enabled                = getBool(hr, "enabled", true, result.warnings);
            result.config.hotReload.watchConfig            = getBool(hr, "watchConfig", true, result.warnings);
            result.config.hotReload.rebuildChunks          = getBool(hr, "rebuildChunks", true, result.warnings);
            result.config.hotReload.allowRescan            = getBool(hr, "allowRescan", true, result.warnings);
            result.config.hotReload.diagComposeTrace       = getBool(hr, "diagComposeTrace", false, result.warnings);
            result.config.hotReload.allowExternalRestack   = getBool(hr, "allowExternalRestack", false, result.warnings);
            if (auto m = hr.find("method"); m != hr.end() && !m->is_null()) {
                if (!m->is_string()) {
                    result.warnings.emplace_back(
                        "config: 'hotReload.method' should be a string, using default \"auto\""
                    );
                } else {
                    bool            ok = false;
                    HotReloadMethod hm = hotReloadMethodFromString(m->get<std::string>(), ok);
                    if (!ok) {
                        result.warnings.emplace_back(
                            "config: unknown hotReload.method '" + m->get<std::string>()
                            + "', using default \"auto\""
                        );
                    } else {
                        result.config.hotReload.method = hm;
                    }
                }
            }
            if (auto m = hr.find("minIntervalMs"); m != hr.end() && !m->is_null()) {
                if (!m->is_number_integer() && !m->is_number_unsigned()) {
                    result.warnings.emplace_back(
                        "config: 'hotReload.minIntervalMs' should be a number, using default"
                    );
                } else {
                    long long v = m->get<long long>();
                    if (v < 0) {
                        result.warnings.emplace_back(
                            "config: 'hotReload.minIntervalMs' must not be negative, using default"
                        );
                    } else {
                        result.config.hotReload.minIntervalMs = v;
                    }
                }
            }
            if (auto m = hr.find("atlasTimeoutMs"); m != hr.end() && !m->is_null()) {
                if (!m->is_number_integer() && !m->is_number_unsigned()) {
                    result.warnings.emplace_back(
                        "config: 'hotReload.atlasTimeoutMs' should be a number, using default"
                    );
                } else {
                    long long v = m->get<long long>();
                    if (v < 0) {
                        result.warnings.emplace_back(
                            "config: 'hotReload.atlasTimeoutMs' must not be negative, using default"
                        );
                    } else {
                        result.config.hotReload.atlasTimeoutMs = v;
                    }
                }
            }
            if (auto m = hr.find("settleMs"); m != hr.end() && !m->is_null()) {
                if (!m->is_number_integer() && !m->is_number_unsigned()) {
                    result.warnings.emplace_back(
                        "config: 'hotReload.settleMs' should be a number, using default"
                    );
                } else {
                    long long v = m->get<long long>();
                    if (v < 0) {
                        result.warnings.emplace_back(
                            "config: 'hotReload.settleMs' must not be negative, using default"
                        );
                    } else {
                        result.config.hotReload.settleMs = v;
                    }
                }
            }
            if (auto m = hr.find("mode"); m != hr.end() && !m->is_null()) {
                if (!m->is_string()) {
                    result.warnings.emplace_back(
                        "config: 'hotReload.mode' should be a string, using default \"deferred\""
                    );
                } else {
                    bool          ok = false;
                    HotReloadMode hm = hotReloadModeFromString(m->get<std::string>(), ok);
                    if (!ok) {
                        result.warnings.emplace_back(
                            "config: unknown hotReload.mode '" + m->get<std::string>()
                            + "', using default \"deferred\""
                        );
                    } else {
                        result.config.hotReload.mode = hm;
                    }
                }
            }
            if (auto m = hr.find("repairSteps"); m != hr.end() && !m->is_null()) {
                if (!m->is_array()) {
                    result.warnings.emplace_back(
                        "config: 'hotReload.repairSteps' should be an array, using empty list"
                    );
                } else {
                    size_t idx = 0;
                    for (auto const& e : *m) {
                        if (!e.is_string()) {
                            result.warnings.emplace_back(
                                "config: hotReload.repairSteps[" + std::to_string(idx)
                                + "] must be a string, skipped"
                            );
                        } else {
                            std::string name = e.get<std::string>();
                            if (isUnsupportedRepairStep(name)) {
                                result.warnings.emplace_back(
                                    std::string("config: hotReload.repairSteps '") + name
                                    + "' disabled: " + unsupportedRepairStepReason(name) + ", ignored"
                                );
                            } else {
                                std::string canon = canonicalRepairStepName(name);
                                if (canon.empty()) {
                                    result.warnings.emplace_back(
                                        "config: unknown hotReload.repairSteps '" + name + "', ignored"
                                    );
                                } else {
                                    result.config.hotReload.repairSteps.push_back(canon);
                                }
                            }
                        }
                        ++idx;
                    }
                }
            }
        }
    }

    if (auto it = doc.find("packs"); it != doc.end() && !it->is_null()) {
        if (!it->is_array()) {
            result.warnings.emplace_back("config: 'packs' should be an array, using empty list");
        } else {
            size_t idx = 0;
            for (auto const& e : *it) {
                if (!e.is_object()) {
                    result.warnings.emplace_back(
                        "config: packs[" + std::to_string(idx) + "] should be an object, skipped"
                    );
                    ++idx;
                    continue;
                }
                PackEntry pe;
                bool      ok = true;
                if (auto s = e.find("source"); s != e.end() && !s->is_null()) {
                    if (!isStr(*s) || s->get<std::string>().empty()) {
                        result.warnings.emplace_back(
                            "config: packs[" + std::to_string(idx) + "].source must be a non-empty string, skipped"
                        );
                        ok = false;
                    } else {
                        pe.source = s->get<std::string>();
                    }
                } else {
                    result.warnings.emplace_back(
                        "config: packs[" + std::to_string(idx) + "] has no 'source', skipped"
                    );
                    ok = false;
                }
                pe.enabled = getBool(e, "enabled", true, result.warnings);
                if (ok) result.config.packs.push_back(std::move(pe));
                ++idx;
            }
        }
    }

    if (auto it = doc.find("servers"); it != doc.end() && !it->is_null()) {
        if (!it->is_array()) {
            result.warnings.emplace_back("config: 'servers' should be an array, using empty list");
        } else {
            size_t idx = 0;
            for (auto const& e : *it) {
                if (!e.is_object()) {
                    result.warnings.emplace_back(
                        "config: servers[" + std::to_string(idx) + "] should be an object, skipped"
                    );
                    ++idx;
                    continue;
                }
                ServerEntry se;
                bool        ok = true;
                if (auto m = e.find("match"); m != e.end() && !m->is_null()) {
                    if (!isStr(*m) || m->get<std::string>().empty()) {
                        result.warnings.emplace_back(
                            "config: servers[" + std::to_string(idx) + "].match must be a non-empty string, skipped"
                        );
                        ok = false;
                    } else {
                        se.match = m->get<std::string>();
                    }
                } else {
                    result.warnings.emplace_back(
                        "config: servers[" + std::to_string(idx) + "] has no 'match', skipped"
                    );
                    ok = false;
                }
                se.enabled = getBool(e, "enabled", true, result.warnings);
                if (auto p = e.find("packs"); p != e.end() && !p->is_null()) {
                    if (!p->is_array()) {
                        result.warnings.emplace_back(
                            "config: servers[" + std::to_string(idx)
                            + "].packs should be an array, using global list"
                        );
                    } else {
                        std::vector<std::string> list;
                        for (auto const& s : *p) {
                            if (isStr(s)) list.push_back(s.get<std::string>());
                            else
                                result.warnings.emplace_back(
                                    "config: servers[" + std::to_string(idx)
                                    + "].packs entries must be strings, skipped entry"
                                );
                        }
                        se.packs = std::move(list);
                    }
                }
                if (ok) result.config.servers.push_back(std::move(se));
                ++idx;
            }
        }
    }

    if (auto it = doc.find("limits"); it != doc.end() && !it->is_null()) {
        if (!it->is_object()) {
            result.warnings.emplace_back("config: 'limits' should be an object, using defaults");
        } else {
            result.config.limits.maxArchiveBytes =
                getU64(*it, "maxArchiveBytes", result.config.limits.maxArchiveBytes, result.warnings);
            result.config.limits.maxUncompressedBytes = getU64(
                *it, "maxUncompressedBytes", result.config.limits.maxUncompressedBytes, result.warnings
            );
            result.config.limits.maxEntries =
                getU64(*it, "maxEntries", result.config.limits.maxEntries, result.warnings);
            result.config.limits.maxEntryBytes =
                getU64(*it, "maxEntryBytes", result.config.limits.maxEntryBytes, result.warnings);
            result.config.limits.maxCompressionRatio =
                getU64(*it, "maxCompressionRatio", result.config.limits.maxCompressionRatio, result.warnings);
        }
    }

    return result;
}

ConfigLoadResult loadConfig(std::filesystem::path const& path) {
    ConfigLoadResult result;
    std::error_code  ec;
    if (!std::filesystem::exists(path, ec)) {
        result.fileMissing = true;
        result.warnings.emplace_back("config: file not found, using defaults");
        return result;
    }
    // Read whole file (binary-safe).
    FILE* f = nullptr;
#ifdef _WIN32
    _wfopen_s(&f, path.c_str(), L"rb");
#else
    f = std::fopen(path.string().c_str(), "rb");
#endif
    if (!f) {
        result.parseFailed = true;
        result.errors.emplace_back("config: cannot open file for reading");
        return result;
    }
    std::string text;
    char        buf[8192];
    size_t      n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0) text.append(buf, n);
    std::fclose(f);
    // Strip UTF-8 BOM if present.
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF
        && static_cast<unsigned char>(text[1]) == 0xBB && static_cast<unsigned char>(text[2]) == 0xBF) {
        text.erase(0, 3);
    }
    return parseConfig(text);
}

// ---- /ppo config-edit helpers ----

namespace {

using ordered_json = nlohmann::ordered_json;

bool sameSource(std::string_view a, std::string_view b) { return toLower(a) == toLower(b); }

// Find the index of `source` in a string list (case-insensitive). -1 when missing.
long long findInStringList(std::vector<std::string> const& list, std::string const& source) {
    for (size_t i = 0; i < list.size(); ++i) {
        if (sameSource(list[i], source)) return static_cast<long long>(i);
    }
    return -1;
}

long long findInPackList(std::vector<PackEntry> const& list, std::string const& source) {
    for (size_t i = 0; i < list.size(); ++i) {
        if (sameSource(list[i].source, source)) return static_cast<long long>(i);
    }
    return -1;
}

ServerEntry* findProfile(AppConfig& cfg, EditTarget const& target) {
    if (!target.perServer) return nullptr;
    for (auto& se : cfg.servers) {
        if (se.match == target.profile && se.packs.has_value()) return &se;
    }
    return nullptr;
}

} // namespace

EditTarget resolveEditTarget(
    AppConfig const&                cfg,
    std::vector<std::string> const& serverKeys
) {
    for (auto const& se : cfg.servers) {
        for (auto const& key : serverKeys) {
            if (!key.empty() && serverPatternMatches(se.match, key)) {
                if (se.packs.has_value()) return EditTarget{true, se.match};
                return EditTarget{false, {}};
            }
        }
    }
    return EditTarget{false, {}};
}

bool isEditTargetDisabled(AppConfig const& cfg, EditTarget const& target) {
    if (!target.perServer) return false;
    for (auto const& se : cfg.servers) {
        if (se.match == target.profile) return !se.enabled;
    }
    return false;
}

bool editTargetContains(AppConfig const& cfg, EditTarget const& target, std::string const& source) {
    if (target.perServer) {
        for (auto const& se : cfg.servers) {
            if (se.match == target.profile && se.packs.has_value()) {
                return findInStringList(*se.packs, source) >= 0;
            }
        }
        return false;
    }
    return findInPackList(cfg.packs, source) >= 0;
}

bool configSetPackEnabled(
    AppConfig&        cfg,
    EditTarget const& target,
    std::string const& source,
    bool              enabled,
    bool              addIfMissing,
    bool&             added
) {
    added = false;
    if (ServerEntry* se = findProfile(cfg, target)) {
        long long idx = findInStringList(*se->packs, source);
        if (idx >= 0) {
            if (!enabled) {
                se->packs->erase(se->packs->begin() + idx);
                return true;
            }
            return false; // already listed
        }
        if (enabled && addIfMissing) {
            se->packs->push_back(source);
            added = true;
            return true;
        }
        return false;
    }
    long long idx = findInPackList(cfg.packs, source);
    if (idx >= 0) {
        PackEntry& pe = cfg.packs[static_cast<size_t>(idx)];
        if (pe.enabled == enabled) return false;
        pe.enabled = enabled;
        return true;
    }
    if (enabled && addIfMissing) {
        cfg.packs.push_back(PackEntry{source, true});
        added = true;
        return true;
    }
    return false;
}

bool configMovePack(AppConfig& cfg, EditTarget const& target, std::string const& source, PackMove mv) {
    auto moveIn = [](auto& list, long long idx, PackMove m) -> bool {
        if (idx < 0) return false;
        size_t i = static_cast<size_t>(idx);
        switch (m) {
        case PackMove::Top:
            if (i == 0) return false;
            { auto e = std::move(list[i]); list.erase(list.begin() + i); list.insert(list.begin(), std::move(e)); }
            return true;
        case PackMove::Up:
            if (i == 0) return false;
            std::swap(list[i], list[i - 1]);
            return true;
        case PackMove::Down:
            if (i + 1 >= list.size()) return false;
            std::swap(list[i], list[i + 1]);
            return true;
        }
        return false;
    };
    if (ServerEntry* se = findProfile(cfg, target)) {
        return moveIn(*se->packs, findInStringList(*se->packs, source), mv);
    }
    return moveIn(cfg.packs, findInPackList(cfg.packs, source), mv);
}

namespace {

// JSON-level list helpers (ordered_json, key-preserving).
long long findInJsonStrings(ordered_json const& arr, std::string const& source) {
    long long i = 0;
    for (auto const& e : arr) {
        if (e.is_string() && sameSource(e.get<std::string>(), source)) return i;
        ++i;
    }
    return -1;
}

long long findInJsonPacks(ordered_json const& arr, std::string const& source) {
    long long i = 0;
    for (auto const& e : arr) {
        if (e.is_object()) {
            auto s = e.find("source");
            if (s != e.end() && s->is_string() && sameSource(s->get<std::string>(), source)) return i;
        }
        ++i;
    }
    return -1;
}

bool moveInJsonArray(ordered_json& arr, long long idx, PackMove mv) {
    if (idx < 0 || arr.empty()) return false;
    size_t i = static_cast<size_t>(idx);
    if (i >= arr.size()) return false;
    switch (mv) {
    case PackMove::Top:
        if (i == 0) return false;
        {
            ordered_json e = std::move(arr[i]);
            arr.erase(arr.begin() + static_cast<ordered_json::difference_type>(i));
            arr.insert(arr.begin(), std::move(e));
        }
        return true;
    case PackMove::Up:
        if (i == 0) return false;
        std::swap(arr[i], arr[i - 1]);
        return true;
    case PackMove::Down:
        if (i + 1 >= arr.size()) return false;
        std::swap(arr[i], arr[i + 1]);
        return true;
    }
    return false;
}

} // namespace

JsonEditResult editConfigJsonToggle(
    std::string_view  text,
    EditTarget const& target,
    std::string const& source,
    bool              enabled,
    bool              addIfMissing
) {
    JsonEditResult r;
    r.text = std::string(text);
    ordered_json doc;
    try {
        doc = ordered_json::parse(text.begin(), text.end());
    } catch (std::exception const& e) {
        r.error = std::string("config: JSON parse error: ") + e.what();
        return r;
    }
    if (!doc.is_object()) {
        r.error = "config: root must be a JSON object";
        return r;
    }
    bool changed = false;
    if (target.perServer) {
        auto sv = doc.find("servers");
        if (sv == doc.end() || !sv->is_array()) {
            r.error = "config: server profile '" + target.profile + "' not found";
            return r;
        }
        bool found = false;
        for (auto& se : *sv) {
            if (!se.is_object()) continue;
            auto m = se.find("match");
            auto p = se.find("packs");
            if (m == se.end() || !m->is_string() || m->get<std::string>() != target.profile) continue;
            if (p == se.end() || !p->is_array()) continue;
            found = true;
            long long idx = findInJsonStrings(*p, source);
            if (idx >= 0) {
                if (!enabled) {
                    p->erase(p->begin() + static_cast<ordered_json::difference_type>(idx));
                    changed = true;
                }
            } else if (enabled && addIfMissing) {
                p->push_back(source);
                changed = true;
            }
            break;
        }
        if (!found) {
            r.error = "config: server profile '" + target.profile + "' has no packs list";
            return r;
        }
    } else {
        auto pk = doc.find("packs");
        if (pk == doc.end() || pk->is_null()) {
            if (enabled && addIfMissing) {
                doc["packs"] = ordered_json::array();
                pk           = doc.find("packs");
            } else {
                r.error = "config: no 'packs' list";
                return r;
            }
        }
        if (!pk->is_array()) {
            r.error = "config: 'packs' should be an array";
            return r;
        }
        long long idx = findInJsonPacks(*pk, source);
        if (idx >= 0) {
            auto& e = (*pk)[static_cast<size_t>(idx)];
            bool cur = true;
            if (auto en = e.find("enabled"); en != e.end() && en->is_boolean()) cur = en->get<bool>();
            if (cur != enabled) {
                e["enabled"] = enabled;
                changed      = true;
            }
        } else if (enabled && addIfMissing) {
            ordered_json e        = ordered_json::object();
            e["source"]           = source;
            e["enabled"]          = true;
            pk->push_back(std::move(e));
            changed = true;
        }
    }
    if (changed) {
        r.text    = doc.dump(2) + "\n";
        r.changed = true;
    }
    return r;
}

JsonEditResult editConfigJsonMove(
    std::string_view  text,
    EditTarget const& target,
    std::string const& source,
    PackMove          mv
) {
    JsonEditResult r;
    r.text = std::string(text);
    ordered_json doc;
    try {
        doc = ordered_json::parse(text.begin(), text.end());
    } catch (std::exception const& e) {
        r.error = std::string("config: JSON parse error: ") + e.what();
        return r;
    }
    if (!doc.is_object()) {
        r.error = "config: root must be a JSON object";
        return r;
    }
    bool applied = false;
    bool exists  = false;
    if (target.perServer) {
        auto sv = doc.find("servers");
        if (sv == doc.end() || !sv->is_array()) {
            r.error = "config: server profile '" + target.profile + "' not found";
            return r;
        }
        bool found = false;
        for (auto& se : *sv) {
            if (!se.is_object()) continue;
            auto m = se.find("match");
            auto p = se.find("packs");
            if (m == se.end() || !m->is_string() || m->get<std::string>() != target.profile) continue;
            if (p == se.end() || !p->is_array()) continue;
            found  = true;
            exists = findInJsonStrings(*p, source) >= 0;
            if (exists) applied = moveInJsonArray(*p, findInJsonStrings(*p, source), mv);
            break;
        }
        if (!found) {
            r.error = "config: server profile '" + target.profile + "' has no packs list";
            return r;
        }
    } else {
        auto pk = doc.find("packs");
        if (pk == doc.end() || !pk->is_array()) {
            r.error = "config: no 'packs' list";
            return r;
        }
        exists = findInJsonPacks(*pk, source) >= 0;
        if (exists) applied = moveInJsonArray(*pk, findInJsonPacks(*pk, source), mv);
    }
    if (!exists) {
        r.error = "config: pack '" + source + "' is not in the edited list (see /ppo list)";
        return r;
    }
    if (!applied) {
        r.error = "config: pack '" + source + "' is already at that position";
        return r;
    }
    r.text    = doc.dump(2) + "\n";
    r.changed = true;
    return r;
}

JsonEditResult editConfigJsonMoveTo(std::string_view text, EditTarget const& target, std::string const& source, std::string const& destination) {
    JsonEditResult result;
    result.text = std::string(text);
    ordered_json doc;
    try { doc = ordered_json::parse(text.begin(), text.end()); }
    catch (std::exception const& e) { result.error = std::string("config: JSON parse error: ") + e.what(); return result; }
    if (!doc.is_object()) { result.error = "config: root must be a JSON object"; return result; }
    ordered_json* packs = nullptr;
    if (target.perServer) {
        auto servers = doc.find("servers");
        if (servers != doc.end() && servers->is_array()) for (auto& s : *servers) {
            if (!s.is_object()) continue;
            auto match = s.find("match"), p = s.find("packs");
            if (match != s.end() && match->is_string() && match->get<std::string>() == target.profile && p != s.end() && p->is_array()) { packs = &*p; break; }
        }
    } else {
        auto p = doc.find("packs");
        if (p != doc.end() && p->is_array()) packs = &*p;
    }
    if (!packs) { result.error = "config: edited list not found"; return result; }
    auto from = target.perServer ? findInJsonStrings(*packs, source) : findInJsonPacks(*packs, source);
    auto to = target.perServer ? findInJsonStrings(*packs, destination) : findInJsonPacks(*packs, destination);
    if (from < 0 || to < 0) { result.error = "config: source or destination is no longer listed"; return result; }
    if (from == to) return result;
    auto item = std::move((*packs)[static_cast<size_t>(from)]);
    packs->erase(packs->begin() + static_cast<ordered_json::difference_type>(from));
    packs->insert(packs->begin() + static_cast<ordered_json::difference_type>(to), std::move(item));
    result.text = doc.dump(2) + "\n"; result.changed = true;
    return result;
}

} // namespace ppo
