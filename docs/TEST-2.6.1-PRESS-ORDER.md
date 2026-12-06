# AMF 2.6.1 - presets keep button presses in the order they were pressed

Build: Apocrypha Menu Framework 2.6.1 FOMOD (commit e854282), installed in the enabled MO2 folder "Apocrypha Menu Framework"
(Njordlinger Test; the previous files are in _install-backups\Apocrypha Menu Framework\20261206-051231).

The change: before 2.6.1, a press the preset in use already held, pressed again in a later session, kept its old place in
the saved list. Now it moves to where it was pressed again, so a load presses everything in the order it was made.

Back up Data\SKSE\Plugins\ApocryphaMenuFramework\RememberedSettings.json before the run and restore it afterwards
(library 16136). Use the same harmless hosted SkyUI script-menu text buttons as request b3d6 (Refresh / Rescan / Apply
rows, no damage). Call them A, B and C - three different rows, on one menu or two.

1. Start a NEW game. Open a hosted script menu with DevBench amf.mcm op=skyui. Press A, then B (answer any box).
   EXPECTED: amf.menu op=presets action=presses lists A then B.
2. amf.menu op=presets action=save name=AMF261Order actions=[A's id, B's id].
   EXPECTED: log "presets: saved ... 2 button press(es)"; AMF261Order.json "actions" is [A, B]; op=presets action=status
   names AMF261Order as the preset in use.
3. Save the game, quit to the main menu, load that save (a new session: the session press list starts empty). Press C, then
   press A again. EXPECTED: action=presses lists C then A.
4. amf.menu op=presets action=save name=AMF261Order actions=[A, B and C's ids].
   EXPECTED (the fix): AMF261Order.json "actions" is in the order B, C, A. FAIL if it is A, B, C (the 2.6.0 order).
5. Start ANOTHER new game. amf.menu op=presets action=load name=AMF261Order actions=true.
   EXPECTED: the "presets: pressed ... marked done" lines come in the order B, C, A, each press finishes (no hang over
   120 s), and the actions line counts 3 pressed.
6. In the on-screen Presets page (open it with a real press), open the save screen. EXPECTED: "Button presses a save
   takes" lists B, C, A in that order.

Send back: pass/fail per step; the AMF261Order.json actions block after steps 2 and 4; the log lines for steps 2, 4 and 5.
