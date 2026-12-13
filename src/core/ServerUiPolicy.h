#pragma once
#include <string>
#include <string_view>
namespace ppo {
inline bool isServerUiAsset(std::string_view input) {
    std::string s; s.reserve(input.size());
    for (unsigned char c : input) {
        if (c == '\\') s.push_back('/');
        else if (c >= 'A' && c <= 'Z') s.push_back(static_cast<char>(c + ('a'-'A')));
        else s.push_back(static_cast<char>(c));
    }
    while (s.starts_with("./")) s.erase(0, 2);
    return s.starts_with("ui/") || s.starts_with("textures/ui/") || s.starts_with("textures/gui/") || s.starts_with("font/");
}
}
