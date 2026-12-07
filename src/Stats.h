#pragma once

// The player's stats: health, magicka, stamina, carry weight, speed, regen rates and the 18 skills.
namespace Stats
{
	struct Stat
	{
		std::string name;
		float       base = 0, current = 0, permanent = 0, temporary = 0, damage = 0;
		float       standard = 0;  // the race's start value (skills: the game's start value plus the race's bonus)
	};

	bool        List(std::vector<Stat>& a_out, std::string& a_error);
	// a_names: stat names, or "skills", "attributes", "all"
	std::string SetBase(const std::string& a_name, float a_value, bool& a_ok);
	std::string ClearModifiers(const std::vector<std::string>& a_names, bool& a_ok);
	std::string ResetToStandard(const std::vector<std::string>& a_names, bool& a_ok);
	std::string Describe();  // what "standard" means, for the AI
}
