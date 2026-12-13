#pragma once

#include <cstdint>
#include <string_view>

inline constexpr unsigned AccessProtocolVersion = 1;

enum class BoardRole : int { None = 0, Viewer = 1, Editor = 2, Owner = 3 };

inline std::string_view roleName(BoardRole role) {
    switch (role) {
        case BoardRole::Viewer: return "viewer";
        case BoardRole::Editor: return "editor";
        case BoardRole::Owner: return "owner";
        case BoardRole::None: return "none";
    }
    return "none";
}

inline BoardRole boardRole(std::string_view name) {
    if (name == "viewer") return BoardRole::Viewer;
    if (name == "editor") return BoardRole::Editor;
    if (name == "owner") return BoardRole::Owner;
    return BoardRole::None;
}
