#include "PCH.h"

#include "AiSource.h"
#include "F1.h"
#include "Mcm.h"
#include "Page.h"

// Mora's Black Book - type what you want changed in plain English; an AI changes MCM options, F1 menu options and the
// player's stats for you. By tonycubed2.

namespace
{
	void SetupLog()
	{
		auto dir = SKSE::log::log_directory();
		if (!dir) {
			return;
		}
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>((*dir / "MorasBlackBook.log").string(), true);
		auto log = std::make_shared<spdlog::logger>("MorasBlackBook", std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		log->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%l] %v");
		spdlog::set_default_logger(std::move(log));
	}

	void OnMessage(SKSE::MessagingInterface::Message* a_msg)
	{
		if (!a_msg) {
			return;
		}
		switch (a_msg->type) {
		case SKSE::MessagingInterface::kPostLoad:
			Page::Register();
			break;
		default:
			break;
		}
	}
}

SKSEPluginInfo(
	.Version = REL::Version{ 3, 0, 0, 0 },
	.Name = "MorasBlackBook"sv,
	.Author = "tonycubed2"sv,
	.StructCompatibility = SKSE::StructCompatibility::Independent,
	.RuntimeCompatibility = SKSE::VersionIndependence::AddressLibrary)

// SKSE versions with a preload phase call this before any plugin's SKSEPlugin_Load: the F1 hooks are in before any
// other mod adds its page. (SKSE 2.2.6 for 1.6.1170 has no preload phase; there SKSEPlugin_Load below does it.)
extern "C" __declspec(dllexport) bool SKSEPlugin_Preload(const void*)
{
	F1::InstallEarly();
	return true;
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	SetupLog();
	spdlog::info("Mora's Black Book version 3 - game {}", REL::Module::get().version().string());

	// as early as possible: the pages other mods add to the F1 menu from now on are recorded
	F1::InstallEarly();
	spdlog::info("F1: {}", F1::Status());

	AiSource::Load();

	if (auto* messaging = SKSE::GetMessagingInterface(); !messaging || !messaging->RegisterListener(OnMessage)) {
		spdlog::error("SKSE messaging unavailable");
		return false;
	}
	if (auto* papyrus = SKSE::GetPapyrusInterface(); !papyrus || !papyrus->Register(Mcm::RegisterPapyrus)) {
		spdlog::warn("Papyrus registration failed: MCM menu choices will not be listed");
	}
	return true;
}
