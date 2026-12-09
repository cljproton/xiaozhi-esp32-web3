#pragma once

#include <string>

namespace fs_icons {

// Mount the LittleFS partition for icons
bool Mount();

// Check if icon file exists for symbol
bool Exists(const char* symbol);

// Get LVGL-compatible file path for symbol (e.g., "L:icon/btc.png")
std::string GetPath(const char* symbol);

// Remove icon file
bool Remove(const char* symbol);

}  // namespace fs_icons
