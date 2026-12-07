#pragma once

#include "gui/Ai.h"

// Where the AI comes from. The player picks one on the F1 page:
//   ReSaver Plus - the AI settings ReSaver Plus already handed to ReSaverHelper (ReSaverHelper_AI.ini)
//   CHIM         - one of the AI connectors set up in CHIM (its database in the DwemerDistro WSL system)
//   Own          - set up here, with the same engine list and model picker as ReSaver Plus
namespace AiSource
{
	enum class Kind
	{
		kResaver = 0,
		kChim = 1,
		kOwn = 2
	};

	struct ChimConnector
	{
		std::string label, url, model, driver, key;
	};

	void Load();
	void Save();

	Kind        GetKind();
	void        SetKind(Kind a_kind);
	bool        AskBeforeChanges();
	void        SetAskBeforeChanges(bool a_ask);

	// the settings for the chosen source; false + why it cannot be used
	bool Build(ai::Settings& a_out, std::string& a_why);
	// a short line for the page: "OpenRouter - deepseek/... (from CHIM)"
	std::string Describe();

	// ReSaver Plus
	bool ReadResaver(ai::Settings& a_out, std::string& a_why, std::string& a_copiedOn);

	// CHIM: slow (starts wsl.exe), call it off the render thread
	bool                       FindChim(std::vector<ChimConnector>& a_out, std::string& a_why);
	std::string                ChimChoice();
	void                       SetChimChoice(const std::string& a_label);
	std::vector<ChimConnector> ChimCache();
	void                       SetChimCache(std::vector<ChimConnector> a_list);

	// own settings (the key is kept encrypted for this Windows user)
	ai::Settings Own();
	void         SetOwn(const ai::Settings& a_s);
}
