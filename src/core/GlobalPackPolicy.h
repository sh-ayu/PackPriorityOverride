#pragma once
#include <set>
#include <string>

namespace ppo {
inline bool removeManagedForRebuild(std::string const& uuid, std::set<std::string> const& managed,
                                    std::set<std::string> const& global) {
    return managed.count(uuid) != 0 && global.count(uuid) == 0;
}
}
