#include "PCH.h"
#include "AiSource.h"

#include "Util.h"

#include "gui/Net.h"

#include <regex>
#include <sstream>

namespace AiSource
{
	namespace
	{
		std::mutex g_lock;
		struct Slot
		{
			Kind         kind = Kind::kResaver;
			std::string  chimChoice;
			ai::Settings own;
			std::string  ownKeyStored;  // "dpapi:..." as kept in the file
		};
		Slot                       g_slots[2];
		bool                       g_ask = true;
		bool                       g_second = false;  // ask the second AI before saying something does not exist
		std::vector<ChimConnector> g_chim;

		int S(int a_slot) { return a_slot == 1 ? 1 : 0; }
		std::string Suffix(int a_slot) { return a_slot == 1 ? "_2" : ""; }

		// the game's working folder is the game folder; Mod Organizer shows its virtual Data folder there
		std::filesystem::path IniPath() { return std::filesystem::path("Data") / "SKSE" / "Plugins" / "MorasBlackBook_AI.ini"; }
		std::filesystem::path ResaverIni() { return std::filesystem::path("Data") / "SKSE" / "Plugins" / "ReSaverHelper_AI.ini"; }

		int PresetIndex(const char* a_startsWith)
		{
			const auto& p = ai::Presets();
			for (std::size_t i = 0; i < p.size(); ++i) {
				if (std::string(p[i].name).rfind(a_startsWith, 0) == 0) {
					return static_cast<int>(i);
				}
			}
			return static_cast<int>(p.size()) - 1;
		}

		std::string StripEnd(std::string s, const std::string& a_end)
		{
			while (!s.empty() && s.back() == '/') {
				s.pop_back();
			}
			if (s.size() >= a_end.size() && Util::Lower(s.substr(s.size() - a_end.size())) == a_end) {
				s.resize(s.size() - a_end.size());
			}
			while (!s.empty() && s.back() == '/') {
				s.pop_back();
			}
			return s;
		}

		ai::Settings FromChim(const ChimConnector& c)
		{
			ai::Settings s;
			const auto   url = Util::Lower(c.url);
			if (url.find("anthropic.com") != std::string::npos) {
				s.preset = PresetIndex("Anthropic");
				s.api = ai::Api::kAnthropic;
				s.baseUrl = StripEnd(StripEnd(c.url, "/messages"), "/v1");
			} else {
				if (url.find("openrouter.ai") != std::string::npos) {
					s.preset = PresetIndex("OpenRouter");
				} else if (url.find("api.openai.com") != std::string::npos) {
					s.preset = PresetIndex("OpenAI");
				} else if (url.find("generativelanguage.googleapis.com") != std::string::npos) {
					s.preset = PresetIndex("Google");
				} else {
					s.preset = PresetIndex("Other");
				}
				s.api = ai::Api::kOpenAI;
				s.baseUrl = StripEnd(c.url, "/chat/completions");
			}
			s.apiKey = c.key;
			s.model = c.model;
			return s;
		}

		std::vector<std::string> Lines(const std::string& a_text)
		{
			std::vector<std::string> out;
			std::string              cur;
			for (char ch : a_text) {
				if (ch == '\n') {
					if (!cur.empty() && cur.back() == '\r') {
						cur.pop_back();
					}
					out.push_back(cur);
					cur.clear();
				} else {
					cur += ch;
				}
			}
			if (!cur.empty()) {
				out.push_back(cur);
			}
			return out;
		}

		std::vector<std::string> Split(const std::string& a_s, char a_sep)
		{
			std::vector<std::string> out;
			std::string              cur;
			for (char ch : a_s) {
				if (ch == a_sep) {
					out.push_back(cur);
					cur.clear();
				} else {
					cur += ch;
				}
			}
			out.push_back(cur);
			return out;
		}

		std::filesystem::path Wsl()
		{
			wchar_t dir[MAX_PATH]{};
			GetSystemDirectoryW(dir, MAX_PATH);
			return std::filesystem::path(dir) / L"wsl.exe";
		}

		// the WSL systems that look like CHIM's (DwemerAI4Skyrim3 and the like)
		std::vector<std::string> ChimDistros(std::string& a_why)
		{
			std::atomic<bool> cancel{ false };
			const auto        r = net::Run(Wsl(), { "-l", "-q" }, {}, 30, cancel, 64 * 1024);
			if (!r.error.empty()) {
				a_why = "WSL is not available on this PC (" + r.error + ")";
				return {};
			}
			std::string text;  // wsl -l writes UTF-16
			for (char ch : r.output) {
				if (ch != '\0') {
					text += ch;
				}
			}
			std::vector<std::string> out;
			for (auto& l : Lines(text)) {
				l = Util::Trim(l);
				if (!l.empty() && Util::Lower(l).find("dwemer") != std::string::npos) {
					out.push_back(l);
				}
			}
			if (out.empty()) {
				a_why = "no CHIM (DwemerDistro) WSL system was found on this PC";
			}
			return out;
		}

		// newer CHIM: the connectors and their API keys are in its database
		bool FromDatabase(const std::string& a_distro, std::vector<ChimConnector>& a_out, std::string& a_why)
		{
			std::atomic<bool> cancel{ false };
			const std::string query =
				"SELECT coalesce(c.label,''), coalesce(c.url,''), coalesce(c.model,''), coalesce(c.driver,''), coalesce(b.api_key,'') "
				"FROM core_llm_connector c LEFT JOIN core_api_badge b ON b.id = c.api_badge_id ORDER BY c.id";
			const auto r = net::Run(Wsl(),
				{ "-d", a_distro, "--", "env", "PGPASSWORD=dwemer", "psql", "-h", "localhost", "-U", "dwemer", "-d", "dwemer", "-A", "-t", "-F", "\t", "-c", query },
				{}, 60, cancel, 1024 * 1024);
			if (!r.error.empty() || r.exitCode != 0) {
				a_why = "CHIM's database did not answer: " + (r.error.empty() ? Util::Trim(r.output).substr(0, 300) : r.error);
				return false;
			}
			for (const auto& l : Lines(r.output)) {
				const auto f = Split(l, '\t');
				if (f.size() < 5 || f[1].empty() || f[2].empty()) {
					continue;
				}
				a_out.push_back({ f[0].empty() ? f[2] : f[0], f[1], f[2], f[3], f[4] });
			}
			return !a_out.empty();
		}

		// older CHIM: conf.php holds $CONNECTOR["name"]["url" / "model" / "API_KEY"]
		bool FromConfPhp(const std::string& a_distro, std::vector<ChimConnector>& a_out, std::string& a_why)
		{
			const std::filesystem::path conf = std::filesystem::path(L"\\\\wsl.localhost") / a_distro / "var" / "www" / "html" / "HerikaServer" / "conf" / "conf.php";
			std::ifstream               f(conf, std::ios::binary);
			if (!f) {
				a_why = "CHIM's conf.php was not found at " + conf.string();
				return false;
			}
			std::map<std::string, ChimConnector> byName;
			const std::regex                     re(R"re(\$CONNECTOR\[["'](\w+)["']\]\[["'](url|model|API_KEY)["']\]\s*=\s*["']([^"']*)["'])re");
			for (std::string l; std::getline(f, l);) {
				std::smatch m;
				if (std::regex_search(l, m, re)) {
					const std::string name = m[1].str(), field = m[2].str(), value = m[3].str();
					auto&             c = byName[name];
					c.label = name;
					c.driver = name;
					if (field == "url") {
						c.url = value;
					} else if (field == "model") {
						c.model = value;
					} else {
						c.key = value;
					}
				}
			}
			for (auto& [name, c] : byName) {
				if (!c.url.empty() && !c.model.empty() && c.url.rfind("http", 0) == 0) {
					a_out.push_back(c);
				}
			}
			if (a_out.empty()) {
				a_why = "no usable connector in CHIM's conf.php";
			}
			return !a_out.empty();
		}

		bool ParseResaver(std::istream& a_in, ai::Settings& a_out, std::string& a_copied, std::string& a_storedKey)
		{
			bool any = false;
			for (std::string l; std::getline(a_in, l);) {
				if (!l.empty() && l.back() == '\r') {
					l.pop_back();
				}
				const auto eq = l.find('=');
				if (l.empty() || l[0] == ';' || eq == std::string::npos) {
					continue;
				}
				const auto k = l.substr(0, eq), v = l.substr(eq + 1);
				any = true;
				if (k == "copied") {
					a_copied = v;
				} else if (k == "ai_preset") {
					a_out.preset = std::clamp(std::atoi(v.c_str()), 0, static_cast<int>(ai::Presets().size()) - 1);
				} else if (k == "ai_api") {
					a_out.api = v == "anthropic" ? ai::Api::kAnthropic : ai::Api::kOpenAI;
				} else if (k == "ai_url") {
					a_out.baseUrl = v;
				} else if (k == "ai_key") {
					a_storedKey = v;
				} else if (k == "ai_model") {
					a_out.model = v;
				} else if (k == "ai_max_tokens") {
					a_out.maxTokens = std::clamp(std::atoi(v.c_str()), 256, 128000);
				} else if (k == "ai_timeout") {
					a_out.timeoutSeconds = std::clamp(std::atoi(v.c_str()), 30, 3600);
				}
			}
			return any;
		}
	}

	void Load()
	{
		std::scoped_lock l(g_lock);
		std::ifstream    f(IniPath(), std::ios::binary);
		if (!f) {
			return;
		}
		std::map<std::string, std::string> v;
		for (std::string line; std::getline(f, line);) {
			if (!line.empty() && line.back() == '\r') {
				line.pop_back();
			}
			const auto eq = line.find('=');
			if (eq == std::string::npos || line[0] == ';') {
				continue;
			}
			v[line.substr(0, eq)] = line.substr(eq + 1);
		}
		auto get = [&](const std::string& k) { auto it = v.find(k); return it == v.end() ? std::string() : it->second; };
		for (int i = 0; i < 2; ++i) {
			auto&      sl = g_slots[i];
			const auto x = Suffix(i);
			if (!get("source" + x).empty()) {
				sl.kind = static_cast<Kind>(std::clamp(std::atoi(get("source" + x).c_str()), 0, 2));
			}
			sl.chimChoice = get("chim_connector" + x);
			// the own settings use ReSaver Plus's key names (ai_preset, ai_url...), with _2 for the second AI
			std::stringstream ss;
			for (const char* k : { "ai_preset", "ai_api", "ai_url", "ai_key", "ai_model", "ai_max_tokens", "ai_timeout" }) {
				const auto val = get(std::string(k) + x);
				if (!val.empty()) {
					ss << k << "=" << val << "\n";
				}
			}
			std::string copied;
			ParseResaver(ss, sl.own, copied, sl.ownKeyStored);
			sl.own.apiKey = net::UnprotectSecret(sl.ownKeyStored);
			ai::FixApi(sl.own);
		}
		g_ask = get("ask") != "0";
		g_second = get("second") == "1";
		spdlog::info("AI: main source {}, second AI {}", static_cast<int>(g_slots[0].kind), g_second ? "on" : "off");
	}

	void Save()
	{
		std::scoped_lock l(g_lock);
		std::error_code  ec;
		std::filesystem::create_directories(IniPath().parent_path(), ec);
		std::ofstream f(IniPath(), std::ios::binary | std::ios::trunc);
		if (!f) {
			spdlog::error("AI: could not write {}", IniPath().string());
			return;
		}
		f << "; Mora's Black Book: where its AI comes from. source: 0 ReSaver Plus, 1 CHIM, 2 own settings.\n";
		f << "; Keys ending in _2 are the second AI (asked before Mora says something does not exist).\n";
		f << "; API keys are encrypted for this Windows user.\n";
		f << "ask=" << (g_ask ? 1 : 0) << "\n";
		f << "second=" << (g_second ? 1 : 0) << "\n";
		for (int i = 0; i < 2; ++i) {
			const auto& sl = g_slots[i];
			const auto  x = Suffix(i);
			f << "source" << x << "=" << static_cast<int>(sl.kind) << "\n";
			f << "chim_connector" << x << "=" << sl.chimChoice << "\n";
			f << "ai_preset" << x << "=" << sl.own.preset << "\n";
			f << "ai_api" << x << "=" << (sl.own.api == ai::Api::kAnthropic ? "anthropic" : "openai") << "\n";
			f << "ai_url" << x << "=" << sl.own.baseUrl << "\n";
			f << "ai_key" << x << "=" << sl.ownKeyStored << "\n";
			f << "ai_model" << x << "=" << sl.own.model << "\n";
			f << "ai_max_tokens" << x << "=" << sl.own.maxTokens << "\n";
			f << "ai_timeout" << x << "=" << sl.own.timeoutSeconds << "\n";
		}
	}

	Kind GetKind(int a_slot)
	{
		std::scoped_lock l(g_lock);
		return g_slots[S(a_slot)].kind;
	}
	void SetKind(int a_slot, Kind a_kind)
	{
		{
			std::scoped_lock l(g_lock);
			g_slots[S(a_slot)].kind = a_kind;
		}
		Save();
	}
	bool AskBeforeChanges()
	{
		std::scoped_lock l(g_lock);
		return g_ask;
	}
	void SetAskBeforeChanges(bool a_ask)
	{
		{
			std::scoped_lock l(g_lock);
			g_ask = a_ask;
		}
		Save();
	}
	bool SecondEnabled()
	{
		std::scoped_lock l(g_lock);
		return g_second;
	}
	void SetSecondEnabled(bool a_on)
	{
		{
			std::scoped_lock l(g_lock);
			g_second = a_on;
		}
		Save();
	}

	bool ReadResaver(ai::Settings& a_out, std::string& a_why, std::string& a_copiedOn)
	{
		std::ifstream f(ResaverIni(), std::ios::binary);
		if (!f) {
			a_why = "ReSaver Plus has not handed its AI settings over yet: set up Ask the AI in ReSaver Plus, then start ReSaver Plus "
			        "once while the game runs (ReSaverHelper keeps the settings in ReSaverHelper_AI.ini).";
			return false;
		}
		std::string  stored;
		ai::Settings s;
		ParseResaver(f, s, a_copiedOn, stored);
		s.apiKey = net::UnprotectSecret(stored);
		if (!stored.empty() && s.apiKey.empty()) {
			a_why = "ReSaver Plus's API key could not be read (it was saved by another Windows user?)";
			return false;
		}
		ai::FixApi(s);
		if (!s.configured()) {
			a_why = "ReSaver Plus's AI settings are not complete (no engine or model)";
			return false;
		}
		a_out = s;
		return true;
	}

	bool FindChim(std::vector<ChimConnector>& a_out, std::string& a_why)
	{
		a_out.clear();
		const auto distros = ChimDistros(a_why);
		for (const auto& d : distros) {
			std::string why;
			if (FromDatabase(d, a_out, why) || FromConfPhp(d, a_out, why)) {
				spdlog::info("AI: {} CHIM connectors found in {}", a_out.size(), d);
				a_why.clear();
				return true;
			}
			a_why = why;
		}
		spdlog::warn("AI: CHIM not found: {}", a_why);
		return false;
	}

	std::string ChimChoice(int a_slot)
	{
		std::scoped_lock l(g_lock);
		return g_slots[S(a_slot)].chimChoice;
	}
	void SetChimChoice(int a_slot, const std::string& a_label)
	{
		{
			std::scoped_lock l(g_lock);
			g_slots[S(a_slot)].chimChoice = a_label;
		}
		Save();
	}
	std::vector<ChimConnector> ChimCache()
	{
		std::scoped_lock l(g_lock);
		return g_chim;
	}
	void SetChimCache(std::vector<ChimConnector> a_list)
	{
		std::scoped_lock l(g_lock);
		g_chim = std::move(a_list);
	}

	ai::Settings Own(int a_slot)
	{
		std::scoped_lock l(g_lock);
		return g_slots[S(a_slot)].own;
	}
	void SetOwn(int a_slot, const ai::Settings& a_s)
	{
		{
			std::scoped_lock l(g_lock);
			auto&            sl = g_slots[S(a_slot)];
			sl.own = a_s;
			ai::FixApi(sl.own);
			sl.ownKeyStored = net::ProtectSecret(a_s.apiKey);
		}
		Save();
	}

	bool Build(int a_slot, ai::Settings& a_out, std::string& a_why)
	{
		switch (GetKind(a_slot)) {
		case Kind::kResaver: {
			std::string copied;
			return ReadResaver(a_out, a_why, copied);
		}
		case Kind::kChim: {
			const auto list = ChimCache();
			const auto want = ChimChoice(a_slot);
			if (list.empty()) {
				a_why = "press \"Find CHIM\" first";
				return false;
			}
			for (const auto& c : list) {
				if (c.label == want) {
					a_out = FromChim(c);
					ai::FixApi(a_out);
					return true;
				}
			}
			a_why = "pick one of CHIM's AI connectors";
			return false;
		}
		case Kind::kOwn:
		default: {
			a_out = Own(a_slot);
			if (!a_out.configured()) {
				a_why = "fill in the engine and model, then press Save";
				return false;
			}
			return true;
		}
		}
	}

	std::string Describe(int a_slot)
	{
		ai::Settings s;
		std::string  why;
		if (!Build(a_slot, s, why)) {
			return why;
		}
		const auto  k = GetKind(a_slot);
		const char* from = k == Kind::kResaver ? "from ReSaver Plus" : k == Kind::kChim ? "from CHIM" : "own settings";
		return std::string(ai::Presets()[static_cast<std::size_t>(s.preset)].name) + " - " + s.model + "  (" + from + ")";
	}
}
