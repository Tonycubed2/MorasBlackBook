#include "PCH.h"
#include "Page.h"

#include "AiSource.h"
#include "Console.h"
#include "F1.h"
#include "Mcm.h"
#include "Mods.h"
#include "Stats.h"
#include "Util.h"

#include <objidl.h>
// GDI+ wants min / max, which NOMINMAX takes away
namespace Gdiplus
{
	using std::max;
	using std::min;
}
#include <gdiplus.h>

#include "core/Json.h"
#include "gui/Ai.h"
#include "gui/Net.h"

namespace Page
{
	namespace
	{
		namespace im = ImGuiMCP;
		using ess::json::Value;

		const im::ImVec4 kYellow{ 1.0f, 0.85f, 0.35f, 1.0f };
		const im::ImVec4 kGreen{ 0.55f, 0.9f, 0.55f, 1.0f };
		const im::ImVec4 kBlue{ 0.6f, 0.8f, 1.0f, 1.0f };
		const im::ImVec4 kRed{ 1.0f, 0.5f, 0.45f, 1.0f };

		// never deleted: its thread must not be joined while the game shuts down
		ai::Chat& Chat()
		{
			static auto* chat = new ai::Chat();
			return *chat;
		}

		char        g_input[4096] = {};
		std::size_t g_seenRevision = 0;

		// own-settings editor, one per AI (0 main, 1 second)
		struct Editor
		{
			ai::Settings             edit;
			bool                     loaded = false;
			char                     url[512] = {};
			char                     key[512] = {};
			char                     model[256] = {};
			std::atomic<bool>        listing{ false };
			std::mutex               modelsLock;
			std::vector<std::string> models;
			std::string              modelsNote;
		};
		Editor g_editors[2];

		// CHIM finder
		std::atomic<bool> g_findingChim{ false };
		std::mutex        g_chimLock;
		std::string       g_chimNote;

		// the second AI's own conversation (never deleted, like the main one)
		ai::Chat& Chat2()
		{
			static auto* chat = new ai::Chat();
			return *chat;
		}

		// ---------------------------------------------------------------- how the page looks (MorasBlackBook.ini)
		struct Look
		{
			float       bg[3] = { 0.03f, 0.06f, 0.11f };       // midnight navy
			float       text[3] = { 0.62f, 0.82f, 1.0f };      // light blue: Mora's words
			float       you[3] = { 0.92f, 0.94f, 0.98f };      // soft white: your words
			float       mora[3] = { 1.0f, 0.82f, 0.4f };       // the "Mora" label
			float       opacity = 1.0f;                        // fully solid
			float       scale = 1.0f;                          // text size
			std::string font;                                  // a font file in Data\SKSE\Plugins\Fonts, "" = the menu's own
		};
		Look g_look;
		bool g_lookLoaded = false;

		std::filesystem::path LookPath() { return std::filesystem::path("Data") / "SKSE" / "Plugins" / "MorasBlackBook.ini"; }

		void SaveLook()
		{
			std::ofstream f(LookPath(), std::ios::binary | std::ios::trunc);
			if (!f) {
				return;
			}
			auto col = [&](const char* k, const float* c) { f << k << "=" << c[0] << "," << c[1] << "," << c[2] << "\n"; };
			f << "; Mora's Black Book: how the chat page looks (also set on the page, under \"How it looks\")\n";
			f << "look=2\n";
			col("background", g_look.bg);
			col("text", g_look.text);
			col("you", g_look.you);
			col("mora", g_look.mora);
			f << "opacity=" << g_look.opacity << "\n";
			f << "text_size=" << g_look.scale << "\n";
			f << "font=" << g_look.font << "\n";
		}

		void LoadLook()
		{
			g_lookLoaded = true;
			std::ifstream f(LookPath(), std::ios::binary);
			auto          col = [](const std::string& v, float* c) {
                float a, b, d;
                if (std::sscanf(v.c_str(), "%f,%f,%f", &a, &b, &d) == 3) {
                    c[0] = std::clamp(a, 0.0f, 1.0f);
                    c[1] = std::clamp(b, 0.0f, 1.0f);
                    c[2] = std::clamp(d, 0.0f, 1.0f);
                }
			};
			std::vector<std::pair<std::string, std::string>> keys;
			int                                              version = 1;
			for (std::string l; std::getline(f, l);) {
				if (!l.empty() && l.back() == '\r') {
					l.pop_back();
				}
				const auto eq = l.find('=');
				if (eq == std::string::npos || l[0] == ';') {
					continue;
				}
				keys.emplace_back(l.substr(0, eq), l.substr(eq + 1));
				if (keys.back().first == "look") {
					version = std::atoi(keys.back().second.c_str());
				}
			}
			for (const auto& [k, v] : keys) {
				// version 1 files carry the old see-through black look: keep only the text colour, size and font from them
				if (version < 2 && (k == "background" || k == "opacity" || k == "you" || k == "mora")) {
					continue;
				}
				if (k == "background") {
					col(v, g_look.bg);
				} else if (k == "text") {
					col(v, g_look.text);
				} else if (k == "you") {
					col(v, g_look.you);
				} else if (k == "mora") {
					col(v, g_look.mora);
				} else if (k == "opacity") {
					g_look.opacity = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.3f, 1.0f);
				} else if (k == "text_size") {
					g_look.scale = std::clamp(static_cast<float>(std::atof(v.c_str())), 0.6f, 2.5f);
				} else if (k == "font") {
					g_look.font = v;
				}
			}
		}

		// the fonts the menu can use: .ttf/.otf files in Data\SKSE\Plugins\Fonts (not its icon fonts). The menu loads them
		// once, when the game starts, so the list taken the first time is what it has now.
		std::vector<std::string> FontsInFolder()
		{
			std::vector<std::string> list;
			std::error_code          ec;
			for (std::filesystem::directory_iterator it(std::filesystem::path("Data") / "SKSE" / "Plugins" / "Fonts", ec), end; !ec && it != end; it.increment(ec)) {
				const auto ext = Util::Lower(it->path().extension().string());
				const auto name = it->path().filename().string();
				if ((ext == ".ttf" || ext == ".otf") && Util::Lower(name).rfind("fa-", 0) != 0) {
					list.push_back(name);
				}
			}
			std::sort(list.begin(), list.end());
			return list;
		}
		const std::vector<std::string>& LoadedFonts()
		{
			static const auto list = FontsInFolder();
			return list;
		}
		std::vector<std::string> g_copiedFonts;  // copied this session: usable after the next start
		std::string              g_fontNote;

		struct WinFont
		{
			std::string           name;  // "Segoe UI"
			std::filesystem::path path;
		};

		// the fonts installed in Windows, from the registry (the names Windows shows); only .ttf / .otf files, the kinds
		// the menu can load
		const std::vector<WinFont>& WindowsFonts()
		{
			static std::vector<WinFont> list;
			static bool                 done = false;
			if (done) {
				return list;
			}
			done = true;
			wchar_t winDir[MAX_PATH]{};
			GetWindowsDirectoryW(winDir, MAX_PATH);
			const std::filesystem::path sysFonts = std::filesystem::path(winDir) / L"Fonts";
			for (HKEY root : { HKEY_LOCAL_MACHINE, HKEY_CURRENT_USER }) {
				HKEY key = nullptr;
				if (RegOpenKeyExW(root, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion\\Fonts", 0, KEY_READ, &key) != ERROR_SUCCESS) {
					continue;
				}
				for (DWORD i = 0;; ++i) {
					wchar_t valueName[512];
					DWORD   nameLen = 512;
					wchar_t data[1024];
					DWORD   dataLen = sizeof(data);
					DWORD   type = 0;
					if (RegEnumValueW(key, i, valueName, &nameLen, nullptr, &type, reinterpret_cast<BYTE*>(data), &dataLen) != ERROR_SUCCESS) {
						break;
					}
					if (type != REG_SZ) {
						continue;
					}
					data[std::min<DWORD>(dataLen / sizeof(wchar_t), 1023)] = L'\0';
					std::filesystem::path file(data);
					if (file.is_relative()) {
						file = sysFonts / file;
					}
					const auto ext = Util::Lower(file.extension().string());
					if (ext != ".ttf" && ext != ".otf") {
						continue;
					}
					std::string name = Util::Utf8(valueName);
					if (const auto p = name.find(" (TrueType)"); p != std::string::npos) {
						name.resize(p);
					}
					if (const auto p = name.find(" (OpenType)"); p != std::string::npos) {
						name.resize(p);
					}
					list.push_back({ name, file });
				}
				RegCloseKey(key);
			}
			std::sort(list.begin(), list.end(), [](const WinFont& a, const WinFont& b) { return Util::Lower(a.name) < Util::Lower(b.name); });
			return list;
		}

		// ---------------------------------------------------------------- font preview
		// The menu cannot draw with a font it did not load at game start, so the preview is a picture: Windows (GDI+) draws
		// a sample line in that font into a PNG in the temp folder, and the menu shows the PNG (its LoadTexture).
		std::mutex  g_previewLock;
		std::string g_previewWanted;  // the PNG being made / shown
		std::string g_previewReady;   // made, waiting to be shown
		std::string g_previewError;
		std::atomic<bool> g_previewBusy{ false };

		bool PngEncoder(CLSID& a_clsid)
		{
			UINT num = 0, size = 0;
			Gdiplus::GetImageEncodersSize(&num, &size);
			if (!size) {
				return false;
			}
			std::vector<BYTE> buf(size);
			auto*             codecs = reinterpret_cast<Gdiplus::ImageCodecInfo*>(buf.data());
			Gdiplus::GetImageEncoders(num, size, codecs);
			for (UINT i = 0; i < num; ++i) {
				if (std::wstring(codecs[i].MimeType) == L"image/png") {
					a_clsid = codecs[i].Clsid;
					return true;
				}
			}
			return false;
		}

		// draws the sample; empty string = done, else why not
		std::string DrawPreview(const std::filesystem::path& a_font, const std::filesystem::path& a_png, const float* a_text, const float* a_bg)
		{
			static ULONG_PTR token = 0;
			static std::once_flag once;
			std::call_once(once, [] {
				Gdiplus::GdiplusStartupInput in;
				Gdiplus::GdiplusStartup(&token, &in, nullptr);
			});
			Gdiplus::PrivateFontCollection pfc;
			if (pfc.AddFontFile(a_font.c_str()) != Gdiplus::Ok || pfc.GetFamilyCount() < 1) {
				return "Windows could not open this font file";
			}
			Gdiplus::FontFamily family;
			int                 found = 0;
			pfc.GetFamilies(1, &family, &found);
			int style = Gdiplus::FontStyleRegular;
			for (int st : { Gdiplus::FontStyleRegular, Gdiplus::FontStyleBold, Gdiplus::FontStyleItalic, Gdiplus::FontStyleBoldItalic }) {
				if (family.IsStyleAvailable(st)) {
					style = st;
					break;
				}
			}
			Gdiplus::Font   fontBig(&family, 30.0f, style, Gdiplus::UnitPixel);
			Gdiplus::Font   fontSmall(&family, 22.0f, style, Gdiplus::UnitPixel);
			Gdiplus::Bitmap bmp(760, 96, PixelFormat32bppARGB);
			Gdiplus::Graphics g(&bmp);
			auto            c = [](float v) { return static_cast<BYTE>(std::clamp(v, 0.0f, 1.0f) * 255.0f + 0.5f); };
			g.Clear(Gdiplus::Color(255, c(a_bg[0]), c(a_bg[1]), c(a_bg[2])));
			g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAliasGridFit);
			Gdiplus::SolidBrush brush(Gdiplus::Color(255, c(a_text[0]), c(a_text[1]), c(a_text[2])));
			g.DrawString(L"Mora's Black Book: hide my helmet, please.", -1, &fontBig, Gdiplus::PointF(10.0f, 8.0f), &brush);
			g.DrawString(L"ABCDEFGHIJKLM abcdefghijklm 0123456789 !?", -1, &fontSmall, Gdiplus::PointF(10.0f, 54.0f), &brush);
			CLSID png{};
			if (!PngEncoder(png)) {
				return "Windows has no PNG writer";
			}
			std::error_code ec;
			std::filesystem::create_directories(a_png.parent_path(), ec);
			if (bmp.Save(a_png.c_str(), &png, nullptr) != Gdiplus::Ok) {
				return "could not write the preview picture";
			}
			return {};
		}

		void RequestPreview(const std::filesystem::path& a_font)
		{
			wchar_t tmp[MAX_PATH]{};
			GetTempPathW(MAX_PATH, tmp);
			char col[32];
			std::snprintf(col, sizeof(col), "%02X%02X%02X%02X%02X%02X", static_cast<int>(g_look.text[0] * 255), static_cast<int>(g_look.text[1] * 255),
				static_cast<int>(g_look.text[2] * 255), static_cast<int>(g_look.bg[0] * 255), static_cast<int>(g_look.bg[1] * 255), static_cast<int>(g_look.bg[2] * 255));
			const auto png = std::filesystem::path(tmp) / L"MorasBlackBook" / (a_font.stem().wstring() + L"_" + Util::Wide(col) + L".png");
			{
				std::scoped_lock l(g_previewLock);
				if (g_previewWanted == png.string()) {
					return;
				}
				g_previewWanted = png.string();
				g_previewReady.clear();
				g_previewError.clear();
			}
			std::error_code ec;
			if (std::filesystem::exists(png, ec)) {
				std::scoped_lock l(g_previewLock);
				g_previewReady = png.string();
				return;
			}
			float text[3] = { g_look.text[0], g_look.text[1], g_look.text[2] };
			float bg[3] = { g_look.bg[0], g_look.bg[1], g_look.bg[2] };
			g_previewBusy = true;
			std::thread([a_font, png, text, bg] {
				const auto err = DrawPreview(a_font, png, text, bg);
				std::scoped_lock l(g_previewLock);
				if (g_previewWanted == png.string()) {
					(err.empty() ? g_previewReady : g_previewError) = err.empty() ? png.string() : err;
				}
				g_previewBusy = false;
			}).detach();
		}

		// copies a Windows font into Mora's own MO2 folder (SKSE\Plugins\Fonts), or else into the game's Data folder
		bool CopyFont(const WinFont& a_font, std::string& a_note)
		{
			std::filesystem::path dir = Mods::OwnFolder();
			dir = dir.empty() ? std::filesystem::path("Data") / "SKSE" / "Plugins" / "Fonts" : dir / "SKSE" / "Plugins" / "Fonts";
			std::error_code ec;
			std::filesystem::create_directories(dir, ec);
			const auto target = dir / a_font.path.filename();
			std::filesystem::copy_file(a_font.path, target, std::filesystem::copy_options::overwrite_existing, ec);
			if (ec) {
				a_note = "Could not copy " + a_font.path.string() + ": " + ec.message();
				return false;
			}
			spdlog::info("Look: copied the font {} to {}", a_font.path.string(), target.string());
			a_note = "Copied \"" + a_font.name + "\" to " + dir.string() + ". Restart Skyrim: the menu loads fonts when the game starts, "
			         "then Mora uses this one.";
			return true;
		}

		im::ImVec4 V4(const float* c, float a = 1.0f) { return im::ImVec4(c[0], c[1], c[2], a); }
		// a shade between the background (t = 0) and the text colour (t = 1), solid
		im::ImVec4 Mix(float t)
		{
			return im::ImVec4(g_look.bg[0] + (g_look.text[0] - g_look.bg[0]) * t, g_look.bg[1] + (g_look.text[1] - g_look.bg[1]) * t,
				g_look.bg[2] + (g_look.text[2] - g_look.bg[2]) * t, 1.0f);
		}

		// the typing box wraps long lines: when a line gets wider than the box, the last space in it becomes a line break
		// (same length, so the cursor stays put). The breaks are turned back into spaces when the request is sent.
		int WrapInput(im::ImGuiInputTextCallbackData* a_data)
		{
			const float width = *static_cast<const float*>(a_data->UserData);
			if (width <= 0.0f || !a_data->Buf) {
				return 0;
			}
			char* buf = a_data->Buf;
			int   start = 0;
			while (start <= a_data->BufTextLen) {
				int end = start;
				while (end < a_data->BufTextLen && buf[end] != '\n') {
					++end;
				}
				if (im::CalcTextSize(buf + start, buf + end).x > width) {
					// the longest start of the line that still fits
					int lo = start, hi = end;
					while (lo < hi) {
						const int mid = (lo + hi + 1) / 2;
						if (im::CalcTextSize(buf + start, buf + mid).x <= width) {
							lo = mid;
						} else {
							hi = mid - 1;
						}
					}
					int space = lo;
					while (space > start && buf[space] != ' ') {
						--space;
					}
					if (space > start && buf[space] == ' ') {
						buf[space] = '\n';
						a_data->BufDirty = true;
						start = space + 1;
						continue;
					}
				}
				start = end + 1;
			}
			return 0;
		}

		// ---------------------------------------------------------------- what the AI is told
		std::string SystemPrompt()
		{
			return
				"You are Mora's Black Book, an assistant inside Skyrim made by tonycubed2. The player types what they want changed in plain "
				"English and you do it: settings in MCM menus (SkyUI's Mod Configuration Menu), settings on the F1 menu (SKSE Menu "
				"Framework pages), and the player's stats. The player talks to you on Mora's Black Book's page of the F1 menu; the game "
				"is paused while it is open. Most players are not programmers.\n"
				"\nTOOLS\n"
				"- f1_list: the F1 menu. Without search or page it lists the pages; with them it lists the options, each with an id, the "
				"page, where on the page (tab / section), its kind, label, current value, and range or choices. f1_set changes one by id "
				"(buttons: value \"\" presses them). Ids come from the latest f1_list.\n"
				"- mcm_search: searches EVERY MCM at once: mod names, page names, and every option's text and value. Give several words "
				"(synonyms). The first search of a session reads all MCM pages and can take a minute; later ones are fast.\n"
				"- mcm_list: the mods that have an MCM menu and their pages. mcm_page: the options of one page, each with its index, type, "
				"text and value (details=true adds slider ranges and menu choices: slower). mcm_set changes one by index.\n"
				"- mods_search: the INSTALLED MODS themselves: their names (Mod Organizer 2's enabled mods), what their Nexus page says "
				"they do, the loaded plugins and the files under Data\\SKSE\\Plugins. mod_info: one mod's whole description. Use them "
				"to learn WHICH mod does what the player wants and HOW (a hotkey, a power, an MCM page), then find that mod's settings "
				"with mcm_search / mcm_list / f1_list by the mod's name.\n"
				"- mod_check: why an installed mod may not work or show its menu: are its plugins loaded and their masters present, are "
				"its SKSE DLLs loaded (and what SKSE's log says), is its MCM listed by SkyUI. mcm_missing: every MCM the game loaded "
				"that SkyUI does not list. mcm_fix: makes one of those register (starts its quest if stopped).\n"
				"- second_opinion: asks a second AI engine (when the player set one up) to look for the same thing with the same "
				"search tools. It cannot change anything.\n"
				"- stats: the player's stats. stats_set_base, stats_clear_bonuses, stats_reset change them.\n"
				"- console_commands: the game's console commands, read live from the game (with the ones SKSE plugins add), with "
				"their parameters and help text. console_run runs one console line, exactly as if the player typed it in the console "
				"(~), and returns what the console printed.\n"
				"\nHOW TO WORK\n"
				"- Look before you change: find the option with the list tools; never guess ids, indexes, names or values.\n"
				"- FINDING A SETTING: always search BOTH places, mcm_search and f1_list with search, each with several words at once: the "
				"player's words plus synonyms and related words (for a helmet: helmet, helm, hood, headgear, head, hat, mask). A feature is "
				"often named differently in the menu (\"Helmet Toggle\", \"Hide headgear\", \"Show head slot\"), and a mod's MCM name "
				"may not say what it does: open the pages of mods whose name fits (mcm_page). Only after both searches with synonyms "
				"found nothing, also search the installed mods (mods_search, several words) before saying that no installed mod has it; say "
				"what you searched for. A mod that matches only in passing (a follower option, a compatibility patch, an armor called "
				"\"Hide Armor\") is not the answer: read its description (mod_info) to be sure. If the right mod is installed but its "
				"menu was not found, say which mod it is, what its description says about using it, and where its settings should be.\n"
				"- SECOND OPINION: before you tell the player that a setting or a mod for what they want does not exist, call "
				"second_opinion with their request and what you already searched. If it finds something, check it yourself with the "
				"list tools before you use it. If no second AI is set up, the tool says so: then just answer.\n"
				"- VET IT THE FIRST TIME: when you find the mod for the job but its menu does not show or it seems not to work, check it "
				"right away without being asked: mod_check on it, then read its requirements in mod_info (the Nexus description: "
				"\"Requirements\", \"requires\", \"needs\") and check EACH one with mods_search. Report plainly: which requirements are "
				"installed, which are missing or not loaded, and what mod_check found. If its MCM is loaded but not listed, offer "
				"mcm_fix (it needs the player's OK like any change).\n"
				"- When a request is unclear or several options could match, ask the player which one (name them).\n"
				"- Change exactly what was asked, nothing more. Before each change say in one short sentence what you will do; the player "
				"may have to approve it, and if they do not, do not retry: ask what they want instead.\n"
				"- After a change, say plainly what it was and what it is now.\n"
				"- Toggles take on/off; sliders a number inside their range; menus and dropdowns one of their choices; colors #RRGGBB; "
				"MCM key options a DirectInput key code.\n"
				"- An MCM \"text\" option acts like a button: setting it runs what the mod does when it is clicked.\n"
				"- Some mods only save F1 changes when their Apply or Save button is pressed: if the page has one, press it after "
				"changing (say so).\n"
				"- Resetting stats: say first exactly which stats and to what values (stats shows the \"standard\" value), because skill "
				"levels and level-up gains are lost. " + Stats::Describe() + "\n"
				"- If a tool says the F1 menu must stay open on this page, tell the player to keep it open and try again.\n" +
				(Mcm::UsesMenuMaid() ? std::string("- This game uses Menu Maid 2, an MCM manager that replaces SkyUI's: MCM menus show and "
					"work through Menu Maid, so SkyUI's own registration does not matter here. Never suggest resetting SkyUI's MCM "
					"(setstage SKI_ConfigManagerInstance 1) or mcm_fix; an MCM the list tools show can be read and changed normally.\n") : std::string()) +
				"- Write plain text: no **bold**, no # headings, no tables.\n"
				"- CONSOLE: you know Skyrim's console well; check a command's exact name and parameters with console_commands before "
				"you use or suggest one you are not sure of. Prefer an MCM, F1 or stats tool when one does the job; use console_run "
				"when the console is the way (items, spells, perks, quests, teleporting, weather, time, unlocking, and so on). Item, "
				"spell and other ids from mods change with the load order: find them first (help \"<name>\" 4 lists matching ids) "
				"and never guess one. Say what a command does before running it; some cannot be undone (killing, removing, quest "
				"stages): say so plainly.\n"
				"- COMMANDS FOR THE PLAYER: whenever you show a console command (to run or for the player to type), put each one on its "
				"own line inside a ``` block, nothing else on that line, so the page shows it with a Copy button.\n"
				"- Plain, short language. Plain text, short paragraphs or simple \"- \" lists.\n";
		}

		// ---------------------------------------------------------------- tools
		struct Args
		{
			Value       v;
			std::string str(const char* k) const { return v.str(k); }
			bool        has(const char* k) const { return v.get(k) != nullptr; }
			double      num(const char* k, double d) const
			{
				const auto* x = v.get(k);
				if (x && x->type == Value::Type::kNumber) {
					return x->n;
				}
				if (x && x->type == Value::Type::kString && !x->s.empty()) {
					return std::atof(x->s.c_str());
				}
				return d;
			}
			bool flag(const char* k) const
			{
				const auto* x = v.get(k);
				if (!x) {
					return false;
				}
				if (x->type == Value::Type::kBool) {
					return x->b;
				}
				if (x->type == Value::Type::kString) {
					return x->s == "true" || x->s == "1";
				}
				return x->type == Value::Type::kNumber && x->n != 0;
			}
			std::vector<std::string> list(const char* k) const
			{
				std::vector<std::string> out;
				const auto*              x = v.get(k);
				if (x && x->type == Value::Type::kArray) {
					for (const auto& e : x->a) {
						if (e.type == Value::Type::kString) {
							out.push_back(e.s);
						}
					}
				} else if (x && x->type == Value::Type::kString) {
					std::string cur;
					for (char c : x->s + ",") {
						if (c == ',') {
							if (!Util::Trim(cur).empty()) {
								out.push_back(Util::Trim(cur));
							}
							cur.clear();
						} else {
							cur += c;
						}
					}
				}
				return out;
			}
		};

		std::vector<ai::Tool> Tools()
		{
			return {
				{ "f1_list", "The F1 menu (SKSE Menu Framework). No arguments: the list of pages with how many options each has. "
							 "With search and/or page: the matching options with their ids.",
					R"J({"type":"object","properties":{"page":{"type":"string","description":"only pages whose path contains this"},"search":{"type":"string","description":"words separated by commas: options whose label, section or page contains any of them (not case-sensitive), e.g. 'helmet, helm, hood, head'"}}})J" },
				{ "mcm_search", "Search every MCM menu at once: mod names, page names, option texts and values. Matches any of the words.",
					R"J({"type":"object","properties":{"words":{"type":"array","items":{"type":"string"},"description":"several words and synonyms, e.g. helmet, helm, hood, headgear, hat"}},"required":["words"]})J" },
				{ "f1_set", "Change one F1 option by its id from f1_list (buttons: value \"\" presses it).",
					R"J({"type":"object","properties":{"id":{"type":"integer"},"value":{"type":"string","description":"on/off, a number, a choice, a text, [1, 2, 3] for several numbers, #RRGGBB"},"why":{"type":"string","description":"one plain sentence for the player: what this changes"}},"required":["id","value"]})J" },
				{ "mcm_list", "The mods that have an MCM menu, with their pages.",
					R"J({"type":"object","properties":{"search":{"type":"string","description":"only mods whose name contains this"}}})J" },
				{ "mcm_page", "The options on one MCM page: index, type, text, value. details=true also gives slider ranges and menu choices (slower).",
					R"J({"type":"object","properties":{"mod":{"type":"string"},"page":{"type":"string","description":"the page name (\"\" for a menu without pages)"},"details":{"type":"boolean"}},"required":["mod","page"]})J" },
				{ "mcm_set", "Change one MCM option by its index on the page (from mcm_page).",
					R"J({"type":"object","properties":{"mod":{"type":"string"},"page":{"type":"string"},"option":{"type":"integer"},"value":{"type":"string","description":"toggle: on/off; slider: a number; menu: one of its choices; color: #RRGGBB; keymap: a DirectInput key code; text option: anything (it is clicked)"},"why":{"type":"string"}},"required":["mod","page","option","value"]})J" },
				{ "mods_search", "Search the installed mods: Mod Organizer 2's enabled mods (names and Nexus descriptions), loaded plugins, files under Data\\SKSE\\Plugins. Matches any of the words.",
					R"J({"type":"object","properties":{"words":{"type":"array","items":{"type":"string"},"description":"several words and synonyms, e.g. helmet, headgear, hide helmet, toggle"}},"required":["words"]})J" },
				{ "mod_info", "The whole Nexus description of one enabled Mod Organizer 2 mod (as mods_search names it).",
					R"J({"type":"object","properties":{"name":{"type":"string"}},"required":["name"]})J" },
				{ "mod_check", "Why an installed mod may not work or show its menu: plugins loaded and masters present, SKSE DLLs loaded (with SKSE's log), MCM listed by SkyUI.",
					R"J({"type":"object","properties":{"name":{"type":"string","description":"the Mod Organizer 2 mod name, as mods_search shows it"}},"required":["name"]})J" },
				{ "mcm_missing", "Every MCM script the game loaded that SkyUI does not list (its menu does not show): mod name, plugin, quest, running or not.",
					R"J({"type":"object","properties":{}})J" },
				{ "mcm_fix", "Make one unlisted MCM register with SkyUI: starts its quest if stopped, else has it register again. Can take up to 40 seconds.",
					R"J({"type":"object","properties":{"quest_id":{"type":"string","description":"the quest id from mcm_missing or mod_check, 8 hex digits"},"why":{"type":"string"}},"required":["quest_id"]})J" },
				{ "second_opinion", "Ask the second AI engine (if the player set one up) to search for the same thing with the same read-only tools. Use it before saying something does not exist.",
					R"J({"type":"object","properties":{"request":{"type":"string","description":"what the player wants, in their words"},"searched":{"type":"string","description":"what you already searched for and found"}},"required":["request"]})J" },
				{ "stats", "The player's stats: base, current, permanent and temporary bonuses, damage, and the standard (start) value.",
					R"J({"type":"object","properties":{}})J" },
				{ "stats_set_base", "Set one stat's base value.",
					R"J({"type":"object","properties":{"stat":{"type":"string","description":"a name from stats, e.g. Health, OneHanded"},"value":{"type":"number"},"why":{"type":"string"}},"required":["stat","value"]})J" },
				{ "stats_clear_bonuses", "Remove lost points (damage) and permanent bonuses or penalties from stats, e.g. a stuck carry weight or speed change.",
					R"J({"type":"object","properties":{"stats":{"type":"array","items":{"type":"string"},"description":"stat names, or \"skills\", \"attributes\", \"all\""},"why":{"type":"string"}},"required":["stats"]})J" },
				{ "stats_reset", "Put stats back to their standard (start) value and clear their bonuses and damage.",
					R"J({"type":"object","properties":{"stats":{"type":"array","items":{"type":"string"},"description":"stat names, or \"skills\", \"attributes\", \"all\""},"why":{"type":"string"}},"required":["stats"]})J" },
				{ "console_commands", "The game's console commands (live from the game, incl. ones SKSE plugins add): name, short name, parameters, help text. Matches any of the words; no words = all of them (long).",
					R"J({"type":"object","properties":{"words":{"type":"array","items":{"type":"string"},"description":"words to look for in the name or help, e.g. additem, item, inventory"}}})J" },
				{ "console_run", "Run one console line, exactly as if the player typed it in the console, and get what the console printed.",
					R"J({"type":"object","properties":{"command":{"type":"string","description":"one console line, e.g. player.additem f 100"},"target":{"type":"string","description":"the reference for commands without a prefix: selected (the one picked in the console, the default), player, or none"},"why":{"type":"string","description":"one plain sentence for the player: what this does"}},"required":["command"]})J" },
			};
		}

		bool Contains(const std::string& a_hay, const std::string& a_needle)
		{
			return a_needle.empty() || Util::Lower(a_hay).find(Util::Lower(a_needle)) != std::string::npos;
		}

		std::string Cut(std::string a_s)
		{
			if (a_s.size() > 30000) {
				a_s.resize(30000);
				a_s += "\n... (cut: search for something narrower)";
			}
			return a_s;
		}

		// what the second AI may use: every tool that only reads
		std::vector<ai::Tool> ReadOnlyTools()
		{
			static const std::set<std::string> changes{ "f1_set", "mcm_set", "mcm_fix", "stats_set_base", "stats_clear_bonuses", "stats_reset", "second_opinion", "console_run" };
			std::vector<ai::Tool>                out;
			for (auto& t : Tools()) {
				if (!changes.contains(t.name)) {
					out.push_back(t);
				}
			}
			return out;
		}

		std::string SecondPrompt()
		{
			return SystemPrompt() +
			       "\nYOU ARE THE SECOND OPINION. Another AI already searched and found nothing that does what the player wants. Search "
			       "again, thoroughly and differently: more synonyms, the installed mods and their descriptions, every MCM and F1 page "
			       "that could fit. You cannot change anything. Answer with exactly where the setting or mod is (mod name, MCM page and "
			       "option index, or F1 option id) and how to use it, or say plainly that it does not exist and what you searched.\n";
		}

		std::string Exec(const ai::ToolCall& a_call, std::string& a_shown, bool& a_error);

		std::string SecondOpinion(const std::string& a_request, const std::string& a_searched, std::string& a_shown, bool& a_error)
		{
			ai::Settings s;
			std::string  why;
			if (!AiSource::SecondEnabled()) {
				return "no second AI is set up (the player can add one under \"Where the AI comes from\")";
			}
			if (!AiSource::Build(1, s, why)) {
				return "the second AI is not ready: " + why;
			}
			auto& c2 = Chat2();
			static bool ready = false;
			if (!ready) {
				ready = true;
				c2.setTools(ReadOnlyTools());
				c2.setExecutor(&Exec);
			}
			if (c2.busy()) {
				a_error = true;
				return "the second AI is still busy";
			}
			a_shown = "asked the second AI (" + s.model + ")";
			c2.clear();
			s.askBeforeChanges = true;
			c2.settings() = s;
			c2.send("The player asked: " + a_request + "\nThe first AI searched: " + (a_searched.empty() ? std::string("(not said)") : a_searched),
				[] { return SecondPrompt(); });
			const auto start = std::chrono::steady_clock::now();
			while (c2.busy()) {
				std::this_thread::sleep_for(200ms);
				c2.pollUi();
				if (Chat().stopping() || std::chrono::steady_clock::now() - start > 10min) {
					c2.stop();
				}
			}
			c2.pollUi();
			std::string answer, used;
			c2.read([&](const std::vector<ai::Message>& a_msgs) {
				for (const auto& m : a_msgs) {
					if (m.role == ai::Message::Role::kTool) {
						used += "  [" + (m.shown.empty() ? m.toolName : m.shown) + "]\n";
					} else if (m.role == ai::Message::Role::kAssistant && !m.text.empty()) {
						answer = m.text;  // its last word
					} else if (m.role == ai::Message::Role::kNote && m.error) {
						answer += "\n(" + m.text + ")";
					}
				}
			});
			spdlog::info("Second AI ({}): {}", s.model, answer.substr(0, 400));
			return "The second AI (" + s.model + ") used:\n" + used + "and answered:\n" + (answer.empty() ? std::string("(nothing)") : answer);
		}

		std::string Exec(const ai::ToolCall& a_call, std::string& a_shown, bool& a_error)
		{
			auto fail = [&](std::string m) {
				a_error = true;
				return m;
			};
			Args args;
			try {
				args.v = ess::json::Parse(a_call.args.empty() ? std::string("{}") : a_call.args);
			} catch (const std::exception& e) {
				return fail(std::string("the arguments are not valid JSON: ") + e.what());
			}
			const auto& name = a_call.name;
			auto        why = [&](const std::string& a_default) { return args.str("why").empty() ? a_default : args.str("why"); };

			// ---------------- F1
			if (name == "f1_list") {
				const auto page = args.str("page"), search = args.str("search");
				a_shown = "read the F1 menu" + (search.empty() ? std::string() : " for \"" + search + "\"");
				std::vector<F1::Option> opts;
				std::string             err;
				if (!F1::Scan(opts, err)) {
					return fail(err);
				}
				if (page.empty() && search.empty()) {
					std::map<std::string, int> counts;
					for (const auto& p : F1::Pages()) {
						counts[p];
					}
					for (const auto& o : opts) {
						++counts[o.page];
					}
					std::string out = "F1 pages (options on each):\n";
					for (const auto& [p, n] : counts) {
						out += "- " + p + " (" + std::to_string(n) + ")\n";
					}
					return Cut(out);
				}
				std::vector<std::string> words;
				{
					std::string cur;
					for (char c : search + ",") {
						if (c == ',' || c == '|') {
							if (!Util::Trim(cur).empty()) {
								words.push_back(Util::Trim(cur));
							}
							cur.clear();
						} else {
							cur += c;
						}
					}
				}
				const auto any = [&](const F1::Option& o) {
					return words.empty() || std::any_of(words.begin(), words.end(), [&](const std::string& w) {
						return Contains(o.label, w) || Contains(o.where, w) || Contains(o.page, w);
					});
				};
				std::string out;
				int         shown = 0;
				for (const auto& o : opts) {
					if (!Contains(o.page, page) || !any(o)) {
						continue;
					}
					out += "[" + std::to_string(o.id) + "] " + o.page + (o.where.empty() ? "" : " > " + o.where) + " | " + o.kind + " \"" + o.label + "\"";
					if (!o.value.empty()) {
						out += " = " + o.value;
					}
					if (!o.range.empty()) {
						out += " (" + o.range + ")";
					}
					if (!o.items.empty()) {
						out += " choices: ";
						for (std::size_t i = 0; i < o.items.size() && i < 40; ++i) {
							out += (i ? " | " : "") + o.items[i];
						}
						if (o.items.size() > 40) {
							out += " | ...";
						}
					}
					if (!o.settable) {
						out += " (cannot be changed from here)";
					}
					out += "\n";
					++shown;
				}
				return Cut(shown ? out : std::string("nothing matches"));
			}
			if (name == "f1_set") {
				const int  id = static_cast<int>(args.num("id", 0));
				const auto value = args.str("value");
				const auto opt = F1::Find(id);
				if (!opt) {
					return fail("no option " + std::to_string(id) + " in the last f1_list: list again");
				}
				const std::string what = opt->page + " > " + (opt->where.empty() ? "" : opt->where + " > ") + opt->label +
				                         (opt->kind == "button" ? ": press" : ": " + (opt->value.empty() ? std::string("?") : opt->value) + " -> " + value);
				a_shown = "F1: " + what;
				if (!Chat().approve(why(what), what)) {
					return fail("the player did not allow this change");
				}
				std::string result;
				if (!F1::Set(id, value, result)) {
					return fail(result);
				}
				return result;
			}

			// ---------------- MCM
			if (name == "mcm_list") {
				a_shown = "listed the MCM menus";
				std::vector<Mcm::ModInfo> mods;
				std::string               err;
				if (!Mcm::Mods(mods, err)) {
					return fail(err);
				}
				std::string out;
				for (const auto& m : mods) {
					if (!Contains(m.name, args.str("search"))) {
						continue;
					}
					out += "- " + m.name;
					if (!m.pages.empty()) {
						out += ": ";
						for (std::size_t i = 0; i < m.pages.size(); ++i) {
							out += (i ? " | " : "") + m.pages[i];
						}
					} else {
						out += " (one page, use page \"\")";
					}
					out += "\n";
				}
				return Cut(out.empty() ? std::string("nothing matches") : out);
			}
			if (name == "mcm_search") {
				const auto words = args.list("words");
				std::string joined;
				for (const auto& w : words) {
					joined += (joined.empty() ? "" : ", ") + w;
				}
				a_shown = "searched every MCM for: " + joined;
				std::vector<Mcm::Hit> hits;
				bool                  complete = true;
				std::string           err;
				if (!Mcm::Search(words, hits, complete, err)) {
					return fail(err);
				}
				std::string out;
				for (const auto& h : hits) {
					if (h.nameOnly) {
						out += "MOD/PAGE NAME: " + h.mod + (h.page.empty() ? "" : " / " + h.page) + "\n";
						continue;
					}
					out += h.mod + (h.page.empty() ? "" : " / " + h.page) + " [" + std::to_string(h.option.index) + "] " + h.option.type + " \"" +
					       h.option.text + "\"" + (h.option.value.empty() ? "" : " = " + h.option.value) + (h.option.disabled ? " (greyed out)" : "") + "\n";
				}
				if (!complete) {
					out += "(time ran out before every MCM page was read: search again to read the rest)\n";
				}
				return Cut(out.empty() ? std::string("nothing matches in any MCM") : out);
			}
			if (name == "mcm_page") {
				const auto mod = args.str("mod"), page = args.str("page");
				a_shown = "read MCM " + mod + (page.empty() ? "" : " / " + page);
				std::vector<Mcm::OptionInfo> opts;
				std::string                  err;
				if (!Mcm::ReadPage(mod, page, args.flag("details"), opts, err)) {
					return fail(err);
				}
				std::string out;
				for (const auto& o : opts) {
					if (o.type == "header") {
						out += "-- " + o.text + " --\n";
						continue;
					}
					out += "[" + std::to_string(o.index) + "] " + o.type + " \"" + o.text + "\"";
					if (!o.value.empty()) {
						out += " = " + o.value;
					}
					if (!o.range.empty()) {
						out += " (" + o.range + ")";
					}
					if (!o.choices.empty()) {
						out += " choices: ";
						for (std::size_t i = 0; i < o.choices.size(); ++i) {
							out += (i ? " | " : "") + o.choices[i];
						}
					}
					if (o.disabled) {
						out += " (greyed out)";
					}
					out += "\n";
				}
				return Cut(out.empty() ? std::string("this page has no options") : out);
			}
			if (name == "mcm_set") {
				const auto mod = args.str("mod"), page = args.str("page"), value = args.str("value");
				const int  option = static_cast<int>(args.num("option", -1));
				const auto what = "MCM " + mod + (page.empty() ? "" : " / " + page) + ", option " + std::to_string(option) + " -> " + value;
				a_shown = what;
				if (!Chat().approve(why(what), what)) {
					return fail("the player did not allow this change");
				}
				std::string result;
				if (!Mcm::Set(mod, page, option, value, result)) {
					return fail(result);
				}
				return result;
			}

			// ---------------- installed mods
			if (name == "mods_search") {
				const auto  words = args.list("words");
				std::string joined;
				for (const auto& w : words) {
					joined += (joined.empty() ? "" : ", ") + w;
				}
				a_shown = "searched the installed mods for: " + joined;
				std::vector<Mods::Hit> hits;
				std::string            err;
				if (!Mods::Search(words, hits, err)) {
					return fail(err);
				}
				std::string out = "(" + Mods::Source() + ")\n";
				for (const auto& h : hits) {
					out += h.kind + ": " + h.name + (h.snippet.empty() ? "" : "\n    " + h.snippet) + "\n";
				}
				return Cut(hits.empty() ? out + "nothing matches" : out);
			}
			if (name == "mod_info") {
				a_shown = "read the description of " + args.str("name");
				return Mods::Describe(args.str("name"));
			}

			if (name == "second_opinion") {
				return SecondOpinion(args.str("request"), args.str("searched"), a_shown, a_error);
			}
			if (name == "mod_check") {
				a_shown = "checked the mod " + args.str("name");
				return Mods::Check(args.str("name"));
			}
			if (name == "mcm_missing") {
				a_shown = "looked for MCM menus SkyUI does not list";
				std::vector<Mcm::Orphan> list;
				std::string              err;
				if (!Mcm::Unregistered(list, err)) {
					return fail(err);
				}
				std::string out;
				for (const auto& o : list) {
					char id[16];
					std::snprintf(id, sizeof(id), "%08X", o.formID);
					out += "- \"" + o.modName + "\" in " + o.plugin + ": quest " + o.quest + " id " + id + ", " + (o.running ? "running" : "NOT running") +
					       (o.configID < 0 ? ", never registered" : "") + "\n";
				}
				return Cut(out.empty() ? std::string("every MCM the game loaded is listed by SkyUI") : out);
			}
			if (name == "mcm_fix") {
				const auto    idText = args.str("quest_id");
				std::uint32_t id = static_cast<std::uint32_t>(std::strtoul(idText.c_str(), nullptr, 16));
				const auto    what = "make the MCM of quest " + idText + " show up";
				a_shown = what;
				if (!id) {
					return fail("needs the quest id (8 hex digits)");
				}
				if (!Chat().approve(why(what), what)) {
					return fail("the player did not allow this change");
				}
				std::string result;
				if (!Mcm::Revive(id, result)) {
					return fail(result);
				}
				return result;
			}

			// ---------------- stats
			if (name == "stats") {
				a_shown = "read the player's stats";
				std::vector<Stats::Stat> list;
				std::string              err;
				if (!Stats::List(list, err)) {
					return fail(err);
				}
				std::string out = "name: base / current (permanent bonus, temporary bonus, damage) standard\n";
				for (const auto& s : list) {
					out += s.name + ": " + Util::Num(s.base) + " / " + Util::Num(s.current) + " (" + Util::Num(s.permanent) + ", " +
					       Util::Num(s.temporary) + ", " + Util::Num(s.damage) + ") standard " + Util::Num(s.standard) + "\n";
				}
				return out;
			}
			if (name == "stats_set_base") {
				const auto  stat = args.str("stat");
				const float value = static_cast<float>(args.num("value", 0));
				const auto  what = "set " + stat + " base to " + Util::Num(value);
				a_shown = what;
				if (!Chat().approve(why(what), what)) {
					return fail("the player did not allow this change");
				}
				bool ok = false;
				auto r = Stats::SetBase(stat, value, ok);
				a_error = !ok;
				return r;
			}
			if (name == "stats_clear_bonuses" || name == "stats_reset") {
				const auto  stats = args.list("stats");
				std::string names;
				for (const auto& s : stats) {
					names += (names.empty() ? "" : ", ") + s;
				}
				if (stats.empty()) {
					return fail("name the stats");
				}
				const bool reset = name == "stats_reset";
				const auto what = std::string(reset ? "reset to standard: " : "clear bonuses and damage: ") + names;
				a_shown = what;
				if (!Chat().approve(why(what), what)) {
					return fail("the player did not allow this change");
				}
				bool ok = false;
				auto r = reset ? Stats::ResetToStandard(stats, ok) : Stats::ClearModifiers(stats, ok);
				a_error = !ok;
				return r;
			}

			// ---------------- console
			if (name == "console_commands") {
				const auto words = args.list("words");
				std::string list;
				for (const auto& w : words) {
					list += (list.empty() ? "" : ", ") + w;
				}
				a_shown = list.empty() ? "read the console command list" : "looked up console commands: " + list;
				return Cut(Console::Search(words));
			}
			if (name == "console_run") {
				const auto command = Util::Trim(args.str("command"));
				auto       target = Util::Lower(args.str("target"));
				if (target == "none") {
					target = "-";
				}
				const auto what = "console: " + command;
				a_shown = what;
				if (!Chat().approve(why(what), what)) {
					return fail("the player did not allow this change");
				}
				bool ok = false;
				auto r = Console::Run(command, target, ok);
				a_error = !ok;
				return r;
			}

			return fail("no tool " + name + " here");
		}

		void Setup()
		{
			static bool done = false;
			if (done) {
				return;
			}
			done = true;
			if (const auto d = SKSE::log::log_directory()) {
				ai::SetLogFile(*d / "MorasBlackBook AI.log");
			}
			Chat().setTools(Tools());
			Chat().setExecutor(&Exec);
		}

		void Help(const char* a_text)
		{
			if (im::IsItemHovered(im::ImGuiHoveredFlags_AllowWhenDisabled)) {
				im::BeginTooltip();
				im::PushTextWrapPos(im::GetFontSize() * 30.0f);
				im::TextUnformatted(a_text);
				im::PopTextWrapPos();
				im::EndTooltip();
			}
		}

		void Copy(char* a_dst, std::size_t a_size, const std::string& a_src)
		{
			const auto n = std::min(a_size - 1, a_src.size());
			std::memcpy(a_dst, a_src.data(), n);
			a_dst[n] = '\0';
		}

		// ---------------------------------------------------------------- AI source
		void DrawOwn(int a_slot)
		{
			auto& e = g_editors[a_slot];
			im::PushID(a_slot);
			if (!e.loaded) {
				e.edit = AiSource::Own(a_slot);
				Copy(e.url, sizeof(e.url), e.edit.baseUrl);
				Copy(e.key, sizeof(e.key), e.edit.apiKey);
				Copy(e.model, sizeof(e.model), e.edit.model);
				e.loaded = true;
			}
			const auto&              presets = ai::Presets();
			std::vector<const char*> names;
			for (const auto& p : presets) {
				names.push_back(p.name);
			}
			int preset = e.edit.preset;
			im::SetNextItemWidth(im::GetFontSize() * 16.0f);
			if (im::Combo("Engine", &preset, names.data(), static_cast<int>(names.size()))) {
				e.edit.preset = preset;
				const auto& p = presets[static_cast<std::size_t>(preset)];
				Copy(e.url, sizeof(e.url), p.baseUrl);
				Copy(e.model, sizeof(e.model), p.model);
				std::scoped_lock l(e.modelsLock);
				e.models.clear();
				e.modelsNote.clear();
			}
			im::TextDisabled("%s", presets[static_cast<std::size_t>(e.edit.preset)].note);
			im::SetNextItemWidth(im::GetFontSize() * 24.0f);
			im::InputText("Address", e.url, sizeof(e.url));
			Help("The engine's web address. Filled in for you; only change it for \"Other\".");
			im::SetNextItemWidth(im::GetFontSize() * 24.0f);
			im::InputText("API key", e.key, sizeof(e.key), im::ImGuiInputTextFlags_Password);
			Help("Kept encrypted for your Windows user. Engines on your own PC (Ollama, LM Studio) need none.");
			im::SetNextItemWidth(im::GetFontSize() * 16.0f);
			im::InputText("Model", e.model, sizeof(e.model));
			im::SameLine();
			im::BeginDisabled(e.listing);
			if (im::Button(e.listing ? "Listing..." : "List models")) {
				e.listing = true;
				ai::Settings st = e.edit;
				st.baseUrl = e.url;
				st.apiKey = e.key;
				ai::FixApi(st);
				Editor* ep = &e;
				std::thread([st, ep] {
					std::string      err;
					auto             list = ai::Chat::ListModels(st, err);
					std::scoped_lock l(ep->modelsLock);
					ep->models = std::move(list);
					ep->modelsNote = err.empty() ? std::to_string(ep->models.size()) + " models" : err;
					ep->listing = false;
				}).detach();
			}
			im::EndDisabled();
			{
				std::scoped_lock l(e.modelsLock);
				if (!e.modelsNote.empty()) {
					im::TextDisabled("%s", e.modelsNote.c_str());
				}
				if (!e.models.empty()) {
					std::vector<const char*> m;
					int                      cur = -1;
					for (std::size_t i = 0; i < e.models.size(); ++i) {
						m.push_back(e.models[i].c_str());
						if (e.models[i] == e.model) {
							cur = static_cast<int>(i);
						}
					}
					im::SetNextItemWidth(im::GetFontSize() * 24.0f);
					if (im::Combo("Pick a model", &cur, m.data(), static_cast<int>(m.size()), 15) && cur >= 0) {
						Copy(e.model, sizeof(e.model), e.models[static_cast<std::size_t>(cur)]);
					}
				}
			}
			if (im::Button("Save")) {
				e.edit.baseUrl = e.url;
				e.edit.apiKey = e.key;
				e.edit.model = e.model;
				AiSource::SetOwn(a_slot, e.edit);
				e.edit = AiSource::Own(a_slot);
			}
			im::PopID();
		}

		void DrawChim(int a_slot)
		{
			im::PushID(a_slot);
			im::BeginDisabled(g_findingChim);
			if (im::Button(g_findingChim ? "Looking for CHIM..." : "Find CHIM")) {
				g_findingChim = true;
				std::thread([] {
					std::vector<AiSource::ChimConnector> list;
					std::string                          why;
					const bool                           ok = AiSource::FindChim(list, why);
					AiSource::SetChimCache(std::move(list));
					{
						std::scoped_lock l(g_chimLock);
						g_chimNote = ok ? std::string() : why;
					}
					g_findingChim = false;
				}).detach();
			}
			im::EndDisabled();
			Help("Reads the AI connectors set up in CHIM (from its DwemerDistro system in WSL). Takes a few seconds.");
			{
				std::scoped_lock l(g_chimLock);
				if (!g_chimNote.empty()) {
					im::TextColored(kRed, "%s", g_chimNote.c_str());
				}
			}
			const auto list = AiSource::ChimCache();
			if (!list.empty()) {
				std::vector<std::string> labels;
				std::vector<const char*> ptrs;
				int                      cur = -1;
				const auto               choice = AiSource::ChimChoice(a_slot);
				for (std::size_t i = 0; i < list.size(); ++i) {
					labels.push_back(list[i].label + "  (" + list[i].model + ")");
					if (list[i].label == choice) {
						cur = static_cast<int>(i);
					}
				}
				for (const auto& x : labels) {
					ptrs.push_back(x.c_str());
				}
				im::SetNextItemWidth(im::GetFontSize() * 24.0f);
				if (im::Combo("CHIM connector", &cur, ptrs.data(), static_cast<int>(ptrs.size())) && cur >= 0) {
					AiSource::SetChimChoice(a_slot, list[static_cast<std::size_t>(cur)].label);
				}
				Help("Pick one that handles tools well (most big models do). CHIM itself is not changed.");
			}
			im::PopID();
		}

		void DrawSlot(int a_slot)
		{
			const char* kinds[] = { "ReSaver Plus's AI", "CHIM's AI", "My own settings" };
			int         kind = static_cast<int>(AiSource::GetKind(a_slot));
			im::PushID(a_slot + 100);
			im::SetNextItemWidth(im::GetFontSize() * 16.0f);
			if (im::Combo("Use", &kind, kinds, 3)) {
				AiSource::SetKind(a_slot, static_cast<AiSource::Kind>(kind));
			}
			switch (AiSource::GetKind(a_slot)) {
			case AiSource::Kind::kResaver:
				im::TextWrapped("%s", "Uses the AI you set up in ReSaver Plus (Tools > Ask the AI > Settings). ReSaver Plus hands it to "
										"ReSaverHelper when it connects to the game; after that ReSaver Plus can stay closed.");
				break;
			case AiSource::Kind::kChim:
				DrawChim(a_slot);
				break;
			case AiSource::Kind::kOwn:
				DrawOwn(a_slot);
				break;
			}
			im::PopID();
		}

		void DrawSource(bool a_ready)
		{
			if (!im::CollapsingHeader("Where the AI comes from", a_ready ? 0 : im::ImGuiTreeNodeFlags_DefaultOpen)) {
				return;
			}
			im::SeparatorText("Main AI");
			DrawSlot(0);
			im::SeparatorText("Second AI (optional)");
			bool second = AiSource::SecondEnabled();
			if (im::Checkbox("Ask a second AI before saying something is not there", &second)) {
				AiSource::SetSecondEnabled(second);
			}
			Help("When the main AI finds nothing, it asks this one to search again (it can only look, never change anything). "
				 "A different engine sometimes finds what the first one missed. It costs a second request only then.");
			if (second) {
				DrawSlot(1);
				ai::Settings s2;
				std::string  why2;
				if (AiSource::Build(1, s2, why2)) {
					im::TextDisabled("%s", ("Second AI: " + AiSource::Describe(1)).c_str());
				} else {
					im::TextColored(kYellow, "%s", ("Second AI: " + why2).c_str());
				}
			}
			im::Spacing();
		}

		void DrawLook()
		{
			if (!im::CollapsingHeader("How it looks")) {
				return;
			}
			bool changed = false;
			changed |= im::ColorEdit3("Background", g_look.bg);
			changed |= im::ColorEdit3("Mora's text", g_look.text);
			Help("Also sets the shades of the boxes, buttons and borders.");
			changed |= im::ColorEdit3("Your text", g_look.you);
			changed |= im::ColorEdit3("\"Mora\" label", g_look.mora);
			im::SetNextItemWidth(im::GetFontSize() * 12.0f);
			changed |= im::SliderFloat("Text size", &g_look.scale, 0.6f, 2.5f, "%.2f");
			// the font: one the menu has loaded, or a Windows font copied for the next start
			const auto&              fonts = LoadedFonts();
			std::vector<std::string> labels{ "The menu's own font" };
			int                      cur = 0;
			for (std::size_t i = 0; i < fonts.size(); ++i) {
				labels.push_back(fonts[i]);
				if (Util::Lower(fonts[i]) == Util::Lower(g_look.font)) {
					cur = static_cast<int>(i) + 1;
				}
			}
			std::vector<const char*> ptrs;
			for (const auto& l : labels) {
				ptrs.push_back(l.c_str());
			}
			im::SetNextItemWidth(im::GetFontSize() * 16.0f);
			if (im::Combo("Font", &cur, ptrs.data(), static_cast<int>(ptrs.size()))) {
				g_look.font = cur == 0 ? std::string() : fonts[static_cast<std::size_t>(cur - 1)];
				changed = true;
			}
			Help("The fonts the menu loaded when the game started. To add one of your Windows fonts, use \"Add a Windows font\" below.");
			if (!g_look.font.empty() && std::find(g_copiedFonts.begin(), g_copiedFonts.end(), g_look.font) != g_copiedFonts.end()) {
				im::TextColored(kYellow, "%s", ("\"" + g_look.font + "\" is used after you restart Skyrim.").c_str());
			}

			if (im::TreeNode("Add a Windows font")) {
				im::TextWrapped("%s",
					"How it works:\n"
					"1. Type part of a font's name below and click the font in the list.\n"
					"2. Press \"Copy this font\". Mora copies the font file into its own MO2 folder (SKSE\\Plugins\\Fonts). Windows and the "
					"font itself are not changed.\n"
					"3. Restart Skyrim. The F1 menu loads fonts only when the game starts; after that Mora's page uses the new font.\n"
					"To undo: pick \"The menu's own font\" above. The copied file can stay, or delete it from Mora's MO2 folder.\n"
					"Keep it to a few fonts: every font file in that folder is loaded at game start and makes the menu's font image bigger.");
				static char filter[64] = {};
				static int  picked = -1;
				im::SetNextItemWidth(im::GetFontSize() * 16.0f);
				im::InputTextWithHint("##fontfilter", "Search Windows fonts", filter, sizeof(filter));
				const auto& win = WindowsFonts();
				const auto  want = Util::Lower(filter);
				std::vector<int> shown;
				for (int i = 0; i < static_cast<int>(win.size()) && shown.size() < 300; ++i) {
					if (want.empty() || Util::Lower(win[static_cast<std::size_t>(i)].name).find(want) != std::string::npos) {
						shown.push_back(i);
					}
				}
				im::BeginChild("##winfonts", im::ImVec2(im::GetFontSize() * 20.0f, im::GetFontSize() * 8.0f), im::ImGuiChildFlags_Border, 0);
				for (int i : shown) {
					const auto& f = win[static_cast<std::size_t>(i)];
					if (im::Selectable((f.name + "##" + std::to_string(i)).c_str(), picked == i)) {
						picked = i;
						RequestPreview(f.path);
					}
				}
				if (shown.empty()) {
					im::TextDisabled("%s", "no font matches");
				}
				im::EndChild();
				// what the picked font looks like
				{
					std::string ready, error;
					{
						std::scoped_lock l(g_previewLock);
						ready = g_previewReady;
						error = g_previewError;
					}
					if (!ready.empty()) {
						if (auto tex = SKSEMenuFramework::LoadTexture(ready)) {
							const float w = im::GetFontSize() * 24.0f;
							im::Image(tex, im::ImVec2(w, w * 96.0f / 760.0f));
						}
					} else if (!error.empty()) {
						im::TextColored(kRed, "%s", ("No preview: " + error).c_str());
					} else if (g_previewBusy) {
						im::TextDisabled("%s", "Drawing a preview...");
					} else {
						im::TextDisabled("%s", "Click a font to see what it looks like.");
					}
				}
				const bool can = picked >= 0 && picked < static_cast<int>(win.size());
				im::BeginDisabled(!can);
				if (im::Button("Copy this font")) {
					const auto& f = win[static_cast<std::size_t>(picked)];
					if (CopyFont(f, g_fontNote)) {
						const auto file = f.path.filename().string();
						g_copiedFonts.push_back(file);
						g_look.font = file;
						changed = true;
					}
				}
				im::EndDisabled();
				if (!g_fontNote.empty()) {
					im::TextWrapped("%s", g_fontNote.c_str());
				}
				im::TreePop();
			}
			if (im::Button("Back to the standard look")) {
				g_look = Look{};
				changed = true;
			}
			if (changed) {
				SaveLook();
			}
			im::Spacing();
		}

		// Mora's reply: plain lines as text; lines inside ``` blocks (console commands) each in a box with a Copy button
		void DrawReply(const std::string& a_text)
		{
			bool        code = false;
			int         row = 0;
			std::string para;
			auto        flush = [&] {
                if (!para.empty()) {
                    im::TextWrapped("%s", para.c_str());
                    para.clear();
                }
			};
			std::size_t pos = 0;
			while (pos <= a_text.size()) {
				auto end = a_text.find('\n', pos);
				if (end == std::string::npos) {
					end = a_text.size();
				}
				auto line = a_text.substr(pos, end - pos);
				pos = end + 1;
				if (!line.empty() && line.back() == '\r') {
					line.pop_back();
				}
				if (Util::Trim(line).rfind("```", 0) == 0) {
					flush();
					code = !code;
					continue;
				}
				if (!code) {
					// the page shows plain text: drop markdown bold/heading marks the AI may still write
					for (std::size_t at; (at = line.find("**")) != std::string::npos;) {
						line.erase(at, 2);
					}
					while (!line.empty() && line[0] == '#') {
						line.erase(0, 1);
						if (!line.empty() && line[0] == ' ') {
							line.erase(0, 1);
							break;
						}
					}
					para += (para.empty() ? "" : "\n") + line;
					continue;
				}
				const auto cmd = Util::Trim(line);
				if (cmd.empty()) {
					continue;
				}
				im::PushID(row++);
				if (im::SmallButton("Copy")) {
					im::SetClipboardText(cmd.c_str());
				}
				im::SameLine();
				im::PushStyleColor(im::ImGuiCol_Text, V4(g_look.you));
				im::PushStyleColor(im::ImGuiCol_FrameBg, Mix(0.16f));
				std::string buf = cmd;
				im::SetNextItemWidth(-1);
				// read-only box: the text can also be selected with the mouse and copied with Ctrl+C
				im::InputText("##cmd", buf.data(), buf.size() + 1, im::ImGuiInputTextFlags_ReadOnly);
				im::PopStyleColor(2);
				im::PopID();
			}
			flush();
		}

		void __stdcall Render()
		{
			Setup();
			if (!g_lookLoaded) {
				LoadLook();
			}
			auto& chat = Chat();
			chat.pollUi();

			ai::Settings settings;
			std::string  why;
			const bool   ready = AiSource::Build(0, settings, why);

			// the whole page on its own background, so the game behind does not make the text hard to read
			// all solid: shades between the background and the text colour, so a colour picked by the player still matches
			const std::pair<int, im::ImVec4> colours[] = {
				{ im::ImGuiCol_ChildBg, V4(g_look.bg) },
				{ im::ImGuiCol_PopupBg, Mix(0.08f) },
				{ im::ImGuiCol_Text, V4(g_look.text) },
				{ im::ImGuiCol_TextDisabled, Mix(0.55f) },
				{ im::ImGuiCol_FrameBg, Mix(0.12f) },
				{ im::ImGuiCol_FrameBgHovered, Mix(0.16f) },
				{ im::ImGuiCol_FrameBgActive, Mix(0.20f) },
				{ im::ImGuiCol_Border, Mix(0.45f) },
				{ im::ImGuiCol_Button, Mix(0.18f) },
				{ im::ImGuiCol_ButtonHovered, Mix(0.30f) },
				{ im::ImGuiCol_ButtonActive, Mix(0.42f) },
				{ im::ImGuiCol_Header, Mix(0.14f) },
				{ im::ImGuiCol_HeaderHovered, Mix(0.24f) },
				{ im::ImGuiCol_HeaderActive, Mix(0.34f) },
				{ im::ImGuiCol_CheckMark, V4(g_look.text) },
				{ im::ImGuiCol_SliderGrab, Mix(0.6f) },
				{ im::ImGuiCol_Separator, Mix(0.35f) },
				{ im::ImGuiCol_ScrollbarBg, Mix(0.06f) },
				{ im::ImGuiCol_ScrollbarGrab, Mix(0.32f) },
			};
			for (const auto& [idx, c] : colours) {
				im::PushStyleColor(idx, c);
			}
			im::PushStyleVar(im::ImGuiStyleVar_ChildRounding, 6.0f);
			im::PushStyleVar(im::ImGuiStyleVar_ChildBorderSize, 1.0f);
			im::PushStyleVar(im::ImGuiStyleVar_FrameRounding, 5.0f);
			im::PushStyleVar(im::ImGuiStyleVar_FrameBorderSize, 1.0f);
			im::PushStyleVar(im::ImGuiStyleVar_FramePadding, im::ImVec2(10.0f, 6.0f));
			im::PushStyleVar(im::ImGuiStyleVar_WindowPadding, im::ImVec2(12.0f, 10.0f));
			constexpr int kStyleVars = 6;
			im::BeginChild("##mbbpage", im::ImVec2(0, 0), im::ImGuiChildFlags_AlwaysUseWindowPadding, 0);
			im::SetWindowFontScale(g_look.scale);
			// a font of our own, only when the menu really switched to it (so the pop below matches)
			bool fontPushed = false;
			if (!g_look.font.empty()) {
				auto* before = im::GetFont();
				SKSEMenuFramework::PushFont(g_look.font);
				fontPushed = im::GetFont() != before;
			}

			im::TextDisabled("%s", ready ? AiSource::Describe(0).c_str() : "");
			DrawSource(ready);
			DrawLook();
			if (!ready) {
				im::TextColored(kYellow, "%s", why.c_str());
			}
			if (!F1::Ready()) {
				im::TextColored(kRed, "%s", ("F1 options cannot be read: " + F1::Status()).c_str());
			}

			bool ask = AiSource::AskBeforeChanges();
			if (im::Checkbox("Ask me before every change", &ask)) {
				AiSource::SetAskBeforeChanges(ask);
			}
			Help("On: every change waits for your OK below the chat. Reading never asks.");
			im::Separator();

			// the conversation
			const float inputH = im::GetFontSize() * 4.5f;
			const float barH = im::GetFrameHeightWithSpacing() * 2.6f;
			im::PushStyleColor(im::ImGuiCol_ChildBg, Mix(0.07f));
			im::BeginChild("##mbbchat", im::ImVec2(0, -(inputH + barH)), im::ImGuiChildFlags_Border | im::ImGuiChildFlags_AlwaysUseWindowPadding, 0);
			im::SetWindowFontScale(g_look.scale);
			chat.read([](const std::vector<ai::Message>& a_msgs) {
				if (a_msgs.empty()) {
					im::TextDisabled("%s", "Type what you want changed, for example:\n"
											"  \"Turn off the camera shake in the F1 menu.\"\n"
											"  \"Set SkyUI's item list font to small.\"\n"
											"  \"My carry weight is stuck at 50, fix it.\"\n"
											"  \"Reset my skills to the start values.\"");
				}
				for (const auto& m : a_msgs) {
					switch (m.role) {
					case ai::Message::Role::kUser:
						im::Spacing();
						im::TextColored(Mix(0.55f), "%s", "You");
						im::PushStyleColor(im::ImGuiCol_Text, V4(g_look.you));
						im::TextWrapped("%s", m.text.c_str());
						im::PopStyleColor();
						im::Spacing();
						break;
					case ai::Message::Role::kAssistant:
						if (!m.text.empty()) {
							im::PushID(static_cast<int>(&m - a_msgs.data()));
							im::Spacing();
							im::TextColored(V4(g_look.mora), "%s", "Mora");
							im::SameLine();
							if (im::SmallButton("Copy reply")) {
								im::SetClipboardText(m.text.c_str());
							}
							DrawReply(m.text);
							im::Spacing();
							im::Separator();
							im::PopID();
						}
						break;
					case ai::Message::Role::kTool:
						if (m.error) {
							im::TextColored(kRed, "%s", ("  [" + (m.shown.empty() ? m.toolName : m.shown) + "]  failed").c_str());
						} else {
							im::TextDisabled("%s", ("  [" + (m.shown.empty() ? m.toolName : m.shown) + "]").c_str());
						}
						if (m.toolName == "console_run" && !m.error) {
							// what the console printed back: shown here as well as given to Mora
							const auto at = m.text.find("console printed: ");
							auto       reply = at == std::string::npos ? m.text : m.text.substr(at + 17);
							if (reply.starts_with("(nothing")) {
								reply = "Command ran; the console printed no reply.";
							}
							im::Indent();
							im::PushStyleColor(im::ImGuiCol_Text, Mix(0.8f));
							im::TextWrapped("%s", reply.c_str());
							im::PopStyleColor();
							im::Unindent();
						}
						break;
					case ai::Message::Role::kNote:
						im::TextColored(m.error ? kRed : kYellow, "%s", m.text.c_str());
						break;
					}
				}
			});
			if (chat.revision() != g_seenRevision) {
				g_seenRevision = chat.revision();
				im::SetScrollHereY(1.0f);
			}
			im::EndChild();
			im::PopStyleColor();

			// a change waiting for the OK
			const auto ap = chat.approval();
			if (ap.pending) {
				im::TextColored(kYellow, "%s", ("Mora wants to: " + ap.what).c_str());
				Help(ap.command.c_str());
				if (im::Button("Apply")) {
					chat.answer(1);
				}
				im::SameLine();
				if (im::Button("Don't")) {
					chat.answer(0);
				}
				im::SameLine();
				if (im::Button("Apply all changes in this chat")) {
					chat.answer(2);
				}
			} else if (chat.busy()) {
				im::TextColored(kYellow, "%s", chat.status().empty() ? "Working..." : chat.status().c_str());
			} else {
				im::TextDisabled("%s", " ");
			}

			// the request
			// Enter sends; Shift+Enter starts a new line (ImGui: with CtrlEnterForNewLine plain Enter "validates", without it a new line)
			static bool refocus = false;
			if (refocus) {
				im::SetKeyboardFocusHere(0);
				refocus = false;
			}
			const bool shift = im::IsKeyDown(im::ImGuiKey_LeftShift) || im::IsKeyDown(im::ImGuiKey_RightShift);
			float      wrapWidth = im::GetContentRegionAvail().x - 2.0f * 10.0f - im::GetFontSize() * 1.5f;
			const bool entered = im::InputTextMultiline("##mbbinput", g_input, sizeof(g_input), im::ImVec2(-1, inputH),
				im::ImGuiInputTextFlags_CallbackEdit | (shift ? 0 : (im::ImGuiInputTextFlags_EnterReturnsTrue | im::ImGuiInputTextFlags_CtrlEnterForNewLine)),
				WrapInput, &wrapWidth);
			if (entered) {
				refocus = true;  // Enter ends the typing; put the cursor back for the next request
			}
			const bool canSend = ready && !chat.busy() && g_input[0] != '\0';
			im::BeginDisabled(!canSend);
			if ((im::Button("Send") || entered) && canSend) {
				std::string text = g_input;
				g_input[0] = '\0';
				std::replace(text.begin(), text.end(), '\n', ' ');
				settings.askBeforeChanges = AiSource::AskBeforeChanges();
				chat.settings() = settings;
				chat.send(text, [] { return SystemPrompt(); });
			}
			im::EndDisabled();
			im::SameLine();
			im::BeginDisabled(!chat.busy());
			if (im::Button("Stop")) {
				chat.stop();
				Chat2().stop();
			}
			im::EndDisabled();
			im::SameLine();
			im::BeginDisabled(chat.busy());
			if (im::Button("New chat")) {
				chat.clear();
			}
			im::EndDisabled();
			Help("Starts over: Mora forgets this conversation.");

			if (fontPushed) {
				im::PopFont();
			}
			im::EndChild();
			im::PopStyleVar(kStyleVars);
			im::PopStyleColor(static_cast<int>(std::size(colours)));

			// other mods' F1 pages, read or changed for the AI (an invisible strip at the bottom)
			F1::OnFrame();
		}
	}

	void Register()
	{
		if (!GetModuleHandleW(L"SKSEMenuFramework.dll")) {
			spdlog::warn("Page: SKSE Menu Framework is not loaded: no F1 page");
			return;
		}
		F1::SetOwnPage(&Render);
		SKSEMenuFramework::SetSection("Mora's Black Book");
		SKSEMenuFramework::AddSectionItem("Chat", Render);
		spdlog::info("Page: added to the F1 menu");
	}
}
