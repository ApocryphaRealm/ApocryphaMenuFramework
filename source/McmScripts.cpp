#include "McmScripts.h"

#include "Input.h"
#include "Keyboard.h"
#include "McmLoader.h"
#include "RememberedSettings.h"
#include "RememberedCore.h"
#include "McmShared.h"
#include "McmStyle.h"
#include "Presets.h"
#include "PresetsCore.h"
#include "PreciseSlider.h"
#include "Registry.h"
#include "Settings.h"
#include "SlotGuard.h"
#include "Strings.h"
#include "Theme.h"
#include "utils/Logger.h"
#include "utils/ModalBox.h"
#include "utils/NullGuard.h"
#include "utils/ToggleSwitch.h"

#include <map>
#include <optional>
#include <tuple>

#include <imgui.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <format>
#include <functional>
#include <optional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string_view>
#include <thread>

#undef GetObject

// See McmScripts.h. Part of the MCM loader. SkyUI's side of every call below was read from SKI_ConfigBase.psc
// and SKI_ConfigManager.psc (SkyUI SE 5.2, as carried in MCM Helper's MIT repo under scripts/private).

namespace mcmloader::scripts
{
	namespace
	{
		using namespace mcmloader::detail;
		using mcmstyle::Fmt;
		using mcmstyle::PageNote;
		using json = nlohmann::json;
		using ObjectPtr = RE::BSTSmartPointer<RE::BSScript::Object>;
		using Clock = std::chrono::steady_clock;
		using strings::TR;

		// SKI_ConfigBase's OPTION_TYPE_* and OPTION_FLAG_*
		enum : int { kEmpty = 0, kHeader = 1, kText = 2, kToggle = 3, kSlider = 4, kMenu = 5, kColor = 6, kKeymap = 7, kInput = 8 };
		constexpr int kFlagDisabled = 0x01;
		constexpr int kFlagHidden = 0x02;
		constexpr int kFlagWithUnmap = 0x04;
		constexpr int kSlots = 128;  // the option buffers' size; slot 2r is row r's left column, 2r+1 its right

		const char* TypeName(int a_type)
		{
			static const char* names[] = { "empty", "header", "text", "toggle", "slider", "menu", "color", "keymap", "input" };
			return a_type >= 0 && a_type <= kInput ? names[a_type] : "unknown";
		}

		struct Option
		{
			int type = kEmpty;
			int flags = 0;
			std::string text;
			std::string str;   // text value / menu value / slider format string
			float num = 0.0f;  // toggle 0/1, slider value, colour, key code
		};

		struct SliderParams
		{
			float start = 0.0f, def = 0.0f, min = 0.0f, max = 1.0f, interval = 1.0f;
		};

		// What the open config shows. Written on VM threads (call results) and the main thread, under g_mutex; the
		// page draws from a copy.
		struct Session
		{
			int mod = -1;
			int page = -2;          // the Pages index the options belong to (-1: the "" page), -2: none built yet
			std::string pageName;
			std::vector<Option> options = std::vector<Option>(kSlots);
			unsigned generation = 0;   // +1 per page build
			std::map<int, SliderParams> sliders;  // slot -> range, this page
			std::map<int, float> sliderShown;     // slot -> a nudge's value, shown until the script has been given it and rebuilt
			std::map<int, float> sliderGiven;     // slot -> the last value the script was given
			std::map<int, std::string> info;      // slot -> HighlightOption's text, this page
			int menuSlot = -1;
			bool menuReady = false;
			int menuStart = -1;
			std::vector<std::string> menuOptions;
		};

		struct SMod
		{
			RE::FormID questId = 0;
			std::string plugin;       // the quest's file stem: the name its translation file carries
			std::string modName;      // the ModName property, raw (may be a $key)
			std::string entryName;    // the AMF entry
			Table translations;
			std::string translationsLanguage;  // the TextLanguage() they were read in
			Table nameTranslations;            // the game's language: for the entry and tab names it registers (2.1.1)
			std::vector<std::string> pages;                  // Pages, raw, as last read
			std::map<std::string, std::string> tabs;         // raw page -> registered tab name
			ObjectPtr script;          // this game's config object (main thread writes; read under g_mutex)
			bool present = false;      // found in this game
			bool hidden = false;       // out of SkyUI's list (UnregisterMod) this game
			bool registered = false;   // _configManager set at the last pass (false: AMF drives it without SkyUI's manager)
		};

		std::mutex g_mutex;
		// nonnull: only insertion is DiscoverNow's push_back(std::make_unique<SMod>()); no assign/reset/erase/clear anywhere
		std::vector<std::unique_ptr<SMod>> g_mods;  // never shrinks: page closures hold indices
		Session g_session;
		std::atomic<int> g_open{ -1 };              // the config OpenConfig was sent to
		std::atomic<bool> g_openedByTool{ false };  // the DevBench tool opened it: no auto-close when no page draws it
		// 2.2.3: how many calls AMF itself sent to a config script have not finished yet (Call() below). While one runs, a
		// UI.InvokeStringA the script makes is AMF's to record, whether or not the Journal is open (the recorder below).
		std::atomic<int> g_callsInFlight{ 0 };
		int g_lastDrawFrame = -10;
		Table g_skyuiTable;  // SkyUI's own strings ($Accept, $Cancel ...), main thread at first discovery

		// ---------------------------------------------------------------------------------------- text

		const Table* g_drawTable = nullptr;  // render thread: the table of the mod being drawn

		const std::string* Find(const Table* a_table, const std::string& a_key)
		{
			if (a_table)
			{
				if (const auto it = a_table->find(a_key); it != a_table->end()) { return &it->second; }
			}
			if (const auto it = g_skyuiTable.find(a_key); it != g_skyuiTable.end()) { return &it->second; }
			return nullptr;
		}

		// SkyUI's translation: "$KEY" whole first; then "$KEY{arg}{arg}" with each arg filling the translation's "{}" in
		// order (Translator.translateNested); an unknown key loses its "$" (as phases 1-2 show it).
		std::string Tr(const Table* a_table, const std::string& a_raw, int a_depth = 0)
		{
			if (a_raw.empty() || a_raw[0] != '$' || a_depth > 4)
			{
				// 2.1.5: a key inside tags is still a key - Atlas Map Markers' headings are
				// "<font color='#FF9900'>$ATLAS_GlobalMarkerSettings</font>", shown raw until now (the owner, 2026-10-07).
				if (a_depth <= 4 && !a_raw.empty() && a_raw[0] != '$')
				{
					const std::string inner = Trim(StripTags(a_raw));
					if (!inner.empty() && inner[0] == '$') { return Tr(a_table, inner, a_depth + 1); }
				}
				return Unescape(StripTags(a_raw));
			}
			if (const auto* text = Find(a_table, a_raw)) { return Unescape(StripTags(*text)); }
			const auto brace = a_raw.find('{');
			if (brace != std::string::npos)
			{
				// The translation files key a nested string with its braces empty ("$PEM_MCM_LimitContainers{}\tTotal
				// available {}, ..."), so "$KEY{}{}" is tried first, then the bare "$KEY".
				std::string key = a_raw.substr(0, brace);
				std::string emptied = key;
				for (std::size_t i = brace; i < a_raw.size(); ++i)
				{
					if (a_raw[i] == '{') { emptied += "{}"; }
				}
				const std::string* text = Find(a_table, emptied);
				if (!text) { text = Find(a_table, key); }
				if (text)
				{
					std::string out = *text;
					std::size_t pos = brace;
					while (pos < a_raw.size() && a_raw[pos] == '{')
					{
						const auto close = a_raw.find('}', pos);
						if (close == std::string::npos) { break; }
						const auto at = out.find("{}");
						if (at == std::string::npos) { break; }
						out.replace(at, 2, Tr(a_table, a_raw.substr(pos + 1, close - pos - 1), a_depth + 1));
						pos = close + 1;
					}
					return Unescape(StripTags(out));
				}
			}
			return ReadableKey(StripTags(a_raw));   // 2.1.5: no "$", no underscores - see McmShared.h
		}

		std::string Tr(const std::string& a_raw) { return Tr(g_drawTable, a_raw); }

		// A slider's format string: "{N}" is the value with N decimals ("{0}", "{1} sec", "$Every {0} seconds" - the
		// whole string is a translation key first, as SkyUI translates it before filling the number in).
		// Returns a printf format for ImGui with the number as "%.Nf" (so precise::SliderFloat steps one shown digit).
		std::string SliderFormat(const std::string& a_skyui)
		{
			std::string fmt = a_skyui.empty() ? std::string("{0}") : a_skyui;
			if (fmt[0] == '$') { fmt = Tr(fmt); }
			std::string out;
			bool placed = false;
			for (std::size_t i = 0; i < fmt.size(); ++i)
			{
				const char c = fmt[i];
				if (c == '%') { out += "%%"; continue; }
				if (c == '{')
				{
					const auto close = fmt.find('}', i);
					if (close != std::string::npos)
					{
						const std::string n = fmt.substr(i + 1, close - i - 1);
						const bool digits = !n.empty() && std::all_of(n.begin(), n.end(), [](unsigned char d) { return std::isdigit(d); });
						if (digits || n.empty())
						{
							out += "%." + (digits ? n : std::string("0")) + "f";
							placed = true;
							i = close;
							continue;
						}
					}
				}
				out += c;
			}
			if (!placed) { out = "%.0f " + out; }  // a format without a number: SkyUI shows the text; keep the value visible
			return out;
		}

		// ---------------------------------------------------------------------------------------- script variables

		// A script variable by name through the type chain, parents' variables first - MCM Helper's
		// ScriptObject::GetVariable (MIT, github.com/Exit-9B/MCM-Helper src/Script/ScriptObject.cpp).
		RE::BSScript::Variable* Var(const ObjectPtr& a_object, std::string_view a_name)
		{
			if (!a_object) { return nullptr; }
			constexpr auto kInvalid = static_cast<std::uint32_t>(-1);
			auto index = kInvalid;
			std::uint32_t offset = 0;
			for (auto cls = a_object->type.get(); cls; cls = cls->GetParent())  // nonnull: the loop condition tests cls before each step
			{
				if (index == kInvalid)
				{
					const auto vars = cls->GetVariableIter();
					for (std::uint32_t i = 0; vars && i < cls->GetNumVariables(); ++i)
					{
						if (vars[i].name == a_name)
						{
							index = i;
							break;
						}
					}
				}
				else
				{
					offset += cls->GetNumVariables();
				}
			}
			if (index == kInvalid) { return nullptr; }
			return std::addressof(a_object->variables[offset + index]);
		}

		template <class F>
		std::uint32_t ForArray(const ObjectPtr& a_object, std::string_view a_name, F&& a_fn)
		{
			const auto var = Var(a_object, a_name);
			if (!var || !var->IsArray()) { return 0; }
			const auto array = var->GetArray();
			if (!array) { return 0; }
			const auto n = array->size();
			for (std::uint32_t i = 0; i < n; ++i) { a_fn(i, (*array)[i]); }
			return n;
		}

		bool IsType(const ObjectPtr& a_object, const char* a_name)
		{
			if (!a_name) { return false; }  // 2.3.0: no name asked for matches nothing
			for (auto cls = a_object ? a_object->type.get() : nullptr; cls; cls = cls->GetParent())  // nonnull: the loop condition tests cls before each step
			{
				const char* name = cls->GetName();  // 2.3.0: a type with no name matches nothing
				if (name && _stricmp(name, a_name) == 0) { return true; }
			}
			return false;
		}

		// The page as the script built it (VM thread, right after SetPage returned).
		std::vector<Option> ReadOptions(const ObjectPtr& a_config)
		{
			std::vector<Option> out(kSlots);
			const auto flags = ForArray(a_config, "_optionFlagsBuf", [&](std::uint32_t i, RE::BSScript::Variable& v) {
				if (i < kSlots && v.IsInt())
				{
					const int f = v.GetSInt();  // AddOption: type + flags * 0x100
					out[i].type = f & 0xFF;
					out[i].flags = (f >> 8) & 0xFF;
				}
			});
			ForArray(a_config, "_textBuf", [&](std::uint32_t i, RE::BSScript::Variable& v) { if (i < kSlots && v.IsString()) { out[i].text = std::string(v.GetString()); } });
			ForArray(a_config, "_strValueBuf", [&](std::uint32_t i, RE::BSScript::Variable& v) { if (i < kSlots && v.IsString()) { out[i].str = std::string(v.GetString()); } });
			ForArray(a_config, "_numValueBuf", [&](std::uint32_t i, RE::BSScript::Variable& v) { if (i < kSlots && v.IsFloat()) { out[i].num = v.GetFloat(); } });
			if (flags < kSlots) { logger::debug("MCM scripts: option buffers hold {} slot(s), not {}", flags, kSlots); }
			return out;
		}

		// 2.2.2: what a variable slot holds, judged from its two raw words with nothing dereferenced (SlotGuard.h). A slot the
		// VM has not finished writing (or whose script object is still being set up) can say "object" and hold a made-up
		// pointer; copying it raises a reference count through that pointer, which is how a new game crashed (Nicallia,
		// 2026-10-17: 0xB2CB0001 in SKI_ConfigBase._configManager of SexLab Aroused's dormant "SLA Config" quest).
		slotguard::Slot SlotOf(const RE::BSScript::Variable& a_var)
		{
			const bool object = a_var.IsObject();
			return slotguard::Classify(object || a_var.IsArray() || a_var.IsString(), slotguard::RawValue(std::addressof(a_var)), object ? 0x30 : 0x10);
		}

		bool SlotStable(const RE::BSScript::Variable* a_var)
		{
			return a_var && SlotOf(*a_var) != slotguard::Slot::kUnstable;
		}

		std::vector<std::string> ReadStringArray(const RE::BSScript::Variable* a_var)
		{
			std::vector<std::string> out;
			if (!a_var || !a_var->IsArray() || !SlotStable(a_var)) { return out; }
			const auto array = a_var->GetArray();
			if (!array) { return out; }
			for (std::uint32_t i = 0; i < array->size(); ++i)
			{
				const auto& v = (*array)[i];
				out.emplace_back(v.IsString() && SlotStable(std::addressof(v)) ? std::string(v.GetString()) : std::string());
			}
			return out;
		}

		// ------------------------------------------------- UI.InvokeStringA recorder (menu lists, message boxes)
		//
		// SetMenuDialogOptions and ShowMessage hand their strings only to the Journal's Flash panel
		// (UI.InvokeStringA("Journal Menu", "_root.ConfigPanelFader.configPanel.setMenuDialogOptions" / ".showMessageDialog",
		// ...)). With the Journal closed SKSE drops those calls, so AMF puts a forwarder in UI.InvokeStringA's slot of the
		// VM's UI type: it records those two calls and ALWAYS runs the original afterwards.
		//
		// WHEN it records (2.2.3): while one of AMF's own calls into a config script is running, or while the Journal is closed.
		// Until 2.2.2 it was "while the Journal is closed" alone, on the belief that an open Journal means SkyUI's own panel
		// asked. It does not: AMF opened from the Journal's SKSE MENUS row draws NESTED over the Journal, which stays open, so
		// every dropdown on a converted MCM page opened empty (Blackspine18859, 2026-10-20: Tactical Retreat's team menu - "the
		// dropdown menu opens, but none of the options populate"), and a ShowMessage question never reached AMF's popup.

		std::mutex g_captureMutex;
		std::vector<std::string> g_capturedMenu;
		bool g_menuCaptured = false;
		struct Message
		{
			bool pending = false;
			std::string text, accept, cancel;
			int mod = -1;
			unsigned seq = 0;   // 2.5.0: one more per question recorded, so the drawer knows a new one from the one it showed
		} g_message;
		// render thread (2.5.0, polish A4): which page first drew the question now pending, and the frame it was last drawn
		unsigned g_questionSeq = 0;
		std::string g_questionOwner;
		int g_questionDrawFrame = -10;

		// Set while the memory drives a menu (a backup reading pages, a restore writing them): those are not the player's
		// changes, so nothing is recorded, and no player is there to answer a question.
		std::atomic<bool> g_memoryDriving{ false };

		// 2.6.0 presets' button presses (Presets.h). Under g_captureMutex:
		//   g_pressAnswers - the answers the PLAYER gave while the press now running waited (cleared when a press starts),
		//                    kept with the press as an action;
		//   g_replayAnswers - while a preset replays a press (g_pressReplay), the recorded answers, given in order to the
		//                    questions that press asks; a question with none left is answered no (the safe answer) and logged.
		std::vector<bool> g_pressAnswers;
		std::deque<bool> g_replayAnswers;
		std::atomic<bool> g_pressReplay{ false };

		void Answer(bool a_yes);

		bool EndsWith(std::string_view a_s, std::string_view a_tail)
		{
			return a_s.size() >= a_tail.size() && a_s.substr(a_s.size() - a_tail.size()) == a_tail;
		}

		void Observe(const RE::BSTSmartPointer<RE::BSScript::Stack>& a_stack)
		{
			const auto stack = a_stack.get();
			const auto frame = stack ? stack->top : nullptr;
			if (!frame) { return; }
			const auto page = frame->GetPageForFrame();
			const auto& menu = frame->GetStackFrameVariable(0, page);
			const auto& target = frame->GetStackFrameVariable(1, page);
			if (!menu.IsString() || !target.IsString() || menu.GetString() != "Journal Menu") { return; }
			const std::string_view t = target.GetString();
			const bool isMenu = EndsWith(t, ".setMenuDialogOptions");
			const bool isMessage = EndsWith(t, ".showMessageDialog");
			if (!isMenu && !isMessage) { return; }
			const int amfCalls = g_callsInFlight.load();
			if (amfCalls <= 0)
			{
				// none of AMF's calls is running: with the Journal open, this is SkyUI's own panel asking - leave it to SkyUI
				if (const auto ui = RE::UI::GetSingleton(); ui && ui->IsMenuOpen("Journal Menu"))
				{
					logger::debug("MCM scripts: {} with the Journal open and no AMF call running - left to SkyUI's panel", isMenu ? "a menu list" : "a question");
					return;
				}
			}
			const auto strings = ReadStringArray(&frame->GetStackFrameVariable(2, page));
			const bool driving = g_memoryDriving.load();
			{
				std::scoped_lock lock(g_captureMutex);
				if (isMenu)
				{
					g_capturedMenu = strings;
					g_menuCaptured = true;
					logger::debug("MCM scripts: recorded a menu list of {} option(s) ({} AMF call(s) running)", strings.size(), amfCalls);
				}
				else
				{
					g_message.pending = true;
					++g_message.seq;
					g_message.text = strings.size() > 0 ? strings[0] : std::string();
					g_message.accept = strings.size() > 1 ? strings[1] : std::string("$Accept");
					g_message.cancel = strings.size() > 2 ? strings[2] : std::string();
					g_message.mod = g_open.load();
					logger::info("MCM scripts: the mod asked a question (ShowMessage) - {}", !driving ? "shown as AMF's popup" :
						g_pressReplay.load() ? "a preset's button press: answered as recorded" : "answered yes: the player said yes to reach the remembered value");
				}
			}
			// A replay has no window to show the question in. Left pending it would hold the queue for good (the watchdog
			// waits for a question showing), so it takes the answer that led to the value being replayed - for a preset's
			// button press (2.6.0), the answer the player gave when it was recorded.
			if (isMessage && driving)
			{
				bool yes = true;
				if (g_pressReplay.load())
				{
					bool recorded = false;
					{
						std::scoped_lock lock(g_captureMutex);
						if (!g_replayAnswers.empty())
						{
							yes = g_replayAnswers.front();
							g_replayAnswers.pop_front();
							recorded = true;
						}
					}
					if (!recorded)
					{
						yes = false;
						logger::warn("presets: the button press asked a question it did not ask when it was recorded - answered no");
					}
					else { logger::info("presets: the button press's question answered {} as recorded", yes ? "yes" : "no"); }
				}
				Answer(yes);
			}
		}

		class InvokeStringAForwarder : public RE::BSScript::IFunction
		{
		public:
			explicit InvokeStringAForwarder(RE::BSTSmartPointer<RE::BSScript::IFunction> a_original) : _original(std::move(a_original)) {}

			const RE::BSFixedString& GetName() const override { return _original->GetName(); }
			const RE::BSFixedString& GetObjectTypeName() const override { return _original->GetObjectTypeName(); }
			const RE::BSFixedString& GetStateName() const override { return _original->GetStateName(); }
			RE::BSScript::TypeInfo GetReturnType() const override { return _original->GetReturnType(); }
			std::uint32_t GetParamCount() const override { return _original->GetParamCount(); }
			void GetParam(std::uint32_t a_idx, RE::BSFixedString& a_name, RE::BSScript::TypeInfo& a_type) const override { _original->GetParam(a_idx, a_name, a_type); }
			std::uint32_t GetStackFrameSize() const override { return _original->GetStackFrameSize(); }
			bool GetIsNative() const override { return _original->GetIsNative(); }
			bool GetIsStatic() const override { return _original->GetIsStatic(); }
			bool GetIsEmpty() const override { return _original->GetIsEmpty(); }
			FunctionType GetFunctionType() const override { return _original->GetFunctionType(); }
			std::uint32_t GetUserFlags() const override { return _original->GetUserFlags(); }
			const RE::BSFixedString& GetDocString() const override { return _original->GetDocString(); }
			void InsertLocals(RE::BSScript::StackFrame* a_frame) override { _original->InsertLocals(a_frame); }
			CallResult Call(const RE::BSTSmartPointer<RE::BSScript::Stack>& a_stack, RE::BSScript::ErrorLogger* a_logger,
				RE::BSScript::Internal::VirtualMachine* a_vm, bool a_arg4) override
			{
				try { Observe(a_stack); }
				catch (...) {}  // recording must never stand in the original's way
				return _original->Call(a_stack, a_logger, a_vm, a_arg4);
			}
			const RE::BSFixedString& GetSourceFilename() const override { return _original->GetSourceFilename(); }
			bool TranslateIPToLineNumber(std::uint32_t a_ip, std::uint32_t& a_line) const override { return _original->TranslateIPToLineNumber(a_ip, a_line); }
			bool GetVarNameForStackIndex(std::uint32_t a_idx, RE::BSFixedString& a_name) const override { return _original->GetVarNameForStackIndex(a_idx, a_name); }
			bool CanBeCalledFromTasklets() const override { return _original->CanBeCalledFromTasklets(); }
			void SetCallableFromTasklets(bool a_callable) override { _original->SetCallableFromTasklets(a_callable); }

		private:
			// nonnull: the one place that makes a forwarder (InstallRecorder) refuses a null slot->func before it, and const means nothing reassigns it
			const RE::BSTSmartPointer<RE::BSScript::IFunction> _original;
		};

		RE::BSTSmartPointer<RE::BSScript::ObjectTypeInfo> g_uiType;  // main thread
		RE::BSTSmartPointer<RE::BSScript::IFunction> g_original;
		RE::BSTSmartPointer<RE::BSScript::IFunction> g_forwarder;
		std::string g_captureState = "not installed";

		RE::BSScript::ObjectTypeInfo::GlobalFuncInfo* FindSlot()
		{
			if (!g_uiType) { return nullptr; }
			const auto funcs = g_uiType->GetGlobalFuncIter();
			for (std::uint32_t i = 0; funcs && i < g_uiType->GetNumGlobalFuncs(); ++i)
			{
				if (funcs[i].func && funcs[i].func->GetName() == "InvokeStringA") { return &funcs[i]; }
			}
			return nullptr;
		}

		// Main thread. Re-checked on every discovery pass: if anything put a different function in the slot since, ours goes
		// back over IT (and forwards to it).
		void InstallRecorder()
		{
			const auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			if (!vm) { return; }
			if (!g_uiType && (!vm->GetScriptObjectType("UI", g_uiType) || !g_uiType))
			{
				g_captureState = "UI is not a loaded script type yet";
				logger::debug("MCM scripts: {} - the recorder waits for the next pass", g_captureState);
				return;
			}
			const auto slot = FindSlot();
			if (!slot)
			{
				g_captureState = "UI.InvokeStringA not found";
				logger::warn("MCM scripts: {} - menu lists and message boxes cannot be shown", g_captureState);
				return;
			}
			if (g_forwarder && slot->func.get() == g_forwarder.get()) { return; }
			// 2.3.0: the forwarder calls the original for everything, so it is never made around a null one
			if (!slot->func)
			{
				g_captureState = "UI.InvokeStringA has no function";
				logger::warn("MCM scripts: {} - menu lists and message boxes cannot be shown", g_captureState);
				return;
			}
			g_original = slot->func;
			g_forwarder.reset(new InvokeStringAForwarder(g_original));
			slot->func = g_forwarder;
			g_captureState = "installed";
			logger::info("MCM scripts: UI.InvokeStringA forwarded through the recorder (original {:X}, forwarder {:X})",
				reinterpret_cast<std::uintptr_t>(g_original.get()), reinterpret_cast<std::uintptr_t>(g_forwarder.get()));
		}

		void RemoveRecorder()
		{
			const auto slot = FindSlot();
			if (slot && g_forwarder && slot->func.get() == g_forwarder.get() && g_original)
			{
				slot->func = g_original;
				logger::info("MCM scripts: UI.InvokeStringA given back its original");
			}
			g_captureState = "not installed";
		}

		// ---------------------------------------------------------------------------------------- the call queue
		//
		// One call at a time, the next started from the previous one's completion - SkyUI's manager is single-threaded
		// too, and _activeOption / _state are shared by every dialog. An op runs on the main thread and calls done()
		// exactly once (from a VM thread when it waited for a call).

		struct Op
		{
			std::string key;  // non-empty: a newer op with the same key replaces this one while it is still waiting
			std::string name;
			std::function<void(std::function<void()>)> run;
			bool change = false;  // a value on its way to the script: leaving the page must not lose it
			// 2.6.0: how long the watchdog lets this op run before the queue moves on. A preset's button press waits longer:
			// a mod's start-up button can run a while inside its OnOptionSelect, and the next press must not start under it.
			int timeoutSec = 15;
		};

		std::mutex g_queueMutex;
		std::deque<Op> g_queue;
		bool g_busy = false;
		Clock::time_point g_busySince{};
		int g_busyTimeoutSec = 15;
		std::string g_busyWith;
		unsigned g_busyTicket = 0;

		void Pump();

		void Enqueue(Op a_op)
		{
			{
				std::scoped_lock lock(g_queueMutex);
				bool replaced = false;
				if (!a_op.key.empty())
				{
					for (auto& queued : g_queue)
					{
						if (queued.key == a_op.key)
						{
							queued = a_op;
							replaced = true;
							break;
						}
					}
				}
				if (!replaced) { g_queue.push_back(std::move(a_op)); }
			}
			Pump();
		}

		void Pump()
		{
			Op op;
			unsigned ticket = 0;
			{
				std::scoped_lock lock(g_queueMutex);
				if (g_busy || g_queue.empty()) { return; }
				g_busy = true;
				g_busySince = Clock::now();
				op = std::move(g_queue.front());
				g_queue.pop_front();
				g_busyWith = op.name;
				g_busyTimeoutSec = op.timeoutSec > 0 ? op.timeoutSec : 15;
				ticket = ++g_busyTicket;
			}
			auto finished = std::make_shared<std::atomic<bool>>(false);
			auto done = [finished, ticket]() {
				if (finished->exchange(true)) { return; }
				{
					std::scoped_lock lock(g_queueMutex);
					if (g_busyTicket != ticket) { return; }  // the watchdog already moved on
					g_busy = false;
					g_busyWith.clear();
				}
				Pump();
			};
			const auto tasks = SKSE::GetTaskInterface();
			if (!tasks)
			{
				done();
				return;
			}
			tasks->AddTask([op = std::move(op), done]() {
				logger::debug("MCM scripts: {}", op.name);
				amf::Call(op.run)(done);
			});
		}

		// A call that never finishes (a script waiting on something that will not come while the game is paused) would
		// hold the queue for good. After 15 s with no question showing, the queue moves on and says so.
		void Watchdog()
		{
			bool stalled = false;
			std::string with;
			int limit = 15;
			{
				std::scoped_lock lock(g_queueMutex);
				limit = g_busyTimeoutSec;
				stalled = g_busy && Clock::now() - g_busySince > std::chrono::seconds(limit);
				with = g_busyWith;
			}
			{
				std::scoped_lock lock(g_captureMutex);
				if (g_message.pending) { stalled = false; }
			}
			if (!stalled) { return; }
			logger::warn("MCM scripts: \"{}\" has not finished after {} s - the queue moves on without it", with, limit);
			{
				std::scoped_lock lock(g_queueMutex);
				g_busy = false;
				++g_busyTicket;
				g_busyWith.clear();
			}
			Pump();
		}

		void ClearQueue(bool a_keepChanges = false)
		{
			std::scoped_lock lock(g_queueMutex);
			if (!a_keepChanges)
			{
				g_queue.clear();
				return;
			}
			// 2.6.0: a backup / restore / press drive's ops are kept too. Erasing them (the player left a page mid-restore)
			// dropped "memory: done", g_memoryDriving stayed set for the rest of the game, and every button press after it
			// went unrecorded with no message (combined run B-20261202-223753-e6a3).
			std::erase_if(g_queue, [](const Op& a_op) { return !a_op.change && !a_op.name.starts_with("memory: "); });
		}

		// Main thread: one call on the config script. a_then runs on a VM thread once it has finished.
		bool Call(const ObjectPtr& a_object, const char* a_function, VarArgs&& a_args, std::function<void(const RE::BSScript::Variable&)> a_then)
		{
			const auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			if (!vm || !a_object) { return false; }
			// 2.2.3: counted as AMF's call from here until the call has finished (its callback runs) or the VM drops it (the
			// callback is released unrun) - the recorder takes what the script hands UI.InvokeStringA meanwhile, even with the
			// Journal open (AMF nested in it)
			struct InFlight
			{
				std::atomic<bool> released{ false };
				InFlight() { g_callsInFlight.fetch_add(1); }
				~InFlight() { Release(); }
				void Release()
				{
					if (!released.exchange(true)) { g_callsInFlight.fetch_sub(1); }
				}
				InFlight(const InFlight&) = delete;
				InFlight& operator=(const InFlight&) = delete;
			};
			auto inFlight = std::make_shared<InFlight>();
			RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> callback{ new ResultFn(
				[then = std::move(a_then), inFlight](const RE::BSScript::Variable& a_result) {
					inFlight->Release();  // finished: anything the script asks UI for from here is not this call's
					if (then) { then(a_result); }
				}) };
			inFlight.reset();  // the callback holds the only reference now
			ObjectPtr object = a_object;
			const bool sent = vm->DispatchMethodCall(object, a_function, &a_args, callback);
			if (!sent) { logger::warn("MCM scripts: {} could not be called on the config script", a_function); }
			return sent;
		}

		VarArgs Args() { return VarArgs{}; }
		VarArgs Args(std::int32_t a_i)
		{
			VarArgs v;
			v.args.resize(1);
			v.args[0].SetSInt(a_i);
			return v;
		}
		VarArgs ArgsF(float a_f)
		{
			VarArgs v;
			v.args.resize(1);
			v.args[0].SetFloat(a_f);
			return v;
		}
		VarArgs ArgsS(const std::string& a_s)
		{
			VarArgs v;
			v.args.resize(1);
			v.args[0].SetString(a_s);
			return v;
		}

		ObjectPtr ScriptOf(int a_mod)
		{
			std::scoped_lock lock(g_mutex);
			if (a_mod < 0 || a_mod >= static_cast<int>(g_mods.size())) { return {}; }
			return g_mods[a_mod]->script;
		}

		// 2.1.6: the menu a queued call belongs to, for the log - "OpenConfig has not finished" named no mod (testing)
		std::string LabelOf(int a_mod)
		{
			std::scoped_lock lock(g_mutex);
			if (a_mod < 0 || a_mod >= static_cast<int>(g_mods.size())) { return {}; }
			return " (" + g_mods[a_mod]->modName + ")";
		}

		// ------------------------------------------------------------------------------- the ops SkyUI's manager makes

		void PrefetchSliders(int a_mod);

		// SetPage(name, index) - OnPageReset fills the buffers - then read them.
		void Build(int a_mod, const ObjectPtr& a_config, int a_page, const std::string& a_name, std::function<void()> a_done)
		{
			VarArgs args;
			args.args.resize(2);
			args.args[0].SetString(a_name);
			args.args[1].SetSInt(a_page);
			const bool sent = Call(a_config, "SetPage", std::move(args), [a_mod, a_config, a_page, a_name, a_done](const RE::BSScript::Variable&) {
				auto options = ReadOptions(a_config);
				bool newPage = false;
				{
					std::scoped_lock lock(g_mutex);
					if (g_open.load() == a_mod)
					{
						newPage = g_session.page != a_page;
						g_session.mod = a_mod;
						g_session.page = a_page;
						g_session.pageName = a_name;
						g_session.options = std::move(options);
						++g_session.generation;
						if (newPage)
						{
							g_session.sliders.clear();
							g_session.sliderShown.clear();
							g_session.sliderGiven.clear();
						}
						// a rebuild can finish while newer nudges wait in the queue: they stay shown, or the next nudge would
						// step from the older value. Once the script has the newest one, what it reports is the truth.
						for (auto it = g_session.sliderShown.begin(); it != g_session.sliderShown.end();)
						{
							const auto given = g_session.sliderGiven.find(it->first);
							if (given != g_session.sliderGiven.end() && given->second == it->second)
							{
								it = g_session.sliderShown.erase(it);
								continue;
							}
							if (it->first >= 0 && it->first < static_cast<int>(g_session.options.size())) { g_session.options[it->first].num = it->second; }
							++it;
						}
						g_session.info.clear();
					}
				}
				PrefetchSliders(a_mod);
				amf::Call(a_done)();
			});
			if (!sent) { amf::Call(a_done)(); }
		}

		// SetPage for a page no longer open: the options it leaves, for a change that reached the script after its page was left.
		void ReadPage(const ObjectPtr& a_config, int a_page, const std::string& a_name, std::function<void(std::vector<Option>)> a_then)
		{
			VarArgs args;
			args.args.resize(2);
			args.args[0].SetString(a_name);
			args.args[1].SetSInt(a_page);
			const bool sent = Call(a_config, "SetPage", std::move(args), [a_config, a_then](const RE::BSScript::Variable&) { amf::Call(a_then)(ReadOptions(a_config)); });
			if (!sent) { amf::Call(a_then)(std::vector<Option>{}); }
		}

		// The page currently open, rebuilt (after every change: the script's own Set*OptionValue calls reach only the Flash
		// panel, and SetOptionFlags never writes back to the arrays - a fresh OnPageReset is the state the script holds).
		void Rebuild(int a_mod, const ObjectPtr& a_config, std::function<void()> a_done)
		{
			int page = -1;
			std::string name;
			{
				std::scoped_lock lock(g_mutex);
				page = g_session.page;
				name = g_session.pageName;
			}
			if (page == -2)
			{
				amf::Call(a_done)();
				return;
			}
			Build(a_mod, a_config, page, name, std::move(a_done));
		}

		void QueueOpen(int a_mod)
		{
			Enqueue({ "", "OpenConfig" + LabelOf(a_mod), [a_mod](std::function<void()> a_done) {
				const auto config = ScriptOf(a_mod);
				if (!config || !Call(config, "OpenConfig", Args(), [a_done](const RE::BSScript::Variable&) { amf::Call(a_done)(); })) { amf::Call(a_done)(); }
			} });
		}

		void QueuePage(int a_mod, int a_page, const std::string& a_name)
		{
			Enqueue({ "page", "SetPage " + a_name, [a_mod, a_page, a_name](std::function<void()> a_done) {
				const auto config = ScriptOf(a_mod);
				if (!config || g_open.load() != a_mod) { amf::Call(a_done)(); return; }
				Build(a_mod, config, a_page, a_name, a_done);
			} });
		}

		void QueueClose(int a_mod)
		{
			// whatever was waiting belonged to the config being closed - but a value on its way still goes in first: a slider
			// shows a nudge at once, so a page left within the rebuild behind it looked set and never was
			ClearQueue(true);
			Enqueue({ "", "CloseConfig" + LabelOf(a_mod), [a_mod](std::function<void()> a_done) {
				const auto config = ScriptOf(a_mod);
				if (!config || !Call(config, "CloseConfig", Args(), [a_done](const RE::BSScript::Variable&) { amf::Call(a_done)(); })) { amf::Call(a_done)(); }
			} });
		}

		void PrefetchSliders(int a_mod)
		{
			std::vector<int> missing;
			{
				std::scoped_lock lock(g_mutex);
				if (g_open.load() != a_mod) { return; }
				for (int i = 0; i < kSlots; ++i)
				{
					if (g_session.options[i].type == kSlider && !g_session.sliders.contains(i)) { missing.push_back(i); }
				}
			}
			for (const int slot : missing)
			{
				Enqueue({ "range:" + std::to_string(slot), "RequestSliderDialogData " + std::to_string(slot), [a_mod, slot](std::function<void()> a_done) {
					const auto config = ScriptOf(a_mod);
					if (!config || g_open.load() != a_mod) { amf::Call(a_done)(); return; }
					if (!Call(config, "RequestSliderDialogData", Args(slot), [a_mod, slot, config, a_done](const RE::BSScript::Variable&) {
							SliderParams p;
							// nonnull: a local array of the addresses of p's five members, never reassigned
							float* fields[] = { &p.start, &p.def, &p.min, &p.max, &p.interval };
							ForArray(config, "_sliderParams", [&](std::uint32_t i, RE::BSScript::Variable& v) { if (i < 5 && v.IsFloat()) { *fields[i] = v.GetFloat(); } });
							if (p.interval <= 0.0f) { p.interval = 1.0f; }
							if (p.max < p.min) { std::swap(p.min, p.max); }
							{
								std::scoped_lock lock(g_mutex);
								if (g_open.load() == a_mod) { g_session.sliders[slot] = p; }
							}
							amf::Call(a_done)();
						}))
					{
						amf::Call(a_done)();
					}
				} });
			}
		}

		// ------------------------------------------------------- Remembered MCM settings: what a change left (RememberedSettings.cpp)

		// A value as the memory stores it: toggle "1"/"0", slider "%.6g", colour and key an integer, menu and input the text.
		std::string MemoryValue(const Option& a_o)
		{
			char buf[32];
			switch (a_o.type)
			{
			case kToggle: return a_o.num != 0.0f ? "1" : "0";
			case kSlider: snprintf(buf, sizeof(buf), "%.6g", a_o.num); return buf;
			case kColor:
			case kKeymap: return std::to_string(static_cast<std::int64_t>(std::lround(a_o.num)));
			default: return a_o.str;  // menu (its shown value) and input
			}
		}

		bool Rememberable(const Option& a_o)
		{
			return a_o.type >= kToggle && a_o.type <= kInput && !a_o.text.empty();
		}

		// Which of the options with this label and type on the page a slot is (two "Enabled" switches in one menu).
		int NthOf(const std::vector<Option>& a_options, int a_slot)
		{
			int nth = 0;
			for (int i = 0; i < a_slot && i < static_cast<int>(a_options.size()); ++i)
			{
				if (a_options[i].type == a_options[a_slot].type && a_options[i].text == a_options[a_slot].text) { ++nth; }
			}
			return nth;
		}

		// A row that runs something instead of holding a value, told from its words (raw key and shown text). Holding g_mutex.
		bool LooksLikeAction(const SMod& a_mod, const Option& a_o)
		{
			return (a_o.type == kToggle || a_o.type == kMenu) && rememberedcore::LooksLikeAction(a_o.text, Tr(&a_mod.translations, a_o.text));
		}

		// What a page holds, by the identity a record uses: type, raw label, which of those on the page.
		std::map<std::tuple<int, std::string, int>, std::string> ValuesOf(const std::vector<Option>& a_options)
		{
			std::map<std::tuple<int, std::string, int>, std::string> out;
			std::map<std::pair<int, std::string>, int> seen;
			for (const Option& o : a_options)
			{
				if (Rememberable(o)) { out[{ o.type, o.text, seen[{ o.type, o.text }]++ }] = MemoryValue(o); }
			}
			return out;
		}

		// The player's change, once the page was rebuilt. Remembered: the row changed (a_menuIndex: the index a menu was set
		// to) and every other row the change moved - "Force first person" turns "Force third person" off, and a record that
		// kept the old value of the other one played the choice back wrong (the owner's camera setting, 2026-11-03). A text
		// row runs something and holds nothing, but what it moved is remembered all the same.
		//
		// A toggle that was pressed and reports the same value is a button, not a setting; so is a row its words name as one
		// (Reset, Uninstall...). Those are never played back. a_before is empty when the page was left before the change ran.
		//
		// 2.6.0 (a_pressed: the change was a SelectOption, a press): a text row pressed, or a toggle found to be a button, is
		// also noted as a BUTTON PRESS a preset can take (presets::NotePress) - named as the player saw it before the press
		// (a "Start" row may say "Stop" once pressed), with the answers given to the questions it asked.
		void RememberChange(int a_mod, const std::string& a_page, const std::vector<Option>& a_before, const std::vector<Option>& a_after, int a_slot, int a_menuIndex,
			bool a_pressed = false)
		{
			if (g_memoryDriving.load() || a_slot < 0 || a_slot >= static_cast<int>(a_after.size())) { return; }
			std::string key;
			std::string entry;
			std::vector<rememberedsettings::Record> records;
			std::optional<rememberedsettings::Record> button;
			std::optional<presetscore::Action> press;
			std::vector<bool> answers;
			if (a_pressed)
			{
				std::scoped_lock lock(g_captureMutex);
				answers = std::move(g_pressAnswers);
				g_pressAnswers.clear();
			}
			{
				std::scoped_lock lock(g_mutex);
				if (a_mod < 0 || a_mod >= static_cast<int>(g_mods.size())) { return; }
				const SMod& mod = *g_mods[a_mod];
				key = "script|" + mod.plugin + "|" + mod.modName;
				entry = mod.entryName;
				const auto record = [&](const Option& a_o, int a_nth, int a_index) {
					rememberedsettings::Record r;
					r.type = static_cast<rememberedsettings::Type>(a_o.type - kToggle);
					r.page = a_page;
					r.text = a_o.text;
					r.nth = a_nth;
					r.value = MemoryValue(a_o);
					r.menuIndex = a_o.type == kMenu ? a_index : -1;
					return r;
				};
				const bool compared = a_before.size() == a_after.size();
				const Option& changed = a_after[a_slot];
				if (Rememberable(changed))
				{
					const bool sameRow = compared && a_before[a_slot].type == changed.type && a_before[a_slot].text == changed.text;
					const bool heldItsValue = changed.type == kToggle && sameRow && MemoryValue(a_before[a_slot]) == MemoryValue(changed);
					if (heldItsValue || LooksLikeAction(mod, changed))
					{
						button = record(changed, NthOf(a_after, a_slot), -1);
						logger::debug("Remembered settings: \"{}\" is a button, not a setting - not remembered", changed.text);
					}
					else { records.push_back(record(changed, NthOf(a_after, a_slot), a_menuIndex)); }
				}
				if (compared)
				{
					const auto was = ValuesOf(a_before);
					std::map<std::pair<int, std::string>, int> seen;
					for (int i = 0; i < static_cast<int>(a_after.size()); ++i)
					{
						const Option& o = a_after[i];
						if (!Rememberable(o)) { continue; }
						const int nth = seen[{ o.type, o.text }]++;
						if (i == a_slot || (o.flags & kFlagHidden) || LooksLikeAction(mod, o)) { continue; }
						const auto it = was.find({ o.type, o.text, nth });
						if (it != was.end() && it->second != MemoryValue(o)) { records.push_back(record(o, nth, -1)); }
					}
				}
				if (a_pressed)
				{
					// the row as the player pressed it: from the page before the press when it was read, else as rebuilt
					const bool fromBefore = a_slot < static_cast<int>(a_before.size()) && a_before[a_slot].type != kEmpty;
					const std::vector<Option>& seenList = fromBefore ? a_before : a_after;
					const Option& pressed = seenList[a_slot];
					const bool isButton = pressed.type == kText || (pressed.type == kToggle && button.has_value());
					if (!isButton)
					{
						logger::debug("presets: \"{}\" was pressed but holds a value ({}) - a setting, not a button press", pressed.text, TypeName(pressed.type));
					}
					else if (pressed.text.empty())
					{
						logger::info("presets: a button with no label was pressed on \"{}\" - not kept as a press (a preset could only guess at it)", a_page);
					}
					else
					{
						presetscore::Action a;
						a.menu = key;
						a.entry = entry;
						a.page = a_page;
						a.type = pressed.type == kToggle ? "toggle" : "text";
						a.text = pressed.text;
						a.nth = NthOf(seenList, a_slot);
						a.answers = answers;
						const std::string shownPage = a_page.empty() ? std::string() : Tr(&mod.translations, a_page);
						const std::string shownRow = Tr(&mod.translations, pressed.text);
						a.shown = shownPage.empty() ? shownRow : shownPage + " > " + shownRow;
						press = std::move(a);
					}
				}
			}
			if (press)
			{
				logger::info("presets: button press noted - {} ({} answer(s) given)", presetscore::ActionLabel(*press), press->answers.size());
				presets::NotePress(*press);
			}
			if (button) { rememberedsettings::ForgetSetting(key, *button); }
			if (!records.empty()) { rememberedsettings::RememberAll(key, entry, records); }
		}

		// An interaction: the Request (when the dialog has one, so _activeOption is this option even if another call ran
		// in between), the accept, then the page rebuilt - and what it left remembered (a_menuIndex: the index a menu
		// was set to, kept as the fallback when its text is not found again).
		void QueueChange(int a_mod, int a_slot, const char* a_request, const char* a_accept, std::function<VarArgs()> a_acceptArgs, const std::string& a_key = {}, int a_menuIndex = -1)
		{
			AMF_REQUIRE_VOID(a_accept);
			AMF_REQUIRE_VOID(a_acceptArgs);
			std::string name = std::string(a_accept) + " " + std::to_string(a_slot);
			int page = -2;
			std::string pageName;
			{
				std::scoped_lock lock(g_mutex);
				page = g_session.page;
				pageName = g_session.pageName;
			}
			// 2.6.0: a SelectOption is a press - the answers given while it runs belong to it (RememberChange)
			const bool pressed = std::string_view(a_accept) == "SelectOption";
			Op op{ a_key, name, [a_mod, a_slot, page, pageName, a_request, a_accept, a_acceptArgs, a_menuIndex, pressed](std::function<void()> a_done) {
				const auto config = ScriptOf(a_mod);
				if (!config) { amf::Call(a_done)(); return; }
				if (pressed)
				{
					std::scoped_lock lock(g_captureMutex);
					g_pressAnswers.clear();
				}
				// the page as it was, for what this change moves; left empty once the page was left (QueueClose keeps this op)
				auto before = std::make_shared<std::vector<Option>>();
				if (g_open.load() == a_mod)
				{
					std::scoped_lock lock(g_mutex);
					*before = g_session.options;
				}
				auto accept = [a_mod, a_slot, page, pageName, a_menuIndex, pressed, config, a_accept, a_acceptArgs, before, a_done]() {
					if (!Call(config, a_accept, amf::Call(a_acceptArgs)(), [a_mod, a_slot, page, pageName, a_menuIndex, pressed, config, before, a_done](const RE::BSScript::Variable&) {
							if (g_open.load() == a_mod)
							{
								Rebuild(a_mod, config, [a_mod, a_slot, pageName, a_menuIndex, pressed, before, a_done]() {
									std::vector<Option> after;
									if (g_open.load() == a_mod)
									{
										std::scoped_lock lock(g_mutex);
										after = g_session.options;
									}
									RememberChange(a_mod, pageName, *before, after, a_slot, a_menuIndex, pressed);
									amf::Call(a_done)();
								});
								return;
							}
							if (page == -2) { amf::Call(a_done)(); return; }
							ReadPage(config, page, pageName, [a_mod, a_slot, pageName, a_menuIndex, pressed, a_done](std::vector<Option> a_after) {
								RememberChange(a_mod, pageName, {}, a_after, a_slot, a_menuIndex, pressed);
								amf::Call(a_done)();
							});
						}))
					{
						amf::Call(a_done)();
					}
				};
				if (!a_request) { accept(); return; }
				// the accept runs on a VM thread here; dispatching from it is what the manager's own events do
				if (!Call(config, a_request, Args(a_slot), [accept](const RE::BSScript::Variable&) { accept(); })) { amf::Call(a_done)(); }
			} };
			op.change = true;
			Enqueue(std::move(op));
		}

		void QueueSelect(int a_mod, int a_slot) { QueueChange(a_mod, a_slot, nullptr, "SelectOption", [a_slot]() { return Args(a_slot); }); }
		void QueueDefault(int a_mod, int a_slot) { QueueChange(a_mod, a_slot, nullptr, "ResetOption", [a_slot]() { return Args(a_slot); }); }
		void QueueSlider(int a_mod, int a_slot, float a_v)
		{
			QueueChange(a_mod, a_slot, "RequestSliderDialogData", "SetSliderValue", [a_slot, a_v]() {
				{
					std::scoped_lock lock(g_mutex);
					g_session.sliderGiven[a_slot] = a_v;
				}
				return ArgsF(a_v);
			}, "slider:" + std::to_string(a_slot));
		}
		// A nudge counts at once: the page rebuild behind it can take a second on a big page, and a nudge stepping from the
		// value still shown would come to the same number as the one before it and collapse into it in the queue.
		void ShowSliderNow(int a_slot, float a_v)
		{
			std::scoped_lock lock(g_mutex);
			g_session.sliderShown[a_slot] = a_v;
			if (a_slot >= 0 && a_slot < static_cast<int>(g_session.options.size())) { g_session.options[a_slot].num = a_v; }
		}
		void QueueMenu(int a_mod, int a_slot, int a_index)
		{
			QueueChange(a_mod, a_slot, "RequestMenuDialogData", "SetMenuIndex", [a_index]() { return Args(a_index); }, {}, a_index);
		}
		void QueueColor(int a_mod, int a_slot, int a_color)
		{
			QueueChange(a_mod, a_slot, "RequestColorDialogData", "SetColorValue", [a_color]() { return Args(a_color); }, "color:" + std::to_string(a_slot));
		}
		void QueueInput(int a_mod, int a_slot, const std::string& a_text)
		{
			QueueChange(a_mod, a_slot, "RequestInputDialogData", "SetInputText", [a_text]() { return ArgsS(a_text); });
		}
		// RemapKey(index, keyCode, conflictControl, conflictName). The conflict is passed empty for now (PLAN: owed) - SkyUI's
		// manager looks it up in the game's control map and every registered config's GetCustomControl first.
		void QueueKey(int a_mod, int a_slot, int a_code)
		{
			QueueChange(a_mod, a_slot, nullptr, "RemapKey", [a_slot, a_code]() {
				VarArgs v;
				v.args.resize(4);
				v.args[0].SetSInt(a_slot);
				v.args[1].SetSInt(a_code);
				v.args[2].SetString("");
				v.args[3].SetString("");
				return v;
			});
		}

		// The menu dialog's list: RequestMenuDialogData runs OnOptionMenuOpen, whose SetMenuDialogOptions reaches the recorder.
		void QueueMenuList(int a_mod, int a_slot)
		{
			{
				std::scoped_lock lock(g_mutex);
				g_session.menuSlot = a_slot;
				g_session.menuReady = false;
			}
			Enqueue({ "menulist", "RequestMenuDialogData " + std::to_string(a_slot), [a_mod, a_slot](std::function<void()> a_done) {
				const auto config = ScriptOf(a_mod);
				if (!config || g_open.load() != a_mod) { amf::Call(a_done)(); return; }
				{
					std::scoped_lock lock(g_captureMutex);
					g_capturedMenu.clear();
					g_menuCaptured = false;
				}
				if (!Call(config, "RequestMenuDialogData", Args(a_slot), [a_mod, a_slot, config, a_done](const RE::BSScript::Variable&) {
						int start = -1;
						ForArray(config, "_menuParams", [&](std::uint32_t i, RE::BSScript::Variable& v) { if (i == 0 && v.IsInt()) { start = v.GetSInt(); } });
						std::vector<std::string> options;
						bool captured = false;
						{
							std::scoped_lock lock(g_captureMutex);
							options = g_capturedMenu;
							captured = g_menuCaptured;
						}
						if (!captured) { logger::warn("MCM scripts: menu {} - no list reached the recorder ({})", a_slot, g_captureState); }
						{
							std::scoped_lock lock(g_mutex);
							if (g_open.load() == a_mod && g_session.menuSlot == a_slot)
							{
								g_session.menuOptions = std::move(options);
								g_session.menuStart = start;
								g_session.menuReady = true;
							}
						}
						amf::Call(a_done)();
					}))
				{
					amf::Call(a_done)();
				}
			} });
		}

		// HighlightOption(i) leaves the mod's help text in _infoText.
		void QueueInfo(int a_mod, int a_slot)
		{
			Enqueue({ "info", "HighlightOption " + std::to_string(a_slot), [a_mod, a_slot](std::function<void()> a_done) {
				const auto config = ScriptOf(a_mod);
				if (!config || g_open.load() != a_mod) { amf::Call(a_done)(); return; }
				if (!Call(config, "HighlightOption", Args(a_slot), [a_mod, a_slot, config, a_done](const RE::BSScript::Variable&) {
						const auto var = Var(config, "_infoText");
						std::string text = var && var->IsString() ? std::string(var->GetString()) : std::string();
						{
							std::scoped_lock lock(g_mutex);
							if (g_open.load() == a_mod) { g_session.info[a_slot] = std::move(text); }
						}
						amf::Call(a_done)();
					}))
				{
					amf::Call(a_done)();
				}
			} });
		}

		// The answer to a ShowMessage, sent as SkyUI's own mod event (SKI_ConfigBase.OnMessageDialogClose reads numArg).
		void Answer(bool a_yes)
		{
			{
				std::scoped_lock lock(g_captureMutex);
				if (!g_message.pending) { return; }
				g_message.pending = false;
				// 2.6.0: the player's answer, kept with the button press it belongs to (a preset may take that press)
				if (!g_memoryDriving.load()) { g_pressAnswers.push_back(a_yes); }
			}
			logger::info("MCM scripts: question answered {}", a_yes ? "yes" : "no");
			if (const auto tasks = SKSE::GetTaskInterface())
			{
				tasks->AddTask([a_yes]() {
					SKSE::ModCallbackEvent event{ "SKICP_messageDialogClosed", "", a_yes ? 1.0f : 0.0f, nullptr };
					if (const auto source = SKSE::GetModCallbackEventSource()) { source->SendEvent(&event); }
				});
			}
		}

		void Open(int a_mod, bool a_byTool)
		{
			const int open = g_open.load();
			if (open == a_mod) { return; }
			if (open >= 0)
			{
				Answer(false);
				QueueClose(open);
			}
			{
				std::scoped_lock lock(g_mutex);
				g_session = Session{};
				g_session.mod = a_mod;
			}
			g_openedByTool.store(a_byTool);
			g_open.store(a_mod);
			QueueOpen(a_mod);
		}

		void Close()
		{
			const int open = g_open.exchange(-1);
			if (open < 0) { return; }
			Answer(false);  // a question still showing would hold the mod's script in its wait loop
			QueueClose(open);
			std::scoped_lock lock(g_mutex);
			g_session = Session{};
		}

		// ---------------------------------------------------------------------------------------------- drawing

		int g_requestedPage = -100;   // render thread: the page last queued, so a frame does not queue it again
		int g_requestedFor = -1;
		int g_menuAsked = -1;         // render thread: the open combo whose list was asked for
		std::pair<unsigned, int> g_infoAsked{ ~0u, -1 };
		std::optional<int> g_capturing;  // render thread: the keymap slot waiting for a key

		// The highlighted option's help (SkyUI's SetInfoText, asked of the script on first highlight) goes to the help bar
		// (2.1.5) - or, with the bar switched off, a popup kept inside the right pane. Hover and controller highlight alike.
		void HelpTooltip(int a_mod, const Session& a_s, int a_slot)
		{
			if (!helpbar::ItemHighlighted()) { return; }
			if (const auto it = a_s.info.find(a_slot); it != a_s.info.end())
			{
				if (!it->second.empty()) { helpbar::OfferForLastItem(Tr(it->second)); }
				return;
			}
			if (g_infoAsked != std::make_pair(a_s.generation, a_slot))
			{
				g_infoAsked = { a_s.generation, a_slot };
				QueueInfo(a_mod, a_slot);
			}
		}

		void DefaultMenu(int a_mod, int a_slot)
		{
			if (ImGui::BeginPopupContextItem("##default"))
			{
				if (ImGui::MenuItem((std::string(icons::kReset) + "  " + TR("AMF_McmScriptDefault", "Reset to default")).c_str())) { QueueDefault(a_mod, a_slot); }
				ImGui::EndPopup();
			}
		}

		// 2.2.4: a control's width on a script page - half the row as before, less when its label needs the room, never under
		// a_minEm text heights (the label then wraps beside it).
		float ScriptControlWidth(const std::string& a_label, float a_minEm)
		{
			const float avail = ImGui::GetContentRegionAvail().x;
			const float half = avail * 0.5f;
			const float least = std::min(ImGui::GetFontSize() * a_minEm, half);
			const float room = avail - mcmstyle::LabelWidth(a_label) - ImGui::GetStyle().ItemInnerSpacing.x;
			return std::clamp(room, least, std::max(least, half));
		}

		// 2.2.4: how wide an option is when nothing on it wraps - what the two-column layout checks against its column.
		float OptionNeed(const Session& a_s, int a_slot)
		{
			const Option& o = a_s.options[a_slot];
			if (o.type == kEmpty || (o.flags & kFlagHidden)) { return 0.0f; }
			const ImGuiStyle& st = ImGui::GetStyle();
			const float font = ImGui::GetFontSize();
			const bool disabled = (o.flags & kFlagDisabled) != 0;
			const std::string text = Tr(o.text);
			float label = mcmstyle::LabelWidth(text);
			if (disabled && o.type != kHeader && !text.empty()) { label += ImGui::CalcTextSize((std::string(icons::kLock) + "  ").c_str()).x; }
			const float gap = st.ItemInnerSpacing.x;
			switch (o.type)
			{
			case kHeader: return label;
			case kText:
			{
				const float value = mcmstyle::LabelWidth(Tr(o.str));
				return label + (label > 0.0f && value > 0.0f ? st.ItemSpacing.x * 3.0f : 0.0f) + value;
			}
			case kToggle: return ImGui::GetFrameHeight() * 2.0f + st.ItemSpacing.x + label;
			case kSlider: return font * 7.0f + gap + label;
			case kMenu: return font * 6.0f + gap + label;
			case kInput: return font * 7.0f + gap + ImGui::CalcTextSize((std::string(icons::kPen) + "  ").c_str()).x + label;
			case kColor: return ImGui::GetFrameHeight() + gap + ImGui::CalcTextSize((std::string(icons::kPalette) + "  ").c_str()).x + label;
			case kKeymap:
			{
				const float button = ImGui::CalcTextSize((std::string(icons::kKeyboard) + "  " + KeyName(static_cast<int>(o.num))).c_str()).x + st.FramePadding.x * 2.0f;
				const float unmap = (o.flags & kFlagWithUnmap) ? ImGui::CalcTextSize(icons::kClear).x + st.FramePadding.x * 2.0f + st.ItemSpacing.x : 0.0f;
				return button + unmap + gap + label;
			}
			default: return label + font * 4.0f;
			}
		}

		void DrawOption(int a_mod, const Session& a_s, int a_slot)
		{
			const Option& o = a_s.options[a_slot];
			if (o.type == kEmpty || (o.flags & kFlagHidden)) { return; }
			const bool disabled = (o.flags & kFlagDisabled) != 0;
			// 2.1.5: an option the mod has switched off carries a lock (the row is greyed as before).
			const std::string label = disabled && o.type != kHeader && !Tr(o.text).empty() ? std::string(icons::kLock) + "  " + Tr(o.text) : Tr(o.text);
			ImGui::PushID(a_slot);
			if (disabled) { ImGui::BeginDisabled(); }
			switch (o.type)
			{
			case kHeader:
				mcmstyle::Heading(label);   // 2.1.5: the theme's heading colour, set apart from the option labels
				break;
			case kText:
			{
				const std::string value = Tr(o.str);
				std::string row = label.empty() ? value : label;
				if (row.empty()) { row = " "; }
				if (ImGui::Selectable((row + "###text").c_str())) { QueueSelect(a_mod, a_slot); }
				// The help and reset menu belong to the row itself, so they are asked before the value line below.
				HelpTooltip(a_mod, a_s, a_slot);
				DefaultMenu(a_mod, a_slot);
				if (!label.empty() && !value.empty())
				{
					const ImVec2 max = ImGui::GetItemRectMax();
					const ImVec2 min = ImGui::GetItemRectMin();
					const float w = ImGui::CalcTextSize(value.c_str()).x;
					// 2.1.5: kept off the column's right edge, so a value never runs into the next column's label (the
					// owner's Atlas screenshot: "DefaultGem Geodes") nor under the pane's edge ("Defaul").
					const float gutter = ImGui::GetStyle().ItemSpacing.x;
					// 2.2.4 (the menu render matrix: "Not Detected" / "API Consumer" drawn over SmoothCam's compatibility labels from
					// text size 2.00): the value goes at the row's right end only while it clears the label; otherwise it goes on
					// its own line under the label, indented.
					if (mcmstyle::LabelWidth(label) + gutter * 2.0f + w <= max.x - min.x)
					{
						ImGui::GetWindowDrawList()->AddText(ImVec2(max.x - w - gutter, (min.y + max.y - ImGui::GetTextLineHeight()) * 0.5f), ImGui::GetColorU32(ImGuiCol_TextDisabled), value.c_str());   // 2.3.0: on the label's line, not the row's top edge
					}
					else
					{
						ImGui::Indent();
						ImGui::PushTextWrapPos(0.0f);
						ImGui::TextDisabled("%s", value.c_str());
						ImGui::PopTextWrapPos();
						ImGui::Unindent();
					}
				}
				break;
			}
			case kToggle:
			{
				bool v = o.num != 0.0f;
				if (widgets::Toggle(label.empty() ? "##toggle" : label.c_str(), &v)) { QueueSelect(a_mod, a_slot); }
				HelpTooltip(a_mod, a_s, a_slot);
				DefaultMenu(a_mod, a_slot);
				break;
			}
			case kSlider:
			{
				const auto it = a_s.sliders.find(a_slot);
				const std::string format = SliderFormat(o.str);
				if (it == a_s.sliders.end())
				{
					char shown[128]{};
					snprintf(shown, sizeof(shown), format.c_str(), o.num);
					ImGui::TextUnformatted(label.c_str());
					ImGui::SameLine();
					ImGui::TextDisabled("%s", shown);
					break;
				}
				const SliderParams& p = it->second;
				float v = o.num;
				const float before = v;
				// 2.2.4: half the row as before, less when the label needs the room (down to 7 text heights); the label wraps
				ImGui::SetNextItemWidth(ScriptControlWidth(label, 7.0f));
				if (precise::SliderFloat(("##slider" + std::to_string(a_slot)).c_str(), &v, p.min, p.max, format.c_str()))
				{
					// the slider's interval can be coarser than the shown digit: a one-digit nudge moves a whole interval
					if (v != before && std::fabs(v - before) < p.interval * 0.5f) { v = before + (v > before ? p.interval : -p.interval); }
					v = p.min + std::round((v - p.min) / p.interval) * p.interval;
					v = std::clamp(v, p.min, p.max);
					if (v != before)
					{
						ShowSliderNow(a_slot, v);
						QueueSlider(a_mod, a_slot, v);
					}
				}
				HelpTooltip(a_mod, a_s, a_slot);
				DefaultMenu(a_mod, a_slot);
				mcmstyle::LabelAfter(label);
				break;
			}
			case kMenu:
			{
				const std::string current = Tr(o.str);
				ImGui::SetNextItemWidth(ScriptControlWidth(label, 6.0f));
				const bool open = theme::BeginComboTight("##menu", current.c_str());
				HelpTooltip(a_mod, a_s, a_slot);
				if (open)
				{
					if (g_menuAsked != a_slot)
					{
						g_menuAsked = a_slot;
						QueueMenuList(a_mod, a_slot);
					}
					if (a_s.menuSlot == a_slot && a_s.menuReady)
					{
						for (int i = 0; i < static_cast<int>(a_s.menuOptions.size()); ++i)
						{
							const std::string text = Tr(a_s.menuOptions[i]) + "##" + std::to_string(i);
							if (ImGui::Selectable(text.c_str(), i == a_s.menuStart)) { QueueMenu(a_mod, a_slot, i); }
						}
						if (a_s.menuOptions.empty()) { ImGui::TextDisabled("-"); }
					}
					else
					{
						ImGui::TextDisabled("%s", TR("AMF_McmScriptLoading", "Loading..."));
					}
					ImGui::EndCombo();
				}
				else if (g_menuAsked == a_slot)
				{
					g_menuAsked = -1;  // closed: the next opening asks again (a list can change with the mod's state)
				}
				DefaultMenu(a_mod, a_slot);
				mcmstyle::LabelAfter(label);
				break;
			}
			case kColor:
			{
				const auto rgb = static_cast<std::uint32_t>(static_cast<std::int64_t>(o.num)) & 0xFFFFFF;
				float col[3]{ ((rgb >> 16) & 0xFF) / 255.0f, ((rgb >> 8) & 0xFF) / 255.0f, (rgb & 0xFF) / 255.0f };
				// 2.2.4: the swatch, then its label wrapped inside the row (ColorEdit3's own label would run past the edge)
				if (ImGui::ColorEdit3("##color", col, ImGuiColorEditFlags_NoInputs))
				{
					const auto c = [](float f) { return static_cast<std::uint32_t>(std::lround(std::clamp(f, 0.0f, 1.0f) * 255.0f)); };
					QueueColor(a_mod, a_slot, static_cast<int>((c(col[0]) << 16) | (c(col[1]) << 8) | c(col[2])));
				}
				HelpTooltip(a_mod, a_s, a_slot);
				DefaultMenu(a_mod, a_slot);
				if (!label.empty()) { mcmstyle::LabelAfter(std::string(icons::kPalette) + "  " + label); }
				break;
			}
			case kKeymap:
			{
				const int code = static_cast<int>(o.num);
				const bool waiting = g_capturing && *g_capturing == a_slot;
				// 2.5.0 (polish B12): while waiting the button says what to do and how to back out, as the MCM Helper and Prisma
				// rows do - it showed only "..." here
				const std::string button = std::string(icons::kKeyboard) + "  " +
					(waiting ? std::string(TR("AMF_McmPressKey", "Press a key or button (Esc cancels)")) : KeyName(code)) + "###key";
				if (ImGui::Button(button.c_str()) && !waiting)
				{
					g_capturing = a_slot;
					input::ArmKeyRowCapture();
				}
				HelpTooltip(a_mod, a_s, a_slot);
				DefaultMenu(a_mod, a_slot);
				if (o.flags & kFlagWithUnmap)
				{
					ImGui::SameLine();
					if (ImGui::SmallButton((std::string(icons::kClear) + "##unmap").c_str())) { QueueKey(a_mod, a_slot, -1); }  // SkyUI's unmap sends -1
				}
				mcmstyle::LabelAfter(label);
				if (waiting) { input::KeepKeyRowCapture(); }
				if (waiting && !input::IsKeyCaptureArmed())
				{
					// 2.4.0: a pad button too, as its SKSE code (right bumper 275). -1: cancelled, the row keeps its key
					const std::int32_t key = input::LastCapturedMcmKey();
					g_capturing.reset();
					if (key >= 0) { QueueKey(a_mod, a_slot, key); }
				}
				break;
			}
			case kInput:
			{
				char buffer[512]{};
				strncpy_s(buffer, o.str.c_str(), _TRUNCATE);
				ImGui::SetNextItemWidth(ScriptControlWidth(std::string(icons::kPen) + "  " + label, 7.0f));
				ImGui::InputText("##input", buffer, sizeof(buffer));
				keyboard::NoteTextField(ImGui::GetItemID());
				if (ImGui::IsItemDeactivatedAfterEdit() && o.str != buffer) { QueueInput(a_mod, a_slot, buffer); }
				HelpTooltip(a_mod, a_s, a_slot);
				DefaultMenu(a_mod, a_slot);
				mcmstyle::LabelAfter(std::string(icons::kPen) + "  " + label);
				break;
			}
			default:
				ImGui::TextDisabled("%s", icons::kWarning);
				ImGui::SameLine();
				ImGui::TextDisabled(TR("AMF_McmUnknownOption", "%s (SkyUI option type %d)"), label.c_str(), o.type);
				break;
			}
			if (disabled) { ImGui::EndDisabled(); }
			ImGui::PopID();
		}

		// The question box. a_owner: the page asking to draw it ("script|3", "helper|Soulsy HUD"); a_title: that mod's
		// name, shown as the box's heading; a_table: that mod's own translations (null: the script mod being drawn).
		//
		// 2.5.0 (polish A2-A4, B18). Three faults of the box as 2.4.3 left it:
		//  - it opened wherever the first one ever had (utils/ModalBox.h) - now centred on the menu each time;
		//  - on an MCM Helper page its text was looked up in the table of the last SCRIPT mod drawn, so Soulsy HUD's
		//    "$SoulsyHUD_SetCreatedMsg" showed as a tidied key - the page now hands over its own mod's table;
		//  - left unanswered it was drawn by whichever MCM page came next, under another mod's name, while the first
		//    mod's script kept waiting - the page that first drew it owns it, and a different page (or no page: the menu
		//    closed, Frame below) answers it "no", as closing SkyUI's own menu does.
		void DrawQuestion(const std::string& a_owner, const std::string& a_title, const Table* a_table)
		{
			Message m;
			{
				std::scoped_lock lock(g_captureMutex);
				m = g_message;
			}
			if (!m.pending) { return; }
			if (m.seq != g_questionSeq)
			{
				g_questionSeq = m.seq;
				g_questionOwner = a_owner;
			}
			else if (g_questionOwner != a_owner)
			{
				logger::info("MCM scripts: a question from \"{}\" was still open when \"{}\" was drawn - answered no", g_questionOwner, a_owner);
				Answer(false);
				return;
			}
			g_questionDrawFrame = ImGui::GetFrameCount();
			const Table* const table = a_table ? a_table : g_drawTable;
			if (!ImGui::IsPopupOpen("##skyuiquestion")) { ImGui::OpenPopup("##skyuiquestion"); }
			modalbox::CenterNext();
			if (ImGui::BeginPopupModal("##skyuiquestion", nullptr, modalbox::kFlags))
			{
				if (!a_title.empty())
				{
					ImGui::PushStyleColor(ImGuiCol_Text, theme::HeaderTextColor());
					ImGui::TextUnformatted(a_title.c_str());
					ImGui::PopStyleColor();
					ImGui::Separator();
				}
				ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
				ImGui::TextUnformatted(Tr(table, m.text).c_str());
				ImGui::PopTextWrapPos();
				ImGui::Spacing();
				const std::string accept = Tr(table, m.accept.empty() ? std::string("$Accept") : m.accept);
				const std::string cancel = m.cancel.empty() ? std::string() : Tr(table, m.cancel);
				const float width = modalbox::ButtonWidth({ accept.c_str(), cancel.empty() ? nullptr : cancel.c_str() });
				if (ImGui::Button((accept + "##yes").c_str(), ImVec2(width, 0.0f)))
				{
					Answer(true);
					ImGui::CloseCurrentPopup();
				}
				if (!cancel.empty())
				{
					ImGui::SameLine();
					// Escape and B say no, where the mod offered a no
					if (ImGui::Button((cancel + "##no").c_str(), ImVec2(width, 0.0f)) || modalbox::CancelPressed())
					{
						Answer(false);
						ImGui::CloseCurrentPopup();
					}
				}
				ImGui::EndPopup();
			}
		}

		// The question on a script mod's own page: owned by that mod, under its name, read with its table.
		void DrawQuestion(int a_mod)
		{
			std::string title;
			{
				std::scoped_lock lock(g_mutex);
				if (a_mod >= 0 && a_mod < static_cast<int>(g_mods.size())) { title = g_mods[a_mod]->entryName.empty() ? g_mods[a_mod]->modName : g_mods[a_mod]->entryName; }
			}
			DrawQuestion("script|" + std::to_string(a_mod), title, nullptr);
		}

		void DrawTab(int a_mod, const std::string& a_rawPage)
		{
			// a replay is driving a menu (right after a load): opening a page now would close that menu and drop the rest of the
			// replay's queue, and with it the op that ends the drive
			if (g_memoryDriving.load())
			{
				g_lastDrawFrame = ImGui::GetFrameCount();
				PageNote(icons::kInfo, TR("AMF_McmMemSettingNow", "Setting this menu's remembered values. One moment."));
				return;
			}
			if (g_open.load() != a_mod)
			{
				Open(a_mod, false);
				g_requestedPage = -100;
				g_menuAsked = -1;
				g_capturing.reset();
			}
			g_lastDrawFrame = ImGui::GetFrameCount();

			int page = -3;  // -3: no longer offered
			std::string plugin;
			{
				std::scoped_lock lock(g_mutex);
				SMod& mod = *g_mods[a_mod];
				// Follows a language change (2.1.1), read again on the drawing thread under the lock; see McmLoader.
				if (const std::string lang = TextLanguage(); !mod.plugin.empty() && mod.translationsLanguage != lang)
				{
					mod.translations = LoadTranslations(mod.plugin);
					mod.translationsLanguage = lang;
				}
				g_drawTable = &mod.translations;
				plugin = mod.plugin;
				if (mod.pages.empty() && a_rawPage.empty()) { page = -1; }
				for (std::size_t i = 0; i < mod.pages.size(); ++i)
				{
					if (mod.pages[i] == a_rawPage) { page = static_cast<int>(i); }
				}
			}
			helpbar::Want(plugin + "|" + a_rawPage);   // 2.1.5: this page's option help goes to the bar under the pane
			PageNote(icons::kInfo, Fmt(TR("AMF_McmScriptNote", "Drawn from %s's own SkyUI script. Changes go to that script, as in SkyUI's menu."),
				plugin.c_str()));
			if (page == -3)
			{
				PageNote(icons::kInfo, TR("AMF_McmScriptEmpty", "Nothing on this page."));
				return;
			}

			Session s;
			{
				std::scoped_lock lock(g_mutex);
				s = g_session;
			}
			if (s.page != page && (g_requestedPage != page || g_requestedFor != a_mod))
			{
				g_requestedPage = page;
				g_requestedFor = a_mod;
				QueuePage(a_mod, page, a_rawPage);
			}
			if (s.page != page)
			{
				PageNote(icons::kLoading, TR("AMF_McmScriptLoading", "Loading..."));
				DrawQuestion(a_mod);
				return;
			}

			{
				bool busy = false;
				{
					std::scoped_lock lock(g_queueMutex);
					busy = g_busy && Clock::now() - g_busySince > std::chrono::milliseconds(1500);
				}
				if (busy) { PageNote(icons::kLoading, TR("AMF_McmScriptWaiting", "Waiting for the mod's script...")); }
			}

			int last = -1;
			for (int i = 0; i < kSlots; ++i)
			{
				if (s.options[i].type != kEmpty) { last = i; }
			}
			if (last < 0)
			{
				PageNote(icons::kInfo, TR("AMF_McmScriptEmpty", "Nothing on this page."));
			}
			else
			{
				// 2.1.5: a real gutter between the two columns (the player's [MCM] uColumnGap, half a line by default), so
				// the left column's right-aligned values no longer touch the right column's labels; the player's row
				// spacing and label / value colours for the body (PageScope).
				const mcmstyle::PageScope look;
				// 2.2.4 (the menu render matrix: SmoothCam's right column cut "Force camera to thirdpers(on)" at the window's
				// edge from text size 2.00, and its status values sat on their labels): the two columns stay only while every
				// option fits its column whole; otherwise the page is ONE column - the left column's options, then the right
				// column's, so each section keeps its own options under it.
				const float column = (ImGui::GetContentRegionAvail().x - mcmstyle::PageScope::ColumnPadding() * 4.0f) * 0.5f;
				float widest = 0.0f;
				for (int i = 0; i <= last; ++i) { widest = std::max(widest, OptionNeed(s, i)); }
				if (widest <= column)
				{
					if (ImGui::BeginTable("##skyuipage", 2, ImGuiTableFlags_SizingStretchSame))
					{
						for (int row = 0; row <= last / 2; ++row)
						{
							ImGui::TableNextRow();
							for (int col = 0; col < 2; ++col)
							{
								ImGui::TableNextColumn();
								DrawOption(a_mod, s, row * 2 + col);
							}
						}
						ImGui::EndTable();
					}
				}
				else
				{
					static std::pair<unsigned, int> s_oneColumnLogged{ 0u, -100 };
					if (s_oneColumnLogged != std::make_pair(static_cast<unsigned>(s.generation), page))
					{
						s_oneColumnLogged = { static_cast<unsigned>(s.generation), page };
						logger::info("MCM scripts: page {} drawn as one column (widest option {:.0f} px, column {:.0f} px)", page, widest, column);
					}
					for (int col = 0; col < 2; ++col)
					{
						for (int row = 0; row <= last / 2; ++row) { DrawOption(a_mod, s, row * 2 + col); }
					}
				}
			}
			DrawQuestion(a_mod);
		}

		// ------------------------------------------------------------------------------------------- discovery

		std::atomic<unsigned> g_loadGeneration{ 0 };

		void SetTabsVisible(SMod& a_mod, bool a_on)
		{
			for (const auto& [raw, tab] : a_mod.tabs) { registry::SetPageVisible(a_mod.entryName.c_str(), tab.c_str(), a_on); }
		}

		// Main thread, g_mutex held: register a tab for every page the script offers now, show them, hide the rest.
		void SyncTabs(std::size_t a_index)
		{
			SMod& mod = *g_mods[a_index];
			std::vector<std::string> wanted = mod.pages;
			if (wanted.empty()) { wanted.push_back(""); }  // no Pages: everything is on the "" page
			std::set<std::string> used;
			for (const auto& [raw, tab] : mod.tabs) { used.insert(tab); }
			for (const auto& raw : wanted)
			{
				if (mod.tabs.contains(raw)) { continue; }
				std::string name = raw.empty() ? std::string(TR("AMF_McmSettingsTab", "Settings")) : Tr(&mod.nameTranslations, raw);
				if (name.empty()) { name = TR("AMF_McmSettingsTab", "Settings"); }
				const std::string base = name;
				for (int n = 2; used.contains(name); ++n) { name = base + " (" + std::to_string(n) + ")"; }
				used.insert(name);
				const int index = static_cast<int>(a_index);
				if (registry::RegisterFn(mod.entryName.c_str(), name.c_str(), [index, raw]() { DrawTab(index, raw); }, true))
				{
					mod.tabs.emplace(raw, name);
				}
			}
			for (const auto& [raw, tab] : mod.tabs)
			{
				const bool show = settings::Get().loadSkyUIScriptMenus && detail::IsImported("script|" + mod.plugin + "|" + mod.modName) &&
				                  std::find(wanted.begin(), wanted.end(), raw) != wanted.end();
				registry::SetPageVisible(mod.entryName.c_str(), tab.c_str(), show);
			}
		}

		// Quests already reported as holding an unsettled variable (one log line per quest, not one per pass).
		std::set<RE::FormID> g_warnedUnstable;

		// 2.4.2 - the save-load stutter since 2.3.0 (Nexus 2026-11-05/06): every discovery pass walked every quest in the game
		// through the guarded attached-script lookup, 160-220 ms of main-thread time on a big list, at 2, 5, 10, 20 and 40 s
		// after a load and later - and the 2 s and 5 s passes piled up behind the loading screen and ran back to back.
		// The first pass after a load (or a new game) still walks every quest. It remembers the quests that carry an
		// SKI_ConfigBase script, or that were left for a later pass; the timed passes after it look at those quests only (a
		// quest's attached scripts are bound when the game loads, so a quest with no config script will not grow one while the
		// game runs). The AMF menu opening still asks for a full walk. A timed pass that arrives within 1.5 s of the last one is
		// merged into it.
		std::vector<RE::FormID> g_candidates;    // main thread only (DiscoverNow runs from SKSE tasks)
		bool g_fullWalkDone = false;
		Clock::time_point g_lastPassEnd{};

		// ------------------------------------------------------------------- the guarded attached-script lookup (2.3.0)
		//
		// WHY (a Nolvus user's crash on 2.2.3, Skyrim 1.5.97, 2026-10-25): discovery called vm->FindBoundObject(handle,
		// "SKI_ConfigBase") for every quest. Inside that call the engine walked the scripts attached to QuickLootIE's MCM quest
		// (handle 0xFFFFFE0EA001), met a script object whose type word read 0x72 and copied it as a smart pointer: "lock inc
		// [rax]" with rax = 0x72 (SkyrimSE+12705B7), a write to address 0x72. The engine judges nothing before that write, and no
		// check of ours can reach inside its call. So the list is read here instead, under the VM's own attachedScriptsLock (the
		// lock that guards the table), every word judged by slotguard::JudgeScript before anything is copied; the smart-pointer
		// copy (the only write) is made under the lock, on an object whose words all looked live. An unstable quest is left for
		// a later pass (rule 17).
		//
		// Asked, not assumed (rule 30): until the table read has agreed once with the VM's own FindBoundObject, each config it
		// finds is also looked up the engine's way and the two compared; a disagreement turns the table read off for the session
		// (back to the engine call, as 2.2.3 did, with an error in the log), so a CommonLib layout that did not match this
		// runtime could cost a guard, never a menu.
		static_assert(sizeof(RE::BSScript::Internal::AttachedScript) == 8);
		static_assert(sizeof(RE::BSFixedString) == 8);
		static_assert(sizeof(RE::BSScript::ObjectTypeInfo) == slotguard::kTypeSpan);

		enum class Bound
		{
			kNone,      // no script of that class on the handle
			kFound,     // found; the out-parameter holds it
			kUnstable,  // a word on the way could not be live: look again on a later pass
		};

		// 0 not yet compared with the engine's lookup, 1 agreed, -1 disagreed (the engine's lookup is used for the session)
		std::atomic<int> g_tableRead{ 0 };

		Bound FindBoundGuarded(RE::BSScript::Internal::VirtualMachine& a_vm, RE::VMHandle a_handle, const char* a_class,
			std::uintptr_t a_pooled, ObjectPtr& a_out)
		{
			RE::BSSpinLockGuard locker(a_vm.attachedScriptsLock);
			const auto it = a_vm.attachedScripts.find(a_handle);
			if (it == a_vm.attachedScripts.end()) { return Bound::kNone; }
			const auto& scripts = it->second;
			const auto count = scripts.size();
			if (count == 0) { return Bound::kNone; }
			const auto data = scripts.data();
			// a quest carries a few scripts; a count in the thousands, or a list that is not mapped, is a table being rewritten
			if (count > 1024 || !data || !slotguard::Readable(data, count * sizeof(RE::BSScript::Internal::AttachedScript))) { return Bound::kUnstable; }
			for (std::uint32_t i = 0; i < count; ++i)
			{
				const auto object = slotguard::AttachedPointer(slotguard::WordAt(reinterpret_cast<std::uintptr_t>(std::addressof(data[i]))));
				if (object == 0) { continue; }  // an emptied slot
				switch (slotguard::JudgeScript(object, a_class, a_pooled))
				{
				case slotguard::Script::kUnstable:
					return Bound::kUnstable;
				case slotguard::Script::kMatch:
					a_out = ObjectPtr(reinterpret_cast<RE::BSScript::Object*>(object));  // the one write: its reference count, judged live, under the lock
					return Bound::kFound;
				case slotguard::Script::kNoMatch:
					break;
				}
			}
			return Bound::kNone;
		}

		// FindBoundGuarded, compared with the engine's own lookup until the two have agreed once.
		Bound FindBound(RE::BSScript::Internal::VirtualMachine& a_vm, RE::VMHandle a_handle, const char* a_class, std::uintptr_t a_pooled,
			ObjectPtr& a_out)
		{
			if (g_tableRead.load() < 0)
			{
				return a_vm.FindBoundObject(a_handle, a_class, a_out) && a_out ? Bound::kFound : Bound::kNone;
			}
			const Bound guarded = FindBoundGuarded(a_vm, a_handle, a_class, a_pooled, a_out);
			if (guarded == Bound::kUnstable || g_tableRead.load() > 0) { return guarded; }
			// not compared yet: every word on this handle looked live, so the engine's walk reads the same sane memory
			ObjectPtr engine;
			const bool engineFound = a_vm.FindBoundObject(a_handle, a_class, engine) && engine;
			if (engineFound == (guarded == Bound::kFound) && (!engineFound || engine.get() == a_out.get()))
			{
				if (engineFound && g_tableRead.exchange(1) == 0)
				{
					logger::info("MCM scripts: the attached-script table read agrees with the VM's own lookup (handle {:#x}) - discovery now reads it guarded, without the VM call",
						a_handle);
				}
				return guarded;
			}
			if (g_tableRead.exchange(-1) >= 0)
			{
				logger::error("MCM scripts: the attached-script table read disagrees with the VM's own lookup on handle {:#x} (table {}, VM {}) - using the VM's lookup for this session",
					a_handle, guarded == Bound::kFound ? "found" : "nothing", engineFound ? "found" : "nothing");
			}
			a_out = engine;
			return engineFound ? Bound::kFound : Bound::kNone;
		}

		void DiscoverNow(bool a_full)
		{
			const auto passStart = Clock::now();
			const slotguard::PassScope regionCache;  // 2.4.2: VirtualQuery answers cached for this pass only (SlotGuard.h)
			const auto vm = RE::BSScript::Internal::VirtualMachine::GetSingleton();
			const auto dataHandler = RE::TESDataHandler::GetSingleton();
			const auto policy = vm ? vm->GetObjectHandlePolicy() : nullptr;
			if (!vm || !dataHandler || !policy)
			{
				logger::debug("MCM scripts: no VM / data handler yet - discovery waits for the next pass");
				return;
			}
			if (g_skyuiTable.empty()) { g_skyuiTable = LoadTranslations("SkyUI_SE"); }
			if (settings::Get().loadSkyUIScriptMenus) { InstallRecorder(); }

			int found = 0;
			int added = 0;
			int unregistered = 0;
			int deferred = 0;
			const RE::BSFixedString configBase("SKI_ConfigBase");  // its pooled pointer: the fast compare in the guarded lookup
			const auto configBasePooled = *reinterpret_cast<const std::uintptr_t*>(std::addressof(configBase));
			const bool walkAll = a_full || !g_fullWalkDone;
			std::vector<RE::TESQuest*> quests;
			if (walkAll)
			{
				const auto& all = dataHandler->GetFormArray<RE::TESQuest>();
				quests.assign(all.begin(), all.end());
			}
			else
			{
				quests.reserve(g_candidates.size());
				for (const auto id : g_candidates)
				{
					if (const auto q = RE::TESForm::LookupByID<RE::TESQuest>(id)) { quests.push_back(q); }
				}
			}
			std::vector<RE::FormID> candidates;
			std::size_t walked = 0;
			for (const auto quest : quests)
			{
				if (!quest) { continue; }
				++walked;
				const auto handle = policy->GetHandleForObject(RE::TESQuest::FORMTYPE, quest);
				if (!handle) { continue; }
				ObjectPtr config;
				// 2.3.0: not vm->FindBoundObject - the engine's walk wrote through a script object's type word (0x72) on a Nolvus
				// list (2026-10-25); the guarded lookup judges every word first and leaves an unsettled quest for a later pass
				const Bound bound = FindBound(*vm, handle, "SKI_ConfigBase", configBasePooled, config);
				if (bound != Bound::kNone) { candidates.push_back(quest->GetFormID()); }
				if (bound == Bound::kUnstable)
				{
					++deferred;
					if (g_warnedUnstable.insert(quest->GetFormID()).second)
					{
						logger::warn("MCM scripts: quest {:08X} ({}) - a script attached to it does not look like a live object yet (handle {:#x}); left for a later pass",
							quest->GetFormID(), quest->GetFormEditorID() ? quest->GetFormEditorID() : "", handle);
					}
					continue;
				}
				if (bound != Bound::kFound || !config) { continue; }
				if (IsType(config, "MCM_ConfigBase")) { continue; }  // MCM Helper's - phases 1-2 draw those from config.json
				// SkyUI registered it (_configManager set) - OR its script has run its own set-up (_initialized: OnGameReload ran
				// OnConfigInit, so ModName and Pages are filled) and SkyUI simply has not, or will not, take it in: a big list
				// whose configs register minutes after a new game, past SkyUI's 128 limit (RegisterMod returns -1 and leaves
				// _configManager None), or a manager replaced by MCM Unlocked / a Barzing layout. SKI_ConfigBase uses
				// _configManager only to remember that it registered (SkyUI 5.2's source: set in OnConfigManagerReady, cleared by
				// SKICP_configManagerReset, never called), so AMF drives such a config the same way (Soulsthat, 2026-10-04: CBBE 3BA,
				// moreHUD, T.N.G., Wyrmstooth ... missing from AMF in his list).
				const auto manager = Var(config, "_configManager");
				// the VALUE, not the type: "_configManager = none" leaves an object-typed None, which IsNoneObject (a None
				// TYPE) does not report - tested 2026-10-04 with TestBench papyrus var after SkyUI's own reset event.
				// 2.2.2: judged from the slot's raw words, never by copying its pointer (GetObject raises the target's reference
				// count - a write through whatever the slot holds). A slot holding a made-up pointer means the script object is
				// still being set up, or the VM is writing it right now: leave this quest for a later pass.
				const auto managerSlot = manager ? SlotOf(*manager) : slotguard::Slot::kNotPointer;
				if (managerSlot == slotguard::Slot::kUnstable)
				{
					++deferred;
					if (g_warnedUnstable.insert(quest->GetFormID()).second)
					{
						logger::warn("MCM scripts: quest {:08X} - SKI_ConfigBase._configManager holds {:#x}, not a live object (script object flags: constructed {}, initialized {}, valid {}, {} propert(ies) still to set); left for a later pass",
							quest->GetFormID(), slotguard::RawValue(manager), config->IsConstructed(), config->IsInitialized(), config->IsValid(),
							static_cast<unsigned>(config->remainingPropsToInit));
					}
					continue;
				}
				const bool registered = managerSlot == slotguard::Slot::kPointer;
				const auto initVar = Var(config, "_initialized");
				const bool initialized = initVar && initVar->IsBool() && initVar->GetBool();
				if (!registered && !initialized) { continue; }  // not set up yet - a later pass looks again
				const auto nameVar = config->GetProperty("ModName");
				if (nameVar && !SlotStable(nameVar)) { ++deferred; continue; }  // ModName being written - a later pass looks again
				const std::string modName = nameVar && nameVar->IsString() ? std::string(nameVar->GetString()) : std::string();
				if (modName.empty()) { continue; }
				const auto pages = ReadStringArray(config->GetProperty("Pages"));
				++found;
				if (!registered) { ++unregistered; }

				std::scoped_lock lock(g_mutex);
				std::size_t index = g_mods.size();
				for (std::size_t i = 0; i < g_mods.size(); ++i)
				{
					if (g_mods[i]->questId == quest->GetFormID()) { index = i; }
				}
				if (index == g_mods.size())
				{
					auto mod = std::make_unique<SMod>();
					mod->questId = quest->GetFormID();
					const auto file = quest->GetFile(0);
					mod->plugin = file ? std::filesystem::path(std::string(file->GetFilename())).stem().string() : std::string();
					mod->modName = modName;
					mod->translations = LoadTranslations(mod->plugin);
					mod->translationsLanguage = TextLanguage();
					mod->nameTranslations = LoadNameTranslations(mod->plugin);
					mod->entryName = Tr(&mod->nameTranslations, modName);
					if (mod->entryName.empty()) { mod->entryName = mod->plugin; }
					mod->entryName += " (MCM)";
					g_mods.push_back(std::move(mod));
					++added;
					logger::info("MCM scripts: {} - quest {:08X} ({}), script {}, {} page(s){}", g_mods.back()->entryName, quest->GetFormID(),
						g_mods.back()->plugin, config->GetTypeInfo() ? config->GetTypeInfo()->GetName() : "?", pages.size(),
						registered ? "" : " - not registered with SkyUI's manager; AMF drives it directly");
				}
				SMod& mod = *g_mods[index];
				mod.script = config;
				mod.present = true;
				mod.registered = registered;
				mod.pages = pages;
				SyncTabs(index);
			}
			if (walkAll)
			{
				g_candidates = std::move(candidates);
				g_fullWalkDone = true;
			}
			else
			{
				// a revisit keeps every candidate it was given (a quest whose lookup now reads none stays listed until the next full walk)
			}
			const auto passMs = std::chrono::duration<double, std::milli>(Clock::now() - passStart).count();
			g_lastPassEnd = Clock::now();
			logger::info("MCM scripts: discovery - {} script-only SkyUI menu(s) in this game, {} new, {} not registered with SkyUI's manager, {} left for a later pass (script variables not settled yet)",
				found, added, unregistered, deferred);
			logger::info("MCM scripts: discovery pass took {:.1f} ms ({} walk, {} quest(s) looked at, {} candidate(s) kept; region checks: {} VirtualQuery, {} cached)",
				passMs, walkAll ? "full" : "candidates only", walked, g_candidates.size(), slotguard::PassScope::Queries(), slotguard::PassScope::Hits());
			mcmloader::WarmSortRules();   // the menus this pass found, judged off the render thread (McmLoader.h)
		}

		// After a load the configs register with SkyUI over the first half-minute: look a few times.
		void ScheduleDiscovery()
		{
			const unsigned generation = ++g_loadGeneration;
			std::thread([generation]() {
				// passes at 2, 5, 10, 20 and 40 s, then 1, 2, 4 and 8 minutes: on a big list a new game's configs set themselves up
				// for minutes (Soulsthat's, 2026-10-04); the AMF menu opening looks again too (RequestDiscovery)
				for (const int gap : { 2, 3, 5, 10, 20, 20, 60, 120, 240 })
				{
					std::this_thread::sleep_for(std::chrono::seconds(gap));
					if (g_loadGeneration.load() != generation || !settings::Get().loadSkyUIScriptMenus) { return; }
					if (const auto tasks = SKSE::GetTaskInterface()) { tasks->AddTask([]() { Discover(); }); }
				}
			}).detach();
		}

		std::atomic<bool> g_watchdogRunning{ false };

		void StartWatchdog()
		{
			if (g_watchdogRunning.exchange(true)) { return; }
			std::thread([]() {
				for (;;)
				{
					std::this_thread::sleep_for(std::chrono::seconds(3));
					Watchdog();
				}
			}).detach();
		}

		int FindMod(const std::string& a_name)
		{
			std::scoped_lock lock(g_mutex);
			const std::string want = Lower(a_name);
			for (std::size_t i = 0; i < g_mods.size(); ++i)
			{
				const SMod& m = *g_mods[i];
				if (Lower(m.entryName) == want || Lower(m.plugin) == want || Lower(m.modName) == want) { return static_cast<int>(i); }
			}
			return -1;
		}
	}

	void OnGameLoaded()
	{
		g_open.store(-1);
		g_fullWalkDone = false;   // 2.4.2: the first pass of every load / new game walks every quest again
		g_candidates.clear();
		g_lastPassEnd = {};
		ClearQueue();
		g_memoryDriving = false;  // a backup or restore that was running belonged to the game just left
		{
			std::scoped_lock lock(g_captureMutex);
			g_message = Message{};
		}
		{
			std::scoped_lock lock(g_mutex);
			g_session = Session{};
			for (auto& mod : g_mods)
			{
				mod->script.reset();
				mod->present = false;
				mod->hidden = false;
				SetTabsVisible(*mod, false);  // shown again as discovery finds each one in this game
			}
		}
		if (settings::Get().loadSkyUIScriptMenus)
		{
			StartWatchdog();
			ScheduleDiscovery();
		}
	}

	std::chrono::milliseconds WaitingFor()
	{
		{
			std::scoped_lock lock(g_captureMutex);
			if (g_message.pending) { return std::chrono::milliseconds(0); }   // a question on screen waits for the player, not the VM
		}
		std::scoped_lock lock(g_queueMutex);
		if (!g_busy) { return g_queue.empty() ? std::chrono::milliseconds(0) : std::chrono::milliseconds(1); }
		return std::max(std::chrono::milliseconds(1), std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - g_busySince));
	}

	void RequestDiscovery()
	{
		// any thread (the renderer, as the menu opens): at most one queued pass every 2 s
		static std::atomic<long long> last{ 0 };
		const long long now = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
		if (now - last.load() < 2000 || !settings::Get().loadSkyUIScriptMenus) { return; }
		last = now;
		logger::debug("MCM scripts: the menu opened - one more discovery pass queued");
		if (const auto tasks = SKSE::GetTaskInterface()) {
			tasks->AddTask([]() {
				// 2.5.0 (polish B17): every opening ran a FULL walk of the game's quests - 17 to 28 ms on the main thread, each
				// time. A full walk now runs on an opening at most every 30 s (and always when none has run in this game);
				// the openings between take the candidates-only pass (3-4 ms), which re-checks every config already seen.
				static Clock::time_point s_lastFullOnOpen{};
				const auto at = Clock::now();
				const bool full = !g_fullWalkDone || s_lastFullOnOpen == Clock::time_point{} || at - s_lastFullOnOpen >= std::chrono::seconds(30);
				if (full) { s_lastFullOnOpen = at; }
				try { DiscoverNow(full); }
				catch (const std::exception& e) { logger::error("MCM scripts: discovery failed - {}", e.what()); }
			});
		}
	}

	void Discover()
	{
		// Runs with the switch off too: the configs it finds are what the SkyUI-list give-back returns. Off, no tab shows
		// and the recorder stays out.
		// 2.4.2: passes that piled up (the 2 s and 5 s timers held behind the loading screen, RunPass right after a timed pass)
		// are merged - a pass within 1.5 s of the last one has nothing new to find.
		if (g_fullWalkDone && g_lastPassEnd != Clock::time_point{} && Clock::now() - g_lastPassEnd < std::chrono::milliseconds(1500))
		{
			logger::debug("MCM scripts: discovery pass merged into the one that ended moments ago");
			return;
		}
		try { DiscoverNow(false); }
		catch (const std::exception& e) { logger::error("MCM scripts: discovery failed - {}", e.what()); }
	}

	void Frame()
	{
		const int open = g_open.load();
		if (open >= 0 && !g_openedByTool.load() && g_lastDrawFrame < ImGui::GetFrameCount() - 1)
		{
			Close();  // the entry stopped being drawn (another entry chosen, or the menu closed): SkyUI's OnMenuClose
			g_requestedPage = -100;
			g_menuAsked = -1;
			g_capturing.reset();
		}
		// 2.5.0 (polish A4): a question that WAS on screen and whose page is no longer drawn - the player closed the menu or
		// went to a page that is not an MCM page - is answered "no", so the mod's script stops waiting. One never shown
		// yet (asked while a tool drives the menu, or a frame before its page draws) is left for its page or the tool.
		bool pending = false;
		unsigned seq = 0;
		{
			std::scoped_lock lock(g_captureMutex);
			pending = g_message.pending;
			seq = g_message.seq;
		}
		if (pending && seq == g_questionSeq && !g_questionOwner.empty() && g_questionDrawFrame < ImGui::GetFrameCount() - 1 &&
			!g_openedByTool.load() && !g_memoryDriving.load())
		{
			logger::info("MCM scripts: the page showing the question of '{}' is no longer drawn - answered no", g_questionOwner);
			Answer(false);
		}
	}

	void SetEnabled(bool a_on)
	{
		logger::info("MCM scripts: switched {} on the settings page", a_on ? "on" : "off");
		if (a_on)
		{
			StartWatchdog();
			if (const auto tasks = SKSE::GetTaskInterface()) { tasks->AddTask([]() { Discover(); }); }
			return;
		}
		Close();
		if (const auto tasks = SKSE::GetTaskInterface())
		{
			tasks->AddTask([]() {
				RemoveRecorder();
				std::scoped_lock lock(g_mutex);
				for (auto& mod : g_mods) { SetTabsVisible(*mod, false); }
			});
		}
	}

	std::vector<MenuInfo> Menus()
	{
		std::vector<MenuInfo> out;
		std::scoped_lock lock(g_mutex);
		for (const auto& m : g_mods) { out.push_back({ "script|" + m->plugin + "|" + m->modName, m->entryName, m->present }); }
		return out;
	}

	void RefreshVisibility()
	{
		std::scoped_lock lock(g_mutex);
		for (std::size_t i = 0; i < g_mods.size(); ++i)
		{
			if (g_mods[i]->present) { SyncTabs(i); }
			else { SetTabsVisible(*g_mods[i], false); }
		}
	}

	std::vector<HideTarget> HideTargets()
	{
		std::vector<HideTarget> out;  // with the switch off too: a menu AMF hid must still be given back
		std::scoped_lock lock(g_mutex);
		for (std::size_t i = 0; i < g_mods.size(); ++i)
		{
			if (g_mods[i]->present && g_mods[i]->script)
			{
				out.push_back({ g_mods[i]->script, g_mods[i]->modName, i, "script|" + g_mods[i]->plugin + "|" + g_mods[i]->modName });
			}
		}
		return out;
	}

	void SetHidden(std::size_t a_index, bool a_hidden)
	{
		std::scoped_lock lock(g_mutex);
		if (a_index < g_mods.size()) { g_mods[a_index]->hidden = a_hidden; }
	}

	int Hidden()
	{
		std::scoped_lock lock(g_mutex);
		return static_cast<int>(std::count_if(g_mods.begin(), g_mods.end(), [](const auto& m) { return m->hidden; }));
	}

	void HostedCallBegin() { g_callsInFlight.fetch_add(1); }
	void HostedCallEnd() { g_callsInFlight.fetch_sub(1); }
	void EnsureRecorder() { InstallRecorder(); }
	void DrawPendingQuestion(const std::string& a_owner, const std::string& a_title, const Table* a_table)
	{
		DrawQuestion("helper|" + a_owner, a_title, a_table);
	}

	int Count()
	{
		if (!settings::Get().loadSkyUIScriptMenus) { return 0; }
		std::scoped_lock lock(g_mutex);
		return static_cast<int>(std::count_if(g_mods.begin(), g_mods.end(), [](const auto& m) { return m->present; }));
	}

	// ------------------------------------------------------------------------------------- remembered MCM settings

	namespace
	{
		int ModForKey(const std::string& a_key)
		{
			std::scoped_lock lock(g_mutex);
			for (std::size_t i = 0; i < g_mods.size(); ++i)
			{
				const SMod& m = *g_mods[i];
				if (m.present && m.script && "script|" + m.plugin + "|" + m.modName == a_key) { return static_cast<int>(i); }
			}
			return -1;
		}

		struct RestoreState
		{
			std::vector<MemoryOption> records;
			int applied = 0;
			int same = 0;
			int missing = 0;
			int left = 0;   // there, but not set: a disabled row, or a row that runs something
		};

		// The slot of the option a record names on the page built now: same type, same raw label, the nth of those.
		int FindSlot(const MemoryOption& a_r)
		{
			const int type = a_r.type + kToggle;
			int seen = 0;
			std::scoped_lock lock(g_mutex);
			for (int i = 0; i < kSlots; ++i)
			{
				const Option& o = g_session.options[i];
				if (o.type != type || o.text != a_r.text) { continue; }
				if (seen == a_r.nth) { return i; }
				++seen;
			}
			return -1;
		}

		bool SameValue(const Option& a_o, const MemoryOption& a_r)
		{
			switch (a_o.type)
			{
			case kToggle: return (a_o.num != 0.0f) == (a_r.value == "1");
			case kSlider:
				try { return std::fabs(a_o.num - std::stof(a_r.value)) < 1e-4f * std::max(1.0f, std::fabs(a_o.num)); }
				catch (...) { return true; }
			case kColor:
			case kKeymap:
				try { return std::lround(a_o.num) == std::stoll(a_r.value); }
				catch (...) { return true; }
			default: return a_o.str == a_r.value;
			}
		}

		// VM or main thread, the record's page built: set the option when it differs, through the calls the page makes.
		void MemoryApply(int a_mod, const ObjectPtr& a_config, std::shared_ptr<RestoreState> a_st, const MemoryOption& a_r, std::function<void()> a_done)
		{
			if (!a_st)
			{
				logger::warn("MCM scripts: remembered setting \"{}\" - no restore state - skipped", a_r.text);
				amf::Call(a_done)();
				return;
			}
			const int slot = FindSlot(a_r);
			if (slot < 0)
			{
				logger::debug("Remembered settings: \"{}\" on page \"{}\" not found - left as it is", a_r.text, a_r.page);
				++a_st->missing;
				amf::Call(a_done)();
				return;
			}
			Option current;
			{
				std::scoped_lock lock(g_mutex);
				current = g_session.options[slot];
			}
			if (SameValue(current, a_r))
			{
				++a_st->same;
				amf::Call(a_done)();
				return;
			}
			bool leave = (current.flags & kFlagDisabled) != 0;   // the player could not change it now either
			{
				std::scoped_lock lock(g_mutex);
				leave = leave || LooksLikeAction(*g_mods[a_mod], current);   // a record older than this check, or imported
			}
			if (leave)
			{
				logger::debug("Remembered settings: \"{}\" is disabled now or runs something - left as it is", a_r.text);
				++a_st->left;
				amf::Call(a_done)();
				return;
			}
			auto finish = [a_mod, a_config, a_st, a_done]() {
				++a_st->applied;
				Rebuild(a_mod, a_config, a_done);  // the next record may be an option this one revealed
			};
			auto fail = [a_st, a_done]() {
				++a_st->missing;
				amf::Call(a_done)();
			};
			// Request (sets _activeOption), then the accept - as QueueChange does
			auto twoStep = [a_config, slot, finish, fail](const char* a_request, const char* a_accept, std::function<VarArgs()> a_args) {
				if (!a_args)
				{
					logger::warn("MCM scripts: remembered setting - no argument maker for {} - not set", a_accept ? a_accept : "?");
					fail();
					return;
				}
				if (!Call(a_config, a_request, Args(slot), [a_config, a_accept, a_args, finish](const RE::BSScript::Variable&) {
						if (!Call(a_config, a_accept, amf::Call(a_args)(), [finish](const RE::BSScript::Variable&) { finish(); })) { finish(); }
					}))
				{
					fail();
				}
			};
			try
			{
				switch (current.type)
				{
				case kToggle:
					if (!Call(a_config, "SelectOption", Args(slot), [finish](const RE::BSScript::Variable&) { finish(); })) { fail(); }
					return;
				case kSlider:
					{
						const float v = std::stof(a_r.value);
						twoStep("RequestSliderDialogData", "SetSliderValue", [v]() { return ArgsF(v); });
					}
					return;
				case kColor:
					{
						const auto c = static_cast<std::int32_t>(std::stoll(a_r.value));
						twoStep("RequestColorDialogData", "SetColorValue", [c]() { return Args(c); });
					}
					return;
				case kInput:
					{
						const std::string text = a_r.value;
						twoStep("RequestInputDialogData", "SetInputText", [text]() { return ArgsS(text); });
					}
					return;
				case kKeymap:
					{
						VarArgs v;
						v.args.resize(4);
						v.args[0].SetSInt(slot);
						v.args[1].SetSInt(static_cast<std::int32_t>(std::stoll(a_r.value)));
						v.args[2].SetString("");
						v.args[3].SetString("");
						if (!Call(a_config, "RemapKey", std::move(v), [finish](const RE::BSScript::Variable&) { finish(); })) { fail(); }
					}
					return;
				case kMenu:
					{
						// the list comes through the recorder; the saved TEXT is looked up in it, the saved index is the fallback
						{
							std::scoped_lock lock(g_captureMutex);
							g_capturedMenu.clear();
							g_menuCaptured = false;
						}
						const MemoryOption r = a_r;
						if (!Call(a_config, "RequestMenuDialogData", Args(slot), [a_config, r, finish, fail](const RE::BSScript::Variable&) {
								std::vector<std::string> list;
								{
									std::scoped_lock lock(g_captureMutex);
									list = g_capturedMenu;
								}
								int index = -1;
								for (std::size_t i = 0; i < list.size(); ++i)
								{
									if (list[i] == r.value) { index = static_cast<int>(i); }
								}
								if (index < 0) { index = r.menuIndex; }
								if (index < 0)
								{
									logger::debug("Remembered settings: menu \"{}\" has no entry \"{}\" now - left as it is", r.text, r.value);
									fail();
									return;
								}
								if (!Call(a_config, "SetMenuIndex", Args(index), [finish](const RE::BSScript::Variable&) { finish(); })) { fail(); }
							}))
						{
							fail();
						}
					}
					return;
				default: fail(); return;
				}
			}
			catch (const std::exception&)
			{
				fail();  // a stored number that does not parse
			}
		}

		// One record: its page built first when the page open now is another.
		void MemoryRestoreOne(int a_mod, std::shared_ptr<RestoreState> a_st, std::size_t a_r, std::function<void()> a_done)
		{
			if (!a_st || a_r >= a_st->records.size())
			{
				logger::warn("MCM scripts: remembered setting {} - no restore state for it - skipped", a_r);
				amf::Call(a_done)();
				return;
			}
			const auto config = ScriptOf(a_mod);
			if (!config || g_open.load() != a_mod)
			{
				++a_st->missing;
				amf::Call(a_done)();
				return;
			}
			const MemoryOption r = a_st->records[a_r];
			std::string openPage;
			bool built = false;
			int pageIndex = -1;
			bool pageFound = r.page.empty();
			{
				std::scoped_lock lock(g_mutex);
				openPage = g_session.pageName;
				built = g_session.page != -2;
				const auto& pages = g_mods[a_mod]->pages;
				for (std::size_t i = 0; i < pages.size(); ++i)
				{
					if (pages[i] == r.page)
					{
						pageIndex = static_cast<int>(i);
						pageFound = true;
						break;
					}
				}
			}
			auto apply = [a_mod, config, a_st, r, a_done]() { MemoryApply(a_mod, config, a_st, r, a_done); };
			if (built && openPage == r.page)
			{
				apply();
				return;
			}
			if (!pageFound)
			{
				logger::debug("Remembered settings: page \"{}\" is not in the menu now - \"{}\" left as it is", r.page, r.text);
				++a_st->missing;
				amf::Call(a_done)();
				return;
			}
			Build(a_mod, config, pageIndex, r.page, apply);
		}

		// ------------------------------------------------------------------ 2.6.0 presets' button presses (MemoryPress)

		struct PressState
		{
			std::vector<PressSpec> presses;
			std::vector<int> results;   // one PressResult per press; kPressFailed until it is sent
		};

		// The slot of the row a press names on the page built now: same option type, same raw label, the nth of those.
		int FindPressSlot(int a_type, const std::string& a_text, int a_nth)
		{
			int seen = 0;
			std::scoped_lock lock(g_mutex);
			for (int i = 0; i < kSlots; ++i)
			{
				const Option& o = g_session.options[i];
				if (o.type != a_type || o.text != a_text) { continue; }
				if (seen == a_nth) { return i; }
				++seen;
			}
			return -1;
		}

		// One press: its page built first when the page open now is another. VM or main thread.
		void PressOne(int a_mod, std::shared_ptr<PressState> a_st, std::size_t a_i, std::function<void()> a_done)
		{
			if (!a_st || a_i >= a_st->presses.size() || a_i >= a_st->results.size())
			{
				logger::warn("presets: button press {} - no press state for it - skipped", a_i);
				amf::Call(a_done)();
				return;
			}
			const auto config = ScriptOf(a_mod);
			if (!config || g_open.load() != a_mod)
			{
				logger::warn("presets: button press \"{}\" - the menu is not open any more (its script went away) - not pressed", a_st->presses[a_i].text);
				amf::Call(a_done)();
				return;
			}
			const PressSpec spec = a_st->presses[a_i];
			std::string openPage;
			bool built = false;
			int pageIndex = -1;
			bool pageFound = spec.page.empty();
			{
				std::scoped_lock lock(g_mutex);
				openPage = g_session.pageName;
				built = g_session.page != -2;
				const auto& pages = g_mods[a_mod]->pages;
				for (std::size_t i = 0; i < pages.size(); ++i)
				{
					if (pages[i] == spec.page)
					{
						pageIndex = static_cast<int>(i);
						pageFound = true;
						break;
					}
				}
			}
			if (!pageFound)
			{
				logger::warn("presets: button press \"{}\" - page \"{}\" is not in the menu now - skipped, not guessed", spec.text, spec.page);
				a_st->results[a_i] = kPressNoPage;
				amf::Call(a_done)();
				return;
			}
			auto press = [a_mod, config, a_st, a_i, spec, a_done]() {
				const int type = spec.type == "toggle" ? kToggle : kText;
				const int slot = FindPressSlot(type, spec.text, spec.nth);
				if (slot < 0)
				{
					logger::warn("presets: button press \"{}\" ({} {} on page \"{}\") not found on the page - skipped, not guessed", spec.text, spec.type,
						spec.nth + 1, spec.page);
					a_st->results[a_i] = kPressNoRow;
					amf::Call(a_done)();
					return;
				}
				int flags = 0;
				{
					std::scoped_lock lock(g_mutex);
					flags = g_session.options[slot].flags;
				}
				if (flags & (kFlagDisabled | kFlagHidden))
				{
					logger::warn("presets: button press \"{}\" is {} on its page now - the player could not press it either - skipped", spec.text,
						(flags & kFlagHidden) ? "hidden" : "disabled");
					a_st->results[a_i] = kPressDisabled;
					amf::Call(a_done)();
					return;
				}
				{
					std::scoped_lock lock(g_captureMutex);
					g_replayAnswers.assign(spec.answers.begin(), spec.answers.end());
				}
				g_pressReplay = true;
				const auto started = Clock::now();
				const bool sent = Call(config, "SelectOption", Args(slot), [a_mod, config, a_st, a_i, spec, started, a_done](const RE::BSScript::Variable&) {
					std::size_t unused = 0;
					{
						std::scoped_lock lock(g_captureMutex);
						unused = g_replayAnswers.size();
						g_replayAnswers.clear();
					}
					g_pressReplay = false;
					logger::info("presets: button press \"{}\" finished after {} ms{}", spec.text,
						std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - started).count(),
						unused ? std::format(" ({} recorded answer(s) not asked for this time)", unused) : std::string());
					Rebuild(a_mod, config, a_done);   // the next press may be on a row this one revealed
				});
				if (!sent)
				{
					g_pressReplay = false;
					logger::warn("presets: button press \"{}\" - SelectOption could not be sent - not pressed", spec.text);
					amf::Call(a_done)();
					return;
				}
				// counted as pressed once it is sent: a call that outlives the watchdog has still run, and a press must
				// never run twice in a save
				a_st->results[a_i] = kPressed;
				logger::info("presets: button press \"{}\" sent (slot {}, {} recorded answer(s))", spec.text, slot, spec.answers.size());
			};
			if (built && openPage == spec.page)
			{
				press();
				return;
			}
			Build(a_mod, config, pageIndex, spec.page, press);
		}

		// The last op of a drive: close the menu as SkyUI does (OnConfigClose), then report.
		void EndDrive(std::function<void()> a_report)
		{
			Enqueue({ "", "memory: close", [a_report](std::function<void()> a_done) {
				Close();  // queues CloseConfig
				Enqueue({ "", "memory: done", [a_report](std::function<void()> a_done2) {
					g_memoryDriving = false;
					amf::Call(a_report)();
					amf::Call(a_done2)();
				} });
				amf::Call(a_done)();
			} });
		}
	}

	void AbandonMemoryDrive()
	{
		if (g_memoryDriving.exchange(false)) { logger::warn("MCM scripts: the settings drive was given up - the player's presses and changes are recorded again"); }
	}

	bool MemoryIdle()
	{
		return g_open.load() < 0 && !g_memoryDriving.load();
	}

	std::string MemoryLabel(const std::string& a_key, const std::string& a_raw)
	{
		if (a_raw.empty()) { return a_raw; }
		std::scoped_lock lock(g_mutex);
		for (const auto& m : g_mods)
		{
			if ("script|" + m->plugin + "|" + m->modName == a_key) { return Tr(&m->translations, a_raw); }
		}
		return Tr(nullptr, a_raw);   // SkyUI's own keys, or the key made readable
	}

	std::vector<std::pair<std::string, std::string>> MemoryMenus()
	{
		std::vector<std::pair<std::string, std::string>> out;
		std::scoped_lock lock(g_mutex);
		for (const auto& m : g_mods)
		{
			if (m->present && m->script) { out.emplace_back("script|" + m->plugin + "|" + m->modName, m->entryName); }
		}
		return out;
	}

	bool MemorySnapshot(const std::string& a_key, std::function<void(std::vector<MemoryOption>)> a_done)
	{
		if (!MemoryIdle()) { return false; }
		const int mod = ModForKey(a_key);
		if (mod < 0) { return false; }
		std::vector<std::pair<int, std::string>> pages;
		{
			std::scoped_lock lock(g_mutex);
			const auto& names = g_mods[mod]->pages;
			if (names.empty()) { pages.emplace_back(-1, std::string()); }
			for (std::size_t i = 0; i < names.size(); ++i) { pages.emplace_back(static_cast<int>(i), names[i]); }
		}
		g_memoryDriving = true;
		auto read = std::make_shared<std::vector<MemoryOption>>();
		Open(mod, true);
		for (const auto& [index, name] : pages)
		{
			Enqueue({ "", "memory: read page " + name, [mod, index, name, read](std::function<void()> a_done) {
				const auto config = ScriptOf(mod);
				if (!config || g_open.load() != mod) { amf::Call(a_done)(); return; }
				Build(mod, config, index, name, [mod, name, read, a_done]() {
					{
						std::scoped_lock lock(g_mutex);
						for (int i = 0; i < kSlots; ++i)
						{
							const Option& o = g_session.options[i];
							if (!Rememberable(o) || (o.flags & kFlagHidden) || LooksLikeAction(*g_mods[mod], o)) { continue; }
							MemoryOption r;
							r.type = o.type - kToggle;
							r.page = name;
							r.text = o.text;
							r.nth = NthOf(g_session.options, i);
							r.value = MemoryValue(o);
							read->push_back(std::move(r));
						}
					}
					amf::Call(a_done)();
				});
			} });
		}
		EndDrive([read, a_done]() { amf::Call(a_done)(*read); });
		return true;
	}

	bool MemoryRestore(const std::string& a_key, std::vector<MemoryOption> a_records, std::function<void(int, int)> a_done)
	{
		if (!MemoryIdle()) { return false; }
		const int mod = ModForKey(a_key);
		if (mod < 0) { return false; }
		g_memoryDriving = true;
		auto state = std::make_shared<RestoreState>();
		state->records = std::move(a_records);
		Open(mod, true);
		for (std::size_t r = 0; r < state->records.size(); ++r)
		{
			Enqueue({ "", "memory: restore " + state->records[r].text, [mod, state, r](std::function<void()> a_done) {
				MemoryRestoreOne(mod, state, r, a_done);
			} });
		}
		// one line per menu (Main Agent's run, 2026-10-06: the per-option "not found" lines - MenuMaid2 rows naming mods no
		// longer installed - repeated for every page; they are at debug level now)
		std::string entry;
		{
			std::scoped_lock lock(g_mutex);
			entry = g_mods[mod]->entryName;
		}
		EndDrive([state, a_done, entry]() {
			logger::info("Remembered settings: {} restored - {} set, {} already right, {} not found, {} left{}", entry, state->applied, state->same, state->missing, state->left,
				state->missing + state->left > 0 ? " (options or pages not in the menu now, disabled rows, rows that run something - details at log level debug)" : "");
			amf::Call(a_done)(state->applied, state->missing);
		});
		return true;
	}

	bool MemoryPress(const std::string& a_key, std::vector<PressSpec> a_presses, std::function<void(std::vector<int>)> a_done)
	{
		if (!MemoryIdle()) { return false; }
		const int mod = ModForKey(a_key);
		if (mod < 0)
		{
			logger::debug("presets: button presses for \"{}\" - the menu is not found in this game", a_key);
			return false;
		}
		g_memoryDriving = true;
		auto state = std::make_shared<PressState>();
		state->presses = std::move(a_presses);
		state->results.assign(state->presses.size(), kPressFailed);
		std::string entry;
		{
			std::scoped_lock lock(g_mutex);
			entry = g_mods[mod]->entryName;
		}
		logger::info("presets: pressing {} button(s) on {}", state->presses.size(), entry);
		Open(mod, true);
		for (std::size_t i = 0; i < state->presses.size(); ++i)
		{
			Op op{ "", "memory: press " + state->presses[i].text, [mod, state, i](std::function<void()> a_done) { PressOne(mod, state, i, a_done); } };
			op.timeoutSec = 120;   // a start-up button may run a while; the next press waits for it (or for this long)
			Enqueue(std::move(op));
		}
		EndDrive([state, a_done, entry]() {
			{
				std::scoped_lock lock(g_captureMutex);
				g_replayAnswers.clear();
			}
			g_pressReplay = false;
			const auto count = [&](int a_r) { return std::count(state->results.begin(), state->results.end(), a_r); };
			logger::info("presets: {} - {} pressed, {} not found (page or row), {} disabled or hidden, {} not sent", entry, count(kPressed),
				count(kPressNoPage) + count(kPressNoRow), count(kPressDisabled), count(kPressFailed));
			amf::Call(a_done)(state->results);
		});
		return true;
	}

	std::string ToolJson(const std::string& a_argsJson)
	{
		json args;
		try { args = json::parse(a_argsJson.empty() ? "{}" : a_argsJson); }
		catch (...) { return R"({"ok":false,"error":"arguments are not JSON"})"; }
		auto str = [&](const char* k) { const auto it = args.find(k); return it != args.end() && it->is_string() ? it->get<std::string>() : std::string(); };
		auto num = [&](const char* k, double d) { const auto it = args.find(k); return it != args.end() && it->is_number() ? it->get<double>() : d; };
		const std::string action = str("action").empty() ? std::string("list") : str("action");

		if (action == "list")
		{
			json out{ { "ok", true }, { "enabled", settings::Get().loadSkyUIScriptMenus }, { "open", g_open.load() }, { "recorder", g_captureState } };
			{
				std::scoped_lock lock(g_queueMutex);
				out["busy"] = g_busy ? g_busyWith : std::string();
				out["queued"] = g_queue.size();
			}
			{
				std::scoped_lock lock(g_captureMutex);
				out["question"] = g_message.pending ? g_message.text : std::string();
			}
			std::scoped_lock lock(g_mutex);
			out["mods"] = json::array();
			for (std::size_t i = 0; i < g_mods.size(); ++i)
			{
				const SMod& m = *g_mods[i];
				out["mods"].push_back({ { "index", i }, { "entry", m.entryName }, { "plugin", m.plugin }, { "modName", m.modName },
					{ "quest", std::format("{:08X}", m.questId) }, { "pages", m.pages }, { "present", m.present }, { "registered", m.registered }, { "hiddenInSkyUI", m.hidden },
					{ "script", m.script && m.script->GetTypeInfo() ? m.script->GetTypeInfo()->GetName() : "" } });
			}
			return out.dump();
		}
		if (action == "answer")
		{
			const auto yes = args.find("yes");
			Answer(yes != args.end() && yes->is_boolean() && yes->get<bool>());
			return R"({"ok":true})";
		}
		if (action == "close")
		{
			Close();
			g_openedByTool.store(false);
			return R"({"ok":true,"queued":"CloseConfig"})";
		}
		if (action == "options")
		{
			Session s;
			{
				std::scoped_lock lock(g_mutex);
				s = g_session;
			}
			const Table* table = nullptr;
			std::unique_lock lock(g_mutex);
			if (s.mod >= 0 && s.mod < static_cast<int>(g_mods.size())) { table = &g_mods[s.mod]->translations; }
			json list = json::array();
			for (int i = 0; i < kSlots; ++i)
			{
				const Option& o = s.options[i];
				if (o.type == kEmpty) { continue; }
				json row{ { "slot", i }, { "type", TypeName(o.type) }, { "flags", o.flags }, { "text", o.text }, { "shown", Tr(table, o.text) },
					{ "str", o.str }, { "num", o.num } };
				if (const auto it = s.sliders.find(i); it != s.sliders.end())
				{
					row["range"] = { it->second.min, it->second.max, it->second.interval, it->second.def };
				}
				if (const auto it = s.info.find(i); it != s.info.end()) { row["info"] = it->second; }
				list.push_back(std::move(row));
			}
			json out{ { "ok", true }, { "mod", s.mod }, { "page", s.page }, { "pageName", s.pageName }, { "generation", s.generation }, { "options", list } };
			if (s.menuSlot >= 0) { out["menu"] = { { "slot", s.menuSlot }, { "ready", s.menuReady }, { "start", s.menuStart }, { "options", s.menuOptions } }; }
			return out.dump();
		}

		if (action == "open")
		{
			const int mod = FindMod(str("mod"));
			if (mod < 0) { return json{ { "ok", false }, { "error", "no SkyUI script menu '" + str("mod") + "' (action list names them)" } }.dump(); }
			Open(mod, true);
			g_openedByTool.store(true);
			// the page: by name, or by index; the first one by default
			std::string name = str("page");
			int page = -1;
			{
				std::scoped_lock lock(g_mutex);
				const auto& pages = g_mods[mod]->pages;
				if (!pages.empty())
				{
					page = 0;
					if (!name.empty())
					{
						const auto it = std::find(pages.begin(), pages.end(), name);
						if (it == pages.end()) { return json{ { "ok", false }, { "error", "no page '" + name + "'" }, { "pages", pages } }.dump(); }
						page = static_cast<int>(it - pages.begin());
					}
					else if (const int n = static_cast<int>(num("pageIndex", 0)); n >= 0 && n < static_cast<int>(pages.size()))
					{
						page = n;
					}
					name = pages[page];
				}
				else
				{
					name.clear();
				}
			}
			QueuePage(mod, page, name);
			return json{ { "ok", true }, { "queued", "OpenConfig, SetPage" }, { "page", page }, { "pageName", name } }.dump();
		}

		const int open = g_open.load();
		if (open < 0) { return R"({"ok":false,"error":"no SkyUI script menu is open - action open first"})"; }
		const int slot = static_cast<int>(num("slot", -1));
		if (action != "page" && (slot < 0 || slot >= kSlots)) { return R"({"ok":false,"error":"slot (0-127) needed"})"; }
		if (action == "page")
		{
			const std::string name = str("page");
			int page = -1;
			{
				std::scoped_lock lock(g_mutex);
				const auto& pages = g_mods[open]->pages;
				const auto it = std::find(pages.begin(), pages.end(), name);
				if (it == pages.end() && !pages.empty()) { return json{ { "ok", false }, { "error", "no page '" + name + "'" }, { "pages", pages } }.dump(); }
				page = it == pages.end() ? -1 : static_cast<int>(it - pages.begin());
			}
			QueuePage(open, page, name);
			return json{ { "ok", true }, { "queued", "SetPage " + name } }.dump();
		}
		if (action == "select") { QueueSelect(open, slot); }
		else if (action == "default") { QueueDefault(open, slot); }
		else if (action == "slider") { QueueSlider(open, slot, static_cast<float>(num("value", 0.0))); }
		else if (action == "menu") { QueueMenu(open, slot, static_cast<int>(num("index", 0))); }
		else if (action == "menuoptions") { QueueMenuList(open, slot); }
		else if (action == "color") { QueueColor(open, slot, static_cast<int>(num("value", 0))); }
		else if (action == "key") { QueueKey(open, slot, static_cast<int>(num("code", -1))); }
		else if (action == "input") { QueueInput(open, slot, str("text")); }
		else if (action == "info") { QueueInfo(open, slot); }
		else
		{
			return json{ { "ok", false }, { "error", "unknown action '" + action +
				"' (list, open, page, options, select, slider, menu, menuoptions, color, key, input, default, info, answer, close)" } }.dump();
		}
		return json{ { "ok", true }, { "queued", action }, { "slot", slot } }.dump();
	}
}

namespace mcmloader::detail
{
	RE::BSScript::Variable* ScriptVar(const RE::BSTSmartPointer<RE::BSScript::Object>& a_object, std::string_view a_name)
	{
		return ::mcmloader::scripts::Var(a_object, a_name);
	}

	std::vector<std::string> ScriptStringArray(const RE::BSScript::Variable* a_var)
	{
		return ::mcmloader::scripts::ReadStringArray(a_var);
	}
}
