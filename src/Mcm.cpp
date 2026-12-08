#include "PCH.h"
#include "Mcm.h"

#include "Util.h"

#ifdef GetObject
#	undef GetObject  // windows.h: GetObjectW, which hides Variable::GetObject
#endif

namespace Mcm
{
	namespace
	{
		using Obj = RE::BSTSmartPointer<RE::BSScript::Object>;
		using VM = RE::BSScript::Internal::VirtualMachine;

		constexpr int kTypeEmpty = 0, kTypeHeader = 1, kTypeText = 2, kTypeToggle = 3, kTypeSlider = 4, kTypeMenu = 5,
					  kTypeColor = 6, kTypeKeymap = 7;
		constexpr int kFlagDisabled = 0x01, kFlagHidden = 0x02;

		const char* TypeName(int a_t)
		{
			switch (a_t) {
			case kTypeHeader: return "header";
			case kTypeText: return "text";
			case kTypeToggle: return "toggle";
			case kTypeSlider: return "slider";
			case kTypeMenu: return "menu";
			case kTypeColor: return "color";
			case kTypeKeymap: return "keymap";
			default: return "empty";
			}
		}

		// ---------------------------------------------------------------- calling Papyrus and waiting for it
		class Waiter : public RE::BSScript::IStackCallbackFunctor
		{
		public:
			explicit Waiter(std::shared_ptr<std::promise<void>> a_p) :
				_p(std::move(a_p)) {}
			void operator()(RE::BSScript::Variable) override
			{
				try {
					_p->set_value();
				} catch (...) {
				}
			}
			void SetObject(const RE::BSTSmartPointer<RE::BSScript::Object>&) override {}

		private:
			std::shared_ptr<std::promise<void>> _p;
		};

		// a_args is handed to the game (it takes it over); false: did not finish in time (a script waiting on a message box...)
		bool Call(const Obj& a_obj, const char* a_fn, RE::BSScript::IFunctionArguments* a_args, std::string& a_error,
			std::chrono::seconds a_timeout = 15s)
		{
			auto prom = std::make_shared<std::promise<void>>();
			auto fut = prom->get_future();
			auto task = SKSE::GetTaskInterface();
			if (!task) {
				a_error = "SKSE task interface unavailable";
				return false;
			}
			std::string fn = a_fn;
			task->AddTask([a_obj, fn, a_args, prom]() {
				auto* vm = VM::GetSingleton();
				Obj   obj = a_obj;
				RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> cb{ new Waiter(prom) };
				if (!vm || !vm->DispatchMethodCall(obj, fn.c_str(), a_args, cb)) {
					spdlog::warn("MCM: could not call {}", fn);
					try {
						prom->set_value();
					} catch (...) {
					}
				}
			});
			if (fut.wait_for(a_timeout) != std::future_status::ready) {
				a_error = std::string("the mod's script did not finish ") + a_fn + " in time (it may be waiting for a message box)";
				return false;
			}
			return true;
		}

		// ---------------------------------------------------------------- reading script variables
		std::vector<std::string> StringArray(const RE::BSScript::Variable* a_v)
		{
			std::vector<std::string> out;
			if (!a_v || !a_v->IsArray()) {
				return out;
			}
			auto arr = a_v->GetArray();
			if (!arr) {
				return out;
			}
			for (std::uint32_t i = 0; i < arr->size(); ++i) {
				const auto& e = (*arr)[i];
				out.emplace_back(e.IsString() ? std::string(e.GetString()) : std::string());
			}
			return out;
		}
		std::vector<double> NumberArray(const RE::BSScript::Variable* a_v, bool a_int)
		{
			std::vector<double> out;
			if (!a_v || !a_v->IsArray()) {
				return out;
			}
			auto arr = a_v->GetArray();
			if (!arr) {
				return out;
			}
			for (std::uint32_t i = 0; i < arr->size(); ++i) {
				const auto& e = (*arr)[i];
				out.push_back(a_int ? static_cast<double>(e.GetSInt()) : static_cast<double>(e.GetFloat()));
			}
			return out;
		}

		// ---------------------------------------------------------------- SkyUI's config manager
		std::mutex g_lock;  // one MCM job at a time
		Obj        g_manager;

		bool Manager(Obj& a_out, std::string& a_error)
		{
			if (g_manager) {
				a_out = g_manager;
				return true;
			}
			Obj found;
			Util::RunOnMain([&found] {
				auto* vm = VM::GetSingleton();
				auto* dh = RE::TESDataHandler::GetSingleton();
				if (!vm || !dh) {
					return;
				}
				auto* policy = vm->GetObjectHandlePolicy();
				if (!policy) {
					return;
				}
				for (auto* q : dh->GetFormArray<RE::TESQuest>()) {
					if (!q) {
						continue;
					}
					const auto h = policy->GetHandleForObject(RE::FormType::Quest, q);
					Obj        o;
					if (vm->FindBoundObject(h, "SKI_ConfigManager", o) && o) {
						found = o;
						return;
					}
				}
			});
			if (!found) {
				a_error = "SkyUI's MCM manager was not found (is SkyUI installed and a save loaded?)";
				return false;
			}
			g_manager = found;
			a_out = found;
			return true;
		}

		struct Config
		{
			std::string              name;   // as registered (often a translation key like "$HT_ModName")
			std::string              shown;  // what the player sees
			Obj                      obj;
			std::vector<std::string> pages;       // as registered: what SetPage takes
			std::vector<std::string> pagesShown;  // what the player sees
		};

		// Menu Maid 2 (Nexus 67556) replaces SkyUI's SKI_ConfigManager script. SkyUI's own _modConfigs / _modNames then
		// only hold what Menu Maid syncs into them (the page it shows, at most 128), and its RegisterMod answers -2 while
		// the manager is in its BUSY state, which with Menu Maid it often is: in Tony's game 109 of 131 MCMs had config
		// id -2 and Menu Maid's DLL had 0 registered, yet the MCM menu showed them (NFF among them) - Menu Maid's DLL
		// finds the MCM scripts by itself and opens them through MenuMaid2.ModSelect. So with Menu Maid the config id says
		// nothing: every MCM script on a running quest is a menu the player can open.
		bool MenuMaid() { return GetModuleHandleW(L"MenuMaid2.dll") != nullptr; }

		// MCM scripts attached to running quests that are not in SkyUI's lists; main thread only
		void AddMenuMaidConfigs(std::vector<Config>& a_out)
		{
			auto* vm = VM::GetSingleton();
			auto* dh = RE::TESDataHandler::GetSingleton();
			if (!vm || !dh) {
				return;
			}
			auto* policy = vm->GetObjectHandlePolicy();
			if (!policy) {
				return;
			}
			std::set<const RE::BSScript::Object*> have;
			for (const auto& c : a_out) {
				have.insert(c.obj.get());
			}
			for (auto* q : dh->GetFormArray<RE::TESQuest>()) {
				if (!q) {
					continue;
				}
				const auto       h = policy->GetHandleForObject(RE::FormType::Quest, q);
				std::vector<Obj> objs;
				{
					RE::BSSpinLockGuard guard(vm->attachedScriptsLock);
					if (auto it = vm->attachedScripts.find(h); it != vm->attachedScripts.end()) {
						for (auto& a : it->second) {
							if (auto* o = a.get()) {
								objs.emplace_back(o);
							}
						}
					}
				}
				for (auto& o : objs) {
					if (have.contains(o.get())) {
						continue;
					}
					bool base = false;
					for (auto* t = o->GetTypeInfo(); t; t = t->GetParent()) {
						if (t->GetName() && Util::Lower(t->GetName()) == "ski_configbase") {
							base = true;
							break;
						}
					}
					if (!base) {
						continue;
					}
					if (!q->IsRunning()) {
						continue;  // a stopped quest's MCM does not work: mcm_missing reports it
					}
					const auto* name = o->GetProperty("ModName");
					if (!name || !name->IsString() || std::string(name->GetString()).empty()) {
						continue;
					}
					Config c;
					c.obj = o;
					c.name = name->GetString();
					c.pages = StringArray(o->GetProperty("Pages"));
					c.shown = Util::Translate(c.name);
					for (const auto& pg : c.pages) {
						c.pagesShown.push_back(Util::Translate(pg));
					}
					have.insert(o.get());
					a_out.push_back(std::move(c));
				}
			}
		}

		bool Configs(std::vector<Config>& a_out, std::string& a_error)
		{
			Obj mgr;
			if (!Manager(mgr, a_error)) {
				return false;
			}
			a_out.clear();
			Util::RunOnMain([&] {
				const auto names = StringArray(mgr->GetVariable("_modNames"));
				const auto* cfgs = mgr->GetVariable("_modConfigs");
				if (!cfgs || !cfgs->IsArray()) {
					return;
				}
				auto arr = cfgs->GetArray();
				for (std::uint32_t i = 0; arr && i < arr->size(); ++i) {
					const auto& e = (*arr)[i];
					if (!e.IsObject()) {
						continue;
					}
					auto o = e.GetObject();
					if (!o) {
						continue;
					}
					Config c;
					c.obj = o;
					c.name = i < names.size() ? names[i] : std::string();
					if (c.name.empty()) {
						continue;
					}
					c.pages = StringArray(o->GetProperty("Pages"));
					c.shown = Util::Translate(c.name);
					for (const auto& pg : c.pages) {
						c.pagesShown.push_back(Util::Translate(pg));
					}
					a_out.push_back(std::move(c));
				}
				if (MenuMaid()) {
					AddMenuMaidConfigs(a_out);
				}
			});
			if (a_out.empty()) {
				a_error = "no MCM menus are registered yet (they register a little after a save loads)";
				return false;
			}
			static std::size_t logged = 0;
			if (logged != a_out.size()) {
				logged = a_out.size();
				std::string list;
				for (const auto& c : a_out) {
					list += "\n  " + c.name + (c.shown != c.name ? " = " + c.shown : "") + " (" + std::to_string(c.pages.size()) + " pages)";
				}
				spdlog::info("MCM: {} menus registered{}:{}", a_out.size(), MenuMaid() ? " (SkyUI and Menu Maid 2)" : " with SkyUI", list);
			}
			return true;
		}

		bool FindConfig(const std::string& a_mod, Config& a_out, std::string& a_error)
		{
			std::vector<Config> all;
			if (!Configs(all, a_error)) {
				return false;
			}
			const auto           want = Util::Lower(Util::Trim(a_mod));
			std::vector<Config*> partial;
			for (auto& c : all) {
				if (Util::Lower(c.name) == want || Util::Lower(c.shown) == want) {
					a_out = c;
					return true;
				}
				if (Util::Lower(c.name).find(want) != std::string::npos || Util::Lower(c.shown).find(want) != std::string::npos) {
					partial.push_back(&c);
				}
			}
			if (partial.size() == 1) {
				a_out = *partial.front();
				return true;
			}
			a_error = partial.empty() ? "no MCM named \"" + a_mod + "\"" : "more than one MCM matches \"" + a_mod + "\": use the exact name";
			return false;
		}

		bool PageIndex(const Config& a_c, const std::string& a_page, std::string& a_name, int& a_index, std::string& a_error)
		{
			if (a_c.pages.empty() || a_page.empty()) {
				a_name.clear();
				a_index = -1;
				if (!a_c.pages.empty() && a_page.empty()) {
					a_error = a_c.shown + " has pages: name one";
					return false;
				}
				return true;
			}
			const auto want = Util::Lower(Util::Trim(a_page));
			for (std::size_t i = 0; i < a_c.pages.size(); ++i) {
				if (Util::Lower(a_c.pages[i]) == want || Util::Lower(a_c.pagesShown[i]) == want) {
					a_name = a_c.pages[i];
					a_index = static_cast<int>(i);
					return true;
				}
			}
			for (std::size_t i = 0; i < a_c.pages.size(); ++i) {
				if (Util::Lower(a_c.pagesShown[i]).find(want) != std::string::npos) {
					a_name = a_c.pages[i];
					a_index = static_cast<int>(i);
					return true;
				}
			}
			a_error = a_c.shown + " has no page \"" + a_page + "\"";
			return false;
		}

		struct Buffers
		{
			std::vector<double>      flags;
			std::vector<std::string> text, str, state;
			std::vector<double>      num;
		};
		Buffers ReadBuffers(const Obj& a_o)
		{
			Buffers b;
			Util::RunOnMain([&] {
				b.flags = NumberArray(a_o->GetVariable("_optionFlagsBuf"), true);
				b.text = StringArray(a_o->GetVariable("_textBuf"));
				b.str = StringArray(a_o->GetVariable("_strValueBuf"));
				b.num = NumberArray(a_o->GetVariable("_numValueBuf"), false);
			});
			return b;
		}

		std::string Hex(int a_c)
		{
			char b[16];
			std::snprintf(b, sizeof(b), "#%06X", a_c & 0xFFFFFF);
			return b;
		}

		std::string ValueText(int a_type, const std::string& a_str, double a_num)
		{
			switch (a_type) {
			case kTypeToggle: return a_num != 0 ? "on" : "off";
			case kTypeText: return Util::Translate(a_str);
			case kTypeSlider: {
				// the string is the display format, e.g. "{1} sec" or "{0}%"
				std::string f = a_str.empty() ? "{0}" : a_str;
				const auto  b = f.find('{');
				const auto  e = f.find('}', b == std::string::npos ? 0 : b);
				if (b != std::string::npos && e != std::string::npos) {
					int  decimals = std::atoi(f.substr(b + 1, e - b - 1).c_str());
					char num[64];
					std::snprintf(num, sizeof(num), "%.*f", std::clamp(decimals, 0, 6), a_num);
					f = f.substr(0, b) + num + f.substr(e + 1);
					return f;
				}
				return Util::Num(a_num);
			}
			case kTypeMenu: return Util::Translate(a_str);
			case kTypeColor: return Hex(static_cast<int>(a_num));
			case kTypeKeymap: return static_cast<int>(a_num) < 0 ? std::string("(none)") : "key code " + std::to_string(static_cast<int>(a_num));
			default: return {};
			}
		}

		// ---------------------------------------------------------------- the choices of a menu option
		std::atomic<bool>        g_capture{ false };
		std::mutex               g_capLock;
		std::vector<std::string> g_captured;

		void InvokeStringA(RE::StaticFunctionTag*, RE::BSFixedString a_menu, RE::BSFixedString a_target, std::vector<RE::BSFixedString> a_args)
		{
			const std::string menu = a_menu.c_str() ? a_menu.c_str() : "";
			const std::string target = a_target.c_str() ? a_target.c_str() : "";
			if (g_capture && menu == "Journal Menu" && target.ends_with(".setMenuDialogOptions")) {
				std::scoped_lock l(g_capLock);
				g_captured.clear();
				for (const auto& s : a_args) {
					g_captured.emplace_back(Util::Translate(s.c_str() ? s.c_str() : ""));
				}
				return;
			}
			// everything else: what SKSE's own UI.InvokeStringA does (queued for the UI thread)
			if (menu.empty() || target.empty()) {
				return;
			}
			std::vector<std::string> args;
			args.reserve(a_args.size());
			for (const auto& s : a_args) {
				args.emplace_back(s.c_str() ? s.c_str() : "");
			}
			auto task = SKSE::GetTaskInterface();
			if (!task) {
				return;
			}
			task->AddUITask([menu, target, args = std::move(args)]() {
				auto* ui = RE::UI::GetSingleton();
				if (!ui) {
					return;
				}
				auto view = ui->GetMovieView(menu);
				if (!view) {
					return;
				}
				std::vector<RE::GFxValue> values(args.size());
				for (std::size_t i = 0; i < args.size(); ++i) {
					values[i].SetString(args[i].c_str());
				}
				view->Invoke(target.c_str(), nullptr, values.data(), static_cast<std::uint32_t>(values.size()));
			});
		}

		struct Session
		{
			Config      cfg;
			std::string page;
			int         pageIndex = -1;
			Buffers     buf;
		};

		// opens the mod's MCM and its page (as the Journal menu does)
		bool Open(Session& s, std::string& a_error)
		{
			if (!Call(s.cfg.obj, "OpenConfig", RE::MakeFunctionArguments(), a_error)) {
				return false;
			}
			if (s.pageIndex >= 0) {
				if (!Call(s.cfg.obj, "SetPage", RE::MakeFunctionArguments(RE::BSFixedString(s.page), static_cast<std::int32_t>(s.pageIndex)), a_error)) {
					return false;
				}
			}
			s.buf = ReadBuffers(s.cfg.obj);
			return true;
		}
		void Close(Session& s)
		{
			std::string ignore;
			Call(s.cfg.obj, "CloseConfig", RE::MakeFunctionArguments(), ignore);
		}

		int TypeAt(const Buffers& b, int i) { return i < static_cast<int>(b.flags.size()) ? static_cast<int>(b.flags[static_cast<std::size_t>(i)]) % 0x100 : 0; }
		int FlagsAt(const Buffers& b, int i) { return i < static_cast<int>(b.flags.size()) ? static_cast<int>(b.flags[static_cast<std::size_t>(i)]) / 0x100 : 0; }
		std::string At(const std::vector<std::string>& v, int i) { return i < static_cast<int>(v.size()) ? v[static_cast<std::size_t>(i)] : std::string(); }
		double At(const std::vector<double>& v, int i) { return i < static_cast<int>(v.size()) ? v[static_cast<std::size_t>(i)] : 0.0; }

		bool MenuChoices(Session& s, int a_i, std::vector<std::string>& a_out, int& a_current, std::string& a_error)
		{
			{
				std::scoped_lock l(g_capLock);
				g_captured.clear();
			}
			g_capture = true;
			const bool ok = Call(s.cfg.obj, "RequestMenuDialogData", RE::MakeFunctionArguments(static_cast<std::int32_t>(a_i)), a_error);
			g_capture = false;
			if (!ok) {
				return false;
			}
			{
				std::scoped_lock l(g_capLock);
				a_out = g_captured;
			}
			std::vector<double> params;
			Util::RunOnMain([&] { params = NumberArray(s.cfg.obj->GetVariable("_menuParams"), true); });
			a_current = params.empty() ? -1 : static_cast<int>(params[0]);
			return true;
		}

		bool SliderParams(Session& s, int a_i, std::vector<double>& a_out, std::string& a_error)
		{
			if (!Call(s.cfg.obj, "RequestSliderDialogData", RE::MakeFunctionArguments(static_cast<std::int32_t>(a_i)), a_error)) {
				return false;
			}
			Util::RunOnMain([&] { a_out = NumberArray(s.cfg.obj->GetVariable("_sliderParams"), false); });
			return true;  // start, default, min, max, interval
		}

		// the options on the page now in the buffers (no slider ranges or menu choices)
		std::vector<OptionInfo> Options(const Buffers& a_b)
		{
			std::vector<OptionInfo> out;
			for (int i = 0; i < static_cast<int>(a_b.flags.size()); ++i) {
				const int type = TypeAt(a_b, i);
				const int flags = FlagsAt(a_b, i);
				if (type == kTypeEmpty || (flags & kFlagHidden)) {
					continue;
				}
				OptionInfo o;
				o.index = i;
				o.type = TypeName(type);
				o.text = Util::Translate(At(a_b.text, i));
				o.value = ValueText(type, At(a_b.str, i), At(a_b.num, i));
				o.disabled = (flags & kFlagDisabled) != 0;
				out.push_back(std::move(o));
			}
			return out;
		}

		// what every MCM page shows, read once per game session for mcm_search ("mod|page", as the player sees them)
		std::mutex                                     g_cacheLock;
		std::map<std::string, std::vector<OptionInfo>> g_cache;

		std::string CacheKey(const std::string& a_mod, const std::string& a_page) { return a_mod + "|" + a_page; }

		void Forget(const std::string& a_mod)
		{
			std::scoped_lock l(g_cacheLock);
			for (auto it = g_cache.begin(); it != g_cache.end();) {
				it = it->first.rfind(a_mod + "|", 0) == 0 ? g_cache.erase(it) : std::next(it);
			}
		}

		bool Prepare(const std::string& a_mod, const std::string& a_page, Session& s, std::string& a_error)
		{
			if (!FindConfig(a_mod, s.cfg, a_error)) {
				return false;
			}
			return PageIndex(s.cfg, a_page, s.page, s.pageIndex, a_error);
		}
	}

	bool Mods(std::vector<ModInfo>& a_out, std::string& a_error)
	{
		std::scoped_lock    l(g_lock);
		std::vector<Config> all;
		if (!Configs(all, a_error)) {
			return false;
		}
		a_out.clear();
		for (auto& c : all) {
			a_out.push_back({ c.shown, c.pagesShown });
		}
		std::sort(a_out.begin(), a_out.end(), [](const ModInfo& a, const ModInfo& b) { return Util::Lower(a.name) < Util::Lower(b.name); });
		return true;
	}

	bool ReadPage(const std::string& a_mod, const std::string& a_page, bool a_details, std::vector<OptionInfo>& a_out, std::string& a_error)
	{
		std::scoped_lock l(g_lock);
		Session          s;
		if (!Prepare(a_mod, a_page, s, a_error)) {
			return false;
		}
		Util::PapyrusWindow papyrus;
		if (!Open(s, a_error)) {
			Close(s);
			return false;
		}
		a_out = Options(s.buf);
		{
			std::scoped_lock l(g_cacheLock);
			g_cache[CacheKey(s.cfg.shown, s.pageIndex >= 0 ? s.cfg.pagesShown[static_cast<std::size_t>(s.pageIndex)] : std::string())] = a_out;
		}
		if (a_details) {
			for (auto& o : a_out) {
				if (o.disabled) {
					continue;
				}
				std::string err;
				if (o.type == "slider") {
					std::vector<double> p;
					if (SliderParams(s, o.index, p, err) && p.size() >= 5) {
						o.range = Util::Num(p[2]) + " to " + Util::Num(p[3]) + ", step " + Util::Num(p[4]) + ", default " + Util::Num(p[1]);
					}
				} else if (o.type == "menu") {
					int cur = -1;
					MenuChoices(s, o.index, o.choices, cur, err);
				}
			}
		}
		Close(s);
		spdlog::info("MCM: read {} / {} ({} options)", s.cfg.shown, Util::Translate(s.page), a_out.size());
		return true;
	}

	bool Set(const std::string& a_mod, const std::string& a_page, int a_option, const std::string& a_value, std::string& a_result)
	{
		std::scoped_lock l(g_lock);
		Session          s;
		if (!Prepare(a_mod, a_page, s, a_result)) {
			return false;
		}
		Util::PapyrusWindow papyrus;
		if (!Open(s, a_result)) {
			Close(s);
			return false;
		}
		const int i = a_option;
		const int type = TypeAt(s.buf, i);
		const int flags = FlagsAt(s.buf, i);
		auto      fail = [&](std::string why) {
            Close(s);
            a_result = std::move(why);
            return false;
		};
		if (i < 0 || i >= static_cast<int>(s.buf.flags.size()) || type == kTypeEmpty || type == kTypeHeader) {
			return fail("option " + std::to_string(i) + " is not a setting on this page: read the page again");
		}
		if (flags & kFlagDisabled) {
			return fail("this option is greyed out in the MCM right now (the mod does not allow changing it at the moment)");
		}
		const std::string before = ValueText(type, At(s.buf.str, i), At(s.buf.num, i));
		std::string       err;
		bool              ok = true;
		switch (type) {
		case kTypeToggle: {
			const auto v = Util::Lower(Util::Trim(a_value));
			const bool want = v == "on" || v == "true" || v == "1" || v == "yes" || v == "enabled" || v == "enable";
			const bool wantOff = v == "off" || v == "false" || v == "0" || v == "no" || v == "disabled" || v == "disable";
			if (!want && !wantOff) {
				return fail("a toggle needs on or off");
			}
			if ((At(s.buf.num, i) != 0) != want) {
				ok = Call(s.cfg.obj, "SelectOption", RE::MakeFunctionArguments(static_cast<std::int32_t>(i)), err);
			}
			break;
		}
		case kTypeText:
			// a text option acts like a button: selecting it does what the mod does on a click
			ok = Call(s.cfg.obj, "SelectOption", RE::MakeFunctionArguments(static_cast<std::int32_t>(i)), err);
			break;
		case kTypeSlider: {
			char*        end = nullptr;
			const double d = std::strtod(Util::Trim(a_value).c_str(), &end);
			if (!end || *end != '\0' || Util::Trim(a_value).empty()) {
				return fail("a slider needs a number");
			}
			std::vector<double> p;
			if (!SliderParams(s, i, p, err)) {
				ok = false;
				break;
			}
			if (p.size() >= 4 && (p[2] != 0 || p[3] != 0) && (d < p[2] || d > p[3])) {
				return fail("out of range: this slider goes from " + Util::Num(p[2]) + " to " + Util::Num(p[3]));
			}
			ok = Call(s.cfg.obj, "SetSliderValue", RE::MakeFunctionArguments(static_cast<float>(d)), err);
			break;
		}
		case kTypeMenu: {
			std::vector<std::string> choices;
			int                      cur = -1;
			if (!MenuChoices(s, i, choices, cur, err)) {
				ok = false;
				break;
			}
			int        pick = -1;
			const auto want = Util::Lower(Util::Trim(a_value));
			for (std::size_t k = 0; k < choices.size(); ++k) {
				if (Util::Lower(choices[k]) == want) {
					pick = static_cast<int>(k);
				}
			}
			if (pick < 0) {
				char*      end = nullptr;
				const long n = std::strtol(want.c_str(), &end, 10);
				if (end && *end == '\0' && !want.empty() && n >= 0 && n < static_cast<long>(choices.size())) {
					pick = static_cast<int>(n);
				}
			}
			if (pick < 0) {
				std::string list;
				for (const auto& c : choices) {
					list += (list.empty() ? "" : ", ") + c;
				}
				return fail("not one of the choices: " + (list.empty() ? std::string("(the mod gave no list)") : list));
			}
			ok = Call(s.cfg.obj, "SetMenuIndex", RE::MakeFunctionArguments(static_cast<std::int32_t>(pick)), err);
			break;
		}
		case kTypeColor: {
			auto t = Util::Trim(a_value);
			if (!t.empty() && t[0] == '#') {
				t.erase(0, 1);
			}
			if (t.size() != 6) {
				return fail("a color needs to look like #FF8800");
			}
			const int c = static_cast<int>(std::strtol(t.c_str(), nullptr, 16));
			if (!Call(s.cfg.obj, "RequestColorDialogData", RE::MakeFunctionArguments(static_cast<std::int32_t>(i)), err)) {
				ok = false;
				break;
			}
			ok = Call(s.cfg.obj, "SetColorValue", RE::MakeFunctionArguments(static_cast<std::int32_t>(c)), err);
			break;
		}
		case kTypeKeymap: {
			char*      end = nullptr;
			const auto t = Util::Trim(a_value);
			const long code = std::strtol(t.c_str(), &end, 0);
			if (!end || *end != '\0' || t.empty()) {
				return fail("a key needs its DirectInput key code (for example 35 for H, -1 for none)");
			}
			ok = Call(s.cfg.obj, "RemapKey", RE::MakeFunctionArguments(static_cast<std::int32_t>(i), static_cast<std::int32_t>(code), RE::BSFixedString(""), RE::BSFixedString("")), err);
			break;
		}
		default:
			return fail("this kind of option cannot be set");
		}
		if (!ok) {
			return fail(err);
		}
		// read the page again: what the mod shows now
		std::string after = "?";
		if (s.pageIndex >= 0) {
			std::string e2;
			if (Call(s.cfg.obj, "SetPage", RE::MakeFunctionArguments(RE::BSFixedString(s.page), static_cast<std::int32_t>(s.pageIndex)), e2)) {
				s.buf = ReadBuffers(s.cfg.obj);
			}
		} else {
			std::string e2;
			if (Call(s.cfg.obj, "SetPage", RE::MakeFunctionArguments(RE::BSFixedString(""), static_cast<std::int32_t>(-1)), e2)) {
				s.buf = ReadBuffers(s.cfg.obj);
			}
		}
		if (i < static_cast<int>(s.buf.flags.size())) {
			after = ValueText(TypeAt(s.buf, i), At(s.buf.str, i), At(s.buf.num, i));
		}
		Close(s);
		Forget(s.cfg.shown);
		a_result = "done: \"" + Util::Translate(At(s.buf.text, i)) + "\" was " + before + ", now shows " + after;
		spdlog::info("MCM: {} / {} option {} -> {} ({})", s.cfg.name, s.page, i, a_value, a_result);
		return true;
	}

	bool Search(const std::vector<std::string>& a_terms, std::vector<Hit>& a_out, bool& a_complete, std::string& a_error)
	{
		std::scoped_lock    l(g_lock);
		std::vector<Config> all;
		if (!Configs(all, a_error)) {
			return false;
		}
		std::vector<std::string> terms;
		for (const auto& t : a_terms) {
			const auto x = Util::Lower(Util::Trim(t));
			if (!x.empty()) {
				terms.push_back(x);
			}
		}
		if (terms.empty()) {
			a_error = "nothing to search for";
			return false;
		}
		const auto matches = [&](const std::string& a_text) {
			const auto low = Util::Lower(a_text);
			return std::any_of(terms.begin(), terms.end(), [&](const std::string& t) { return low.find(t) != std::string::npos; });
		};

		a_out.clear();
		a_complete = true;
		const auto                          deadline = std::chrono::steady_clock::now() + 150s;
		std::optional<Util::PapyrusWindow> papyrus;
		for (auto& c : all) {
			std::vector<std::pair<std::string, int>> pages;  // shown name, index (-1: a menu without pages)
			if (c.pages.empty()) {
				pages.emplace_back(std::string(), -1);
			}
			for (std::size_t i = 0; i < c.pages.size(); ++i) {
				pages.emplace_back(c.pagesShown[i], static_cast<int>(i));
			}
			// the mod's or a page's own name
			for (const auto& [shown, idx] : pages) {
				if (matches(c.shown) || (!shown.empty() && matches(shown))) {
					a_out.push_back({ c.shown, shown, {}, true });
				}
			}
			// the options: from the cache, else read now (one OpenConfig per mod)
			bool opened = false;
			for (const auto& [shown, idx] : pages) {
				std::vector<OptionInfo> opts;
				bool                    have = false;
				{
					std::scoped_lock cl(g_cacheLock);
					if (auto it = g_cache.find(CacheKey(c.shown, shown)); it != g_cache.end()) {
						opts = it->second;
						have = true;
					}
				}
				if (!have) {
					if (std::chrono::steady_clock::now() > deadline) {
						a_complete = false;
						continue;
					}
					if (!papyrus) {
						papyrus.emplace();
					}
					std::string err;
					if (!opened) {
						if (!Call(c.obj, "OpenConfig", RE::MakeFunctionArguments(), err, 10s)) {
							spdlog::warn("MCM search: {} did not open: {}", c.shown, err);
							break;
						}
						opened = true;
					}
					if (idx >= 0 && !Call(c.obj, "SetPage", RE::MakeFunctionArguments(RE::BSFixedString(c.pages[static_cast<std::size_t>(idx)]), static_cast<std::int32_t>(idx)), err, 10s)) {
						spdlog::warn("MCM search: {} / {} did not open: {}", c.shown, shown, err);
						continue;
					}
					opts = Options(ReadBuffers(c.obj));
					std::scoped_lock cl(g_cacheLock);
					g_cache[CacheKey(c.shown, shown)] = opts;
				}
				for (const auto& o : opts) {
					if (o.type != "header" && (matches(o.text) || matches(o.value))) {
						a_out.push_back({ c.shown, shown, o, false });
					}
				}
			}
			if (opened) {
				std::string ignore;
				Call(c.obj, "CloseConfig", RE::MakeFunctionArguments(), ignore, 10s);
			}
		}
		spdlog::info("MCM search: {} hits{}", a_out.size(), a_complete ? "" : " (time ran out: not every page was read)");
		return true;
	}

	namespace
	{
		bool DerivesFromConfigBase(const RE::BSScript::ObjectTypeInfo* a_type, std::string& a_script)
		{
			a_script = a_type && a_type->GetName() ? a_type->GetName() : "";
			for (auto* t = a_type; t; t = t->GetParent()) {
				if (t->GetName() && Util::Lower(t->GetName()) == "ski_configbase") {
					return true;
				}
			}
			return false;
		}

		std::string QuestName(RE::TESQuest* a_q)
		{
			std::string n = a_q->GetFormEditorID() ? a_q->GetFormEditorID() : "";
			if (n.empty() && a_q->GetName() && *a_q->GetName()) {
				n = a_q->GetName();
			}
			char id[16];
			std::snprintf(id, sizeof(id), "%08X", a_q->GetFormID());
			return n.empty() ? std::string(id) : n + " (" + id + ")";
		}
	}

	bool UsesMenuMaid() { return MenuMaid(); }

	bool Unregistered(std::vector<Orphan>& a_out, std::string& a_error)
	{
		std::scoped_lock    l(g_lock);
		std::vector<Config> all;
		std::string         ignore;
		Configs(all, ignore);  // empty is fine: then every MCM script is unlisted
		std::set<const RE::BSScript::Object*> listed;
		for (const auto& c : all) {
			listed.insert(c.obj.get());
		}
		a_out.clear();
		const bool ran = Util::RunOnMain([&] {
			auto* vm = VM::GetSingleton();
			auto* dh = RE::TESDataHandler::GetSingleton();
			if (!vm || !dh) {
				return;
			}
			auto* policy = vm->GetObjectHandlePolicy();
			for (auto* q : dh->GetFormArray<RE::TESQuest>()) {
				if (!q) {
					continue;
				}
				const auto                h = policy->GetHandleForObject(RE::FormType::Quest, q);
				std::vector<Obj>          objs;
				{
					RE::BSSpinLockGuard guard(vm->attachedScriptsLock);
					if (auto it = vm->attachedScripts.find(h); it != vm->attachedScripts.end()) {
						for (auto& a : it->second) {
							if (auto* o = a.get()) {
								objs.emplace_back(o);
							}
						}
					}
				}
				for (auto& o : objs) {
					std::string script;
					if (!DerivesFromConfigBase(o->GetTypeInfo(), script) || listed.contains(o.get())) {
						continue;
					}
					Orphan x;
					x.formID = q->GetFormID();
					x.quest = QuestName(q);
					x.plugin = q->GetFile(0) ? std::string(q->GetFile(0)->GetFilename()) : std::string("?");
					x.script = script;
					const auto names = o->GetProperty("ModName");
					x.modName = names && names->IsString() ? Util::Translate(std::string(names->GetString())) : std::string();
					if (const auto* id = o->GetVariable("_configID")) {
						x.configID = id->GetSInt();
					}
					x.running = q->IsRunning();
					a_out.push_back(std::move(x));
				}
			}
		});
		if (!ran) {
			a_error = "the game did not answer in time";
			return false;
		}
		spdlog::info("MCM: {} MCM scripts are loaded but not listed by SkyUI", a_out.size());
		for (const auto& o : a_out) {
			spdlog::info("  {} [{}] in {}: {} ({}, config id {})", o.modName, o.script, o.plugin, o.quest, o.running ? "running" : "NOT running", o.configID);
		}
		return true;
	}

	bool Revive(std::uint32_t a_questFormID, std::string& a_result)
	{
		std::vector<Orphan> orphans;
		std::string         err;
		if (!Unregistered(orphans, err)) {
			a_result = err;
			return false;
		}
		const auto it = std::find_if(orphans.begin(), orphans.end(), [&](const Orphan& o) { return o.formID == a_questFormID; });
		if (it == orphans.end()) {
			a_result = "that quest has no unlisted MCM (maybe it is listed now)";
			return false;
		}
		const Orphan target = *it;
		bool         started = false;
		{
			std::scoped_lock l(g_lock);
			Util::PapyrusWindow papyrus;
			if (!target.running) {
				Util::RunOnMain([&] {
					if (auto* q = RE::TESForm::LookupByID<RE::TESQuest>(a_questFormID)) {
						started = q->Start();
					}
				});
				if (!started) {
					a_result = "the quest " + target.quest + " would not start";
					return false;
				}
			} else {
				// the script registers with SkyUI when it hears SkyUI's "ready" call: have it listen again
				Obj obj;
				Util::RunOnMain([&] {
					auto* vm = VM::GetSingleton();
					auto* q = RE::TESForm::LookupByID<RE::TESQuest>(a_questFormID);
					if (!vm || !q) {
						return;
					}
					const auto          h = vm->GetObjectHandlePolicy()->GetHandleForObject(RE::FormType::Quest, q);
					RE::BSSpinLockGuard guard(vm->attachedScriptsLock);
					if (auto f = vm->attachedScripts.find(h); f != vm->attachedScripts.end()) {
						for (auto& a : f->second) {
							std::string script;
							if (auto* o = a.get(); o && DerivesFromConfigBase(o->GetTypeInfo(), script)) {
								obj = Obj(o);
							}
						}
					}
				});
				if (!obj || !Call(obj, "OnGameReload", RE::MakeFunctionArguments(), err)) {
					a_result = "could not make " + target.quest + " register again: " + err;
					return false;
				}
			}
			// SkyUI calls "ready" every 30 seconds; wait for the menu to show up in its list
			for (int i = 0; i < 40; ++i) {
				std::this_thread::sleep_for(1s);
				std::vector<Config> all;
				std::string         ignore;
				if (Configs(all, ignore) && std::any_of(all.begin(), all.end(), [&](const Config& c) {
						return c.obj && c.obj->GetTypeInfo() && target.script == c.obj->GetTypeInfo()->GetName();
					})) {
					Forget(target.modName);
					a_result = (started ? "started the quest; " : "") + std::string("the MCM \"") + target.modName + "\" is listed now";
					return true;
				}
			}
		}
		a_result = (started ? "started the quest, but " : "") + std::string("SkyUI has not listed \"") + target.modName +
		           "\" after 40 seconds: save and load the game, then check again";
		return false;
	}

	bool RegisterPapyrus(RE::BSScript::IVirtualMachine* a_vm)
	{
		if (!a_vm) {
			return false;
		}
		a_vm->RegisterFunction("InvokeStringA", "UI", InvokeStringA, true);
		spdlog::info("MCM: UI.InvokeStringA registered (reads MCM menu choices)");
		return true;
	}
}
