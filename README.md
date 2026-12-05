Risen Console Plus 1.0 (RCP)
===========================================================================

**English** · [简体中文](README.zh-CN.md)

Risen's developer console is awkward. You have to type `minsky` quickly to unlock
it, the console cannot paste, a command only runs when capitalisation and
punctuation match exactly, and a mistyped one has to be erased by hand.

RCP fixes that. It hooks the game's own console from inside the game process and
changes no game file.

FEATURES
--------
- Developer mode on one key: `+/=` toggles it, with an optional beep.
- Paste: with the console open press `Ctrl+V`; the plugin types the command in.
- Auto-correct: fixes capitalisation, punctuation and typos; a rejected command
  is retyped in its correct form.
- Aliases you can edit (`RCP_MAP.txt`): teleport, weather, debug actions.
- Debug-key blocking: the game's debug shortcuts stop firing while developer
  mode is on.
- Rejected commands are cleared from the input box automatically.
- Crash and hang reports are written next to the executable.

REQUIREMENTS
------------
- Risen, Steam version: the default branch and the `publicbeta` branch. The 2009
  original was not tested.
- A 64-bit ASI loader in the game's bin folder, such as `d3d9.dll`:
  https://github.com/ThirteenAG/Ultimate-ASI-Loader/releases

INSTALL
-------
1. Copy the four files from the zip's `bin` folder into the game's bin folder
   (next to `Risen.exe`), for example `...\Steam\steamapps\common\Risen\bin`:

       RCP_RisenConsolePlus.asi     the plugin
       RCP_RisenConsolePlus.ini     settings
       RCP_ConsoleCommands.txt      command list the plugin uses (do not edit)
       RCP_MAP.txt                  aliases (this one is yours to edit)

2. Start the game, press `+/=` to enable developer mode, then `~` to open the
   console.
3. To change settings, edit `RCP_RisenConsolePlus.ini`. Saved changes apply
   within about a second; no restart. If the file is missing, the plugin writes
   the default one on the next launch and never overwrites an existing one.

The rest of the zip (this README, the Chinese instructions, the command list to
copy from, LICENSE and the optional folder) does not go into bin.

CONFIGURATION
-------------
Every key has a bilingual comment in the ini.

    ToggleKey       developer mode key (default OEM_PLUS, the +/= key)
    EnableOnStart   1 = enter developer mode automatically at startup
    Beep            1 = beep when toggling
    PasteKey        paste key (default Ctrl+V)
    PasteDelayMs    delay between typed characters (ms); 0 = fastest
    KeyDelayMs      delay between the keys the plugin sends (ms); 0 = fastest,
                    also sets how fast a rejected line is erased
    BlockDebugKeys  1 = block the game's debug hotkeys
    BlockList       default = every debug combo in ConfigDefault.xml;
                    prefix an entry with "-" to let it through
    FixTier         auto-correct levels: off / normal / strong
    DebugLog        0 = key lines only, 1 = every detail (troubleshooting)
    CrashLog        1 = write a text report on a crash
    CrashDump       1 = also write a minidump
    HangWatch       1 = freeze watchdog
    HangReportMs    how long the game may stop responding before it counts as a
                    freeze (ms)
    PasteMode       unicode = send characters, keys = simulate keypress
    EraseRejected   1 = cleanup rejected commands

OPTIONAL: CLEAN UP THE GAME'S DEBUG KEYS
----------------------------------------
The zip's optional folder (`Optional可选_ConfigDefault`) ships two `<DebugKeys>`
blocks: a cleaned-up one and the game's original for restoring.
Replace the `<DebugKeys ...> </DebugKeys>` section in
`Risen\data\ini\ConfigDefault.xml` with either block and restart the game
(it is read once at launch). Back up the file first.

On `publicbeta` that section may be wrapped in `<!-- -->`. Delete both comment
marks when you replace it, or the game reads no debug key at all.

LOGS
----
- `bin\RCP_RisenConsolePlus.log` - normal log; set `DebugLog=1` for full detail.
- `bin\RCP_RisenConsolePlus_crash.log` - only when something crashes outside the
  known shutdown crash (see below).
- A startup self-check ends with `selfcheck: ===== N ok, M warn, K fail =====`.
  No log file at all means the plugin never loaded: check the ASI loader in bin.

Risen itself faults while the engine tears down after the window closes. That is
a known game bug, it happens with or without RCP, and it only leaves one line in
the normal log (`known exit crash ... no file written`). No report file means no
real crash.

BUILD FROM SOURCE
-----------------
Source: `src/RisenConsolePlus.c` plus `src/rcp_bus_v2.h` (shared plugin bus v2).

    zig cc -target x86_64-windows-gnu -shared -Os -fms-extensions -s ^
        -o RCP_RisenConsolePlus.asi src\RisenConsolePlus.c ^
        -lkernel32 -luser32 -lwinmm -limm32

`tools\build.bat` runs exactly this when `zig` is on `PATH`. `-limm32` is
required (the IME guard calls `ImmAssociateContext`).

Offline tests are single-file builds with a `-DCONSOLEQOL_TEST_*` define; they
need no game:

    test_keyparse_plus  -DCONSOLEQOL_TEST         17 key parses + 56 block combos
    test_map            -DCONSOLEQOL_TEST_MAP     55 alias checks (needs a folder
                                                  with RCP_MAP.txt and
                                                  RCP_ConsoleCommands.txt)
    test_mapfix         -DCONSOLEQOL_TEST_MAPFIX  16 checks against a fixture map
    test_cap            -DCONSOLEQOL_TEST_CAP     34 capture checks
    test_fixmap         -DCONSOLEQOL_TEST_FIXMAP  fuzzy-match sanity counts
    test_ini            -DCONSOLEQOL_TEST_INI     dumps keys from an ini

Implementation notes worth knowing:
- Debug-key blocking uses a low-level keyboard hook: only while the game window
  is in the foreground, never for injected input, and the plugin's own keys win.
- `publicbeta` is detected by module timestamps; the one hard-coded camera-getter
  address (`Script_Game.dll+0xEA640`) has a byte-signature fallback, and when
  both fail tcl is not installed instead of guessing.
- `tcl` toggles the free camera through engine exports; "beam the player to the
  camera" has no export, so it presses the game's own
  `OnDebugMovePlayerToCamera` combo.
- `DllMain` only disables thread notifications and starts a worker thread; engine
  calls happen from the worker, guarded by SEH.
- Logs are sanitized as they are written.

KNOWN LIMITATIONS
-----------------
- `tcl` needs `OnDebugMovePlayerToCamera` to stay bound in ConfigDefault.xml.
- Auto-correct on the `strong` tier is aggressive and can turn one command into
  another.
- The console may still print an error for a rejected command; that is expected.
- On non-US layouts the console key and `+/=` can sit elsewhere; bind `ToggleKey`
  to whatever fits your keyboard.
- Toggle and paste keys only work while the game window is focused.

UNINSTALL
---------
Delete the `RCP_` files from bin. The game itself is untouched.

LICENSE
-------
MIT, see LICENSE.

Bugs and suggestions: https://github.com/vimove/Risen-ConsolePlus/issues
Downloads: the Releases tab of this repository, or Nexus Mods.
