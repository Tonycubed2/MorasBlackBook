#pragma once

// MCM menus (SkyUI): every mod's MCM is a Papyrus script (SKI_ConfigBase) that SkyUI's config manager drives while
// the Journal menu is open. Mora's Black Book drives it the same way: OpenConfig, SetPage (the mod's OnPageReset
// fills the option buffers), then reads _optionFlagsBuf / _textBuf / _strValueBuf / _numValueBuf, and changes an
// option through the same calls the menu makes (SelectOption, RequestSliderDialogData + SetSliderValue,
// RequestMenuDialogData + SetMenuIndex, RequestColorDialogData + SetColorValue, RemapKey), then CloseConfig.
namespace Mcm
{
	struct ModInfo
	{
		std::string              name;
		std::vector<std::string> pages;
	};

	struct OptionInfo
	{
		int                      index = 0;  // the option's place on the page (what mcm_set takes)
		std::string              type;       // header, text, toggle, slider, menu, color, keymap
		std::string              text;
		std::string              value;
		std::string              range;      // sliders, with details
		std::vector<std::string> choices;    // menus, with details
		bool                     disabled = false;
	};

	struct Hit
	{
		std::string mod, page;  // as the player sees them
		OptionInfo  option;
		bool        nameOnly = false;  // the mod's or the page's name matched
	};

	bool Mods(std::vector<ModInfo>& a_out, std::string& a_error);
	// every page of every MCM, matched against the words (any of them); pages read once are kept for the session.
	// a_complete false: time ran out before every page was read (ask again: the rest is read then)
	bool Search(const std::vector<std::string>& a_terms, std::vector<Hit>& a_out, bool& a_complete, std::string& a_error);
	bool ReadPage(const std::string& a_mod, const std::string& a_page, bool a_details, std::vector<OptionInfo>& a_out, std::string& a_error);
	bool Set(const std::string& a_mod, const std::string& a_page, int a_option, const std::string& a_value, std::string& a_result);

	// MCM scripts the game has loaded that SkyUI does not list (their menu does not show)
	struct Orphan
	{
		std::uint32_t formID = 0;  // the quest
		std::string   quest, plugin, script, modName;
		bool          running = false;
		int           configID = -1;
	};
	bool Unregistered(std::vector<Orphan>& a_out, std::string& a_error);
	// Menu Maid 2 (an MCM manager that replaces SkyUI's) is installed: MCMs show through it, not SkyUI's own list
	bool UsesMenuMaid();
	// starts the quest if it is stopped, else has the script register again (OnGameReload); waits until SkyUI lists it
	bool Revive(std::uint32_t a_questFormID, std::string& a_result);

	// SKSE Papyrus registration: UI.InvokeStringA, to see the choices an MCM menu option offers
	bool RegisterPapyrus(RE::BSScript::IVirtualMachine* a_vm);
}
