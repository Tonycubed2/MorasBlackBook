#include "PCH.h"
#include "Console.h"

#include "Util.h"
#include <MinHook.h>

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
			// Each table ends with an entry whose name is empty or "ADD NEW FUNCTIONS BEFORE THIS ONE!!!" (checked in the
			// 1.6.1170 exe: 439 console commands, 736 script commands; right after the console table comes other data).
			// The walk stops there; 1000 is only a safety cap.
			return {
				{ RE::SCRIPT_FUNCTION::GetFirstConsoleCommand(), 1000, "console" },
				{ RE::SCRIPT_FUNCTION::GetFirstScriptCommand(), 1000, "script/console" },
			};
		}

		// The command table holds raw pointers set by the game and by plugins; some entries (unused slots, entries past
		// the end of a table that is shorter in this game version) hold junk such as 0xA. Every read goes through these,
		// so a bad pointer only skips that entry instead of crashing the game.
		bool ReadMem(const void* a_src, void* a_dst, std::size_t a_size)
		{
			if (reinterpret_cast<std::uintptr_t>(a_src) < 0x10000) {
				return false;
			}
			__try {
				std::memcpy(a_dst, a_src, a_size);
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		bool ReadCStr(const char* a_src, char* a_out, std::size_t a_cap)
		{
			a_out[0] = '\0';
			if (reinterpret_cast<std::uintptr_t>(a_src) < 0x10000) {
				return false;
			}
			__try {
				std::size_t i = 0;
				for (; i + 1 < a_cap && a_src[i]; ++i) {
					a_out[i] = a_src[i];
				}
				a_out[i] = '\0';
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				a_out[0] = '\0';
				return false;
			}
		}

		// "" for a null, unreadable or non-text pointer
		// which DLL a code address belongs to (for the log: names the plugin that changed a command)
		std::string ModuleOf(const void* a_addr)
		{
			HMODULE mod = nullptr;
			if (!a_addr || !GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
							   static_cast<LPCWSTR>(a_addr), &mod)) {
				return "unknown";
			}
			wchar_t path[MAX_PATH]{};
			GetModuleFileNameW(mod, path, MAX_PATH);
			return std::filesystem::path(path).filename().string();
		}

		std::string Str(const char* a_s)
		{
			char buf[1024];
			if (!a_s || !ReadCStr(a_s, buf, sizeof(buf))) {
				return {};
			}
			for (const char* c = buf; *c; ++c) {
				const auto u = static_cast<unsigned char>(*c);
				if (u < 0x20 && u != '\n' && u != '\t' && u != '\r') {
					return {};
				}
			}
			return buf;
		}

		// What the console prints while Mora runs a line. ConsoleLog::VPrint is hooked (MinHook, like the F1 hooks); during
		// Run, on the thread that runs the line, every printed line is copied here before the game's own VPrint shows it.
		// (Reading the console's text buffer before and after is only the fallback: how the game keeps that buffer is not
		// known well enough to rely on it.)
		using VPrint_t = void (*)(RE::ConsoleLog*, const char*, std::va_list);
		VPrint_t                   g_vprint = nullptr;
		std::atomic<std::uint32_t> g_captureThread{ 0 };
		std::string                g_captured;

		void VPrintHook(RE::ConsoleLog* a_this, const char* a_fmt, std::va_list a_args)
		{
			if (a_fmt && g_captureThread.load() != 0 && g_captureThread.load() == GetCurrentThreadId()) {
				std::va_list copy;
				va_copy(copy, a_args);
				char      buf[0x1000];
				const int n = std::vsnprintf(buf, sizeof(buf), a_fmt, copy);
				va_end(copy);
				if (n > 0) {
					g_captured.append(buf, std::min<std::size_t>(static_cast<std::size_t>(n), sizeof(buf) - 1));
					if (g_captured.back() != '\n') {
						g_captured += '\n';
					}
				}
			}
			g_vprint(a_this, a_fmt, a_args);
		}

		bool HookPrint()
		{
			static int state = 0;  // 0 not tried, 1 hooked, 2 could not
			if (state == 0) {
				state = 2;
				const auto init = MH_Initialize();  // the F1 hooks usually started MinHook already
				auto*      target = reinterpret_cast<void*>(REL::Relocation<std::uintptr_t>{ RELOCATION_ID(50180, 51110) }.address());
				if ((init == MH_OK || init == MH_ERROR_ALREADY_INITIALIZED) &&
					MH_CreateHook(target, reinterpret_cast<void*>(&VPrintHook), reinterpret_cast<void**>(&g_vprint)) == MH_OK &&
					MH_EnableHook(target) == MH_OK) {
					state = 1;
					spdlog::info("Console: reading what the console prints");
				} else {
					spdlog::warn("Console: could not hook the console's print; reading its text buffer instead");
				}
			}
			return state == 1;
		}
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
				RE::SCRIPT_FUNCTION f;
				if (!ReadMem(t.first + i, &f, sizeof(f))) {
					break;  // past the readable end of the table
				}
				const auto name = Str(f.functionName);
				if (name.empty() && f.functionName && !Str(f.shortName).empty()) {
					// a broken name with other fields set: a plugin changed this entry badly
				} else if (name.empty() || name.starts_with("ADD NEW FUNCTIONS")) {
					break;  // the end of this table
				}
				// a field that does not point at readable text: skip the entry and say once, in the log, who changed it
				const bool badShort = f.shortName && Str(f.shortName).empty();
				const bool badHelp = f.helpString && Str(f.helpString).empty();
				if (name.empty() || badShort || badHelp) {
					static std::set<std::string> told;
					const auto key = std::string(t.kind) + std::to_string(i);
					if (told.insert(key).second) {
						spdlog::warn("Console: skipped {} command #{} \"{}\": {}{}{}(its code is in {})", t.kind, i, name,
							name.empty() ? "bad name pointer " : "", badShort ? "bad short-name pointer " : "",
							badHelp ? "bad help-text pointer " : "", ModuleOf(reinterpret_cast<const void*>(f.executeFunction)));
					}
					continue;
				}
				if (!seen.insert(Util::Lower(name)).second) {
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
				if (f.numParams && f.numParams <= 32 && f.params) {
					std::string params;
					bool        good = true;
					for (std::uint16_t p = 0; p < f.numParams && good; ++p) {
						RE::SCRIPT_PARAMETER prm;
						if (!ReadMem(f.params + p, &prm, sizeof(prm))) {
							good = false;
							break;
						}
						auto pname = Str(prm.paramName);
						if (prm.paramName && pname.empty()) {
							static std::set<std::string> told;
							if (told.insert(name).second) {
								spdlog::warn("Console: command \"{}\" has a bad parameter-name pointer {} (its code is in {})", name,
									static_cast<const void*>(prm.paramName), ModuleOf(reinterpret_cast<const void*>(f.executeFunction)));
							}
						}
						params += " <" + (pname.empty() ? std::string("?") : pname) + ": " +
						          ParamName(static_cast<std::uint32_t>(prm.paramType.get())) + (prm.optional ? ", optional" : "") + ">";
					}
					if (good) {
						out += "  params:" + params;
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
            const bool        hooked = HookPrint();
            auto*             log = RE::ConsoleLog::GetSingleton();
            const std::size_t before = log ? log->buffer.length() : 0;
            // the console turns this on while it runs a typed line; many commands (getav, getpos, getglobalvalue...) only
            // print their answer when it is on
            auto*      tls = RE::GetStaticTLSData();
            const bool wasConsoleMode = tls && tls->consoleMode;
            if (tls) {
                tls->consoleMode = true;
            }
            g_captured.clear();
            g_captureThread = GetCurrentThreadId();
            script->SetCommand(line);
            script->CompileAndRun(target);
            g_captureThread = 0;
            if (tls) {
                tls->consoleMode = wasConsoleMode;
            }
            if (hooked && !g_captured.empty()) {
                printed = std::move(g_captured);
            } else if (log && log->buffer.c_str() && log->buffer.length() > before) {
                printed.assign(log->buffer.c_str() + before, log->buffer.length() - before);
            }
            g_captured.clear();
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
		return "ran: " + line + "\nconsole printed: " + (printed.empty() ? "(nothing: the command ran and printed no reply)" : printed);
	}
}
