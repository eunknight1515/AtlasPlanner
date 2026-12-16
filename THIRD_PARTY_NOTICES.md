# Third-party notices and attribution

## Atlas2 / GameHelper

- The player-hideout UI/route behavior and the Atlas2 ritual reward labels and
  default reward weights are extracted from the Atlas2 GameHelper plugin.
- Atlas2 is licensed under the GNU General Public License v3.0 (see `LICENSE`).
- GameHelper's `ImportantUiElements.cs` / `AtlasNodeOffsets.cs` describe the
  player-hideout node layout used by this plugin.

## POE2Fixer Plugin SDK and public reference plugins

- `POEFixer/plugin_sdk/` and `POEFixer/imgui/` are the plugin development files
  published in POEFixer's public `ExamplePlugin` repository.
- The ritual reward calculation in `AP_Calc.h` follows the offline WELL512 /
  eligibility-weight reward calculator documented in POEFixer's public
  `ForetoldRewards` repository. That repository is credited to the POEFixer
  authors. The reward pool rows, conditions, stat ids and labels are game data.
- No POE2Fixer core binary is redistributed in this repository.

## Dear ImGui

- Dear ImGui is Copyright (c) 2014-2025 Omar Cornut and contributors, MIT
  License. The copy is included from the POEFixer `ExamplePlugin` repository
  for plugin builds.

## Game data and trademarks

- Path of Exile 2 and its item/modifier names are trademarks of Grinding Gear
  Games. This is a community plugin and is not affiliated with or endorsed by
  Grinding Gear Games or POEFixer.

If you intend to publish this repository or binaries broadly, verify the
license/redistribution terms of the upstream POEFixer sources with their
authors.
