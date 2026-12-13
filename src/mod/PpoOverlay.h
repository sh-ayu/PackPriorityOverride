#pragma once
#include <memory>
#include <string>
namespace ll::mod { class Mod; }
namespace ppo::overlay {
bool install(std::weak_ptr<ll::mod::Mod> owner);
bool uninstall();
bool open(std::string& message);
}
