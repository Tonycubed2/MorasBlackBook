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

	// MCM texts are often translation keys ("$HT_ModName"): the game shows them through its translation files
	// (Interface\Translations\<mod>_<LANGUAGE>.txt). This gives the text the player sees; anything else comes back as it is.
	inline std::string Translate(const std::string& a_s)
	{
		if (a_s.size() < 2 || a_s[0] != '$') {
			return a_s;
		}
		auto* mgr = RE::BSScaleformManager::GetSingleton();
		if (!mgr || !mgr->loader) {
			return a_s;
		}
		auto translator = mgr->loader->GetState<RE::BSScaleformTranslator>(RE::GFxState::StateType::kTranslator);
		if (!translator) {
			return a_s;
		}
		// a key can carry a value after it: "$Key{value}"
		std::string key = a_s, tail;
		if (const auto b = key.find('{'); b != std::string::npos) {
			tail = key.substr(b);
			key.resize(b);
		}
		auto& map = translator->translator.translationMap;
		auto  it = map.find(RE::BSFixedStringW(Wide(key).c_str()));
		if (it == map.end()) {
			return a_s;
		}
		auto text = Utf8(it->second.c_str());
		if (!tail.empty() && tail.size() >= 2 && tail.back() == '}') {
			const auto value = tail.substr(1, tail.size() - 2);
			if (const auto p = text.find("{}"); p != std::string::npos) {
				text.replace(p, 2, value);
			} else {
				text += " " + value;
			}
		}
		return text.empty() ? a_s : text;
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
