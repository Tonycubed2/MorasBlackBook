#pragma once

#include "SKSEMenuFramework.h"

namespace Util
{
	// runs a_fn on the game's main thread (SKSE task) and waits; false: it did not run in time
	inline bool RunOnMain(std::function<void()> a_fn, std::chrono::milliseconds a_timeout = 10s)
	{
		auto task = SKSE::GetTaskInterface();
		if (!task) {
			return false;
		}
		auto done = std::make_shared<std::promise<void>>();
		auto fut = done->get_future();
		task->AddTask([fn = std::move(a_fn), done]() {
			try {
				fn();
			} catch (const std::exception& e) {
				spdlog::error("main thread task failed: {}", e.what());
			} catch (...) {
				spdlog::error("main thread task failed");
			}
			try {
				done->set_value();
			} catch (...) {
			}
		});
		return fut.wait_for(a_timeout) == std::future_status::ready;
	}

	inline std::string Lower(std::string s)
	{
		for (auto& c : s) {
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		}
		return s;
	}

	inline std::string Trim(std::string s)
	{
		while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
			s.pop_back();
		}
		std::size_t i = 0;
		while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) {
			++i;
		}
		return s.substr(i);
	}

	inline std::wstring Wide(const std::string& a_s)
	{
		if (a_s.empty()) {
			return {};
		}
		const int n = MultiByteToWideChar(CP_UTF8, 0, a_s.data(), static_cast<int>(a_s.size()), nullptr, 0);
		std::wstring w(static_cast<std::size_t>(n), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, a_s.data(), static_cast<int>(a_s.size()), w.data(), n);
		return w;
	}

	inline std::string Utf8(const wchar_t* a_w)
	{
		if (!a_w || !*a_w) {
			return {};
		}
		const int   n = WideCharToMultiByte(CP_UTF8, 0, a_w, -1, nullptr, 0, nullptr, nullptr);
		std::string s(static_cast<std::size_t>(n > 0 ? n - 1 : 0), '\0');
		if (n > 1) {
			WideCharToMultiByte(CP_UTF8, 0, a_w, -1, s.data(), n, nullptr, nullptr);
		}
		return s;
	}

	// MCM texts are often translation keys ("$_HT_Title"): the game shows them through the mods' translation files,
	// Data\Interface\Translations\<mod>_<LANGUAGE>.txt (UTF-16, "key<TAB>text" per line). They are read here once,
	// from the files themselves: the game's own translator is not touched (ScaleformTranslation++ and the like replace
	// it, so its memory layout is not known). Files packed inside a BSA are not read; their keys stay as they are.
	inline const std::unordered_map<std::string, std::string>& Translations()
	{
		static std::unordered_map<std::string, std::string> map;
		static std::once_flag                               once;
		std::call_once(once, [] {
			std::string lang = "ENGLISH";
			if (auto* ini = RE::INISettingCollection::GetSingleton()) {
				if (auto* set = ini->GetSetting("sLanguage:General"); set && set->GetType() == RE::Setting::Type::kString && set->data.s && *set->data.s) {
					lang = set->data.s;
				}
			}
			for (auto& c : lang) {
				c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
			}
			const std::string     suffix = "_" + lang + ".TXT";
			std::error_code       ec;
			std::vector<std::filesystem::path> files, fallback;
			for (std::filesystem::directory_iterator it(std::filesystem::path("Data") / "Interface" / "Translations", ec), end; !ec && it != end; it.increment(ec)) {
				std::string name = it->path().filename().string();
				std::string up = name;
				for (auto& c : up) {
					c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
				}
				if (up.size() > suffix.size() && up.ends_with(suffix)) {
					files.push_back(it->path());
				} else if (up.ends_with("_ENGLISH.TXT")) {
					fallback.push_back(it->path());
				}
			}
			auto load = [](const std::filesystem::path& a_file, bool a_overwrite) {
				std::ifstream f(a_file, std::ios::binary);
				std::string   raw((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
				if (raw.size() < 2) {
					return;
				}
				std::wstring w;
				std::size_t  i = 0;
				if (static_cast<unsigned char>(raw[0]) == 0xFF && static_cast<unsigned char>(raw[1]) == 0xFE) {
					i = 2;
				}
				for (; i + 1 < raw.size(); i += 2) {
					w += static_cast<wchar_t>(static_cast<unsigned char>(raw[i]) | (static_cast<unsigned char>(raw[i + 1]) << 8));
				}
				std::size_t pos = 0;
				while (pos < w.size()) {
					auto eol = w.find(L'\n', pos);
					if (eol == std::wstring::npos) {
						eol = w.size();
					}
					std::wstring line = w.substr(pos, eol - pos);
					pos = eol + 1;
					if (!line.empty() && line.back() == L'\r') {
						line.pop_back();
					}
					const auto tab = line.find(L'\t');
					if (tab == std::wstring::npos || tab == 0 || line[0] != L'$') {
						continue;
					}
					auto key = Utf8(line.substr(0, tab).c_str());
					auto text = Utf8(line.substr(tab + 1).c_str());
					if (a_overwrite || !map.contains(key)) {
						map[std::move(key)] = std::move(text);
					}
				}
			};
			for (const auto& f : files) {
				load(f, true);
			}
			for (const auto& f : fallback) {
				load(f, false);  // a mod without a file in the game's language: its English text
			}
			spdlog::info("Translations: {} texts from {} files ({})", map.size(), files.size() + fallback.size(), lang);
		});
		return map;
	}

	inline std::string Translate(const std::string& a_s)
	{
		if (a_s.size() < 2 || a_s[0] != '$') {
			return a_s;
		}
		// a key can carry a value after it: "$Key{value}"
		std::string key = a_s, tail;
		if (const auto b = key.find('{'); b != std::string::npos) {
			tail = key.substr(b);
			key.resize(b);
		}
		const auto& map = Translations();
		const auto  it = map.find(key);
		if (it == map.end() || it->second.empty()) {
			return a_s;
		}
		auto text = it->second;
		if (tail.size() >= 2 && tail.back() == '}') {
			const auto value = tail.substr(1, tail.size() - 2);
			if (const auto p = text.find("{}"); p != std::string::npos) {
				text.replace(p, 2, value);
			} else {
				text += " " + value;
			}
		}
		return text;
	}

	inline std::string Num(double a_v)
	{
		char b[64];
		std::snprintf(b, sizeof(b), "%g", a_v);
		return b;
	}

	// The F1 menu freezes the game while it is open (SKSE Menu Framework sets Main::freezeTime), and with time frozen
	// Papyrus does not run. MCM work needs Papyrus, so while it runs time is unfrozen and the game is paused the way
	// the Journal menu pauses it (UI::numPausesGame, as every pausing menu does): scripts run, the world stays still.
	// Afterwards time is frozen again if the F1 menu is still open.
	class PapyrusWindow
	{
	public:
		PapyrusWindow()
		{
			auto* main = RE::Main::GetSingleton();
			if (main) {
				auto& freeze = REL::RelocateMember<bool>(main, 0x16, 0x0E);
				if (freeze) {
					freeze = false;
					_unfroze = true;
				}
			}
			if (!REL::Module::IsVR()) {
				_paused = RunOnMain([] {
					if (auto* ui = RE::UI::GetSingleton()) {
						++ui->numPausesGame;
					}
				});
			}
		}
		~PapyrusWindow()
		{
			if (_paused) {
				RunOnMain([] {
					if (auto* ui = RE::UI::GetSingleton(); ui && ui->numPausesGame > 0) {
						--ui->numPausesGame;
					}
				});
			}
			if (_unfroze && SKSEMenuFramework::IsAnyBlockingWindowOpened()) {
				if (auto* main = RE::Main::GetSingleton()) {
					REL::RelocateMember<bool>(main, 0x16, 0x0E) = true;
				}
			}
		}
		PapyrusWindow(const PapyrusWindow&) = delete;
		PapyrusWindow& operator=(const PapyrusWindow&) = delete;

	private:
		bool _unfroze = false;
		bool _paused = false;
	};
}
