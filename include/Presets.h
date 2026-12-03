#pragma once

// ============================================================================================
// SETTINGS PRESETS (2.3.0). The owner, 2026-10-25 01:00: save all of AMF's current settings across mods, "like MCM normally
// does", so players can keep presets (easy / hard, profiles) and a modlist author can ship one; 01:05: picking a preset,
// Save current as..., Load (with the diff) and Delete live in Settings > General, and nowhere else.
// Plan: D:\Claude output\4. plans\amf-settings-presets\PLAN.md. The format, selection and comparison: PresetsCore.h.
//
// One feature with Remembered settings, not a second system: a user preset IS a Remembered settings profile
// (SKSE\Plugins\ApocryphaMenuFramework\RememberedSettings\<name>.json) - its "menus" block (script menus, MCM Helper values
// kept in the save) plus a "files" block (INI pages, TOML pages, Prisma MCM Redux, MCM Helper ModSetting values). The preset
// in use is the profile in use: the last one loaded or saved. Shipped presets (a modlist author's) are read only, in
// Data\SKSE\Plugins\ApocryphaMenuFramework\Presets\<name>.json.
//
// Every value is read through its page's own get and written through its page's own set (INI / TOML / Prisma / MCM Helper),
// and script menus through Remembered settings' read and restore - nothing here writes a mod's file itself.
// FLICK pages are drawn by their mods' own code, which keeps their values; AMF has no path to them.
// ============================================================================================

#include "PresetsCore.h"

#include <string>

// 2.6.0 BUTTON PRESSES (a modlist author on Nexus, 2026-12-02: "start Frostfall automatically for players"). A preset can
// also hold presses of buttons on script menus' pages (PresetsCore.h Action): a text row, or a toggle that is a button. The
// player picks them on the save screen - every press made in this session is listed with a switch (off), the presses the
// preset in use already holds are listed switched on. Loading a preset presses them in order, one call at a time through
// the script menus' queue (McmScripts.h MemoryPress), answering their questions as recorded, AT MOST ONCE PER SAVED GAME:
// a press is marked done in the save's own AMF state (Persistence.h, "presetAction.<id>"). A row not found is skipped and
// logged, never guessed. Shipped (modlist) presets carry them the same way.

namespace presets
{
	// Any thread: a button press the player just made on a script menu's page (McmScripts.cpp RememberChange).
	void NotePress(const presetscore::Action& a_action);

	// Settings > General: the Presets section (render thread).
	void DrawGeneralSection();

	// The preset in use (the Remembered settings profile in use).
	std::string InUse();

	// DevBench amf.menu op=presets: do = list | save {name, skip?:[group keys], actions?:[action ids]} | diff {name, shipped?} |
	// load {keys?:[group keys], actions?:bool} (after diff) | delete {name} | presses (this session's presses and the preset
	// in use's, with their ids) | actions {name, shipped?} (a preset's presses, done in this save or not) | replay {name,
	// shipped?} (press a preset's buttons now, once per save, values untouched) | status. save / diff / load / replay start
	// the work and return at once; status reports the phase, the comparison and the last result. Thread-safe.
	std::string ToolJson(const std::string& a_argsJson);
}
