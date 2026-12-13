#pragma once
// PackPriorityOverride core: Bedrock manifest.json parsing (format 1/2/3).
// No LeviLamina includes; standalone-testable.

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace ppo {

struct PackVersion {
    std::uint16_t major = 0;
    std::uint16_t minor = 0;
    std::uint16_t patch = 0;
    std::string   asString() const;
};

struct ManifestModule {
    std::string          type; // e.g. "resources", "data", "script", ...
    std::string          uuid;
    std::vector<int>     version;
    std::string          entry;
    std::string          language;
};

struct ManifestDependency {
    bool        isModule = false; // true -> module_name form, false -> uuid form
    std::string uuid;
    std::string moduleName;
    std::vector<int> version;
};

struct ParsedManifest {
    int         formatVersion = 0;
    std::string headerUuid;
    PackVersion headerVersion;
    std::string name;
    bool        hasName = false;
    PackVersion minEngineVersion;
    bool        hasMinEngine = false;
    std::vector<ManifestModule>     modules;
    std::vector<ManifestDependency> dependencies;
    bool hasSubpacks = false;
};

struct ManifestParseResult {
    bool                  ok = false;
    ParsedManifest        manifest;
    std::vector<std::string> errors;
    std::vector<std::string> warnings;
};

// Parse + validate a manifest.json document. Never throws.
ManifestParseResult parseManifest(std::string_view text);

// Strict canonical UUID check: 8-4-4-4-12 lowercase/uppercase hex.
bool isValidUuid(std::string_view s);
std::string normalizeUuid(std::string_view s); // lowercase

// Game version for min_engine_version gating (Bedrock 1.26.60).
inline constexpr std::uint16_t kMaxEngineMajor = 1;
inline constexpr std::uint16_t kMaxEngineMinor = 26;
inline constexpr std::uint16_t kMaxEnginePatch = 60;

} // namespace ppo
