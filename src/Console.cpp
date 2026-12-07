#include "PCH.h"
#include "Console.h"

#include "Util.h"

namespace Console
{
	namespace
	{
		const char* ParamName(std::uint32_t a_type)
		{
			static const char* names[] = { "text", "integer", "number", "item", "reference", "actor value", "actor", "spell", "axis (X/Y/Z)",
				"cell", "anim group", "magic item", "sound", "topic", "quest", "race", "class", "faction", "sex", "global", "furniture or form list",
				"object", "script variable", "quest stage", "map marker", "actor base", "container reference", "worldspace or list",
				"crime type", "package", "combat style", "magic effect", "form type", "weather", "NPC", "owner", "shader effect", "form list",
				"menu icon", "perk", "note", "misc stat", "imagespace modifier", "imagespace", "VATS value", "VATS value data",
				"event function", "event function member", "event function data", "voice type", "encounter zone", "idle", "message",
				"item or form list", "alignment", "equip type", "object or form list", "music", "crit stage", "keyword", "ref type",
				"location", "form", "alias", "shout", "word of power", "relationship rank", "scene", "casting source", "association type",
				"ward state", "package data", "package data number", "furniture anim type", "furniture entry type", "?",
				"script variable", "reference effect", "package data", "?", "skill action", "knowable form", "region" };
			return a_type < std::size(names) ? names[a_type] : "?";
		}

		struct Table
		{
			RE::SCRIPT_FUNCTION* first;
			std::uint32_t        count;
			const char*          kind;
		};

		std::vector<Table> Tables()
		{
			using C = RE::SCRIPT_FUNCTION::Commands;
			return {
				{ RE::SCRIPT_FUNCTION::GetFirstConsoleCommand(), C::kConsoleCommandsEnd - C::kConsoleOpBase, "console" },
				{ RE::SCRIPT_FUNCTION::GetFirstScriptCommand(), C::kScriptCommandsEnd - C::kScriptOpBase, "script/console" },
			};
		}

		std::string Str(const char* a_s) { return a_s ? std::string(a_s) : std::string(); }
	}

	std::string Search(const std::vector<std::string>& a_words)
	{
		std::vector<std::string> words;
		for (const auto& w : a_words) {
			if (!Util::Trim(w).empty()) {
				words.push_back(Util::Lower(Util::Trim(w)));
			}
		}
		std::string out;
		std::size_t found = 0;
		std::set<std::string> seen;
		for (const auto& t : Tables()) {
			if (!t.first) {
				continue;
			}
			for (std::uint32_t i = 0; i < t.count; ++i) {
				const auto& f = t.first[i];
				const auto  name = Str(f.functionName);
				if (name.empty() || !seen.insert(Util::Lower(name)).second) {
					continue;
				}
				const auto shortName = Str(f.shortName);
				const auto help = Str(f.helpString);
				if (!words.empty()) {
					const auto hay = Util::Lower(name + " " + shortName + " " + help);
					bool       hit = false;
					for (const auto& w : words) {
						if (hay.find(w) != std::string::npos) {
							hit = true;
							break;
						}
					}
					if (!hit) {
						continue;
					}
				}
				++found;
				out += name;
				if (!shortName.empty()) {
					out += " (" + shortName + ")";
				}
				if (f.referenceFunction) {
					out += " [needs a reference: player.<cmd>, <refid>.<cmd> or the selected one]";
				}
				if (f.numParams && f.params) {
					out += "  params:";
					for (std::uint16_t p = 0; p < f.numParams; ++p) {
						const auto& prm = f.params[p];
						out += std::string(" <") + (prm.paramName ? prm.paramName : "?") + ": " +
						       ParamName(static_cast<std::uint32_t>(prm.paramType.get())) + (prm.optional ? ", optional" : "") + ">";
					}
				}
				if (!help.empty()) {
					out += "  - " + help;
				}
				out += "\n";
			}
		}
		if (!found) {
			return "no console command matches";
		}
		return std::to_string(found) + " commands (from the game's own command table, incl. commands added by SKSE plugins):\n" + out;
	}

	std::string Run(const std::string& a_line, const std::string& a_target, bool& a_ok)
	{
		a_ok = false;
		const auto line = Util::Trim(a_line);
		if (line.empty()) {
			return "no command given";
		}
		if (line.size() > 500) {
			return "the command is too long (the console takes up to 500 characters)";
		}
		// quitting from inside the F1 menu loses everything since the last save, so the player does that themself
		auto first = Util::Lower(line.substr(0, line.find(' ')));
		if (first == "qqq" || first == "quitgame") {
			return "Mora does not quit the game: save first, then type qqq in the console yourself";
		}

		std::string printed;
		std::string error;
		const bool  ran = Util::RunOnMain([&] {
            auto* factory = RE::IFormFactory::GetConcreteFormFactoryByType<RE::Script>();
            auto* script = factory ? factory->Create() : nullptr;
            if (!script) {
                error = "the game could not make a console script";
                return;
            }
            RE::TESObjectREFR* target = nullptr;
            RE::NiPointer<RE::TESObjectREFR> selected;
            const auto t = Util::Lower(a_target);
            if (t == "player") {
                target = RE::PlayerCharacter::GetSingleton();
            } else if (t == "selected" || t.empty()) {
                selected = RE::Console::GetSelectedRef();
                target = selected.get();
            }
            auto*             log = RE::ConsoleLog::GetSingleton();
            const std::size_t before = log ? log->buffer.length() : 0;
            script->SetCommand(line);
            script->CompileAndRun(target);
            if (log && log->buffer.c_str() && log->buffer.length() > before) {
                printed.assign(log->buffer.c_str() + before, log->buffer.length() - before);
            }
            delete script;
		});
		if (!ran) {
			return "the game did not run the command (the main thread did not answer)";
		}
		if (!error.empty()) {
			return error;
		}
		a_ok = true;
		spdlog::info("Console: ran \"{}\"", line);
		printed = Util::Trim(printed);
		if (printed.size() > 6000) {
			printed = printed.substr(printed.size() - 6000);
		}
		return "ran: " + line + "\nconsole printed: " + (printed.empty() ? "(nothing)" : printed);
	}
}
