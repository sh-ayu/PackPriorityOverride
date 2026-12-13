// Pure address-diagnostic formatting helpers (see AddrDiag.h). LL-free.

#include "AddrDiag.h"

#include <cstdio>

namespace ppo {

std::string addrDiagBaseName(std::string_view path) {
    try {
        if (path.empty()) return {};
        std::size_t pos = path.find_last_of("/\\");
        if (pos == std::string_view::npos) return std::string(path);
        return std::string(path.substr(pos + 1));
    } catch (...) {
        return {};
    }
}

bool addrDiagIsExecutableProtect(std::uint32_t protect) {
    // PAGE_EXECUTE(0x10) | EXECUTE_READ(0x20) | EXECUTE_READWRITE(0x40) |
    // EXECUTE_WRITECOPY(0x80). Higher bits (GUARD/NOCACHE/WRITECOMBINE)
    // are ignored by the mask.
    return (protect & 0xF0u) != 0u;
}

std::string addrDiagFormatRva(std::uint64_t rva) {
    try {
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(rva));
        return buf;
    } catch (...) {
        return {};
    }
}

std::string addrDiagStateName(std::uint32_t state) {
    try {
        switch (state) {
        case 0x1000u:  return "COMMITTED";
        case 0x2000u:  return "RESERVED";
        case 0x10000u: return "FREE";
        default:       break;
        }
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "0x%X", state);
        return buf;
    } catch (...) {
        return {};
    }
}

std::string addrDiagTypeName(std::uint32_t type) {
    try {
        switch (type) {
        case 0x1000000u: return "IMAGE";
        case 0x40000u:   return "MAPPED";
        case 0x20000u:   return "PRIVATE";
        case 0x0u:       return "NONE";
        default:         break;
        }
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "0x%X", type);
        return buf;
    } catch (...) {
        return {};
    }
}

std::string addrDiagProtectName(std::uint32_t protect) {
    try {
        switch (protect & 0xFFu) {
        case 0x10u: return "EXECUTE";
        case 0x20u: return "EXECUTE_READ";
        case 0x40u: return "EXECUTE_READWRITE";
        case 0x80u: return "EXECUTE_WRITECOPY";
        case 0x01u: return "NOACCESS";
        case 0x02u: return "READONLY";
        case 0x04u: return "READWRITE";
        case 0x08u: return "WRITECOPY";
        case 0x00u: return "NONE";
        default:    break;
        }
        char buf[32]{};
        std::snprintf(buf, sizeof(buf), "0x%X", protect);
        return buf;
    } catch (...) {
        return {};
    }
}

std::string addrDiagClassifyRegion(std::uint32_t state, std::uint32_t type) {
    try {
        if (state == 0x10000u) return "free";
        if (state == 0x2000u) return "reserved";
        if (type == 0x1000000u) return "image";
        if (type == 0x20000u) return "private";
        if (type == 0x40000u) return "mapped";
        return "unknown";
    } catch (...) {
        return {};
    }
}

std::string addrDiagFormatRegion(
    std::string_view name,
    std::uint32_t    state,
    std::uint32_t    type,
    std::uint32_t    protect
) {
    try {
        std::string out("candidate ");
        out += name;
        out += " region=";
        out += addrDiagClassifyRegion(state, type);
        out += " state=";
        out += addrDiagStateName(state);
        out += " type=";
        out += addrDiagTypeName(type);
        out += " protect=";
        out += addrDiagProtectName(protect);
        return out;
    } catch (...) {
        return {};
    }
}

std::string addrDiagFormatResolved(
    std::string_view name,
    std::string_view module,
    std::uint64_t    rva
) {
    try {
        std::string out("candidate ");
        out += name;
        out += " status=resolved module=";
        out += module;
        out += " rva=";
        out += addrDiagFormatRva(rva);
        return out;
    } catch (...) {
        return {};
    }
}

std::string addrDiagFormatMiss(std::string_view name, std::string_view reason) {
    try {
        std::string out("candidate ");
        out += name;
        out += " status=miss reason=";
        out += reason;
        return out;
    } catch (...) {
        return {};
    }
}

AddrDiagCandidateReport addrDiagRunCandidate(
    std::string_view                  name,
    bool                              hasAddress,
    std::function<AddrDiagQueryResult()>  query,
    std::function<AddrDiagModuleResult()> module
) {
    try {
        if (!hasAddress) return {{}, addrDiagFormatMiss(name, "unresolved"), false};
        AddrDiagQueryResult q{};
        try {
            if (query) q = query();
        } catch (...) {
            q.queried = false;
        }
        if (!q.queried) return {{}, addrDiagFormatMiss(name, "query-failed"), false};
        std::string region = addrDiagFormatRegion(name, q.state, q.type, q.protect);
        // MEM_COMMIT = 0x1000.
        if (q.state != 0x1000u || !addrDiagIsExecutableProtect(q.protect)) {
            return {region, addrDiagFormatMiss(name, "non-executable-region"), false};
        }
        AddrDiagModuleResult m{};
        try {
            if (module) m = module();
        } catch (...) {
            m.known = false;
        }
        if (!m.known || m.module.empty()) {
            std::string reason = m.missReason.empty() ? "module-unknown" : m.missReason;
            return {region, addrDiagFormatMiss(name, reason), false};
        }
        return {region, addrDiagFormatResolved(name, m.module, m.rva), true};
    } catch (...) {
        try {
            return {{}, addrDiagFormatMiss(name, "unresolved"), false};
        } catch (...) {
            return {};
        }
    }
}

} // namespace ppo
