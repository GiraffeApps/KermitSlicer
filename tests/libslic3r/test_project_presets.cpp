#include <catch2/catch_test_macros.hpp>

#include <memory>
#include <string>
#include <vector>

#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PrintConfig.hpp"
#include "libslic3r/ProjectPresets.hpp"

using namespace Slic3r;

namespace {

// A filament collection holding the system preset "Generic PLA" (nozzle 220 °C) and the user preset
// "My PLA" that inherits from it (nozzle 230 °C).
struct Filaments : public PresetCollection
{
    Filaments()
        : PresetCollection(Preset::TYPE_FILAMENT, Preset::filament_options(), static_cast<const PrintRegionConfig&>(FullPrintConfig::defaults()))
    {
        DynamicPrintConfig system_config(default_preset().config);
        system_config.option<ConfigOptionInts>("nozzle_temperature", true)->values = {220};
        load_preset(std::string(), "Generic PLA", system_config, /*select=*/false);
        DynamicPrintConfig user_config(system_config);
        user_config.option<ConfigOptionInts>("nozzle_temperature", true)->values = {230};
        Preset::inherits(user_config) = "Generic PLA";
        load_preset(std::string(), "My PLA", user_config, /*select=*/false);

        Preset* system       = find_preset("Generic PLA", false, true);
        system->is_system    = true;
        system->is_default   = false;
        system->is_visible   = true;
        system->filament_id  = "GFL99";
        Preset* user         = find_preset("My PLA", false, true);
        user->is_default     = false;
        user->is_visible     = true;
        user->filament_id    = "GFL99";
    }

    int nozzle_temperature(const std::string& name)
    {
        return find_preset(name, false, true)->config.option<ConfigOptionInts>("nozzle_temperature")->values.front();
    }
};

} // namespace

TEST_CASE("A system preset copied into the project inherits from it under a free name", "[ProjectPresets]")
{
    Filaments   filaments;
    std::string error;
    const std::string name = copy_preset_to_project(filaments, "Generic PLA", error);
    CHECK(error.empty());
    REQUIRE(name == "Generic PLA (Project)");
    const Preset* copy = filaments.find_preset(name, false, true);
    REQUIRE(copy != nullptr);
    CHECK(copy->is_project_embedded);
    CHECK_FALSE(copy->is_system);
    CHECK(copy->inherits() == "Generic PLA");
    CHECK(copy->filament_id == "GFL99");
    CHECK(copy->config.option<ConfigOptionStrings>("filament_settings_id")->values.front() == name);
    CHECK(filaments.nozzle_temperature(name) == 220);
}

TEST_CASE("A second copy of a preset into the project gets the next free name", "[ProjectPresets]")
{
    Filaments   filaments;
    std::string error;
    copy_preset_to_project(filaments, "My PLA", error);
    CHECK(copy_preset_to_project(filaments, "My PLA", error) == "My PLA (Project 2)");
}

TEST_CASE("A user preset copied into the project keeps its own parent and settings", "[ProjectPresets]")
{
    Filaments   filaments;
    std::string error;
    const std::string name = copy_preset_to_project(filaments, "My PLA", error);
    REQUIRE(name == "My PLA (Project)");
    CHECK(filaments.find_preset(name, false, true)->inherits() == "Generic PLA");
    CHECK(filaments.nozzle_temperature(name) == 230);
}

TEST_CASE("A project preset and the default preset are not copied into the project", "[ProjectPresets]")
{
    Filaments   filaments;
    std::string error;
    const std::string name = copy_preset_to_project(filaments, "My PLA", error);
    CHECK(copy_preset_to_project(filaments, name, error).empty());
    CHECK_FALSE(error.empty());
    error.clear();
    CHECK(copy_preset_to_project(filaments, filaments.default_preset().name, error).empty());
    CHECK_FALSE(error.empty());
}

TEST_CASE("A project preset entry adds the same preset to another collection", "[ProjectPresets]")
{
    Filaments   source;
    std::string error;
    const std::string  name  = copy_preset_to_project(source, "My PLA", error);
    ProjectPresetEntry entry = project_preset_entry(*source.find_preset(name, false, true));
    CHECK(entry.type == Preset::TYPE_FILAMENT);
    CHECK(entry.inherits == "Generic PLA");

    Filaments target;
    REQUIRE(add_project_preset_entry(target, entry, error) == name);
    CHECK(error.empty());
    const Preset* added = target.find_preset(name, false, true);
    REQUIRE(added != nullptr);
    CHECK(added->is_project_embedded);
    CHECK(added->inherits() == "Generic PLA");
    CHECK(added->filament_id == "GFL99");
    CHECK(target.nozzle_temperature(name) == 230);
}

TEST_CASE("A system preset's entry names the system preset as the parent", "[ProjectPresets]")
{
    Filaments filaments;
    CHECK(project_preset_entry(*filaments.find_preset("Generic PLA", false, true)).inherits == "Generic PLA");
}

TEST_CASE("A project preset entry replaces the project preset of its name but not a user preset", "[ProjectPresets]")
{
    Filaments   filaments;
    std::string error;
    ProjectPresetEntry entry = project_preset_entry(*filaments.find_preset("My PLA", false, true));

    // "My PLA" is a user preset, so the entry takes a free name...
    const std::string first = add_project_preset_entry(filaments, entry, error);
    CHECK(first == "My PLA (Project)");
    CHECK_FALSE(filaments.find_preset("My PLA", false, true)->is_project_embedded);

    // ...and an entry under that name replaces the project preset.
    DynamicPrintConfig changed = filaments.find_preset(first, false, true)->config;
    changed.option<ConfigOptionInts>("nozzle_temperature")->values = {240};
    Preset updated(Preset::TYPE_FILAMENT, first);
    updated.config = changed;
    CHECK(add_project_preset_entry(filaments, project_preset_entry(updated), error) == first);
    CHECK(filaments.nozzle_temperature(first) == 240);
}

TEST_CASE("A project preset entry of another type is refused", "[ProjectPresets]")
{
    Filaments          filaments;
    ProjectPresetEntry entry;
    entry.type = Preset::TYPE_PRINT;
    entry.name = "Some process";
    std::string error;
    CHECK(add_project_preset_entry(filaments, entry, error).empty());
    CHECK_FALSE(error.empty());
}

TEST_CASE("A project preset copied to the user's presets drops the project suffix where it is free", "[ProjectPresets]")
{
    Filaments   filaments;
    std::string error;
    const std::string project_name = copy_preset_to_project(filaments, "Generic PLA", error);
    // "Generic PLA" is taken by the system preset, so the copy is named after it.
    const std::string user_name = copy_project_preset_to_user(filaments, project_name, error);
    CHECK(user_name == "Generic PLA (Copy)");
    const Preset* copy = filaments.find_preset(user_name, false, true);
    REQUIRE(copy != nullptr);
    CHECK(copy->is_user());
    CHECK(copy->inherits() == "Generic PLA");
    CHECK(filaments.nozzle_temperature(user_name) == 220);
}

TEST_CASE("A project preset whose parent is not loaded becomes a standalone user preset", "[ProjectPresets]")
{
    Filaments          filaments;
    ProjectPresetEntry entry = project_preset_entry(*filaments.find_preset("My PLA", false, true));
    entry.name               = "Shared PLA";
    entry.inherits           = "Some Vendor PLA";
    std::string error;
    REQUIRE(add_project_preset_entry(filaments, entry, error) == "Shared PLA");
    const std::string user_name = copy_project_preset_to_user(filaments, "Shared PLA", error);
    REQUIRE(user_name == "Shared PLA (Copy)");
    CHECK(filaments.find_preset(user_name, false, true)->inherits().empty());
    CHECK(filaments.nozzle_temperature(user_name) == 230);
}

TEST_CASE("Only a project preset is copied to the user's presets", "[ProjectPresets]")
{
    Filaments   filaments;
    std::string error;
    CHECK(copy_project_preset_to_user(filaments, "My PLA", error).empty());
    CHECK_FALSE(error.empty());
}

TEST_CASE("Removing a project preset keeps the selected preset selected", "[ProjectPresets]")
{
    Filaments   filaments;
    std::string error;
    const std::string name = copy_preset_to_project(filaments, "Generic PLA", error);
    // "Generic PLA (Project)" sorts before "My PLA", so the selection has to move down one place.
    REQUIRE(filaments.select_preset_by_name("My PLA", true));
    REQUIRE(remove_project_preset(filaments, name, error));
    CHECK(error.empty());
    CHECK(filaments.find_preset(name, false, true) == nullptr);
    CHECK(filaments.get_selected_preset().name == "My PLA");
}

TEST_CASE("The selected project preset is not removed", "[ProjectPresets]")
{
    Filaments   filaments;
    std::string error;
    const std::string name = copy_preset_to_project(filaments, "Generic PLA", error);
    REQUIRE(filaments.select_preset_by_name(name, true));
    CHECK_FALSE(remove_project_preset(filaments, name, error));
    CHECK_FALSE(error.empty());
    CHECK(filaments.find_preset(name, false, true) != nullptr);
}

TEST_CASE("A project preset another preset inherits from is not removed", "[ProjectPresets]")
{
    Filaments          filaments;
    std::string        error;
    const std::string  base  = copy_preset_to_project(filaments, "Generic PLA", error);
    ProjectPresetEntry entry = project_preset_entry(*filaments.find_preset("My PLA", false, true));
    entry.name               = "Child PLA";
    entry.inherits           = base;
    REQUIRE(add_project_preset_entry(filaments, entry, error) == "Child PLA");
    CHECK_FALSE(remove_project_preset(filaments, base, error));
    CHECK(error.find("Child PLA") != std::string::npos);
}

namespace {
struct FakeStore : ProjectPresetStore
{
    std::string                     project_name() const override { return "Farm"; }
    std::vector<ProjectPresetEntry> list(std::string&) override { return {}; }
    bool                            save(const ProjectPresetEntry&, std::string&) override { return true; }
    bool                            remove(Preset::Type, const std::string&, std::string&) override { return true; }
};
} // namespace

TEST_CASE("The project preset store is the one installed last, and none after a reset", "[ProjectPresets]")
{
    auto store = std::make_shared<FakeStore>();
    set_project_preset_store(store);
    CHECK(project_preset_store() == store);
    set_project_preset_store(nullptr);
    CHECK(project_preset_store() == nullptr);
}
