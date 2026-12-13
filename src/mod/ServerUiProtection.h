#pragma once
#include <memory>
#include <cstdint>
#include <set>
#include <string>
#include <vector>
class ResourcePackStack;
namespace ppo::serverui {
bool install() noexcept;
bool uninstall() noexcept;
void clear() noexcept;
std::uint64_t deferredCount() noexcept;
struct Stats { std::size_t localCount = 0, serverCount = 0; std::uint64_t deferred = 0, hudDeferred = 0; };
Stats stats() noexcept;
void update(ResourcePackStack const& stack, std::set<std::string> const& managed, std::vector<std::string> const& server, bool enabled) noexcept;
}
