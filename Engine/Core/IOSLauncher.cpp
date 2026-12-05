/**
 *  IOSLauncher.cpp
 *  onscripter-new
 *
 *  Finds the game folder the user copied into the app's Documents on iOS and
 *  builds the engine arguments the Android launcher passes (ONSActivity).
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#include "Engine/Core/IOSLauncher.hpp"

#include <algorithm>
#include <system_error>

#ifdef IOS
#include <CoreFoundation/CoreFoundation.h>
#include <objc/message.h>
#include <objc/runtime.h>
#endif

namespace fs = std::filesystem;

namespace IOSLauncher {

namespace {

bool holdsGame(const fs::path &dir) {
	std::error_code ec;
	return fs::is_regular_file(dir / "game.hash", ec) || fs::is_regular_file(dir / "default.cfg", ec);
}

size_t importFolder(const fs::path &from, const fs::path &to) {
	std::error_code ec;
	if (!fs::is_directory(from, ec))
		return 0;
	if (fs::exists(to, ec) && !fs::is_empty(to, ec))
		return 0;
	fs::create_directories(to, ec);
	if (ec)
		return 0;

	size_t copied = 0;
	for (fs::directory_iterator it(from, ec), end; !ec && it != end; it.increment(ec)) {
		std::error_code fileError;
		if (!it->is_regular_file(fileError))
			continue;
		// copy_options::none fails instead of replacing an existing file.
		if (fs::copy_file(it->path(), to / it->path().filename(), fs::copy_options::none, fileError))
			copied++;
	}
	return copied;
}

} // namespace

std::optional<fs::path> findGameRoot(const fs::path &documents) {
	if (holdsGame(documents))
		return documents;

	std::error_code ec;
	std::vector<fs::path> folders;
	for (fs::directory_iterator it(documents, ec), end; !ec && it != end; it.increment(ec)) {
		std::error_code entryError;
		if (it->is_directory(entryError) && it->path().filename() != "SaveData")
			folders.push_back(it->path());
	}
	std::sort(folders.begin(), folders.end());

	for (const auto &folder : folders)
		if (holdsGame(folder))
			return folder;
	return std::nullopt;
}

std::vector<std::string> engineArguments(const fs::path &root) {
	// --use-logfile: an app started from the home screen has no console, so the
	// log goes to out.txt/err.txt in SaveData, readable through iTunes File Sharing.
	std::vector<std::string> arguments{"--root", root.string(), "--hwdecoder", "off", "--use-logfile"};
	std::error_code ec;
	if (fs::is_regular_file(root / "ar.file", ec)) {
		arguments.emplace_back("--game-script");
		arguments.emplace_back("ar.file");
	}
	return arguments;
}

size_t importRetroidSaves(const fs::path &root, const fs::path &saveRoot) {
	return importFolder(root / "ONScripter-RU-Arabic" / "SaveData" / "UminekoPS3ficationAr", saveRoot / "UminekoPS3ficationAr") +
	       importFolder(root / "ONScripter-RU" / "SaveData" / "UminekoPS3ficationEn", saveRoot / "UminekoPS3ficationEn");
}

std::vector<fs::path> backupExclusions(const fs::path &root, const fs::path &documents) {
	if (root != documents)
		return {root};
	std::vector<fs::path> entries;
	std::error_code ec;
	for (fs::directory_iterator it(documents, ec), end; !ec && it != end; it.increment(ec)) {
		const auto name = it->path().filename();
		if (name != "SaveData" && name != "ons.cfg")
			entries.push_back(it->path());
	}
	std::sort(entries.begin(), entries.end());
	return entries;
}

#ifdef IOS
bool excludeFromBackup(const fs::path &path) {
	const std::string native = path.string();
	CFURLRef url = CFURLCreateFromFileSystemRepresentation(kCFAllocatorDefault, reinterpret_cast<const UInt8 *>(native.c_str()),
	                                                       static_cast<CFIndex>(native.size()), true);
	if (!url)
		return false;
	const bool excluded = CFURLSetResourcePropertyForKey(url, kCFURLIsExcludedFromBackupKey, kCFBooleanTrue, nullptr);
	CFRelease(url);
	return excluded;
}

int displayRateCapHz() {
	// NSProcessInfo through the Objective-C runtime: this build compiles no Objective-C.
	// Fetched once: the shared instance never changes, and the engine never drains the
	// autorelease pool the getter may leave it in.
	static const id info = reinterpret_cast<id (*)(id, SEL)>(objc_msgSend)(
	    reinterpret_cast<id>(objc_getClass("NSProcessInfo")), sel_registerName("processInfo"));
	if (!info)
		return 0;
	const BOOL lowPower = reinterpret_cast<BOOL (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("isLowPowerModeEnabled"));
	// NSProcessInfoThermalState is an NSInteger; 2 is NSProcessInfoThermalStateSerious.
	const long thermal = reinterpret_cast<long (*)(id, SEL)>(objc_msgSend)(info, sel_registerName("thermalState"));
	return lowPower || thermal >= 2 ? 60 : 0;
}
#else
bool excludeFromBackup(const fs::path &) {
	return false;
}

int displayRateCapHz() {
	return 0;
}
#endif

} // namespace IOSLauncher
