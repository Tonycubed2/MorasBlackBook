#include "PCH.h"
#include "Mods.h"

#include "Mcm.h"
#include "Util.h"

#include <ShlObj.h>

namespace Mods
{
	namespace
	{
		struct Mod
		{
			std::string name;
			std::string description;  // plain text
		};

		std::mutex               g_lock;
		bool                     g_loaded = false;
		std::vector<Mod>         g_mods;     // MO2
		std::vector<std::string> g_plugins;  // loaded plugins
		std::vector<std::string> g_files;    // Data\SKSE\Plugins
		std::string              g_source = "not read yet";
		std::filesystem::path    g_modsDir;  // MO2's mods folder

		std::string Trim(std::string s) { return Util::Trim(std::move(s)); }

		// MO2 writes paths with forward slashes, sometimes in quotes, and "@ByteArray(...)" around some values
		std::string IniValue(std::string v)
		{
			v = Trim(v);
			if (v.size() >= 2 && v.front() == '"' && v.back() == '"') {
				v = v.substr(1, v.size() - 2);
			}
			if (v.rfind("@ByteArray(", 0) == 0 && v.back() == ')') {
				v = v.substr(11, v.size() - 12);
			}
			return v;
		}

		std::map<std::string, std::string> ReadIni(const std::filesystem::path& a_path)
		{
			std::map<std::string, std::string> out;  // "section/key" lowercase -> value
			std::ifstream                      f(a_path, std::ios::binary);
			std::string                        section;
			for (std::string l; std::getline(f, l);) {
				if (!l.empty() && l.back() == '\r') {
					l.pop_back();
				}
				l = Trim(l);
				if (l.empty() || l[0] == ';' || l[0] == '#') {
					continue;
				}
				if (l.front() == '[' && l.back() == ']') {
					section = Util::Lower(l.substr(1, l.size() - 2));
					continue;
				}
				const auto eq = l.find('=');
				if (eq == std::string::npos) {
					continue;
				}
				out[section + "/" + Util::Lower(Trim(l.substr(0, eq)))] = l.substr(eq + 1);
			}
			return out;
		}

		std::filesystem::path ModulePath(const wchar_t* a_module)
		{
			HMODULE m = GetModuleHandleW(a_module);
			if (!m) {
				return {};
			}
			wchar_t buf[MAX_PATH]{};
			GetModuleFileNameW(m, buf, MAX_PATH);
			return std::filesystem::path(buf).parent_path();
		}

		std::filesystem::path Expand(std::string a_value, const std::filesystem::path& a_base)
		{
			a_value = IniValue(a_value);
			const std::string token = "%BASE_DIR%";
			if (const auto p = a_value.find(token); p != std::string::npos) {
				a_value.replace(p, token.size(), a_base.string());
			}
			std::filesystem::path p = std::filesystem::path(Util::Wide(a_value));
			if (p.is_relative()) {
				p = a_base / p;
			}
			return p.lexically_normal();
		}

		// "Nexus description" as saved by MO2: one line, "\n" escapes, BBCode and a few HTML tags
		std::string Clean(std::string a_text)
		{
			a_text = IniValue(a_text);
			std::string out;
			out.reserve(a_text.size());
			for (std::size_t i = 0; i < a_text.size(); ++i) {
				const char c = a_text[i];
				if (c == '\\' && i + 1 < a_text.size()) {
					const char n = a_text[i + 1];
					if (n == 'n') {
						out += ' ';
						++i;
						continue;
					}
					if (n == '"' || n == '\\') {
						out += n;
						++i;
						continue;
					}
				}
				if (c == '[' || c == '<') {
					const char close = c == '[' ? ']' : '>';
					const auto e = a_text.find(close, i);
					if (e != std::string::npos && e - i < 120) {
						i = e;
						out += ' ';
						continue;
					}
				}
				out += c;
			}
			// collapse spaces
			std::string res;
			bool        space = false;
			for (char c : out) {
				if (std::isspace(static_cast<unsigned char>(c))) {
					if (!space && !res.empty()) {
						res += ' ';
					}
					space = true;
				} else {
					res += c;
					space = false;
				}
			}
			return res;
		}

		std::optional<std::filesystem::path> FindMo2Ini(const std::filesystem::path& a_mo2)
		{
			if (a_mo2.empty()) {
				return std::nullopt;
			}
			std::error_code ec;
			if (std::filesystem::exists(a_mo2 / "ModOrganizer.ini", ec)) {
				return a_mo2 / "ModOrganizer.ini";  // portable install
			}
			// instance install: %LOCALAPPDATA%\ModOrganizer\<instance>\ModOrganizer.ini; the one whose base directory is
			// this MO2 (or holds its profiles) is the running one
			PWSTR local = nullptr;
			if (FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &local))) {
				return std::nullopt;
			}
			const std::filesystem::path root = std::filesystem::path(local) / L"ModOrganizer";
			CoTaskMemFree(local);
			std::optional<std::filesystem::path> fallback;
			for (std::filesystem::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec)) {
				const auto ini = it->path() / "ModOrganizer.ini";
				if (!std::filesystem::exists(ini, ec)) {
					continue;
				}
				const auto v = ReadIni(ini);
				const auto base = v.contains("settings/base_directory") ? Expand(v.at("settings/base_directory"), it->path()) : it->path();
				if (Util::Lower(base.string()) == Util::Lower(a_mo2.lexically_normal().string())) {
					return ini;
				}
				const auto game = v.contains("general/gamename") ? Util::Lower(IniValue(v.at("general/gamename"))) : std::string();
				if (!fallback && game.find("skyrim") != std::string::npos) {
					fallback = ini;
				}
			}
			return fallback;
		}

		void LoadMo2()
		{
			const auto mo2 = ModulePath(L"usvfs_x64.dll");
			if (mo2.empty()) {
				g_source = "not started from Mod Organizer 2";
				return;
			}
			std::filesystem::path base = mo2, mods = mo2 / "mods", profiles = mo2 / "profiles";
			std::string           profile;
			if (const auto ini = FindMo2Ini(mo2)) {
				const auto v = ReadIni(*ini);
				base = v.contains("settings/base_directory") ? Expand(v.at("settings/base_directory"), ini->parent_path()) : ini->parent_path();
				mods = v.contains("settings/mod_directory") ? Expand(v.at("settings/mod_directory"), base) : base / "mods";
				profiles = v.contains("settings/profiles_directory") ? Expand(v.at("settings/profiles_directory"), base) : base / "profiles";
				if (v.contains("general/selected_profile")) {
					profile = IniValue(v.at("general/selected_profile"));
				}
				spdlog::info("Mods: MO2 settings from {}", ini->string());
			}
			std::error_code ec;
			if (!std::filesystem::exists(profiles, ec) && std::filesystem::exists(mo2 / "profiles", ec)) {
				profiles = mo2 / "profiles";
			}
			// no profile named: the one MO2 wrote last (it writes the running profile's lists when it starts the game)
			if (profile.empty() || !std::filesystem::exists(profiles / Util::Wide(profile) / "modlist.txt", ec)) {
				std::filesystem::file_time_type newest{};
				for (std::filesystem::directory_iterator it(profiles, ec), end; !ec && it != end; it.increment(ec)) {
					const auto t = std::filesystem::last_write_time(it->path() / "plugins.txt", ec);
					if (!ec && t > newest) {
						newest = t;
						profile = it->path().filename().string();
					}
					ec.clear();
				}
			}
			std::ifstream list(profiles / Util::Wide(profile) / "modlist.txt", std::ios::binary);
			if (!list) {
				g_source = "Mod Organizer 2 found, but not its mod list";
				return;
			}
			const bool haveMods = std::filesystem::exists(mods, ec);
			if (haveMods) {
				g_modsDir = mods;
			}
			for (std::string l; std::getline(list, l);) {
				if (!l.empty() && l.back() == '\r') {
					l.pop_back();
				}
				if (l.size() < 2 || l[0] != '+' || l.ends_with("_separator")) {
					continue;  // only enabled mods
				}
				Mod m;
				m.name = l.substr(1);
				if (haveMods) {
					const auto meta = ReadIni(mods / Util::Wide(m.name) / "meta.ini");
					if (auto it = meta.find("general/nexusdescription"); it != meta.end()) {
						m.description = Clean(it->second);
					}
				}
				g_mods.push_back(std::move(m));
			}
			g_source = "Mod Organizer 2, profile \"" + profile + "\" (" + std::to_string(g_mods.size()) + " enabled mods" +
			           (haveMods ? "" : ", mods folder not found: no descriptions") + ")";
		}

		void LoadGame()
		{
			if (auto* dh = RE::TESDataHandler::GetSingleton()) {
				for (auto* f : dh->files) {
					if (f && f->GetFilename().size()) {
						g_plugins.emplace_back(f->GetFilename());
					}
				}
			}
			std::error_code ec;
			for (std::filesystem::recursive_directory_iterator it(std::filesystem::path("Data") / "SKSE" / "Plugins",
					 std::filesystem::directory_options::skip_permission_denied, ec),
				 end;
				 !ec && it != end; it.increment(ec)) {
				if (it.depth() > 2) {
					it.disable_recursion_pending();
					continue;
				}
				auto rel = std::filesystem::relative(it->path(), std::filesystem::path("Data") / "SKSE" / "Plugins", ec).string();
				if (!rel.empty()) {
					g_files.push_back(rel);
				}
				if (g_files.size() > 20000) {
					break;
				}
			}
		}

		void Load()
		{
			if (g_loaded) {
				return;
			}
			g_loaded = true;
			LoadMo2();
			Util::RunOnMain([] { LoadGame(); });
			spdlog::info("Mods: {}; {} loaded plugins; {} files under SKSE\\Plugins", g_source, g_plugins.size(), g_files.size());
		}

		std::string Around(const std::string& a_text, std::size_t a_pos)
		{
			const std::size_t from = a_pos > 160 ? a_pos - 160 : 0;
			std::string       s = a_text.substr(from, 360);
			return (from ? "..." : "") + s + (from + 360 < a_text.size() ? "..." : "");
		}
	}

	bool Search(const std::vector<std::string>& a_words, std::vector<Hit>& a_out, std::string& a_error)
	{
		std::scoped_lock l(g_lock);
		Load();
		std::vector<std::string> words;
		for (const auto& w : a_words) {
			if (auto x = Util::Lower(Trim(w)); !x.empty()) {
				words.push_back(x);
			}
		}
		if (words.empty()) {
			a_error = "nothing to search for";
			return false;
		}
		const auto find = [&](const std::string& a_text) -> std::optional<std::size_t> {
			const auto low = Util::Lower(a_text);
			for (const auto& w : words) {
				if (const auto p = low.find(w); p != std::string::npos) {
					return p;
				}
			}
			return std::nullopt;
		};
		a_out.clear();
		for (const auto& m : g_mods) {
			if (find(m.name)) {
				a_out.push_back({ "MO2 mod", m.name, m.description.substr(0, 300) + (m.description.size() > 300 ? "..." : "") });
			} else if (const auto p = find(m.description)) {
				a_out.push_back({ "MO2 mod", m.name, Around(m.description, *p) });
			}
		}
		for (const auto& p : g_plugins) {
			if (find(p)) {
				a_out.push_back({ "plugin", p, {} });
			}
		}
		for (const auto& f : g_files) {
			if (find(f)) {
				a_out.push_back({ "SKSE file", f, {} });
			}
		}
		return true;
	}

	std::string Describe(const std::string& a_name)
	{
		std::scoped_lock l(g_lock);
		Load();
		const auto want = Util::Lower(Trim(a_name));
		for (const auto& m : g_mods) {
			if (Util::Lower(m.name) == want) {
				return m.description.empty() ? std::string("(no description saved for this mod)") : m.description.substr(0, 6000);
			}
		}
		return "no enabled mod named \"" + a_name + "\"";
	}

	namespace
	{
		// the masters a plugin needs, from its header (TES4 record, MAST subrecords)
		std::vector<std::string> Masters(const std::filesystem::path& a_plugin)
		{
			std::vector<std::string> out;
			std::ifstream            f(a_plugin, std::ios::binary);
			char                     hdr[24];
			if (!f.read(hdr, 24) || std::string(hdr, 4) != "TES4") {
				return out;
			}
			const std::uint32_t size = *reinterpret_cast<std::uint32_t*>(hdr + 4);
			if (size > 1 << 20) {
				return out;
			}
			std::string data(size, '\0');
			if (!f.read(data.data(), size)) {
				return out;
			}
			std::size_t   pos = 0;
			std::uint32_t big = 0;
			while (pos + 6 <= data.size()) {
				const std::string   type = data.substr(pos, 4);
				std::uint32_t       len = *reinterpret_cast<const std::uint16_t*>(data.data() + pos + 4);
				pos += 6;
				if (type == "XXXX") {
					big = *reinterpret_cast<const std::uint32_t*>(data.data() + pos);
					pos += len;
					continue;
				}
				if (big) {
					len = big;
					big = 0;
				}
				if (pos + len > data.size()) {
					break;
				}
				if (type == "MAST") {
					out.emplace_back(data.c_str() + pos);
				}
				pos += len;
			}
			return out;
		}

		std::vector<std::string> SkseLogLines(const std::string& a_dll)
		{
			std::vector<std::string> out;
			const auto               dir = SKSE::log::log_directory();
			if (!dir) {
				return out;
			}
			std::ifstream f(*dir / "skse64.log", std::ios::binary);
			const auto    want = Util::Lower(a_dll);
			const auto    stem = Util::Lower(std::filesystem::path(a_dll).stem().string());
			for (std::string l; std::getline(f, l);) {
				const auto low = Util::Lower(l);
				if ((low.find(want) != std::string::npos || low.find("\"" + stem + "\"") != std::string::npos) &&
					(low.find("couldn't") != std::string::npos || low.find("error") != std::string::npos || low.find("disabled") != std::string::npos ||
						low.find("incompatible") != std::string::npos || low.find("not loaded") != std::string::npos || low.find("loaded correctly") != std::string::npos)) {
					if (!l.empty() && l.back() == '\r') {
						l.pop_back();
					}
					out.push_back(l);
				}
			}
			return out;
		}
	}

	std::string Check(const std::string& a_name)
	{
		std::filesystem::path folder;
		std::string           name;
		{
			std::scoped_lock l(g_lock);
			Load();
			const auto want = Util::Lower(Trim(a_name));
			for (const auto& m : g_mods) {
				if (Util::Lower(m.name) == want) {
					name = m.name;
				}
			}
			if (name.empty()) {
				for (const auto& m : g_mods) {
					if (Util::Lower(m.name).find(want) != std::string::npos) {
						name = m.name;
						break;
					}
				}
			}
			if (name.empty()) {
				return "no enabled Mod Organizer 2 mod named \"" + a_name + "\"";
			}
			if (g_modsDir.empty()) {
				return name + ": Mod Organizer 2's mods folder was not found, so its files cannot be checked";
			}
			folder = g_modsDir / Util::Wide(name);
		}
		std::string     out = "Mod \"" + name + "\":\n";
		std::error_code ec;

		// plugins
		std::vector<std::filesystem::path> plugins;
		for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
			const auto ext = Util::Lower(it->path().extension().string());
			if (ext == ".esp" || ext == ".esm" || ext == ".esl") {
				plugins.push_back(it->path());
			}
		}
		std::vector<std::string> pluginNames;
		for (const auto& p : plugins) {
			const auto file = p.filename().string();
			pluginNames.push_back(Util::Lower(file));
			bool                     loaded = false;
			std::vector<std::string> missing;
			const auto               masters = Masters(p);
			Util::RunOnMain([&] {
				auto* dh = RE::TESDataHandler::GetSingleton();
				if (!dh) {
					return;
				}
				loaded = dh->LookupModByName(file) != nullptr;
				for (const auto& m : masters) {
					if (!dh->LookupModByName(m)) {
						missing.push_back(m);
					}
				}
			});
			out += "- plugin " + file + ": " + (loaded ? "loaded" : "NOT loaded (not ticked in the plugin list, or a master is missing)");
			if (!masters.empty()) {
				out += "; needs " + std::to_string(masters.size()) + " masters";
			}
			if (!missing.empty()) {
				out += "; MISSING masters:";
				for (const auto& m : missing) {
					out += " " + m;
				}
			}
			out += "\n";
		}
		if (plugins.empty()) {
			out += "- no plugin (.esp/.esm/.esl)\n";
		}

		// SKSE DLLs
		bool anyDll = false;
		for (std::filesystem::directory_iterator it(folder / "SKSE" / "Plugins", ec), end; !ec && it != end; it.increment(ec)) {
			if (Util::Lower(it->path().extension().string()) != ".dll") {
				continue;
			}
			anyDll = true;
			const auto file = it->path().filename();
			const bool loaded = GetModuleHandleW(file.c_str()) != nullptr;
			out += "- SKSE DLL " + file.string() + ": " + (loaded ? "loaded" : "NOT loaded") + "\n";
			if (!loaded) {
				for (const auto& l : SkseLogLines(file.string())) {
					out += "    skse64.log: " + l + "\n";
				}
			}
		}
		if (!anyDll) {
			out += "- no SKSE DLL\n";
		}

		// MCM menus of its plugins that SkyUI does not list
		std::vector<Mcm::Orphan> orphans;
		std::string              err;
		if (Mcm::Unregistered(orphans, err)) {
			bool any = false;
			for (const auto& o : orphans) {
				if (std::find(pluginNames.begin(), pluginNames.end(), Util::Lower(o.plugin)) == pluginNames.end()) {
					continue;
				}
				any = true;
				char id[16];
				std::snprintf(id, sizeof(id), "%08X", o.formID);
				out += "- MCM \"" + o.modName + "\" (script " + o.script + ", quest " + o.quest + ", quest id " + id + "): NOT listed by SkyUI, quest " +
				       (o.running ? "running" : "NOT running") + (o.configID < 0 ? ", never registered" : "") + " -> mcm_fix can repair this\n";
			}
			if (!any && !plugins.empty()) {
				out += "- its MCM (if it has one) is listed by SkyUI, or it has none\n";
			}
		}
		out += "Requirements: read them in mod_info (the Nexus description) and check each with mods_search.";
		spdlog::info("Mods: check of {}:\n{}", name, out);
		return out;
	}

	std::filesystem::path OwnFolder()
	{
		std::scoped_lock l(g_lock);
		Load();
		if (g_modsDir.empty()) {
			return {};
		}
		std::error_code ec;
		for (const auto& m : g_mods) {
			const auto dir = g_modsDir / Util::Wide(m.name);
			if (std::filesystem::exists(dir / "SKSE" / "Plugins" / "MorasBlackBook.dll", ec)) {
				return dir;
			}
		}
		return {};
	}

	std::string Source()
	{
		std::scoped_lock l(g_lock);
		Load();
		return g_source;
	}
}
