# Mora's Black Book

An SKSE plugin for Skyrim SE/AE by tonycubed2. Open the F1 menu (SKSE Menu Framework), go to **Mora's Black Book > Chat**,
and type what you want changed in plain English. An AI finds the setting and changes it:

- **MCM menus** (SkyUI): toggles, sliders, menus, colors, key options, text options.
- **F1 menu pages** of other mods: checkboxes, sliders, number boxes, text boxes, dropdowns, radio choices, colors, buttons.
- **Player stats**: base values, stuck bonuses or penalties, and reset to the start values.

Every change waits for **Apply** unless "Ask me before every change" is turned off.

## Where the AI comes from

Pick one under "Where the AI comes from":

1. **ReSaver Plus's AI**: the settings ReSaver Plus handed to ReSaverHelper (`ReSaverHelper_AI.ini`).
2. **CHIM's AI**: press Find CHIM, then pick one of the AI connectors set up in CHIM (read from its DwemerDistro WSL system).
3. **My own settings**: the same engine list and model picker as ReSaver Plus.

Settings are kept in `Data\SKSE\Plugins\MorasBlackBook_AI.ini` (the API key encrypted for your Windows user).

## Requirements

- SKSE, Address Library for SKSE Plugins
- SKSE Menu Framework (the F1 menu)
- SkyUI (for MCM menus)

## Known limits

- F1: hand-made dropdowns (BeginCombo lists) are listed but cannot be set. Options inside a tab of a tab inside another
  tab are only found when both tabs have the same position. Mods that draw their own overlay outside the F1 menu are not reached.
- MCM: a mod whose MCM waits for a message box during a change will time out.
- The F1 menu has to stay open on Mora's Black Book while the AI reads or changes F1 options.

## Building

`buildhelper.cmd` (MSVC 14.44, CMake preset `build-release-msvc`, vcpkg `commonlibsse-ng-fork`). Output:
`build\release-msvc\MorasBlackBook.dll`.

Includes MinHook (BSD 2-clause, `third_party/minhook`) and ReSaver Plus's AI chat code (`rspp-src`).
