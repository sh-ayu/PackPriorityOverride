// Pure formatting helpers for the opt-in setStack observer. See header.

#include "core/SetStackTrace.h"

namespace ppo {

const char* setStackTypeName(int typeValue) {
    switch (typeValue) {
        case 0:  return "Level";
        case 1:  return "Global";
        case 2:  return "Treatment";
        case 3:  return "BaseGame";
        case 4:  return "Size"; // enum sentinel, not a real stack; logged distinctly
        default: return "Unknown";
    }
}

std::string setStackTypeLabel(int typeValue) {
    try {
        std::string out = setStackTypeName(typeValue);
        out += '(';
        out += std::to_string(typeValue);
        out += ')';
        return out;
    } catch (...) {
        return "Unknown(?)";
    }
}

std::string setStackPayloadLabel(long long count, std::vector<std::string> const& firstUuids) {
    try {
        if (count < 0) return "n/a";
        std::string out = "count=" + std::to_string(count) + " first=[";
        std::size_t n = firstUuids.size();
        if (n > 3) n = 3; // hard bound: never more than 3 identities
        for (std::size_t i = 0; i < n; ++i) {
            if (i) out += ',';
            out += firstUuids[i];
        }
        out += ']';
        return out;
    } catch (...) {
        return "n/a";
    }
}

} // namespace ppo
