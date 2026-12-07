#pragma once

// The game's console: the commands it knows (read live from the game's command table, so commands that SKSE plugins
// add are there too) and running one, the same way typing it in the console does.
namespace Console
{
	// commands whose name, short name or help text contains any of the words ("" = all), with their parameters
	std::string Search(const std::vector<std::string>& a_words);
	// runs one console line; a_target: "selected" (the console's picked reference), "player", or "" (none).
	// Returns what the console printed.
	std::string Run(const std::string& a_line, const std::string& a_target, bool& a_ok);
}
