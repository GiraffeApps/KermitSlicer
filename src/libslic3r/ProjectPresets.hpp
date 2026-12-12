#pragma once

#include "Preset.hpp"

#include <memory>
#include <string>
#include <vector>

namespace Slic3r {

// Presets a project carries, and the hook a project server plugs into.
//
// A project carries presets as project-embedded presets ("Preset Inside Project"): copies that live in
// the loaded project, are written into its .3mf and never touch the user's preset folder. The
// functions below move presets between the user's library and the project: a copy of any preset into
// the project, a copy of a project preset into the user's presets, and its removal from the project.
// docs/HLSD/preset-library.md has the design.
//
// A project that lives on a server also keeps its presets there, so everyone on the project gets them.
// The server's client implements ProjectPresetStore and installs it with set_project_preset_store();
// with none installed, the .3mf is the only place a project's presets are kept.

// A preset as a project stores it: the document a preset file holds (ConfigBase::save_to_json), with
// the full config, and what a list of them shows without parsing it.
struct ProjectPresetEntry
{
    Preset::Type type = Preset::TYPE_INVALID; // TYPE_PRINT, TYPE_FILAMENT or TYPE_PRINTER
    std::string  name;
    std::string  inherits;    // the system or user preset it was made from, or empty
    std::string  filament_id; // filaments only
    std::string  json;        // the preset document, full config
    // Filled by a store that knows them, for display only.
    std::string author;
    std::string updated_at; // ISO 8601
};

// The entry for `preset`, with its full config.
ProjectPresetEntry project_preset_entry(const Preset& preset);

// The name for a copy of `base` that no preset of `presets` has: `base` itself when it is free, else
// `base` with " (<suffix>)", then " (<suffix> 2)" and so on.
std::string unused_preset_name(const PresetCollection& presets, const std::string& base, const std::string& suffix);

// Copies the preset named `name` into the project, as a project-embedded preset named after it plus
// " (Project)" where that name is taken. The copy keeps the config and, for a system preset, inherits
// from it, so it stays compatible with the same printers. Returns the copy's name; on failure, an empty
// name and the reason in `error`. Refuses a preset that is in the project already, and the default.
std::string copy_preset_to_project(PresetCollection& presets, const std::string& name, std::string& error);

// Adds `entry` to the project as a project-embedded preset, replacing a project preset of the same
// name; a user or system preset of that name is left alone and the entry takes a free name. Returns
// the name it was added under; on failure, an empty name and the reason in `error`.
std::string add_project_preset_entry(PresetCollection& presets, const ProjectPresetEntry& entry, std::string& error);

// Adds a user preset holding the project preset `name`'s config, under a name no preset has (the
// project preset's own name without " (Project)" where it is free). It inherits what the project
// preset inherits where that preset is loaded, and is standalone otherwise. Nothing is written: the
// caller saves it (save_user_preset()). Returns the new preset's name; on failure, an empty name and
// the reason in `error`.
std::string copy_project_preset_to_user(PresetCollection& presets, const std::string& name, std::string& error);

// Writes the user preset `name` to the user's preset folder, as a diff against its parent where it has
// one, as saving it in its tab does.
bool save_user_preset(PresetCollection& presets, const std::string& name);

// Removes the project preset `name`. Refuses one that is selected, and one another preset inherits
// from. Returns false with the reason in `error`.
bool remove_project_preset(PresetCollection& presets, const std::string& name, std::string& error);

// A project's presets on a project server. Every call runs on the UI thread and may block on the
// network; an implementation keeps its calls short or caches. A failed call returns false, or an empty
// list, with the reason in `error`, in the user's language where the implementation can give it.
class ProjectPresetStore
{
public:
    virtual ~ProjectPresetStore() = default;

    // The project's display name, for "Saved to <project>".
    virtual std::string project_name() const = 0;
    virtual std::vector<ProjectPresetEntry> list(std::string& error) = 0;
    // Adds the entry, or replaces the one of the same type and name.
    virtual bool save(const ProjectPresetEntry& entry, std::string& error) = 0;
    virtual bool remove(Preset::Type type, const std::string& name, std::string& error) = 0;
};

// The store of the project that is open, or null when no project server project is open. The project
// client sets it when a server project opens and resets it when the project closes.
std::shared_ptr<ProjectPresetStore> project_preset_store();
void set_project_preset_store(std::shared_ptr<ProjectPresetStore> store);

} // namespace Slic3r
