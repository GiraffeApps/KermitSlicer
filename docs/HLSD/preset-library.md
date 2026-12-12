# Preset library

The Preset Library (`PresetLibraryDialog`) is one window for every printer, filament and process
preset the app has, wherever it comes from, and for the printer catalog. It exists because a print
farm works across many printers and projects: a person needs to see what presets exist, add a
printer model with all its presets in one step, and carry presets with a project so everyone who
opens it prints with the same settings. It opens from File > Preset Library (the top menu on Windows
and Linux, the File menu on macOS) and, on its printer catalog, from File > Import > Import Printers.

## Presets page

Lists the presets of one type (printers, filaments or processes) with their source and whether they
fit the selected printer, filtered by source and by the words of a search. The sources are a vendor's
system profiles (shown by the vendor's name), the user's own presets, preset bundles and the project.
System presets of printer models that are not installed are left out: the printer catalog adds them.

Its actions reuse what the rest of the app does:

| Action | What runs |
|---|---|
| Use | `Ops::select_preset()` for a printer or process; `Ops::assign_filament_preset()` to filament slot 1 for a filament |
| Save to project | `copy_preset_to_project()`, then the project server's store, when one is installed |
| Copy to my presets | `copy_project_preset_to_user()` and `save_user_preset()`, marked for cloud sync as a preset saved in its tab is |
| Remove from project | `remove_project_preset()`, then the project server's store |
| Import, Export | the File menu's Import Configs and Export Preset Bundle |

## Printer catalog

Lists every printer model the shipped vendor profiles and the installed ones hold, as the Printer
Selection dialog does (`Ops::printer_models()`, which reads `<data_dir>/cache/wizard_profile_data.json`
or loads every vendor once, off the UI thread). Add printer installs every nozzle of the model and
Remove printer removes them (`Ops::install_printers()`, `Ops::uninstall_printers()`): the vendor's
bundle is copied from the shipped profiles, its printer, filament and process presets load, and a
newly added printer is selected. A person who wants to pick single nozzles opens the Printer
Selection dialog from the page.

## Project presets

A project carries presets as project-embedded presets (`Preset::is_project_embedded`, shown as
"Preset Inside Project" in the Save Preset dialog). They live in the loaded project, are written into
its .3mf (`PresetBundle::get_current_project_embedded_presets()`) and loaded from it, and never touch
the user's preset folder. `libslic3r/ProjectPresets.hpp` moves presets between the user's library and
the project:

- A copy into the project keeps the preset's full config. A copy of a system preset inherits from
  it, so it stays compatible with the same printers and its changes show against it. The copy takes
  the preset's name, or the name with " (Project)", " (Project 2)" and so on where that is taken,
  because preset names are unique within a collection.
- A copy into the user's presets drops " (Project)" where the name is free, else takes " (Copy)". It
  inherits what the project preset inherits where that parent is loaded, and is standalone otherwise,
  because a user preset whose parent is missing does not load.
- A project preset that is selected, or that another preset inherits from, is not removed.

## The project server hook

A project that lives on a project server keeps its presets there too, so everyone on the project
gets them. `ProjectPresetStore` is the interface the server's client implements:
`project_name()`, `list()`, `save(entry)` and `remove(type, name)`. The client installs its store with
`set_project_preset_store()` when a server project opens, and resets it to null when the project
closes. With no store, the .3mf is the only place a project's presets are kept, and the dialog says so.

A `ProjectPresetEntry` carries a preset as the document a preset file holds
(`ConfigBase::save_to_json()`), with the full config so it needs no other file to load, plus its type,
name, parent, filament id and, from the server, its author and update time. When the Preset Library
opens, it adds every entry the store lists to the project (`add_project_preset_entry()`): an entry
replaces the project preset of its name, and takes a free name where a user or system preset has it.
Save to project and Remove from project write to the store after the change to the project, and a
store that refuses leaves the change in the .3mf and says why.

The store's calls run on the UI thread, so an implementation keeps them short or caches.
