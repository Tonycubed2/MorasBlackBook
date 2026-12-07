#pragma once

// The installed mods themselves, for when a setting cannot be found in the menus: which mod does what.
//   - Mod Organizer 2: the enabled mods of the running profile (modlist.txt), each with the description saved
//     from its Nexus page (meta.ini nexusDescription)
//   - any mod manager: the loaded plugins (.esp/.esm/.esl) and the files under Data\SKSE\Plugins
namespace Mods
{
	struct Hit
	{
		std::string kind;     // "MO2 mod", "plugin", "SKSE file"
		std::string name;
		std::string snippet;  // a short part of the description around the match (MO2 mods)
	};

	bool        Search(const std::vector<std::string>& a_words, std::vector<Hit>& a_out, std::string& a_error);
	std::string Describe(const std::string& a_name);  // an MO2 mod's whole description (cut to a few thousand characters)
	std::string Source();
	// Mora's Black Book's own MO2 mod folder (the one holding SKSE\Plugins\MorasBlackBook.dll); empty without MO2
	std::filesystem::path OwnFolder();
	// why an installed mod may not work or show its menu: its plugins loaded (and their masters), its SKSE DLLs
	// loaded (and what SKSE's log says about them), its MCM listed by SkyUI
	std::string Check(const std::string& a_name);                             // where the list came from, for the log and the AI
}
