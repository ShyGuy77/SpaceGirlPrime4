#pragma once
#include <cstdint>
#include <string>
#include <vector>
// Independent implementation of Steam's binary KeyValues shortcut container.
// Returns false without changing 'output' for unrecognized / corrupt inputs.
bool za_steam_vdf_insert(const std::vector<uint8_t>& input,
                         const std::string& quoted_exe, const std::string& quoted_start_dir,
                         const std::string& app_name, std::vector<uint8_t>& output,
                         bool& already_present, std::string& error);
bool za_steam_vdf_contains(const std::vector<uint8_t>& input,
                           const std::string& quoted_exe, std::string& error);
// MP4-ID1: the entry for legacy_quoted_exe now runs quoted_exe (same appid and name); see the .cpp.
bool za_steam_vdf_retarget(const std::vector<uint8_t>& input,
                           const std::string& legacy_quoted_exe, const std::string& quoted_exe,
                           const std::string& quoted_start_dir, std::vector<uint8_t>& output,
                           bool& retargeted, bool& already_present, std::string& error);
