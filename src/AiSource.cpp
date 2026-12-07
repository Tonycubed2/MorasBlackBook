#include "PCH.h"
#include "AiSource.h"

#include "Util.h"

#include "gui/Net.h"

#include <regex>

namespace AiSource
{
	namespace
	{
		std::mutex                 g_lock;
		Kind                       g_kind = Kind::kResaver;
		bool                       g_ask = true;
		std::string                g_chimChoice;
		std::vector<ChimConnector> g_chim;
		ai::Settings               g_own;
		std::string                g_ownKeyStored;  // "dpapi:..." as kept in the file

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
		std::string copied;
		ParseResaver(f, g_own, copied, g_ownKeyStored);
		g_own.apiKey = net::UnprotectSecret(g_ownKeyStored);
		ai::FixApi(g_own);
		f.clear();
		f.seekg(0);
		for (std::string line; std::getline(f, line);) {
			if (!line.empty() && line.back() == '\r') {
				line.pop_back();
			}
			const auto eq = line.find('=');
			if (eq == std::string::npos) {
				continue;
			}
			const auto k = line.substr(0, eq), v = line.substr(eq + 1);
			if (k == "source") {
				g_kind = static_cast<Kind>(std::clamp(std::atoi(v.c_str()), 0, 2));
			} else if (k == "ask") {
				g_ask = v != "0";
			} else if (k == "chim_connector") {
				g_chimChoice = v;
			}
		}
		spdlog::info("AI: source {} loaded", static_cast<int>(g_kind));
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
		f << "; Mora's Black Book: where its AI comes from. source: 0 ReSaver Plus, 1 CHIM, 2 own settings below.\n";
		f << "; The API key is encrypted for this Windows user.\n";
		f << "source=" << static_cast<int>(g_kind) << "\n";
		f << "ask=" << (g_ask ? 1 : 0) << "\n";
		f << "chim_connector=" << g_chimChoice << "\n";
		f << "ai_preset=" << g_own.preset << "\n";
		f << "ai_api=" << (g_own.api == ai::Api::kAnthropic ? "anthropic" : "openai") << "\n";
		f << "ai_url=" << g_own.baseUrl << "\n";
		f << "ai_key=" << g_ownKeyStored << "\n";
		f << "ai_model=" << g_own.model << "\n";
		f << "ai_max_tokens=" << g_own.maxTokens << "\n";
		f << "ai_timeout=" << g_own.timeoutSeconds << "\n";
	}

	Kind GetKind()
	{
		std::scoped_lock l(g_lock);
		return g_kind;
	}
	void SetKind(Kind a_kind)
	{
		{
			std::scoped_lock l(g_lock);
			g_kind = a_kind;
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

	bool ReadResaver(ai::Settings& a_out, std::string& a_why, std::string& a_copiedOn)
	{
		std::ifstream f(ResaverIni(), std::ios::binary);
		if (!f) {
			a_why = "ReSaver Plus has not handed its AI settings over yet: set up Ask the AI in ReSaver Plus, then start ReSaver Plus "
			        "once while the game runs (ReSaverHelper keeps the settings in ReSaverHelper_AI.ini).";
			return false;
		}
		std::string stored;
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

	std::string ChimChoice()
	{
		std::scoped_lock l(g_lock);
		return g_chimChoice;
	}
	void SetChimChoice(const std::string& a_label)
	{
		{
			std::scoped_lock l(g_lock);
			g_chimChoice = a_label;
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

	ai::Settings Own()
	{
		std::scoped_lock l(g_lock);
		return g_own;
	}
	void SetOwn(const ai::Settings& a_s)
	{
		{
			std::scoped_lock l(g_lock);
			g_own = a_s;
			ai::FixApi(g_own);
			g_ownKeyStored = net::ProtectSecret(a_s.apiKey);
		}
		Save();
	}

	bool Build(ai::Settings& a_out, std::string& a_why)
	{
		switch (GetKind()) {
		case Kind::kResaver: {
			std::string copied;
			return ReadResaver(a_out, a_why, copied);
		}
		case Kind::kChim: {
			const auto list = ChimCache();
			const auto want = ChimChoice();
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
			a_out = Own();
			if (!a_out.configured()) {
				a_why = "fill in the engine and model, then press Save";
				return false;
			}
			return true;
		}
		}
	}

	std::string Describe()
	{
		ai::Settings s;
		std::string  why;
		if (!Build(s, why)) {
			return why;
		}
		const char* from = GetKind() == Kind::kResaver ? "from ReSaver Plus" : GetKind() == Kind::kChim ? "from CHIM" : "own settings";
		return std::string(ai::Presets()[static_cast<std::size_t>(s.preset)].name) + " - " + s.model + "  (" + from + ")";
	}
}
