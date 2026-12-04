#include "Engine/Core/IOSLauncher.hpp"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void require(bool condition, const char *message) {
	if (!condition) {
		std::cerr << "FAILED: " << message << '\n';
		std::exit(1);
	}
}

// A fresh, empty directory for one test case.
fs::path freshDir(const char *name) {
	const fs::path dir = fs::temp_directory_path() / "ons_ios_launcher_tests" / name;
	fs::remove_all(dir);
	fs::create_directories(dir);
	return dir;
}

void writeFile(const fs::path &path, const std::string &content = "x") {
	fs::create_directories(path.parent_path());
	std::ofstream(path, std::ios::binary) << content;
}

std::string readFile(const fs::path &path) {
	std::ifstream in(path, std::ios::binary);
	return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

const fs::path ArabicSaves  = fs::path("ONScripter-RU-Arabic") / "SaveData" / "UminekoPS3ficationAr";
const fs::path EnglishSaves = fs::path("ONScripter-RU") / "SaveData" / "UminekoPS3ficationEn";

void findGameRootTests() {
	using IOSLauncher::findGameRoot;
	{
		const auto docs = freshDir("top");
		writeFile(docs / "game.hash");
		require(findGameRoot(docs) == docs, "contents copied straight into Documents");
	}
	{
		const auto docs = freshDir("one_level");
		writeFile(docs / "Umineko" / "default.cfg");
		require(findGameRoot(docs) == docs / "Umineko", "game folder one level down");
	}
	{
		const auto docs = freshDir("first_by_name");
		writeFile(docs / "B" / "game.hash");
		writeFile(docs / "A" / "default.cfg");
		require(findGameRoot(docs) == docs / "A", "first candidate by name");
	}
	{
		const auto docs = freshDir("skip_savedata");
		writeFile(docs / "SaveData" / "game.hash");
		writeFile(docs / "Umineko" / "game.hash");
		require(findGameRoot(docs) == docs / "Umineko", "SaveData is never the game");
	}
	{
		const auto docs = freshDir("file_not_folder");
		writeFile(docs / "Umineko");
		require(!findGameRoot(docs), "a file is not a game folder");
	}
	{
		const auto docs = freshDir("nested_twice");
		writeFile(docs / "Umineko" / "Umineko" / "game.hash");
		require(!findGameRoot(docs), "nested twice is not found");
	}
	require(!findGameRoot(freshDir("empty")), "nothing copied yet");
	require(!findGameRoot(freshDir("missing") / "nope"), "missing Documents");
}

void engineArgumentsTests() {
	using IOSLauncher::engineArguments;
	{
		const auto root = freshDir("args_ar");
		writeFile(root / "ar.file");
		writeFile(root / "default.cfg");
		const std::vector<std::string> want{"--root", root.string(), "--hwdecoder", "off", "--use-logfile", "--game-script", "ar.file"};
		require(engineArguments(root) == want, "Arabic like Retroid");
	}
	{
		const auto root = freshDir("args_en");
		writeFile(root / "default.cfg");
		const std::vector<std::string> want{"--root", root.string(), "--hwdecoder", "off", "--use-logfile"};
		require(engineArguments(root) == want, "English when ar.file is missing");
	}
}

void importRetroidSavesTests() {
	using IOSLauncher::importRetroidSaves;
	{
		const auto base = freshDir("import_first");
		const auto root = base / "game", saves = base / "SaveData";
		for (const char *name : {"gloval.sav", "envdata", "readlbl.sav", "save1.dat"})
			writeFile(root / ArabicSaves / name, name);
		writeFile(root / ArabicSaves / "caches" / "inner.bin");
		require(importRetroidSaves(root, saves) == 4, "first launch copies the regular files");
		require(readFile(saves / "UminekoPS3ficationAr" / "gloval.sav") == "gloval.sav", "copied content");
		require(!fs::exists(saves / "UminekoPS3ficationAr" / "caches"), "subfolders are not copied");
		require(importRetroidSaves(root, saves) == 0, "second launch copies nothing");
	}
	{
		const auto base = freshDir("import_existing");
		const auto root = base / "game", saves = base / "SaveData";
		writeFile(root / ArabicSaves / "gloval.sav", "retroid");
		writeFile(root / ArabicSaves / "envdata", "retroid");
		writeFile(saves / "UminekoPS3ficationAr" / "gloval.sav", "iphone");
		require(importRetroidSaves(root, saves) == 0, "an iPhone save blocks the import");
		require(readFile(saves / "UminekoPS3ficationAr" / "gloval.sav") == "iphone", "iPhone save untouched");
		require(!fs::exists(saves / "UminekoPS3ficationAr" / "envdata"), "nothing mixed in");
	}
	{
		const auto base = freshDir("import_empty_destination");
		const auto root = base / "game", saves = base / "SaveData";
		writeFile(root / ArabicSaves / "gloval.sav");
		fs::create_directories(saves / "UminekoPS3ficationAr");
		require(importRetroidSaves(root, saves) == 1, "an empty destination still imports");
	}
	{
		const auto base = freshDir("import_none");
		require(importRetroidSaves(base / "game", base / "SaveData") == 0, "no Retroid folder");
	}
	{
		const auto base = freshDir("import_english");
		const auto root = base / "game", saves = base / "SaveData";
		writeFile(root / EnglishSaves / "gloval.sav", "en");
		require(importRetroidSaves(root, saves) == 1, "English pair too");
		require(readFile(saves / "UminekoPS3ficationEn" / "gloval.sav") == "en", "English content");
	}
}

void backupExclusionsTests() {
	using IOSLauncher::backupExclusions;
	{
		const auto docs = freshDir("backup_folder");
		writeFile(docs / "Umineko" / "game.hash");
		writeFile(docs / "SaveData" / "UminekoPS3ficationAr" / "gloval.sav");
		const std::vector<fs::path> want{docs / "Umineko"};
		require(backupExclusions(docs / "Umineko", docs) == want, "game folder excluded, SaveData untouched");
	}
	{
		const auto docs = freshDir("backup_flat");
		writeFile(docs / "game.hash");
		writeFile(docs / "ar.file");
		writeFile(docs / "sound" / "bgm.ogg");
		writeFile(docs / "ons.cfg");
		writeFile(docs / "SaveData" / "UminekoPS3ficationAr" / "gloval.sav");
		const std::vector<fs::path> want{docs / "ar.file", docs / "game.hash", docs / "sound"};
		require(backupExclusions(docs, docs) == want, "contents in Documents: everything but SaveData and ons.cfg");
	}
}

} // namespace

int main() {
	findGameRootTests();
	engineArgumentsTests();
	importRetroidSavesTests();
	backupExclusionsTests();
#ifndef IOS
	require(!IOSLauncher::excludeFromBackup(freshDir("backup")), "backup exclusion is iOS only");
#endif
	fs::remove_all(fs::temp_directory_path() / "ons_ios_launcher_tests");
	return 0;
}
