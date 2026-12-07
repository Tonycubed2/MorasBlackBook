#include "PCH.h"
#include "F1.h"

#include <MinHook.h>

// How it works (see F1.h). The framework's exports are cimgui functions (extern "C", the x64 calling convention), the
// same ones every F1 page calls through SKSEMenuFramework.h. MinHook puts a jump at the start of each one, so even
// mods that keep the function address from GetProcAddress come through here. Outside Mora's Black Book's own
// scanning (t_tr == nullptr) every hook just calls the original: other pages draw exactly as before.

namespace F1
{
	namespace
	{
		// ------------------------------------------------------------------ ImGui types as cimgui passes them
		struct V2
		{
			float x, y;
		};
		struct V4
		{
			float x, y, z, w;
		};
		constexpr int kCondAlways = 1 << 0;           // ImGuiCond_Always
		constexpr int kTabSetSelected = 1 << 1;       // ImGuiTabItemFlags_SetSelected
		constexpr int kTreeNoPushOnOpen = 1 << 3;     // ImGuiTreeNodeFlags_NoTreePushOnOpen
		constexpr int kWinNoScrollbar = 1 << 3;       // ImGuiWindowFlags_NoScrollbar
		constexpr int kWinNoScrollWithMouse = 1 << 4; // ImGuiWindowFlags_NoScrollWithMouse
		constexpr int kWinNoNav = (1 << 16) | (1 << 17);  // ImGuiWindowFlags_NoNavInputs | NoNavFocus

		// ------------------------------------------------------------------ the pages other mods add
		struct Section
		{
			std::string    path;
			RenderFunction fn = nullptr;
			bool           bad = false;  // crashed once while scanned: never scanned again this session
		};
		std::mutex           g_secLock;
		std::vector<Section> g_sections;
		RenderFunction       g_own = nullptr;
		HMODULE              g_module = nullptr;
		std::atomic<bool>    g_ready{ false };
		std::string          g_status = "not started";

		// ------------------------------------------------------------------ one walk through one page
		struct Ctx
		{
			bool        tab;  // tab item (else tree node)
			std::string label;
		};
		struct Traverse
		{
			int                        page = -1;
			std::vector<Ctx>           ctx;
			std::vector<int>           tabPath;    // index of each open tab item, outermost first
			std::vector<int>           bars;       // tab items seen so far in each open tab bar
			std::string                header, sep, lastText;
			std::map<std::string, int> occurrences;
		};
		thread_local Traverse* t_tr = nullptr;

		enum class Mode
		{
			kScan,
			kApply
		};
		Mode g_mode = Mode::kScan;
		int  g_pass = 0;        // scan: the tab index every tab bar is asked to show
		int  g_maxTabs = 0;     // scan: the most tabs one bar had

		struct Record
		{
			Option           opt;
			std::vector<int> tabPath;
			int              section = -1;
		};
		std::map<std::string, Record> g_found;  // this scan, by key

		struct Target
		{
			std::string      key;
			std::vector<int> tabPath;
			std::string      value;
			bool             done = false;
			bool             ok = false;
			std::string      result;
			bool             haveNew = false;
			std::string      newValue;
		} g_target;

		// stable numbers for the AI (key -> id) for the whole session
		std::mutex                   g_idLock;
		std::map<std::string, int>   g_ids;
		std::map<int, Record>        g_last;  // the last scan, by id

		int IdFor(const std::string& a_key)
		{
			std::scoped_lock l(g_idLock);
			auto             it = g_ids.find(a_key);
			if (it != g_ids.end()) {
				return it->second;
			}
			const int id = static_cast<int>(g_ids.size()) + 1;
			g_ids.emplace(a_key, id);
			return id;
		}

		// ------------------------------------------------------------------ text helpers
		std::string Display(const char* a_label)
		{
			if (!a_label) {
				return {};
			}
			std::string s = a_label;
			const auto  p = s.find("##");
			if (p != std::string::npos) {
				s.resize(p);
			}
			while (!s.empty() && (s.back() == ' ' || s.back() == ':')) {
				s.pop_back();
			}
			return s;
		}

		std::string Fmt(const char* a_fmt, va_list a_args)
		{
			if (!a_fmt) {
				return {};
			}
			va_list copy;
			va_copy(copy, a_args);
			const int n = std::vsnprintf(nullptr, 0, a_fmt, copy);
			va_end(copy);
			if (n <= 0) {
				return {};
			}
			std::string out(static_cast<std::size_t>(n) + 1, '\0');
			std::vsnprintf(out.data(), out.size(), a_fmt, a_args);
			out.resize(static_cast<std::size_t>(n));
			return out;
		}

		std::string Num(double a_v)
		{
			char b[64];
			std::snprintf(b, sizeof(b), "%g", a_v);
			return b;
		}

		std::string Lower(std::string s)
		{
			for (auto& c : s) {
				c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			}
			return s;
		}

		std::string Trim(std::string s)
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

		bool ParseBool(const std::string& a_s, bool& a_out)
		{
			const auto s = Lower(Trim(a_s));
			if (s == "on" || s == "true" || s == "1" || s == "yes" || s == "checked" || s == "enabled" || s == "enable") {
				a_out = true;
				return true;
			}
			if (s == "off" || s == "false" || s == "0" || s == "no" || s == "unchecked" || s == "disabled" || s == "disable") {
				a_out = false;
				return true;
			}
			return false;
		}

		bool ParseDouble(const std::string& a_s, double& a_out)
		{
			const auto s = Trim(a_s);
			if (s.empty()) {
				return false;
			}
			char* end = nullptr;
			a_out = std::strtod(s.c_str(), &end);
			return end && *end == '\0';
		}

		std::vector<double> ParseList(const std::string& a_s)
		{
			std::vector<double> out;
			std::string         cur;
			auto                flush = [&] {
                double d;
                if (!cur.empty() && ParseDouble(cur, d)) {
                    out.push_back(d);
                }
                cur.clear();
			};
			for (char c : a_s) {
				if (c == ',' || c == ' ' || c == '[' || c == ']' || c == '(' || c == ')' || c == ';') {
					flush();
				} else {
					cur += c;
				}
			}
			flush();
			return out;
		}

		std::string Where(const Traverse& t)
		{
			std::string w;
			auto        add = [&](const std::string& s) {
                if (s.empty()) {
                    return;
                }
                if (!w.empty()) {
                    w += " > ";
                }
                w += s;
			};
			for (const auto& c : t.ctx) {
				add(c.label);
			}
			add(t.header);
			add(t.sep);
			return w;
		}

		// ------------------------------------------------------------------ the heart: a widget was drawn
		struct Probe
		{
			const char*                                                 kind;
			const char*                                                 label;
			std::string                                                 value;
			std::string                                                 range;
			std::vector<std::string>                                    items;
			bool                                                        settable = true;
			std::function<bool(const std::string&, std::string&)>       set;  // writes the new value; false + why
		};

		bool OnWidget(Probe&& p, bool a_ret)
		{
			auto& t = *t_tr;
			std::string label = Display(p.label);
			if (label.empty()) {
				label = t.lastText;
			}
			t.lastText.clear();
			const auto where = Where(t);
			std::string key = std::to_string(t.page) + "|" + where + "|" + (p.label ? p.label : "") + "|" + p.kind;
			const int   n = t.occurrences[key]++;
			key += "#" + std::to_string(n);

			if (g_mode == Mode::kScan) {
				if (!g_found.contains(key)) {
					Record r;
					r.opt.where = where;
					r.opt.kind = p.kind;
					r.opt.label = label;
					r.opt.value = p.value;
					r.opt.range = p.range;
					r.opt.items = p.items;
					r.opt.settable = p.settable && static_cast<bool>(p.set);
					r.tabPath = t.tabPath;
					r.section = t.page;
					g_found.emplace(key, std::move(r));
				}
				return a_ret;
			}

			// apply
			if (key != g_target.key) {
				return a_ret;
			}
			if (g_target.done) {
				g_target.haveNew = true;
				g_target.newValue = p.value;
				return a_ret;
			}
			g_target.done = true;
			if (!p.set) {
				g_target.result = "this option cannot be changed from here";
				return a_ret;
			}
			std::string why;
			if (!p.set(g_target.value, why)) {
				g_target.result = why.empty() ? "that value does not fit this option" : why;
				return a_ret;
			}
			g_target.ok = true;
			return true;  // "changed": the mod reacts exactly as to a click
		}

		bool Active() { return t_tr != nullptr; }

		// ------------------------------------------------------------------ originals
#define MBB_ORIG(name, ret, ...)     \
	using name##_t = ret (*)(__VA_ARGS__); \
	name##_t o_##name = nullptr;

		MBB_ORIG(AddSectionItem, void, const char*, RenderFunction)
		MBB_ORIG(igSetNextItemOpen, void, bool, int)
		MBB_ORIG(igCheckbox, bool, const char*, bool*)
		MBB_ORIG(igCheckboxFlags_IntPtr, bool, const char*, int*, int)
		MBB_ORIG(igCheckboxFlags_UintPtr, bool, const char*, unsigned int*, unsigned int)
		MBB_ORIG(igSliderFloat, bool, const char*, float*, float, float, const char*, int)
		MBB_ORIG(igSliderFloat2, bool, const char*, float*, float, float, const char*, int)
		MBB_ORIG(igSliderFloat3, bool, const char*, float*, float, float, const char*, int)
		MBB_ORIG(igSliderFloat4, bool, const char*, float*, float, float, const char*, int)
		MBB_ORIG(igSliderInt, bool, const char*, int*, int, int, const char*, int)
		MBB_ORIG(igSliderInt2, bool, const char*, int*, int, int, const char*, int)
		MBB_ORIG(igSliderInt3, bool, const char*, int*, int, int, const char*, int)
		MBB_ORIG(igSliderInt4, bool, const char*, int*, int, int, const char*, int)
		MBB_ORIG(igSliderAngle, bool, const char*, float*, float, float, const char*, int)
		MBB_ORIG(igSliderScalar, bool, const char*, int, void*, const void*, const void*, const char*, int)
		MBB_ORIG(igVSliderFloat, bool, const char*, V2, float*, float, float, const char*, int)
		MBB_ORIG(igVSliderInt, bool, const char*, V2, int*, int, int, const char*, int)
		MBB_ORIG(igDragFloat, bool, const char*, float*, float, float, float, const char*, int)
		MBB_ORIG(igDragFloat2, bool, const char*, float*, float, float, float, const char*, int)
		MBB_ORIG(igDragFloat3, bool, const char*, float*, float, float, float, const char*, int)
		MBB_ORIG(igDragFloat4, bool, const char*, float*, float, float, float, const char*, int)
		MBB_ORIG(igDragInt, bool, const char*, int*, float, int, int, const char*, int)
		MBB_ORIG(igDragInt2, bool, const char*, int*, float, int, int, const char*, int)
		MBB_ORIG(igDragScalar, bool, const char*, int, void*, float, const void*, const void*, const char*, int)
		MBB_ORIG(igInputText, bool, const char*, char*, size_t, int, void*, void*)
		MBB_ORIG(igInputTextMultiline, bool, const char*, char*, size_t, V2, int, void*, void*)
		MBB_ORIG(igInputTextWithHint, bool, const char*, const char*, char*, size_t, int, void*, void*)
		MBB_ORIG(igInputInt, bool, const char*, int*, int, int, int)
		MBB_ORIG(igInputFloat, bool, const char*, float*, float, float, const char*, int)
		MBB_ORIG(igInputDouble, bool, const char*, double*, double, double, const char*, int)
		MBB_ORIG(igInputScalar, bool, const char*, int, void*, const void*, const void*, const char*, int)
		MBB_ORIG(igCombo_Str_arr, bool, const char*, int*, const char* const*, int, int)
		MBB_ORIG(igCombo_Str, bool, const char*, int*, const char*, int)
		MBB_ORIG(igCombo_FnStrPtr, bool, const char*, int*, const char* (*)(void*, int), void*, int, int)
		MBB_ORIG(igListBox_Str_arr, bool, const char*, int*, const char* const*, int, int)
		MBB_ORIG(igBeginCombo, bool, const char*, const char*, int)
		MBB_ORIG(igRadioButton_Bool, bool, const char*, bool)
		MBB_ORIG(igRadioButton_IntPtr, bool, const char*, int*, int)
		MBB_ORIG(igButton, bool, const char*, V2)
		MBB_ORIG(igSmallButton, bool, const char*)
		MBB_ORIG(igColorEdit3, bool, const char*, float*, int)
		MBB_ORIG(igColorEdit4, bool, const char*, float*, int)
		MBB_ORIG(igCollapsingHeader_TreeNodeFlags, bool, const char*, int)
		MBB_ORIG(igCollapsingHeader_BoolPtr, bool, const char*, bool*, int)
		MBB_ORIG(igTreeNode_Str, bool, const char*)
		MBB_ORIG(igTreeNodeEx_Str, bool, const char*, int)
		MBB_ORIG(igTreeNode_StrStr, bool, const char*, const char*, ...)
		MBB_ORIG(igTreeNodeEx_StrStr, bool, const char*, int, const char*, ...)
		MBB_ORIG(igTreePop, void)
		MBB_ORIG(igBeginTabBar, bool, const char*, int)
		MBB_ORIG(igEndTabBar, void)
		MBB_ORIG(igBeginTabItem, bool, const char*, bool*, int)
		MBB_ORIG(igEndTabItem, void)
		MBB_ORIG(igSeparatorText, void, const char*)
		MBB_ORIG(igTextUnformatted, void, const char*, const char*)
		MBB_ORIG(igText, void, const char*, ...)
		MBB_ORIG(igTextWrapped, void, const char*, ...)
		MBB_ORIG(igTextColored, void, const V4, const char*, ...)
		MBB_ORIG(igTextDisabled, void, const char*, ...)
		MBB_ORIG(igBeginChild_Str, bool, const char*, V2, int, int)
		MBB_ORIG(igEndChild, void)
		MBB_ORIG(igPushID_Ptr, void, const void*)
		MBB_ORIG(igPopID, void)

#undef MBB_ORIG

		void ForceOpen()
		{
			if (o_igSetNextItemOpen) {
				o_igSetNextItemOpen(true, kCondAlways);
			}
		}

		// ------------------------------------------------------------------ setters
		template <class T>
		std::function<bool(const std::string&, std::string&)> SetNumber(T* a_v)
		{
			return [a_v](const std::string& s, std::string& why) {
				double d;
				if (!ParseDouble(s, d)) {
					why = "needs a number";
					return false;
				}
				*a_v = static_cast<T>(d);
				return true;
			};
		}

		template <class T>
		std::function<bool(const std::string&, std::string&)> SetNumbers(T* a_v, int a_n)
		{
			return [a_v, a_n](const std::string& s, std::string& why) {
				auto list = ParseList(s);
				if (static_cast<int>(list.size()) != a_n) {
					why = "needs " + std::to_string(a_n) + " numbers, like [1, 2" + (a_n > 2 ? ", 3" : "") + (a_n > 3 ? ", 4" : "") + "]";
					return false;
				}
				for (int i = 0; i < a_n; ++i) {
					a_v[i] = static_cast<T>(list[static_cast<std::size_t>(i)]);
				}
				return true;
			};
		}

		template <class T>
		std::string ValueOf(const T* a_v, int a_n)
		{
			if (a_n == 1) {
				return Num(static_cast<double>(*a_v));
			}
			std::string s = "[";
			for (int i = 0; i < a_n; ++i) {
				s += (i ? ", " : "") + Num(static_cast<double>(a_v[i]));
			}
			return s + "]";
		}

		std::string Range(double a_min, double a_max)
		{
			if (a_min == 0 && a_max == 0) {
				return {};
			}
			return Num(a_min) + " to " + Num(a_max);
		}

		std::function<bool(const std::string&, std::string&)> SetChoice(int* a_cur, std::vector<std::string> a_items)
		{
			return [a_cur, items = std::move(a_items)](const std::string& s, std::string& why) {
				const auto want = Lower(Trim(s));
				for (std::size_t i = 0; i < items.size(); ++i) {
					if (Lower(items[i]) == want) {
						*a_cur = static_cast<int>(i);
						return true;
					}
				}
				double d;
				if (ParseDouble(s, d) && d >= 0 && d < static_cast<double>(items.size())) {
					*a_cur = static_cast<int>(d);
					return true;
				}
				why = "not one of the choices";
				return false;
			};
		}

		// ImGuiDataType: S8 U8 S16 U16 S32 U32 S64 U64 Float Double
		double ReadScalar(int a_type, const void* a_p)
		{
			if (!a_p) {
				return 0;
			}
			switch (a_type) {
			case 0: return *static_cast<const std::int8_t*>(a_p);
			case 1: return *static_cast<const std::uint8_t*>(a_p);
			case 2: return *static_cast<const std::int16_t*>(a_p);
			case 3: return *static_cast<const std::uint16_t*>(a_p);
			case 4: return *static_cast<const std::int32_t*>(a_p);
			case 5: return *static_cast<const std::uint32_t*>(a_p);
			case 6: return static_cast<double>(*static_cast<const std::int64_t*>(a_p));
			case 7: return static_cast<double>(*static_cast<const std::uint64_t*>(a_p));
			case 8: return *static_cast<const float*>(a_p);
			case 9: return *static_cast<const double*>(a_p);
			default: return 0;
			}
		}
		bool WriteScalar(int a_type, void* a_p, double a_v)
		{
			switch (a_type) {
			case 0: *static_cast<std::int8_t*>(a_p) = static_cast<std::int8_t>(a_v); return true;
			case 1: *static_cast<std::uint8_t*>(a_p) = static_cast<std::uint8_t>(a_v); return true;
			case 2: *static_cast<std::int16_t*>(a_p) = static_cast<std::int16_t>(a_v); return true;
			case 3: *static_cast<std::uint16_t*>(a_p) = static_cast<std::uint16_t>(a_v); return true;
			case 4: *static_cast<std::int32_t*>(a_p) = static_cast<std::int32_t>(a_v); return true;
			case 5: *static_cast<std::uint32_t*>(a_p) = static_cast<std::uint32_t>(a_v); return true;
			case 6: *static_cast<std::int64_t*>(a_p) = static_cast<std::int64_t>(a_v); return true;
			case 7: *static_cast<std::uint64_t*>(a_p) = static_cast<std::uint64_t>(a_v); return true;
			case 8: *static_cast<float*>(a_p) = static_cast<float>(a_v); return true;
			case 9: *static_cast<double*>(a_p) = a_v; return true;
			default: return false;
			}
		}
		std::function<bool(const std::string&, std::string&)> SetScalar(int a_type, void* a_p)
		{
			return [a_type, a_p](const std::string& s, std::string& why) {
				double d;
				if (!ParseDouble(s, d)) {
					why = "needs a number";
					return false;
				}
				return WriteScalar(a_type, a_p, d);
			};
		}

		std::function<bool(const std::string&, std::string&)> SetText(char* a_buf, size_t a_size)
		{
			return [a_buf, a_size](const std::string& s, std::string& why) {
				if (!a_buf || a_size == 0) {
					why = "this text box has no room";
					return false;
				}
				if (s.size() + 1 > a_size) {
					why = "too long: this text box takes " + std::to_string(a_size - 1) + " characters";
					return false;
				}
				std::memcpy(a_buf, s.c_str(), s.size() + 1);
				return true;
			};
		}

		std::function<bool(const std::string&, std::string&)> Press()
		{
			return [](const std::string&, std::string&) { return true; };
		}

		std::string Hex(const float* a_c, int a_n)
		{
			std::string s = "#";
			for (int i = 0; i < a_n; ++i) {
				char b[4];
				std::snprintf(b, sizeof(b), "%02X", static_cast<int>(std::clamp(a_c[i], 0.0f, 1.0f) * 255.0f + 0.5f));
				s += b;
			}
			return s;
		}
		std::function<bool(const std::string&, std::string&)> SetColor(float* a_c, int a_n)
		{
			return [a_c, a_n](const std::string& s, std::string& why) {
				auto t = Trim(s);
				if (!t.empty() && t[0] == '#') {
					t.erase(0, 1);
				}
				if (t.size() == static_cast<std::size_t>(a_n * 2)) {
					for (int i = 0; i < a_n; ++i) {
						a_c[i] = static_cast<float>(std::strtol(t.substr(static_cast<std::size_t>(i * 2), 2).c_str(), nullptr, 16)) / 255.0f;
					}
					return true;
				}
				why = a_n == 4 ? "needs a color like #FF8800FF" : "needs a color like #FF8800";
				return false;
			};
		}

		// ------------------------------------------------------------------ hooks: context
		void __cdecl h_AddSectionItem(const char* a_path, RenderFunction a_fn)
		{
			if (a_path && a_fn) {
				std::scoped_lock l(g_secLock);
				bool             known = false;
				for (auto& s : g_sections) {
					if (s.fn == a_fn && s.path == a_path) {
						known = true;
					}
				}
				if (!known) {
					g_sections.push_back({ a_path, a_fn });
				}
			}
			o_AddSectionItem(a_path, a_fn);
		}

		bool h_igCollapsingHeader_TreeNodeFlags(const char* a_label, int a_flags)
		{
			if (!Active()) {
				return o_igCollapsingHeader_TreeNodeFlags(a_label, a_flags);
			}
			ForceOpen();
			const bool r = o_igCollapsingHeader_TreeNodeFlags(a_label, a_flags);
			t_tr->header = Display(a_label);
			t_tr->sep.clear();
			t_tr->lastText.clear();
			return r;
		}
		bool h_igCollapsingHeader_BoolPtr(const char* a_label, bool* a_visible, int a_flags)
		{
			if (!Active()) {
				return o_igCollapsingHeader_BoolPtr(a_label, a_visible, a_flags);
			}
			ForceOpen();
			const bool r = o_igCollapsingHeader_BoolPtr(a_label, a_visible, a_flags);
			t_tr->header = Display(a_label);
			t_tr->sep.clear();
			t_tr->lastText.clear();
			return r;
		}

		void PushTree(const std::string& a_label, bool a_open, int a_flags)
		{
			if (!a_open) {
				return;
			}
			if (a_flags & kTreeNoPushOnOpen) {
				t_tr->header = a_label;
				t_tr->sep.clear();
				return;
			}
			t_tr->ctx.push_back({ false, a_label });
			t_tr->header.clear();
			t_tr->sep.clear();
		}

		bool h_igTreeNode_Str(const char* a_label)
		{
			if (!Active()) {
				return o_igTreeNode_Str(a_label);
			}
			ForceOpen();
			const bool r = o_igTreeNode_Str(a_label);
			PushTree(Display(a_label), r, 0);
			return r;
		}
		bool h_igTreeNodeEx_Str(const char* a_label, int a_flags)
		{
			if (!Active()) {
				return o_igTreeNodeEx_Str(a_label, a_flags);
			}
			ForceOpen();
			const bool r = o_igTreeNodeEx_Str(a_label, a_flags);
			PushTree(Display(a_label), r, a_flags);
			return r;
		}
		bool h_igTreeNode_StrStr(const char* a_id, const char* a_fmt, ...)
		{
			va_list args;
			va_start(args, a_fmt);
			const auto text = Fmt(a_fmt, args);
			va_end(args);
			if (!Active()) {
				return o_igTreeNode_StrStr(a_id, "%s", text.c_str());
			}
			ForceOpen();
			const bool r = o_igTreeNode_StrStr(a_id, "%s", text.c_str());
			PushTree(text, r, 0);
			return r;
		}
		bool h_igTreeNodeEx_StrStr(const char* a_id, int a_flags, const char* a_fmt, ...)
		{
			va_list args;
			va_start(args, a_fmt);
			const auto text = Fmt(a_fmt, args);
			va_end(args);
			if (!Active()) {
				return o_igTreeNodeEx_StrStr(a_id, a_flags, "%s", text.c_str());
			}
			ForceOpen();
			const bool r = o_igTreeNodeEx_StrStr(a_id, a_flags, "%s", text.c_str());
			PushTree(text, r, a_flags);
			return r;
		}
		void h_igTreePop()
		{
			if (Active()) {
				for (auto it = t_tr->ctx.rbegin(); it != t_tr->ctx.rend(); ++it) {
					if (!it->tab) {
						t_tr->ctx.erase(std::next(it).base());
						break;
					}
				}
				t_tr->header.clear();
				t_tr->sep.clear();
			}
			o_igTreePop();
		}

		bool h_igBeginTabBar(const char* a_id, int a_flags)
		{
			if (!Active()) {
				return o_igBeginTabBar(a_id, a_flags);
			}
			const bool r = o_igBeginTabBar(a_id, a_flags);
			if (r) {
				t_tr->bars.push_back(0);
			}
			return r;
		}
		void h_igEndTabBar()
		{
			if (Active() && !t_tr->bars.empty()) {
				const int n = t_tr->bars.back();
				g_maxTabs = std::max(g_maxTabs, n);
				t_tr->bars.pop_back();
			}
			o_igEndTabBar();
		}
		bool h_igBeginTabItem(const char* a_label, bool* a_open, int a_flags)
		{
			if (!Active() || t_tr->bars.empty()) {
				return o_igBeginTabItem(a_label, a_open, a_flags);
			}
			const int depth = static_cast<int>(t_tr->bars.size()) - 1;
			const int idx = t_tr->bars.back()++;
			int       want = -1;
			if (g_mode == Mode::kScan) {
				want = g_pass;
			} else if (depth < static_cast<int>(g_target.tabPath.size())) {
				want = g_target.tabPath[static_cast<std::size_t>(depth)];
			}
			if (idx == want) {
				a_flags |= kTabSetSelected;
			}
			const bool r = o_igBeginTabItem(a_label, a_open, a_flags);
			if (r) {
				t_tr->ctx.push_back({ true, Display(a_label) });
				t_tr->tabPath.push_back(idx);
				t_tr->header.clear();
				t_tr->sep.clear();
			}
			return r;
		}
		void h_igEndTabItem()
		{
			if (Active()) {
				for (auto it = t_tr->ctx.rbegin(); it != t_tr->ctx.rend(); ++it) {
					if (it->tab) {
						t_tr->ctx.erase(std::next(it).base());
						break;
					}
				}
				if (!t_tr->tabPath.empty()) {
					t_tr->tabPath.pop_back();
				}
				t_tr->header.clear();
				t_tr->sep.clear();
			}
			o_igEndTabItem();
		}

		void h_igSeparatorText(const char* a_label)
		{
			if (Active()) {
				t_tr->sep = Display(a_label);
				t_tr->lastText.clear();
			}
			o_igSeparatorText(a_label);
		}

		void SeeText(std::string a_text)
		{
			if (!Active()) {
				return;
			}
			while (!a_text.empty() && (a_text.back() == ' ' || a_text.back() == ':' || a_text.back() == '\n')) {
				a_text.pop_back();
			}
			if (a_text.size() > 120) {
				a_text.resize(120);
			}
			t_tr->lastText = std::move(a_text);
		}

		void h_igTextUnformatted(const char* a_text, const char* a_end)
		{
			if (Active() && a_text) {
				SeeText(a_end ? std::string(a_text, a_end) : std::string(a_text));
			}
			o_igTextUnformatted(a_text, a_end);
		}
		void h_igText(const char* a_fmt, ...)
		{
			va_list args;
			va_start(args, a_fmt);
			const auto text = Fmt(a_fmt, args);
			va_end(args);
			SeeText(text);
			o_igText("%s", text.c_str());
		}
		void h_igTextWrapped(const char* a_fmt, ...)
		{
			va_list args;
			va_start(args, a_fmt);
			const auto text = Fmt(a_fmt, args);
			va_end(args);
			SeeText(text);
			o_igTextWrapped("%s", text.c_str());
		}
		void h_igTextColored(const V4 a_col, const char* a_fmt, ...)
		{
			va_list args;
			va_start(args, a_fmt);
			const auto text = Fmt(a_fmt, args);
			va_end(args);
			SeeText(text);
			o_igTextColored(a_col, "%s", text.c_str());
		}
		void h_igTextDisabled(const char* a_fmt, ...)
		{
			va_list args;
			va_start(args, a_fmt);
			const auto text = Fmt(a_fmt, args);
			va_end(args);
			SeeText(text);
			o_igTextDisabled("%s", text.c_str());
		}

		// ------------------------------------------------------------------ hooks: options
		bool h_igCheckbox(const char* a_label, bool* a_v)
		{
			if (!Active()) {
				return o_igCheckbox(a_label, a_v);
			}
			const bool r = o_igCheckbox(a_label, a_v);
			if (!a_v) {
				return r;
			}
			return OnWidget({ "checkbox", a_label, *a_v ? "on" : "off", {}, {}, true,
								[a_v](const std::string& s, std::string& why) {
									bool b;
									if (!ParseBool(s, b)) {
										why = "needs on or off";
										return false;
									}
									*a_v = b;
									return true;
								} },
				r);
		}
		bool h_igCheckboxFlags_IntPtr(const char* a_label, int* a_flags, int a_value)
		{
			if (!Active()) {
				return o_igCheckboxFlags_IntPtr(a_label, a_flags, a_value);
			}
			const bool r = o_igCheckboxFlags_IntPtr(a_label, a_flags, a_value);
			if (!a_flags) {
				return r;
			}
			return OnWidget({ "checkbox", a_label, (*a_flags & a_value) == a_value ? "on" : "off", {}, {}, true,
								[a_flags, a_value](const std::string& s, std::string& why) {
									bool b;
									if (!ParseBool(s, b)) {
										why = "needs on or off";
										return false;
									}
									*a_flags = b ? (*a_flags | a_value) : (*a_flags & ~a_value);
									return true;
								} },
				r);
		}
		bool h_igCheckboxFlags_UintPtr(const char* a_label, unsigned int* a_flags, unsigned int a_value)
		{
			if (!Active()) {
				return o_igCheckboxFlags_UintPtr(a_label, a_flags, a_value);
			}
			const bool r = o_igCheckboxFlags_UintPtr(a_label, a_flags, a_value);
			if (!a_flags) {
				return r;
			}
			return OnWidget({ "checkbox", a_label, (*a_flags & a_value) == a_value ? "on" : "off", {}, {}, true,
								[a_flags, a_value](const std::string& s, std::string& why) {
									bool b;
									if (!ParseBool(s, b)) {
										why = "needs on or off";
										return false;
									}
									*a_flags = b ? (*a_flags | a_value) : (*a_flags & ~a_value);
									return true;
								} },
				r);
		}

#define MBB_SLIDER(name, T, N, kindText)                                                                              \
	bool h_##name(const char* a_label, T* a_v, T a_min, T a_max, const char* a_fmt, int a_flags)                     \
	{                                                                                                                \
		if (!Active()) {                                                                                             \
			return o_##name(a_label, a_v, a_min, a_max, a_fmt, a_flags);                                             \
		}                                                                                                            \
		const bool r = o_##name(a_label, a_v, a_min, a_max, a_fmt, a_flags);                                         \
		if (!a_v) {                                                                                                  \
			return r;                                                                                                \
		}                                                                                                            \
		return OnWidget({ kindText, a_label, ValueOf(a_v, N), Range(a_min, a_max), {}, true,                         \
							N == 1 ? SetNumber(a_v) : SetNumbers(a_v, N) },                                             \
			r);                                                                                                      \
	}
		MBB_SLIDER(igSliderFloat, float, 1, "slider")
		MBB_SLIDER(igSliderFloat2, float, 2, "slider")
		MBB_SLIDER(igSliderFloat3, float, 3, "slider")
		MBB_SLIDER(igSliderFloat4, float, 4, "slider")
		MBB_SLIDER(igSliderInt, int, 1, "slider")
		MBB_SLIDER(igSliderInt2, int, 2, "slider")
		MBB_SLIDER(igSliderInt3, int, 3, "slider")
		MBB_SLIDER(igSliderInt4, int, 4, "slider")
#undef MBB_SLIDER

		bool h_igSliderAngle(const char* a_label, float* a_rad, float a_min, float a_max, const char* a_fmt, int a_flags)
		{
			if (!Active()) {
				return o_igSliderAngle(a_label, a_rad, a_min, a_max, a_fmt, a_flags);
			}
			const bool r = o_igSliderAngle(a_label, a_rad, a_min, a_max, a_fmt, a_flags);
			if (!a_rad) {
				return r;
			}
			constexpr double kDeg = 57.29577951308232;
			return OnWidget({ "slider (degrees)", a_label, Num(*a_rad * kDeg), Range(a_min, a_max), {}, true,
								[a_rad](const std::string& s, std::string& why) {
									double d;
									if (!ParseDouble(s, d)) {
										why = "needs a number of degrees";
										return false;
									}
									*a_rad = static_cast<float>(d / kDeg);
									return true;
								} },
				r);
		}

		bool h_igSliderScalar(const char* a_label, int a_type, void* a_p, const void* a_min, const void* a_max, const char* a_fmt, int a_flags)
		{
			if (!Active()) {
				return o_igSliderScalar(a_label, a_type, a_p, a_min, a_max, a_fmt, a_flags);
			}
			const bool r = o_igSliderScalar(a_label, a_type, a_p, a_min, a_max, a_fmt, a_flags);
			if (!a_p) {
				return r;
			}
			return OnWidget({ "slider", a_label, Num(ReadScalar(a_type, a_p)), Range(ReadScalar(a_type, a_min), ReadScalar(a_type, a_max)), {}, true,
								SetScalar(a_type, a_p) },
				r);
		}
		bool h_igVSliderFloat(const char* a_label, V2 a_size, float* a_v, float a_min, float a_max, const char* a_fmt, int a_flags)
		{
			if (!Active()) {
				return o_igVSliderFloat(a_label, a_size, a_v, a_min, a_max, a_fmt, a_flags);
			}
			const bool r = o_igVSliderFloat(a_label, a_size, a_v, a_min, a_max, a_fmt, a_flags);
			if (!a_v) {
				return r;
			}
			return OnWidget({ "slider", a_label, Num(*a_v), Range(a_min, a_max), {}, true, SetNumber(a_v) }, r);
		}
		bool h_igVSliderInt(const char* a_label, V2 a_size, int* a_v, int a_min, int a_max, const char* a_fmt, int a_flags)
		{
			if (!Active()) {
				return o_igVSliderInt(a_label, a_size, a_v, a_min, a_max, a_fmt, a_flags);
			}
			const bool r = o_igVSliderInt(a_label, a_size, a_v, a_min, a_max, a_fmt, a_flags);
			if (!a_v) {
				return r;
			}
			return OnWidget({ "slider", a_label, Num(*a_v), Range(a_min, a_max), {}, true, SetNumber(a_v) }, r);
		}

#define MBB_DRAG(name, T, N)                                                                                           \
	bool h_##name(const char* a_label, T* a_v, float a_speed, T a_min, T a_max, const char* a_fmt, int a_flags)       \
	{                                                                                                                \
		if (!Active()) {                                                                                             \
			return o_##name(a_label, a_v, a_speed, a_min, a_max, a_fmt, a_flags);                                    \
		}                                                                                                            \
		const bool r = o_##name(a_label, a_v, a_speed, a_min, a_max, a_fmt, a_flags);                                \
		if (!a_v) {                                                                                                  \
			return r;                                                                                                \
		}                                                                                                            \
		return OnWidget({ "number", a_label, ValueOf(a_v, N), Range(a_min, a_max), {}, true,                         \
							N == 1 ? SetNumber(a_v) : SetNumbers(a_v, N) },                                             \
			r);                                                                                                      \
	}
		MBB_DRAG(igDragFloat, float, 1)
		MBB_DRAG(igDragFloat2, float, 2)
		MBB_DRAG(igDragFloat3, float, 3)
		MBB_DRAG(igDragFloat4, float, 4)
		MBB_DRAG(igDragInt, int, 1)
		MBB_DRAG(igDragInt2, int, 2)
#undef MBB_DRAG

		bool h_igDragScalar(const char* a_label, int a_type, void* a_p, float a_speed, const void* a_min, const void* a_max, const char* a_fmt, int a_flags)
		{
			if (!Active()) {
				return o_igDragScalar(a_label, a_type, a_p, a_speed, a_min, a_max, a_fmt, a_flags);
			}
			const bool r = o_igDragScalar(a_label, a_type, a_p, a_speed, a_min, a_max, a_fmt, a_flags);
			if (!a_p) {
				return r;
			}
			return OnWidget({ "number", a_label, Num(ReadScalar(a_type, a_p)), Range(ReadScalar(a_type, a_min), ReadScalar(a_type, a_max)), {}, true,
								SetScalar(a_type, a_p) },
				r);
		}

		bool h_igInputText(const char* a_label, char* a_buf, size_t a_size, int a_flags, void* a_cb, void* a_ud)
		{
			if (!Active()) {
				return o_igInputText(a_label, a_buf, a_size, a_flags, a_cb, a_ud);
			}
			const bool r = o_igInputText(a_label, a_buf, a_size, a_flags, a_cb, a_ud);
			if (!a_buf) {
				return r;
			}
			const bool password = (a_flags & (1 << 10)) != 0;  // ImGuiInputTextFlags_Password
			return OnWidget({ "text", a_label, password ? std::string("(hidden)") : std::string(a_buf), {}, {}, !password, SetText(a_buf, a_size) }, r);
		}
		bool h_igInputTextMultiline(const char* a_label, char* a_buf, size_t a_size, V2 a_box, int a_flags, void* a_cb, void* a_ud)
		{
			if (!Active()) {
				return o_igInputTextMultiline(a_label, a_buf, a_size, a_box, a_flags, a_cb, a_ud);
			}
			const bool r = o_igInputTextMultiline(a_label, a_buf, a_size, a_box, a_flags, a_cb, a_ud);
			if (!a_buf) {
				return r;
			}
			std::string v = a_buf;
			if (v.size() > 200) {
				v = v.substr(0, 200) + "...";
			}
			return OnWidget({ "text", a_label, v, {}, {}, true, SetText(a_buf, a_size) }, r);
		}
		bool h_igInputTextWithHint(const char* a_label, const char* a_hint, char* a_buf, size_t a_size, int a_flags, void* a_cb, void* a_ud)
		{
			if (!Active()) {
				return o_igInputTextWithHint(a_label, a_hint, a_buf, a_size, a_flags, a_cb, a_ud);
			}
			const bool r = o_igInputTextWithHint(a_label, a_hint, a_buf, a_size, a_flags, a_cb, a_ud);
			if (!a_buf) {
				return r;
			}
			const bool password = (a_flags & (1 << 10)) != 0;
			const char* label = a_label;
			std::string hinted;
			if (Display(a_label).empty() && a_hint && *a_hint) {
				hinted = a_hint;  // the grey hint names the box when the label is hidden
				label = hinted.c_str();
			}
			return OnWidget({ "text", label, password ? std::string("(hidden)") : std::string(a_buf), {}, {}, !password, SetText(a_buf, a_size) }, r);
		}
		bool h_igInputInt(const char* a_label, int* a_v, int a_step, int a_fast, int a_flags)
		{
			if (!Active()) {
				return o_igInputInt(a_label, a_v, a_step, a_fast, a_flags);
			}
			const bool r = o_igInputInt(a_label, a_v, a_step, a_fast, a_flags);
			if (!a_v) {
				return r;
			}
			return OnWidget({ "number", a_label, Num(*a_v), {}, {}, true, SetNumber(a_v) }, r);
		}
		bool h_igInputFloat(const char* a_label, float* a_v, float a_step, float a_fast, const char* a_fmt, int a_flags)
		{
			if (!Active()) {
				return o_igInputFloat(a_label, a_v, a_step, a_fast, a_fmt, a_flags);
			}
			const bool r = o_igInputFloat(a_label, a_v, a_step, a_fast, a_fmt, a_flags);
			if (!a_v) {
				return r;
			}
			return OnWidget({ "number", a_label, Num(*a_v), {}, {}, true, SetNumber(a_v) }, r);
		}
		bool h_igInputDouble(const char* a_label, double* a_v, double a_step, double a_fast, const char* a_fmt, int a_flags)
		{
			if (!Active()) {
				return o_igInputDouble(a_label, a_v, a_step, a_fast, a_fmt, a_flags);
			}
			const bool r = o_igInputDouble(a_label, a_v, a_step, a_fast, a_fmt, a_flags);
			if (!a_v) {
				return r;
			}
			return OnWidget({ "number", a_label, Num(*a_v), {}, {}, true, SetNumber(a_v) }, r);
		}
		bool h_igInputScalar(const char* a_label, int a_type, void* a_p, const void* a_step, const void* a_fast, const char* a_fmt, int a_flags)
		{
			if (!Active()) {
				return o_igInputScalar(a_label, a_type, a_p, a_step, a_fast, a_fmt, a_flags);
			}
			const bool r = o_igInputScalar(a_label, a_type, a_p, a_step, a_fast, a_fmt, a_flags);
			if (!a_p) {
				return r;
			}
			return OnWidget({ "number", a_label, Num(ReadScalar(a_type, a_p)), {}, {}, true, SetScalar(a_type, a_p) }, r);
		}

		std::string Current(const std::vector<std::string>& a_items, const int* a_cur)
		{
			if (!a_cur || *a_cur < 0 || *a_cur >= static_cast<int>(a_items.size())) {
				return "(none)";
			}
			return a_items[static_cast<std::size_t>(*a_cur)];
		}

		bool h_igCombo_Str_arr(const char* a_label, int* a_cur, const char* const* a_items, int a_count, int a_h)
		{
			if (!Active()) {
				return o_igCombo_Str_arr(a_label, a_cur, a_items, a_count, a_h);
			}
			const bool r = o_igCombo_Str_arr(a_label, a_cur, a_items, a_count, a_h);
			if (!a_cur) {
				return r;
			}
			std::vector<std::string> items;
			for (int i = 0; a_items && i < a_count && i < 500; ++i) {
				items.emplace_back(a_items[i] ? a_items[i] : "");
			}
			auto cur = Current(items, a_cur);
			return OnWidget({ "dropdown", a_label, cur, {}, items, true, SetChoice(a_cur, items) }, r);
		}
		bool h_igCombo_Str(const char* a_label, int* a_cur, const char* a_zeros, int a_h)
		{
			if (!Active()) {
				return o_igCombo_Str(a_label, a_cur, a_zeros, a_h);
			}
			const bool r = o_igCombo_Str(a_label, a_cur, a_zeros, a_h);
			if (!a_cur) {
				return r;
			}
			std::vector<std::string> items;
			for (const char* p = a_zeros; p && *p && items.size() < 500; p += std::strlen(p) + 1) {
				items.emplace_back(p);
			}
			auto cur = Current(items, a_cur);
			return OnWidget({ "dropdown", a_label, cur, {}, items, true, SetChoice(a_cur, items) }, r);
		}
		bool h_igCombo_FnStrPtr(const char* a_label, int* a_cur, const char* (*a_get)(void*, int), void* a_ud, int a_count, int a_h)
		{
			if (!Active()) {
				return o_igCombo_FnStrPtr(a_label, a_cur, a_get, a_ud, a_count, a_h);
			}
			const bool r = o_igCombo_FnStrPtr(a_label, a_cur, a_get, a_ud, a_count, a_h);
			if (!a_cur || !a_get) {
				return r;
			}
			std::vector<std::string> items;
			for (int i = 0; i < a_count && i < 500; ++i) {
				const char* s = a_get(a_ud, i);
				items.emplace_back(s ? s : "");
			}
			auto cur = Current(items, a_cur);
			return OnWidget({ "dropdown", a_label, cur, {}, items, true, SetChoice(a_cur, items) }, r);
		}
		bool h_igListBox_Str_arr(const char* a_label, int* a_cur, const char* const* a_items, int a_count, int a_h)
		{
			if (!Active()) {
				return o_igListBox_Str_arr(a_label, a_cur, a_items, a_count, a_h);
			}
			const bool r = o_igListBox_Str_arr(a_label, a_cur, a_items, a_count, a_h);
			if (!a_cur) {
				return r;
			}
			std::vector<std::string> items;
			for (int i = 0; a_items && i < a_count && i < 500; ++i) {
				items.emplace_back(a_items[i] ? a_items[i] : "");
			}
			auto cur = Current(items, a_cur);
			return OnWidget({ "list", a_label, cur, {}, items, true, SetChoice(a_cur, items) }, r);
		}
		bool h_igBeginCombo(const char* a_label, const char* a_preview, int a_flags)
		{
			if (!Active()) {
				return o_igBeginCombo(a_label, a_preview, a_flags);
			}
			const bool r = o_igBeginCombo(a_label, a_preview, a_flags);
			// a hand-made dropdown: its choices only exist while its list is open, so it is listed but cannot be set
			OnWidget({ "dropdown (custom)", a_label, a_preview ? a_preview : "", {}, {}, false, nullptr }, r);
			return r;
		}
		bool h_igRadioButton_Bool(const char* a_label, bool a_active)
		{
			if (!Active()) {
				return o_igRadioButton_Bool(a_label, a_active);
			}
			const bool r = o_igRadioButton_Bool(a_label, a_active);
			return OnWidget({ "choice", a_label, a_active ? "selected" : "not selected", {}, {}, true, Press() }, r);
		}
		bool h_igRadioButton_IntPtr(const char* a_label, int* a_v, int a_button)
		{
			if (!Active()) {
				return o_igRadioButton_IntPtr(a_label, a_v, a_button);
			}
			const bool r = o_igRadioButton_IntPtr(a_label, a_v, a_button);
			if (!a_v) {
				return r;
			}
			return OnWidget({ "choice", a_label, *a_v == a_button ? "selected" : "not selected", {}, {}, true,
								[a_v, a_button](const std::string&, std::string&) {
									*a_v = a_button;
									return true;
								} },
				r);
		}
		bool h_igButton(const char* a_label, V2 a_size)
		{
			if (!Active()) {
				return o_igButton(a_label, a_size);
			}
			const bool r = o_igButton(a_label, a_size);
			return OnWidget({ "button", a_label, {}, {}, {}, true, Press() }, r);
		}
		bool h_igSmallButton(const char* a_label)
		{
			if (!Active()) {
				return o_igSmallButton(a_label);
			}
			const bool r = o_igSmallButton(a_label);
			return OnWidget({ "button", a_label, {}, {}, {}, true, Press() }, r);
		}
		bool h_igColorEdit3(const char* a_label, float* a_c, int a_flags)
		{
			if (!Active()) {
				return o_igColorEdit3(a_label, a_c, a_flags);
			}
			const bool r = o_igColorEdit3(a_label, a_c, a_flags);
			if (!a_c) {
				return r;
			}
			return OnWidget({ "color", a_label, Hex(a_c, 3), {}, {}, true, SetColor(a_c, 3) }, r);
		}
		bool h_igColorEdit4(const char* a_label, float* a_c, int a_flags)
		{
			if (!Active()) {
				return o_igColorEdit4(a_label, a_c, a_flags);
			}
			const bool r = o_igColorEdit4(a_label, a_c, a_flags);
			if (!a_c) {
				return r;
			}
			return OnWidget({ "color", a_label, Hex(a_c, 4), {}, {}, true, SetColor(a_c, 4) }, r);
		}

		// ------------------------------------------------------------------ install
		struct HookDef
		{
			const char* name;
			void*       detour;
			void**      original;
			bool        required;
		};

#define MBB_HOOK(name, req) { #name, reinterpret_cast<void*>(&h_##name), reinterpret_cast<void**>(&o_##name), req }

		bool Resolve(const char* a_name, void** a_out)
		{
			*a_out = reinterpret_cast<void*>(GetProcAddress(g_module, a_name));
			return *a_out != nullptr;
		}

		// draws one page inside our invisible strip; false: it crashed
		bool SafeCall(RenderFunction a_fn)
		{
			__try {
				a_fn();
				return true;
			} __except (EXCEPTION_EXECUTE_HANDLER) {
				return false;
			}
		}

		// ------------------------------------------------------------------ jobs (AI thread <-> render thread)
		struct Job
		{
			bool                     apply = false;
			int                      frame = 0;
			int                      section = -1;  // apply: the page
			std::promise<void>       done;
			std::atomic<bool>        cancelled{ false };
			std::vector<Section>     pages;         // copy, taken when the job starts
		};
		std::mutex           g_jobLock;
		std::shared_ptr<Job> g_job;

	}

	// the invisible strip: a child window 1 pixel high, so nothing shows, but the pages still run normally inside it
	namespace
	{
		bool DrawPages(const std::vector<Section>& a_pages, int a_only)
		{
			if (!o_igBeginChild_Str || !o_igEndChild || !o_igPushID_Ptr || !o_igPopID) {
				return false;
			}
			o_igBeginChild_Str("##mbb_scan", V2{ -1.0f, 1.0f }, 0, kWinNoScrollbar | kWinNoScrollWithMouse | kWinNoNav);
			for (int i = 0; i < static_cast<int>(a_pages.size()); ++i) {
				const auto& s = a_pages[static_cast<std::size_t>(i)];
				if (a_only >= 0 && i != a_only) {
					continue;
				}
				if (s.bad || !s.fn || s.fn == g_own) {
					continue;
				}
				Traverse t;
				t.page = i;
				o_igPushID_Ptr(reinterpret_cast<const void*>(s.fn));
				t_tr = &t;
				const bool ok = SafeCall(s.fn);
				t_tr = nullptr;
				o_igPopID();
				if (!ok) {
					spdlog::error("F1: the page \"{}\" crashed while being read; it is skipped from now on", s.path);
					std::scoped_lock l(g_secLock);
					for (auto& x : g_sections) {
						if (x.fn == s.fn && x.path == s.path) {
							x.bad = true;
						}
					}
				}
			}
			o_igEndChild();
			return true;
		}
	}

	void InstallEarly()
	{
		static std::once_flag once;
		std::call_once(once, [] {
			g_module = GetModuleHandleW(L"SKSEMenuFramework.dll");
			if (!g_module) {
				// load it now (SKSE loads it again later and gets this same copy), so the pages other plugins add while SKSE
				// loads them pass through the hook below
				g_module = LoadLibraryW(L"Data\\SKSE\\Plugins\\SKSEMenuFramework.dll");
			}
			if (!g_module) {
				g_status = "SKSE Menu Framework is not installed: the F1 menu cannot be used";
				spdlog::warn("F1: {}", g_status);
				return;
			}
			if (MH_Initialize() != MH_OK) {
				g_status = "MinHook could not start";
				spdlog::error("F1: {}", g_status);
				return;
			}
			const HookDef hooks[] = {
				MBB_HOOK(AddSectionItem, true),
				MBB_HOOK(igCheckbox, true),
				MBB_HOOK(igCheckboxFlags_IntPtr, false),
				MBB_HOOK(igCheckboxFlags_UintPtr, false),
				MBB_HOOK(igSliderFloat, true),
				MBB_HOOK(igSliderFloat2, false),
				MBB_HOOK(igSliderFloat3, false),
				MBB_HOOK(igSliderFloat4, false),
				MBB_HOOK(igSliderInt, true),
				MBB_HOOK(igSliderInt2, false),
				MBB_HOOK(igSliderInt3, false),
				MBB_HOOK(igSliderInt4, false),
				MBB_HOOK(igSliderAngle, false),
				MBB_HOOK(igSliderScalar, false),
				MBB_HOOK(igVSliderFloat, false),
				MBB_HOOK(igVSliderInt, false),
				MBB_HOOK(igDragFloat, false),
				MBB_HOOK(igDragFloat2, false),
				MBB_HOOK(igDragFloat3, false),
				MBB_HOOK(igDragFloat4, false),
				MBB_HOOK(igDragInt, false),
				MBB_HOOK(igDragInt2, false),
				MBB_HOOK(igDragScalar, false),
				MBB_HOOK(igInputText, true),
				MBB_HOOK(igInputTextMultiline, false),
				MBB_HOOK(igInputTextWithHint, false),
				MBB_HOOK(igInputInt, false),
				MBB_HOOK(igInputFloat, false),
				MBB_HOOK(igInputDouble, false),
				MBB_HOOK(igInputScalar, false),
				MBB_HOOK(igCombo_Str_arr, true),
				MBB_HOOK(igCombo_Str, false),
				MBB_HOOK(igCombo_FnStrPtr, false),
				MBB_HOOK(igListBox_Str_arr, false),
				MBB_HOOK(igBeginCombo, false),
				MBB_HOOK(igRadioButton_Bool, false),
				MBB_HOOK(igRadioButton_IntPtr, false),
				MBB_HOOK(igButton, true),
				MBB_HOOK(igSmallButton, false),
				MBB_HOOK(igColorEdit3, false),
				MBB_HOOK(igColorEdit4, false),
				MBB_HOOK(igCollapsingHeader_TreeNodeFlags, true),
				MBB_HOOK(igCollapsingHeader_BoolPtr, false),
				MBB_HOOK(igTreeNode_Str, true),
				MBB_HOOK(igTreeNodeEx_Str, false),
				MBB_HOOK(igTreeNode_StrStr, false),
				MBB_HOOK(igTreeNodeEx_StrStr, false),
				MBB_HOOK(igTreePop, true),
				MBB_HOOK(igBeginTabBar, true),
				MBB_HOOK(igEndTabBar, true),
				MBB_HOOK(igBeginTabItem, true),
				MBB_HOOK(igEndTabItem, true),
				MBB_HOOK(igSeparatorText, false),
				MBB_HOOK(igTextUnformatted, true),
				MBB_HOOK(igText, true),
				MBB_HOOK(igTextWrapped, false),
				MBB_HOOK(igTextColored, false),
				MBB_HOOK(igTextDisabled, false),
			};
			int made = 0, missing = 0;
			for (const auto& h : hooks) {
				void* target = nullptr;
				if (!Resolve(h.name, &target)) {
					++missing;
					spdlog::warn("F1: SKSEMenuFramework.dll has no {}{}", h.name, h.required ? " (needed)" : "");
					if (h.required) {
						g_status = std::string("this SKSE Menu Framework version has no ") + h.name;
						return;
					}
					continue;
				}
				if (MH_CreateHook(target, h.detour, h.original) != MH_OK) {
					spdlog::error("F1: could not hook {}", h.name);
					if (h.required) {
						g_status = std::string("could not hook ") + h.name;
						return;
					}
					continue;
				}
				++made;
			}
			// not hooked, only called
			Resolve("igSetNextItemOpen", reinterpret_cast<void**>(&o_igSetNextItemOpen));
			Resolve("igBeginChild_Str", reinterpret_cast<void**>(&o_igBeginChild_Str));
			Resolve("igEndChild", reinterpret_cast<void**>(&o_igEndChild));
			Resolve("igPushID_Ptr", reinterpret_cast<void**>(&o_igPushID_Ptr));
			Resolve("igPopID", reinterpret_cast<void**>(&o_igPopID));
			if (MH_EnableHook(MH_ALL_HOOKS) != MH_OK) {
				g_status = "could not turn the hooks on";
				spdlog::error("F1: {}", g_status);
				return;
			}
			g_ready = true;
			g_status = "ready";
			spdlog::info("F1: hooked {} SKSE Menu Framework functions ({} not in this version)", made, missing);
		});
	}

	bool        Ready() { return g_ready; }
	std::string Status() { return g_status; }
	void        SetOwnPage(RenderFunction a_fn) { g_own = a_fn; }

	std::vector<std::string> Pages()
	{
		std::vector<std::string> out;
		std::scoped_lock         l(g_secLock);
		for (const auto& s : g_sections) {
			if (s.fn != g_own) {
				out.push_back(s.path + (s.bad ? "  (skipped: it crashed when read)" : ""));
			}
		}
		return out;
	}

	void OnFrame()
	{
		std::shared_ptr<Job> job;
		{
			std::scoped_lock l(g_jobLock);
			job = g_job;
		}
		if (!job || !g_ready) {
			return;
		}
		if (job->cancelled) {
			std::scoped_lock l(g_jobLock);
			g_job.reset();
			return;
		}

		bool finished = false;
		if (!job->apply) {
			if (job->frame == 0) {
				g_found.clear();
				g_maxTabs = 0;
			}
			g_mode = Mode::kScan;
			g_pass = job->frame;
			DrawPages(job->pages, -1);
			++job->frame;
			// frame N shows tab N-1 (a tab picked in one frame opens in the next): one frame more than the most tabs
			finished = job->frame > std::min(g_maxTabs + 1, 16);
		} else {
			g_mode = Mode::kApply;
			DrawPages(job->pages, job->section);
			++job->frame;
			finished = (g_target.done && (!g_target.ok || g_target.haveNew)) || job->frame >= 8;
		}
		g_mode = Mode::kScan;
		if (finished) {
			std::scoped_lock l(g_jobLock);
			if (g_job == job) {
				g_job.reset();
			}
			try {
				job->done.set_value();
			} catch (...) {
			}
		}
	}

	namespace
	{
		bool RunJob(const std::shared_ptr<Job>& a_job, std::string& a_error)
		{
			if (!g_ready) {
				a_error = "the F1 menu cannot be read: " + g_status;
				return false;
			}
			{
				std::scoped_lock l(g_secLock);
				a_job->pages = g_sections;
			}
			auto fut = a_job->done.get_future();
			{
				std::scoped_lock l(g_jobLock);
				if (g_job) {
					a_error = "busy with another F1 job";
					return false;
				}
				g_job = a_job;
			}
			if (fut.wait_for(15s) != std::future_status::ready) {
				a_job->cancelled = true;
				std::scoped_lock l(g_jobLock);
				if (g_job == a_job) {
					g_job.reset();
				}
				a_error = "the F1 menu has to stay open on Mora's Black Book while this runs (it reads the other pages from there)";
				return false;
			}
			return true;
		}
	}

	bool Scan(std::vector<Option>& a_out, std::string& a_error)
	{
		auto job = std::make_shared<Job>();
		if (!RunJob(job, a_error)) {
			return false;
		}
		// g_found is only written on the render thread while a job runs; the job is over now
		std::map<int, Record> last;
		a_out.clear();
		for (auto& [key, rec] : g_found) {
			Record r = rec;
			r.opt.id = IdFor(key);
			if (r.section >= 0 && r.section < static_cast<int>(job->pages.size())) {
				r.opt.page = job->pages[static_cast<std::size_t>(r.section)].path;
			}
			a_out.push_back(r.opt);
			last.emplace(r.opt.id, std::move(r));
		}
		std::sort(a_out.begin(), a_out.end(), [](const Option& a, const Option& b) {
			return a.page != b.page ? a.page < b.page : a.id < b.id;
		});
		{
			std::scoped_lock l(g_idLock);
			g_last = std::move(last);
		}
		spdlog::info("F1: read {} options on {} pages", a_out.size(), job->pages.size());
		return true;
	}

	std::optional<Option> Find(int a_id)
	{
		std::scoped_lock l(g_idLock);
		auto             it = g_last.find(a_id);
		if (it == g_last.end()) {
			return std::nullopt;
		}
		return it->second.opt;
	}

	bool Set(int a_id, const std::string& a_value, std::string& a_result)
	{
		Record      rec;
		std::string key;
		{
			std::scoped_lock l(g_idLock);
			auto             it = g_last.find(a_id);
			if (it == g_last.end()) {
				a_result = "no option " + std::to_string(a_id) + " in the last list: list the F1 options again";
				return false;
			}
			rec = it->second;
			for (const auto& [k, v] : g_ids) {
				if (v == a_id) {
					key = k;
				}
			}
		}
		if (!rec.opt.settable) {
			a_result = "this option cannot be changed from here (" + rec.opt.kind + ")";
			return false;
		}
		auto job = std::make_shared<Job>();
		job->apply = true;
		job->section = rec.section;
		g_target = Target{};
		g_target.key = key;
		g_target.tabPath = rec.tabPath;
		g_target.value = a_value;
		std::string err;
		if (!RunJob(job, err)) {
			a_result = err;
			return false;
		}
		if (!g_target.done) {
			a_result = "the option was not found on its page any more (the page changed): list the F1 options again";
			return false;
		}
		if (!g_target.ok) {
			a_result = g_target.result;
			return false;
		}
		a_result = rec.opt.kind == "button" ? "pressed" : ("set; it now shows: " + (g_target.haveNew ? g_target.newValue : a_value));
		spdlog::info("F1: {} / {} \"{}\" -> {} ({})", rec.opt.page, rec.opt.where, rec.opt.label, a_value, a_result);
		return true;
	}
}
