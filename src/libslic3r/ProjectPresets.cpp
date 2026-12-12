#include "ProjectPresets.hpp"

#include "Config.hpp"
#include "PrintConfig.hpp"
#include "Semver.hpp"
#include "libslic3r_version.h"

#include <boost/filesystem/fstream.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>

#include <map>
#include <mutex>
#include <sstream>
#include <utility>

namespace Slic3r {

namespace {

const char* const PROJECT_SUFFIX = "Project";

// The option that names a preset in its own config, which a copy under another name has to follow.
void set_settings_id(Preset::Type type, DynamicPrintConfig& config, const std::string& name)
{
    if (type == Preset::TYPE_PRINT)
        config.option<ConfigOptionString>("print_settings_id", true)->value = name;
    else if (type == Preset::TYPE_FILAMENT) {
        auto* ids = config.option<ConfigOptionStrings>("filament_settings_id", true);
        if (ids->values.empty())
            ids->values.emplace_back();
        ids->values[0] = name;
    } else if (type == Preset::TYPE_PRINTER)
        config.option<ConfigOptionString>("printer_settings_id", true)->value = name;
}

// `name` without a trailing " (Project)" or " (Project N)".
std::string without_project_suffix(const std::string& name)
{
    const std::string marker = std::string(" (") + PROJECT_SUFFIX;
    const size_t      pos    = name.rfind(marker);
    if (pos == std::string::npos || name.back() != ')')
        return name;
    const std::string rest = name.substr(pos + marker.size(), name.size() - 1 - pos - marker.size());
    if (!rest.empty() && (rest[0] != ' ' || rest.find_first_not_of("0123456789", 1) != std::string::npos))
        return name;
    return name.substr(0, pos);
}

// Inserts a preset of `config` under `name`, without selecting it, and returns it. The collection's
// sort order can move other presets, so callers look presets up again afterwards.
Preset& insert_copy(PresetCollection& presets, const std::string& name, DynamicPrintConfig&& config)
{
    set_settings_id(presets.type(), config, name);
    Preset& preset     = presets.load_preset(std::string(), name, std::move(config), /*select=*/false);
    preset.vendor      = nullptr;
    preset.is_default  = false;
    preset.is_system   = false;
    preset.is_external = false;
    preset.is_visible  = true;
    preset.alias.clear();
    preset.renamed_from.clear();
    preset.setting_id.clear();
    preset.base_id.clear();
    preset.bundle_id.clear();
    preset.version = Semver::parse(SoftFever_VERSION).value_or(Semver());
    return preset;
}

std::mutex                          s_store_mutex;
std::shared_ptr<ProjectPresetStore> s_store;

} // namespace

ProjectPresetEntry project_preset_entry(const Preset& preset)
{
    ProjectPresetEntry entry;
    entry.type        = preset.type;
    entry.name        = preset.name;
    entry.inherits    = preset.is_system ? preset.name : preset.inherits();
    entry.filament_id = preset.filament_id;
    std::ostringstream os;
    preset.config.save_to_json(os, preset.name, PROJECT_SUFFIX, preset.version.to_string(), /*replace_invalid_utf8=*/true);
    entry.json = os.str();
    return entry;
}

std::string unused_preset_name(const PresetCollection& presets, const std::string& base, const std::string& suffix)
{
    auto taken = [&presets](const std::string& candidate) {
        return const_cast<PresetCollection&>(presets).find_preset(candidate, false, true) != nullptr;
    };
    if (!taken(base))
        return base;
    std::string name = base + " (" + suffix + ")";
    for (int i = 2; taken(name); ++i)
        name = base + " (" + suffix + " " + std::to_string(i) + ")";
    return name;
}

std::string copy_preset_to_project(PresetCollection& presets, const std::string& name, std::string& error)
{
    const Preset* source = presets.find_preset(name, false, true);
    if (source == nullptr) {
        error = "No preset is named \"" + name + "\".";
        return {};
    }
    if (source->is_default) {
        error = "The default preset cannot be added to a project.";
        return {};
    }
    if (source->is_project_embedded) {
        error = "\"" + name + "\" is in the project already.";
        return {};
    }
    DynamicPrintConfig config      = source->config;
    const std::string  inherits    = source->is_system ? source->name : source->inherits();
    const std::string  filament_id = source->filament_id;
    Preset::inherits(config)       = inherits;

    const std::string copy_name = unused_preset_name(presets, source->name, PROJECT_SUFFIX);
    Preset&           copy      = insert_copy(presets, copy_name, std::move(config));
    copy.filament_id            = filament_id;
    copy.is_project_embedded    = true;
    return copy_name;
}

std::string add_project_preset_entry(PresetCollection& presets, const ProjectPresetEntry& entry, std::string& error)
{
    if (entry.type != presets.type()) {
        error = "The preset \"" + entry.name + "\" is of another type.";
        return {};
    }
    if (entry.name.empty()) {
        error = "A project preset has no name.";
        return {};
    }
    // A preset document is read from a file, so the entry goes through one.
    namespace fs        = boost::filesystem;
    const fs::path file = fs::temp_directory_path() / fs::unique_path("project-preset-%%%%-%%%%-%%%%.json");
    {
        fs::ofstream out(file, std::ios::binary);
        out << entry.json;
        if (!out) {
            error = "The preset \"" + entry.name + "\" could not be read.";
            return {};
        }
    }
    DynamicPrintConfig                 config = presets.default_preset().config;
    std::map<std::string, std::string> key_values;
    std::string                        reason;
    try {
        config.load_from_json(file.string(), ForwardCompatibilitySubstitutionRule::EnableSilent, key_values, reason);
    } catch (const std::exception& ex) {
        reason = ex.what();
    }
    boost::system::error_code ec;
    fs::remove(file, ec);
    if (!reason.empty()) {
        error = "The preset \"" + entry.name + "\" could not be read: " + reason;
        return {};
    }
    Preset::normalize(config);
    Preset::inherits(config) = entry.inherits;

    // A project preset of the same name is the one being replaced; any other preset keeps its name.
    std::string name = entry.name;
    if (const Preset* existing = presets.find_preset(name, false, true); existing != nullptr && !existing->is_project_embedded)
        name = unused_preset_name(presets, entry.name, PROJECT_SUFFIX);
    Preset& preset             = insert_copy(presets, name, std::move(config));
    preset.filament_id         = entry.filament_id;
    preset.is_project_embedded = true;
    return name;
}

std::string copy_project_preset_to_user(PresetCollection& presets, const std::string& name, std::string& error)
{
    const Preset* source = presets.find_preset(name, false, true);
    if (source == nullptr || !source->is_project_embedded) {
        error = "No project preset is named \"" + name + "\".";
        return {};
    }
    DynamicPrintConfig config      = source->config;
    const std::string  filament_id = source->filament_id;
    // Keep the parent only where it is loaded: a user preset that inherits from a missing one would not load.
    if (!Preset::inherits(config).empty() && presets.find_preset2(Preset::inherits(config), true) == nullptr)
        Preset::inherits(config).clear();

    const std::string user_name = unused_preset_name(presets, without_project_suffix(source->name), "Copy");
    Preset&           copy      = insert_copy(presets, user_name, std::move(config));
    copy.filament_id            = filament_id;
    copy.is_project_embedded    = false;
    copy.file                   = presets.path_for_preset(copy);
    return user_name;
}

bool save_user_preset(PresetCollection& presets, const std::string& name)
{
    Preset* preset = presets.find_preset(name, false, true);
    if (preset == nullptr || !preset->is_user())
        return false;
    if (preset->file.empty())
        preset->file = presets.path_for_preset(*preset);
    Preset* parent = preset->inherits().empty() ? nullptr : presets.find_preset2(preset->inherits(), true);
    if (parent != nullptr) {
        Preset::normalize_inherits(preset->config, parent);
        if (preset->base_id.empty())
            preset->base_id = parent->setting_id;
    }
    return preset->save(parent != nullptr ? &parent->config : nullptr);
}

bool remove_project_preset(PresetCollection& presets, const std::string& name, std::string& error)
{
    const Preset* preset = presets.find_preset(name, false, true);
    if (preset == nullptr || !preset->is_project_embedded) {
        error = "No project preset is named \"" + name + "\".";
        return false;
    }
    if (&presets.get_selected_preset() == preset) {
        error = "\"" + name + "\" is in use. Select another preset first.";
        return false;
    }
    for (const Preset& other : presets)
        if (other.inherits() == name) {
            error = "\"" + other.name + "\" inherits from \"" + name + "\".";
            return false;
        }
    return presets.delete_preset(name);
}

std::shared_ptr<ProjectPresetStore> project_preset_store()
{
    std::lock_guard<std::mutex> lock(s_store_mutex);
    return s_store;
}

void set_project_preset_store(std::shared_ptr<ProjectPresetStore> store)
{
    std::lock_guard<std::mutex> lock(s_store_mutex);
    s_store = std::move(store);
}

} // namespace Slic3r
