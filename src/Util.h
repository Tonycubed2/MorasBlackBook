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
