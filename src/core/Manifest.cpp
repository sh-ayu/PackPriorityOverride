// Bedrock manifest.json parsing with validation for the override use-case.
// Accepts format_version 1/2/3, header.version as [a,b,c] or "a.b.c" string,
// min_engine_version as [a,b,c] or string. Rejects: bad UUID, min_engine too
// new, packs without a "resources" module.

#include "Manifest.h"

#include <cctype>
#include <charconv>
#include <sstream>

#include <nlohmann/json.hpp>

namespace ppo {
namespace {

using nlohmann::json;

bool hexDigit(char c) {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool parseVersionArray(json const& j, std::vector<int>& out, int maxParts = 3) {
    if (!j.is_array() || j.empty() || static_cast<int>(j.size()) > maxParts) return false;
    out.clear();
    for (auto const& e : j) {
        if (!e.is_number_integer()) return false;
        long long v = e.get<long long>();
        if (v < 0 || v > 65535) return false;
        out.push_back(static_cast<int>(v));
    }
    return true;
}

bool parseVersionString(std::string_view s, std::vector<int>& out) {
    out.clear();
    // Accept "1", "1.2", "1.2.3" plus optional prerelease/build suffix (ignored).
    size_t end = s.find_first_of("-+");
    std::string_view core = (end == std::string_view::npos) ? s : s.substr(0, end);
    size_t start = 0;
    while (start <= core.size() && out.size() < 3) {
        size_t dot = core.find('.', start);
        std::string_view part =
            (dot == std::string_view::npos) ? core.substr(start) : core.substr(start, dot - start);
        if (part.empty()) return false;
        int v = 0;
        auto [ptr, ec] =
            std::from_chars(part.data(), part.data() + part.size(), v);
        if (ec != std::errc() || ptr != part.data() + part.size() || v < 0 || v > 65535) return false;
        out.push_back(v);
        if (dot == std::string_view::npos) break;
        start = dot + 1;
    }
    return !out.empty();
}

bool parseVersionFlexible(json const& j, std::vector<int>& out) {
    if (j.is_array()) return parseVersionArray(j, out);
    if (j.is_string()) return parseVersionString(j.get<std::string>(), out);
    return false;
}

PackVersion toPackVersion(std::vector<int> const& v) {
    PackVersion pv;
    if (v.size() > 0) pv.major = static_cast<std::uint16_t>(v[0]);
    if (v.size() > 1) pv.minor = static_cast<std::uint16_t>(v[1]);
    if (v.size() > 2) pv.patch = static_cast<std::uint16_t>(v[2]);
    return pv;
}

} // namespace

std::string PackVersion::asString() const {
    std::ostringstream os;
    os << major << '.' << minor << '.' << patch;
    return os.str();
}

bool isValidUuid(std::string_view s) {
    if (s.size() != 36) return false;
    for (size_t i = 0; i < 36; ++i) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (s[i] != '-') return false;
        } else if (!hexDigit(s[i])) {
            return false;
        }
    }
    return true;
}

std::string normalizeUuid(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

ManifestParseResult parseManifest(std::string_view text) {
    ManifestParseResult r;
    json                doc;
    try {
        doc = json::parse(text.begin(), text.end());
    } catch (std::exception const& e) {
        r.errors.emplace_back(std::string("manifest: JSON parse error: ") + e.what());
        return r;
    }
    if (!doc.is_object()) {
        r.errors.emplace_back("manifest: root must be a JSON object");
        return r;
    }

    // format_version: integer 1..3 (accept "2"-style strings too, tolerantly).
    {
        auto it = doc.find("format_version");
        if (it == doc.end() || it->is_null()) {
            r.errors.emplace_back("manifest: missing 'format_version'");
            return r;
        }
        int fv = 0;
        if (it->is_number_integer()) fv = it->get<int>();
        else if (it->is_string()) {
            std::string const fvStr = it->get<std::string>();
            auto [ptr, ec]          = std::from_chars(
                fvStr.data(),
                fvStr.data() + fvStr.size(),
                fv
            );
            if (ec != std::errc() || ptr != fvStr.data() + fvStr.size()) fv = 0;
        } else {
            r.errors.emplace_back("manifest: 'format_version' must be a number");
            return r;
        }
        if (fv < 1 || fv > 3) {
            r.errors.emplace_back("manifest: unsupported format_version " + std::to_string(fv) + " (need 1-3)");
            return r;
        }
        r.manifest.formatVersion = fv;
    }

    // header
    {
        auto it = doc.find("header");
        if (it == doc.end() || !it->is_object()) {
            r.errors.emplace_back("manifest: missing 'header' object");
            return r;
        }
        json const& h = *it;
        auto        uuidIt = h.find("uuid");
        if (uuidIt == h.end() || !uuidIt->is_string() || !isValidUuid(uuidIt->get<std::string>())) {
            r.errors.emplace_back("manifest: header.uuid missing or not a valid UUID");
            return r;
        }
        r.manifest.headerUuid = normalizeUuid(uuidIt->get<std::string>());

        auto verIt = h.find("version");
        std::vector<int> ver;
        if (verIt == h.end() || verIt->is_null() || !parseVersionFlexible(*verIt, ver)) {
            r.errors.emplace_back("manifest: header.version must be [a,b,c] or \"a.b.c\"");
            return r;
        }
        r.manifest.headerVersion = toPackVersion(ver);

        if (auto n = h.find("name"); n != h.end() && n->is_string()) {
            r.manifest.name    = n->get<std::string>();
            r.manifest.hasName = true;
        } else {
            r.warnings.emplace_back("manifest: header.name missing, using UUID as display name");
            r.manifest.name = r.manifest.headerUuid;
        }

        if (auto m = h.find("min_engine_version"); m != h.end() && !m->is_null()) {
            std::vector<int> mev;
            if (!parseVersionFlexible(*m, mev)) {
                r.errors.emplace_back("manifest: header.min_engine_version must be [a,b,c] or \"a.b.c\"");
                return r;
            }
            r.manifest.minEngineVersion = toPackVersion(mev);
            r.manifest.hasMinEngine     = true;
            auto const& e               = r.manifest.minEngineVersion;
            bool tooNew = (e.major > kMaxEngineMajor)
                       || (e.major == kMaxEngineMajor && e.minor > kMaxEngineMinor)
                       || (e.major == kMaxEngineMajor && e.minor == kMaxEngineMinor && e.patch > kMaxEnginePatch);
            if (tooNew) {
                r.errors.emplace_back(
                    "manifest: min_engine_version " + e.asString() + " is newer than supported 1.26.60"
                );
                return r;
            }
        }
    }

    // modules: must contain at least one "resources" module.
    {
        auto it = doc.find("modules");
        if (it == doc.end() || !it->is_array() || it->empty()) {
            r.errors.emplace_back("manifest: missing or empty 'modules' array");
            return r;
        }
        for (auto const& m : *it) {
            if (!m.is_object()) continue;
            ManifestModule mod;
            if (auto t = m.find("type"); t != m.end() && t->is_string()) mod.type = t->get<std::string>();
            if (auto u = m.find("uuid"); u != m.end() && u->is_string()) mod.uuid = u->get<std::string>();
            if (auto v = m.find("version"); v != m.end() && !v->is_null()) {
                std::vector<int> vv;
                if (parseVersionFlexible(*v, vv)) mod.version = vv;
            }
            if (auto e = m.find("entry"); e != m.end() && e->is_string()) mod.entry = e->get<std::string>();
            if (auto l = m.find("language"); l != m.end() && l->is_string())
                mod.language = l->get<std::string>();
            r.manifest.modules.push_back(std::move(mod));
        }
        bool hasResources = false;
        for (auto const& m : r.manifest.modules) {
            if (m.type == "resources") {
                hasResources = true;
                break;
            }
        }
        if (!hasResources) {
            r.errors.emplace_back(
                "manifest: no module of type \"resources\" (data/script-only packs are not supported by this mod)"
            );
            return r;
        }
    }

    // dependencies (optional): {uuid, version} or {module_name, version}.
    if (auto it = doc.find("dependencies"); it != doc.end() && !it->is_null()) {
        if (!it->is_array()) {
            r.warnings.emplace_back("manifest: 'dependencies' should be an array, ignored");
        } else {
            for (auto const& d : *it) {
                if (!d.is_object()) continue;
                ManifestDependency dep;
                if (auto u = d.find("uuid"); u != d.end() && u->is_string()) {
                    dep.uuid = u->get<std::string>();
                } else if (auto mn = d.find("module_name"); mn != d.end() && mn->is_string()) {
                    dep.isModule   = true;
                    dep.moduleName = mn->get<std::string>();
                } else {
                    r.warnings.emplace_back("manifest: dependency without uuid/module_name ignored");
                    continue;
                }
                if (auto v = d.find("version"); v != d.end() && !v->is_null()) {
                    std::vector<int> vv;
                    if (parseVersionFlexible(*v, vv)) dep.version = vv;
                }
                r.manifest.dependencies.push_back(std::move(dep));
            }
        }
    }

    if (auto it = doc.find("subpacks"); it != doc.end() && !it->is_null()) {
        r.manifest.hasSubpacks = true;
        if (!it->is_array())
            r.warnings.emplace_back("manifest: 'subpacks' should be an array (presence noted anyway)");
    }

    r.ok = true;
    return r;
}

} // namespace ppo
