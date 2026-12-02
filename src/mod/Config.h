#pragma once

#include "mod/TouchModeModel.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>

namespace touch_cursor {

struct ModConfig {
    int           hotkey           = detail::kDefaultHotkey; // Virtual-Key code, default VK_F8 (0x77 / 119)
    std::uint32_t minTapHoldMs     = detail::kDefaultMinTapHoldMs;
    std::uint32_t cursorRefreshMs  = detail::kDefaultCursorRefreshMs;
    float         touchCircleScale = detail::kDefaultTouchCircleScale;
};

inline ModConfig loadOrCreateConfig(std::filesystem::path const& path) {
    ModConfig cfg;
    try {
        if (std::filesystem::exists(path)) {
            std::ifstream in(path);
            auto          j = nlohmann::json::parse(in, nullptr, false);
            if (j.is_object()) {
                if (auto it = j.find("hotkey"); it != j.end() && it->is_number_integer()) {
                    int const vk = it->get<int>();
                    if (vk > 0 && vk <= 0xFF) cfg.hotkey = vk;
                }
                if (auto it = j.find("min_tap_hold_ms"); it != j.end() && it->is_number_unsigned()) {
                    cfg.minTapHoldMs = std::clamp<std::uint32_t>(it->get<std::uint32_t>(), 0, 500);
                }
                if (auto it = j.find("cursor_refresh_ms"); it != j.end() && it->is_number_unsigned()) {
                    cfg.cursorRefreshMs = std::clamp<std::uint32_t>(it->get<std::uint32_t>(), 50, 2000);
                }
                if (auto it = j.find("touch_circle_scale"); it != j.end() && it->is_number()) {
                    cfg.touchCircleScale = std::clamp(it->get<float>(), 0.5f, 2.0f);
                }
                return cfg;
            }
        }
        std::error_code ec;
        std::filesystem::create_directories(path.parent_path(), ec);
        std::ofstream out(path);
        if (out) {
            nlohmann::json j = {
                {"hotkey",             cfg.hotkey          },
                {"min_tap_hold_ms",    cfg.minTapHoldMs    },
                {"cursor_refresh_ms",  cfg.cursorRefreshMs },
                {"touch_circle_scale", cfg.touchCircleScale},
            };
            out << j.dump(4) << '\n';
        }
    } catch (...) {}
    return cfg;
}

} // namespace touch_cursor
