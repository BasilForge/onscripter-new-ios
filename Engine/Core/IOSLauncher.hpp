/**
 *  IOSLauncher.hpp
 *  onscripter-new
 *
 *  Finds the game folder the user copied into the app's Documents on iOS and
 *  builds the engine arguments the Android launcher passes (ONSActivity).
 *  Plain C++ and <filesystem>, so the tests run on every host.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace IOSLauncher {

// documents itself when it holds game.hash or default.cfg; otherwise the first child
// directory by name (skipping "SaveData") that holds one; nullopt when none does.
std::optional<std::filesystem::path> findGameRoot(const std::filesystem::path &documents);

// {"--root", root, "--hwdecoder", "off"} plus {"--game-script", "ar.file"} when root/ar.file exists.
std::vector<std::string> engineArguments(const std::filesystem::path &root);

// Copies regular files from root/ONScripter-RU-Arabic/SaveData/UminekoPS3ficationAr into
// saveRoot/UminekoPS3ficationAr, and ONScripter-RU/SaveData/UminekoPS3ficationEn into
// saveRoot/UminekoPS3ficationEn, each only when its destination is missing or empty.
// Returns the number of files copied. Never overwrites.
size_t importRetroidSaves(const std::filesystem::path &root, const std::filesystem::path &saveRoot);

// What to keep out of iCloud backup: root when the game sits in its own folder; when its
// contents sit straight in documents, every entry there except SaveData and ons.cfg.
// Sorted by name.
std::vector<std::filesystem::path> backupExclusions(const std::filesystem::path &root, const std::filesystem::path &documents);

// Marks path with kCFURLIsExcludedFromBackupKey. IOS builds only; false on failure.
bool excludeFromBackup(const std::filesystem::path &path);

// 60 while Low Power Mode is on or the phone runs hot (thermal state serious or worse),
// when iOS holds a ProMotion display at 60 Hz itself; otherwise 0, no cap. 0 off IOS.
int displayRateCapHz();

} // namespace IOSLauncher
