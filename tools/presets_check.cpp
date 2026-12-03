// Off-game check of AMF's settings presets (include/PresetsCore.h) - the file format, the selection, the comparison shown
// before a load, the backup's name and the preset list - the same code the game runs.
//   tools\presets_check.bat [<a folder of preset .json files> ...]
// With folders, every .json in them is also read and written back in memory (read only, nothing on disk is touched) and must
// read again to the same groups. Prints one line per check and "presets_check: N of N passed"; exits 1 on any failure.
#include "../include/PresetsCore.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

namespace
{
	int g_pass = 0, g_fail = 0;

	void Check(bool a_ok, const std::string& a_what)
	{
		(a_ok ? g_pass : g_fail)++;
		std::cout << (a_ok ? "PASS " : "FAIL ") << a_what << "\n";
	}

	// A Remembered settings profile as 2.1.2 - 2.2.x wrote it (no presetVersion, no files).
	const char* kOldProfile = R"({
	"profile": "Default",
	"menus": {
		"script|Foo.esp|Foo": { "entry": "Foo", "autoRestore": true, "settings": [
			{ "type": "toggle", "value": "1", "page": "General", "text": "Enable", "nth": 0 },
			{ "type": "menu", "value": "Hard", "page": "General", "text": "Difficulty", "nth": 0, "menuIndex": 2 } ] },
		"mcmhelper|Bar": { "entry": "Bar", "autoRestore": false, "settings": [ { "type": "helper", "value": "5", "id": "iCount" } ] }
	}
})";

	presetscore::Preset Sample()
	{
		presetscore::Preset p;
		p.profile = "Hard";
		p.saved = "2026-10-25 01:30";
		p.amfVersion = "2.3.0";
		p.files.push_back({ "ini", "skse/plugins/foo.ini", "Foo (INI)", { { "General", "bEnable", "1" }, { "General", "fScale", "1.50" } } });
		p.files.push_back({ "toml", "skse/plugins/gone.toml", "Gone (TOML)", { { "", "Main.bX", "true" } } });
		p.files.push_back({ "prisma", "MyMod", "My Mod (Prisma)", { { "", "speed", "3" } } });
		p.files.push_back({ "mcmhelper", "Bar", "Bar", { { "", "iCount", "7" }, { "", "sName", "Lydia" } } });
		presetscore::MenuPart foo;
		foo.entry = "Foo";
		foo.settings.push_back({ "toggle", "General", "Enable", 0, "", "0", -1 });
		foo.settings.push_back({ "slider", "General", "Range", 1, "", "40", -1 });
		p.menus["script|Foo.esp|Foo"] = foo;
		presetscore::MenuPart helper;
		helper.entry = "Bar";
		helper.settings.push_back({ "helper", "", "", 0, "gBarGlobal", "2", -1 });
		helper.settings.push_back({ "helper", "", "", 0, "gGoneControl", "9", -1 });
		p.menus["mcmhelper|Bar"] = helper;
		p.extra["author"] = "a modlist author";
		return p;
	}

	void FolderRoundTrips(const std::filesystem::path& a_dir)
	{
		std::error_code ec;
		for (const auto& f : std::filesystem::directory_iterator(a_dir, ec))
		{
			if (f.path().extension() != ".json") { continue; }
			std::ifstream in(f.path(), std::ios::binary);
			std::stringstream ss;
			ss << in.rdbuf();
			presetscore::Preset p, q;
			std::string err;
			if (!presetscore::Parse(ss.str(), p, err))
			{
				std::cout << "not read " << f.path().string() << " (" << err << ")\n";
				continue;
			}
			const bool again = presetscore::Parse(presetscore::Write(p), q, err);
			Check(again && presetscore::Groups(p).size() == presetscore::Groups(q).size() && presetscore::Write(p) == presetscore::Write(q),
				"real file round trip: " + f.path().filename().string() + " (" + std::to_string(presetscore::Groups(p).size()) + " groups)");
		}
	}
}

int main(int argc, char** argv)
{
	using namespace presetscore;
	std::string err;

	// ---- the format
	{
		Preset p;
		Check(Parse(kOldProfile, p, err), "a pre-2.3.0 Remembered settings profile reads as a preset");
		Check(p.version == kVersion && p.files.empty() && p.menus.size() == 2, "  ... with its two menus and no files");
		Check(p.menus["script|Foo.esp|Foo"].settings.size() == 2 && p.menus["script|Foo.esp|Foo"].settings[1].menuIndex == 2, "  ... records and a menu's index kept");
		Check(!p.menus["mcmhelper|Bar"].autoRestore, "  ... a menu switched out of the automatic restore stays out");
		const std::string w = Write(p);
		const json j = json::parse(w);
		Check(j["menus"]["script|Foo.esp|Foo"]["settings"][0].contains("page") && !j["menus"]["script|Foo.esp|Foo"]["settings"][0].contains("menuIndex"),
			"menus block written as Remembered settings writes it (menuIndex only on a menu row)");
		Check(j["menus"]["mcmhelper|Bar"]["settings"][0].contains("id") && !j["menus"]["mcmhelper|Bar"]["settings"][0].contains("page"),
			"an MCM Helper record keeps its id and no page");
	}
	{
		const Preset s = Sample();
		Preset q;
		Check(Parse(Write(s), q, err), "a full preset writes and reads back");
		Check(q.files.size() == 4 && q.menus.size() == 2 && q.profile == "Hard" && q.saved == s.saved && q.amfVersion == "2.3.0", "  ... every part kept");
		Check(q.files[0].values[1].section == "General" && q.files[0].values[1].value == "1.50", "  ... an INI value keeps its section and its text as written");
		Check(q.extra.contains("author") && Write(q) == Write(s), "  ... a key this version does not know survives, byte for byte");
	}
	{
		Preset p;
		Check(!Parse("not json", p, err) && !err.empty(), "text that is not JSON is refused with a reason");
		Check(!Parse("[1,2]", p, err), "a JSON array is refused");
		Check(!Parse(R"({"presetVersion": 99, "menus": {}})", p, err) && err.find("newer") != std::string::npos, "a newer presetVersion is refused, not half-read");
		Check(Parse(R"({"presetVersion":1,"files":[{"kind":"flick","id":"x","values":[{"name":"a","value":"1"}]},{"kind":"ini","id":"","values":[]},{"kind":"INI","id":"a.ini","values":[{"name":"","value":"1"},{"name":"k","value":2}]}]})", p, err),
			"a file with odd parts still reads");
		Check(p.files.size() == 1 && p.files[0].kind == "ini" && p.files[0].values.size() == 1 && p.files[0].values[0].value == "2",
			"  ... an unknown kind and an empty id are dropped, a kind's case does not matter, a value written as a number is text");
	}

	// ---- groups and selection
	{
		const Preset s = Sample();
		Check(GroupKey("ini", "SKSE/Plugins/Foo.ini") == "ini|skse/plugins/foo.ini", "a file's group is its kind and its id in small letters");
		Check(GroupKey("mcmhelper", "Bar") == "mcmhelper-ini|bar" && GroupKey("mcmhelper", "bar") != "mcmhelper|bar",
			"MCM Helper file values never share a group with the same mod's save-kept values");
		const auto groups = Groups(s);
		Check(groups.size() == 6, "six groups: four files, two menus");
		const Preset only = Select(s, { "ini|skse/plugins/foo.ini", "script|Foo.esp|Foo" });
		Check(only.files.size() == 1 && only.menus.size() == 1 && only.menus.contains("script|Foo.esp|Foo"), "a chosen set keeps only the mods chosen");
		Check(Select(s, {}).files.size() == 4, "an empty choice keeps every mod");
	}
	{
		std::map<std::string, MenuPart> base, over;
		base["k"].settings = { { "toggle", "P", "A", 0, "", "0", -1 }, { "slider", "P", "B", 0, "", "1", -1 } };
		over["k"].settings = { { "slider", "P", "B", 0, "", "9", -1 }, { "toggle", "P", "C", 0, "", "1", -1 } };
		over["n"].settings = { { "helper", "", "", 0, "x", "1", -1 } };
		MergeMenus(base, over);
		Check(base["k"].settings.size() == 3 && base["k"].settings[1].value == "9" && base["k"].settings[2].text == "C" && base["k"].settings[0].text == "A",
			"a live read merges over what was remembered: same setting in place, a new one last, the first-changed order kept");
		Check(base.contains("n"), "  ... and a menu only read now is added");
	}

	// ---- the comparison shown before a load
	{
		const Preset preset = Sample();
		Preset current;
		current.files.push_back({ "ini", "SKSE/Plugins/Foo.ini", "Foo (INI)", { { "general", "BENABLE", "1" }, { "General", "fScale", "1.00" } } });
		current.files.push_back({ "prisma", "MyMod", "My Mod (Prisma)", { { "", "speed", "3" } } });
		current.files.push_back({ "mcmhelper", "Bar", "Bar", { { "", "iCount", "5" } } });
		MenuPart helperNow;
		helperNow.settings = { { "helper", "", "", 0, "gBarGlobal", "2", -1 } };
		current.menus["mcmhelper|Bar"] = helperNow;
		// the script menu is installed but was not read (no game loaded): its rows say so
		const std::set<std::string> installed{ "ini|skse/plugins/foo.ini", "prisma|mymod", "mcmhelper-ini|bar", "mcmhelper|Bar", "script|Foo.esp|Foo" };
		const Diff d = Compare(preset, current, installed);
		auto find = [&](const std::string& a_setting) -> const DiffRow* {
			for (const auto& r : d.rows) { if (r.setting == a_setting) { return &r; } }
			return nullptr;
		};
		Check(d.notInstalled.size() == 1 && d.notInstalled[0].second == "Gone (TOML)", "a mod not installed is listed as skipped, never compared");
		const DiffRow* scale = find("General > fScale");
		Check(scale && scale->state == 0 && scale->current == "1.00" && scale->preset == "1.50", "a value that differs: current -> preset");
		Check(!find("General > bEnable") && !find("speed"), "a value already the same is not a row (matched by section and name, any case)");
		const DiffRow* count = find("iCount");
		const DiffRow* name = find("sName");
		Check(count && count->state == 0 && name && name->state == 1, "an MCM Helper file value: one differs, one is not in this game");
		const DiffRow* gone = find("gGoneControl");
		Check(gone && gone->state == 1 && !find("gBarGlobal"), "a save-kept value: one not found, one already the same");
		// 2.3.0 (the 2026-10-25 run: 1,730 "(not read)" rows counted as changes): a mod not read is listed apart, with no rows
		Check(!find("General > Enable") && !find("General > Range (2)"), "a script menu not read now has NO rows");
		Check(d.notRead.size() == 1 && d.notRead[0].first == "script|Foo.esp|Foo" && d.notRead[0].second == "Foo" && d.notReadSettings == 2,
			"... it is listed apart as not read, with its 2 settings");
		Check(d.Differing() == 2, "only settings read and found to differ are counted as changes (2), never unread ones");
		Check(d.same == 3, "three settings are already the same");
		Check(d.changes.size() == 2 && d.changes.at("ini|skse/plugins/foo.ini") == 1 && d.changes.at("mcmhelper-ini|bar") == 1,
			"changes counted per mod (rows that cannot be read or found are not counted as changes)");
		Check(!d.changes.contains("mcmhelper|Bar"), "a mod whose only rows are 'not found' has no change to count");
		bool sorted = true;
		for (std::size_t i = 1; i < d.rows.size(); ++i) { sorted = sorted && detail::Lower(d.rows[i - 1].entry) <= detail::Lower(d.rows[i].entry); }
		Check(sorted, "rows sorted by mod name");
		const Diff none = Compare(preset, current, {});
		Check(none.rows.empty() && none.notInstalled.size() == 6, "with nothing installed, every mod is skipped and nothing would be written");

		// read, with a labeler: the script menu's rows are named through it (2.3.0: raw $KEY labels shown in words)
		Preset read = current;
		MenuPart fooNow;
		fooNow.settings = { { "toggle", "General", "Enable", 0, "", "1", -1 }, { "slider", "General", "Range", 1, "", "40", -1 } };
		read.menus["script|Foo.esp|Foo"] = fooNow;
		const Diff labelled = Compare(preset, read, installed, [](const std::string& a_group, const MenuRecord& a_r) {
			return a_group + ":" + (a_r.text == "Enable" ? std::string("Turn it on") : a_r.text);
		});
		bool named = false;
		for (const auto& r : labelled.rows) { named = named || (r.setting == "script|Foo.esp|Foo:Turn it on" && r.current == "1" && r.preset == "0"); }
		Check(named && labelled.notRead.empty() && labelled.Differing() == 3, "a script menu read now: its differing row is named by the labeler; nothing unread");

		// one setting held twice (TrueHUD's MCM: a visible and a hidden control of one key) is compared once
		Preset twice;
		twice.files.push_back({ "mcmhelper", "TrueHUD", "TrueHUD", { { "", "bEnableRecentLoot:General", "1" }, { "", "bEnableRecentLoot:General", "1" } } });
		Preset twiceNow;
		twiceNow.files.push_back({ "mcmhelper", "TrueHUD", "TrueHUD", { { "", "bEnableRecentLoot:General", "0" } } });
		const Diff once = Compare(twice, twiceNow, { "mcmhelper-ini|truehud" });
		Check(once.rows.size() == 1 && once.Differing() == 1, "a setting the preset holds twice is one row");
	}

	// ---- 2.6.0: button presses (actions)
	{
		Preset s = Sample();
		Action start;
		start.menu = "script|Frostfall.esp|Frostfall";
		start.entry = "Frostfall";
		start.page = "$FrostfallOverview";
		start.type = "text";
		start.text = "$FrostfallStart";
		start.answers = { true };
		start.shown = "Overview > Start Frostfall";
		Action second = start;
		second.nth = 1;
		second.answers = {};
		Action toggle = start;
		toggle.type = "toggle";
		s.actions = { start, second, toggle };
		const std::string w = Write(s);
		const json j = json::parse(w);
		Check(j.contains("actions") && j["actions"].size() == 3 && j["presetVersion"] == kVersion && kVersion == 1,
			"actions are written in their own top-level list, and presetVersion stays 1 (a higher one is refused by 2.3.0-2.5.x)");
		bool menusClean = true;
		for (const auto& [k, m] : j["menus"].items())
		{
			for (const auto& r : m["settings"]) { menusClean = menusClean && r["type"] != "text"; }
		}
		Check(menusClean, "  ... never inside \"menus\", which a build before 2.6.0 plays back as values");
		Check(j["actions"][0]["answers"].is_array() && j["actions"][0]["answers"][0] == true && j["actions"][1]["answers"].empty(),
			"  ... each with the answers given to its confirm boxes, in order (none: an empty list)");
		Preset q;
		Check(Parse(w, q, err) && q.actions.size() == 3 && q.actions[0].page == "$FrostfallOverview" && q.actions[0].text == "$FrostfallStart" &&
				  q.actions[0].answers == std::vector<bool>{ true } && q.actions[1].nth == 1 && q.actions[2].type == "toggle" && !q.extra.contains("actions"),
			"actions read back with page, raw label, nth, type and answers - and are not kept a second time as an unknown key");
		Check(Write(q) == w, "  ... and write back byte for byte");
		// what a 2.3.0 - 2.5.x reader does with the same file: every key it does not know goes to extra, untouched
		const json known = json::parse(w);
		json oldExtra = json::object();
		for (const auto& [k, v] : known.items())
		{
			if (k != "presetVersion" && k != "profile" && k != "saved" && k != "amfVersion" && k != "menus" && k != "files") { oldExtra[k] = v; }
		}
		Check(oldExtra.contains("actions") && oldExtra["actions"] == j["actions"], "an older AMF keeps the actions as an unknown key, ignores them and writes them back");
		Check(Write(Sample()).find("\"actions\"") == std::string::npos, "a preset with no presses has no \"actions\" key - the same file as before 2.6.0");
		Check(ActionIdentity(start) != ActionIdentity(second) && ActionIdentity(start) != ActionIdentity(toggle), "two rows of the same label are told apart by nth and by type");
		Action again = start;
		again.answers = { false };
		again.entry = "Frostfall (renamed)";
		Check(ActionId(start) == ActionId(again) && ActionId(start).size() == 16 && ActionDoneKey(start) == "presetAction." + ActionId(start),
			"an action's id (and its once-per-save key) depends on what is pressed, not on the answers or the entry's name");
		Check(ActionId(start) != ActionId(second), "  ... and differs for a different row");
		std::vector<Action> base{ start, toggle };
		MergeActions(base, { second, again });
		Check(base.size() == 3 && base[0].answers == std::vector<bool>{ false } && base[2].nth == 1, "merging presses: the same press keeps its place with the newer answers, a new one goes last");
		Check(ActionLabel(start) == "Frostfall: Overview > Start Frostfall" && ActionLabel(second, "Overview > Start") == "Frostfall: Overview > Start (2)",
			"an action's name in the lists: entry, then the row in words (and which of the same label)");
		Preset odd;
		Check(Parse(R"({"presetVersion":1,"actions":[{"menu":"script|A.esp|A","text":""},{"menu":"","text":"Go"},{"menu":"script|A.esp|A","type":"slider","text":"Go"},{"menu":"script|A.esp|A","text":"Go","answers":[1,0]},7]})", odd, err) &&
				  odd.actions.size() == 1 && odd.actions[0].type == "text" && odd.actions[0].answers == std::vector<bool>{ true, false },
			"an action with no label, no menu or a type that is no button is dropped (never guessed); a missing type is a text row; numeric answers read");
		const Preset sel = Select(s, { "ini|skse/plugins/foo.ini" });
		Check(sel.actions.size() == 3, "choosing mods for a load keeps the preset's presses (they have their own switch)");
	}

	// ---- names and the list
	{
		std::tm t{};
		t.tm_year = 126; t.tm_mon = 9; t.tm_mday = 25; t.tm_hour = 1; t.tm_min = 5; t.tm_sec = 9;
		Check(BackupName(t) == "Backup 2026-10-25 01-05-09", "the backup before a load is named by the time, with no ':' (a file name)");
		Check(SavedStamp(t) == "2026-10-25 01:05", "the saved stamp");
		Check(SafeName("Easy: 1/2?") == "Easy 12" && SafeName("  ...  ") == "Default" && SafeName(" Hard. ") == "Hard", "a preset name is made safe as a file name, never empty");
		const auto list = MergeLists({ "Default", "hard", "Backup 2026-10-25 01-05-09", "Default" }, { "Njordlinger Recommended", "hard" });
		Check(list.size() == 5 && list[0].shipped && list[0].name == "hard" && list[1].shipped && !list[2].shipped,
			"shipped presets first (read only), then the player's; a name in both is listed twice, a duplicate once");
	}

	// ---- the dropdown's pick (retest batch B-20261025-053652-453d, c0a3: after the preset in use was deleted through
	// DevBench, the dropdown kept showing "AMF Test Shipped" while Default was in use)
	{
		auto before = MergeLists({ "PT A", "Default" }, { "AMF Test Shipped" });   // [0] the shipped one, [1] Default, [2] PT A
		DropdownPick pick;
		DropdownInUseChanged(pick, "PT A");
		Check(DropdownRow(before, pick, "PT A") == IndexOf(before, "PT A", false), "with nothing picked the dropdown shows the preset in use");
		pick.name = "AMF Test Shipped"; pick.shipped = true;   // the player picks the shipped preset (P10), and does not load it
		Check(!DropdownInUseChanged(pick, "PT A") && DropdownRow(before, pick, "PT A") == 0, "a pick is held while the preset in use stays the same");
		// DevBench deletes "PT A" (the preset in use): the preset in use becomes Default; the list read before still has PT A
		const bool changed = DropdownInUseChanged(pick, "Default");
		Check(changed && pick.name.empty(), "FIX: the preset in use changing (here a DevBench delete) drops the pick - the page reads the list again");
		const auto after = MergeLists({ "Default" }, { "AMF Test Shipped" });
		const int row = DropdownRow(after, pick, "Default");
		Check(row >= 0 && after[static_cast<std::size_t>(row)].name == "Default" && !after[static_cast<std::size_t>(row)].shipped,
			"FIX: the dropdown then shows Default (in use), not AMF Test Shipped");
		DropdownPick stale;
		DropdownInUseChanged(stale, "Default");
		const auto old = MergeLists({ "PT A" }, { "AMF Test Shipped" });   // a list read before the change: no Default in it
		Check(DropdownRow(old, stale, "Default") == -1, "FIX: a preset in use missing from the list shows nothing picked - never the first row (a shipped preset) in its place");
		DropdownPick gone;
		DropdownInUseChanged(gone, "Default");
		gone.name = "PT B";   // picked, then deleted elsewhere while the preset in use stayed the same
		Check(DropdownRow(after, gone, "Default") == IndexOf(after, "Default", false) && gone.name.empty(), "a picked preset deleted elsewhere falls back to the preset in use");
	}

	for (int i = 1; i < argc; ++i) { FolderRoundTrips(argv[i]); }

	std::cout << "presets_check: " << g_pass << " of " << (g_pass + g_fail) << " passed\n";
	return g_fail == 0 ? 0 : 1;
}
