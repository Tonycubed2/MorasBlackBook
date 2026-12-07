#pragma once

// The F1 menu (SKSE Menu Framework): every other mod's page is drawn through the framework's exported ImGui
// functions (igCheckbox, igSliderFloat, igCombo_Str_arr, igButton...). Mora's Black Book hooks those exports and
// draws each mod's page itself, inside an invisible strip of its own page, to list every option (name, value,
// range, choices) and to change one: it answers that option's widget as if the player had clicked it, so the mod
// runs its own code exactly as for a real click.
namespace F1
{
	using RenderFunction = void(__stdcall*)();

	// SKSEPlugin_Load (and SKSEPlugin_Preload on SKSE versions that have it): loads SKSEMenuFramework.dll if it is
	// not loaded yet and hooks its exports, so every page other mods add from then on is seen
	void InstallEarly();
	bool Ready();
	std::string Status();

	void SetOwnPage(RenderFunction a_fn);  // never scanned

	// our page's Render calls this every frame (the framework's render thread): runs the waiting job
	void OnFrame();

	struct Option
	{
		int                      id = 0;
		std::string              page;   // the mod's F1 path, e.g. "Camera Colony/Offsets"
		std::string              where;  // tab / section / header inside the page
		std::string              kind;   // checkbox, slider, number, text, dropdown, radio, color, button
		std::string              label;
		std::string              value;
		std::string              range;  // "0 to 100" for sliders
		std::vector<std::string> items;  // dropdown choices
		bool                     settable = true;
	};

	// from the AI's thread: they wait for frames, so the F1 menu must stay open on Mora's Black Book
	bool                     Scan(std::vector<Option>& a_out, std::string& a_error);
	bool                     Set(int a_id, const std::string& a_value, std::string& a_result);
	std::vector<std::string> Pages();
	std::optional<Option>    Find(int a_id);  // from the last scan
}
