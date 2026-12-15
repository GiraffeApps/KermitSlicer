#pragma once

#include <map>
#include <memory>
#include <string>
#include <vector>

namespace Slic3r {
class ModelObject;
namespace GUI {
class GLCanvas3D;
class GLModel;
class GLTexture;
class PartPlate;
namespace Kermit {

// A printer a plate is sliced for: a printer preset, and optionally the physical printer (with its print host)
// the plate is sent to.
struct PlatePrinter
{
    std::string preset;
    std::string physical; // full name, "<printer> * <preset>", empty for the preset alone

    bool        empty() const { return preset.empty(); }
    bool        operator==(const PlatePrinter& rhs) const { return preset == rhs.preset && physical == rhs.physical; }
    bool        operator!=(const PlatePrinter& rhs) const { return !(*this == rhs); }
    // The name shown to people: the physical printer's name when there is one, else the preset's.
    std::string label() const;
};

// Lets each plate of a project use its own printer.
//
// A project whose plates all use the printer selected in the sidebar stores nothing, as before. Once one plate
// gets another printer, every plate records its printer in the project file. Making a plate the current one
// selects its printer in the sidebar, so slicing, the preview and sending always use the plate's printer, and a
// plate aimed at a printer with another bed takes that bed's size on the canvas.
//
// Picking a printer in the sidebar asks whether it is for the current plate or for all plates. Each plate shows
// its printer on a flat card just behind the bed's back-left corner, with the printer's photo; clicking the card picks a
// printer for that plate alone.
//
// Each printer of a mixed project also keeps its own filament slots: the filaments, their colours and the purge
// volumes. Switching to a plate's printer puts that printer's slots in the sidebar, and the project file keeps
// them with the plates, so a printer with an AMS and one with a single spool each show what is loaded in it.
// Objects keep their filament numbers when the slot count changes, so they read the slots of their own plate's
// printer. Used on the UI thread only.
class PlatePrinters
{
public:
    static PlatePrinters& get();

    PlatePrinter selected() const;
    PlatePrinter of(const PartPlate& plate) const;
    // Whether the plates of the project use more than one printer.
    bool         mixed() const;

    // Gives one plate a printer. When it is the current plate, the sidebar switches to it.
    void assign(int plate_index, const PlatePrinter& printer);
    // Gives every plate the same printer and selects it in the sidebar.
    void assign_all(const PlatePrinter& printer);

    // Selects the current plate's printer in the sidebar. Called after the current plate changes.
    void activate_current_plate();
    // Called before a printer picked in the sidebar is selected, with its name. Asks whether it is for this plate
    // or for all plates when the project has several; false when the person cancels.
    bool confirm_sidebar_change(const std::string& new_printer_label);
    // Called after the selected printer changed, from wherever it was picked.
    void on_printer_selected();
    // Records which printer each plate uses and sizes the plates after their printers' beds. Called after a project
    // is loaded or the plates change.
    void refresh();

    // The printer card of a plate, drawn flat on the bed with the plate's icons (the "printbed" shader is in use).
    void render_card(const PartPlate& plate, bool bottom);
    // Makes the printer cards clickable; drawn with the canvas overlays.
    void render(GLCanvas3D& canvas);

    // The filament slots of a plate's printer, serialized for the project file; empty when the plates share
    // one printer or the printer's slots are not known.
    std::string filaments_of(const PartPlate& plate) const;
    // Takes a plate's printer's filament slots from the project file being loaded.
    void        load_filaments(const PartPlate& plate, const std::string& serialized);
    // Whether an object reads the filament slots of another printer than the selected one: the plates use several
    // printers and none of the object's instances is on the current plate, or this class is selecting a plate's
    // printer. Changes to the selected printer's slots
    // (fewer slots, a deleted slot) leave such an object's filament numbers and paint alone.
    bool        keeps_filaments(const ModelObject& object) const;
    // Forgets the filament slots of the printers, when another project is opened or a new one is started.
    void        clear_filaments() { m_filaments.clear(); }

    // True while this class selects a plate's printer, so that the change is not taken as the person's.
    bool switching() const { return m_switching > 0; }

private:
    PlatePrinters() = default;

    struct Card;
    // The card of a plate on the bed, in world mm; empty when the plate is too small for one.
    static bool card_rect(const PartPlate& plate, double aspect, double& x0, double& y0, double& x1, double& y1);
    GLTexture*  card_texture(const PlatePrinter& printer);

    bool switch_to(const PlatePrinter& printer);
    // Gives each plate the bed size of its printer, as it looks with `sel` selected. Returns whether a size changed.
    bool size_plates(const PlatePrinter& sel);
    // Gives every plate that uses the sidebar's printer that printer explicitly, before one plate changes.
    void pin_all();
    void show_menu(int plate_index);

    // A printer's filament slots: the filament presets, and the project settings that hold one value per slot.
    struct Filaments
    {
        std::vector<std::string>           presets;
        std::map<std::string, std::string> options; // serialized, by option key
    };
    static std::string key_of(const PlatePrinter& printer) { return printer.preset + '\n' + printer.physical; }
    static Filaments   current_filaments();
    // Puts a printer's filament slots in the sidebar; the caller then applies the full config.
    static void        apply_filaments(const Filaments& filaments);
    void               remember_filaments() { m_filaments[key_of(selected())] = current_filaments(); }
    // Puts the slots remembered for the selected printer in the sidebar. Returns whether there were any.
    bool               restore_filaments();

    enum class Scope { CurrentPlate, AllPlates };
    int   m_switching        = 0;
    Scope m_scope            = Scope::CurrentPlate;
    int   m_known_plates     = -1;
    bool  m_refresh_pending  = false;
    // Card textures by printer and colour scheme, and card geometry by plate.
    std::map<std::string, std::unique_ptr<GLTexture>> m_card_textures;
    std::map<const PartPlate*, std::unique_ptr<Card>> m_cards;
    // Filament slots by printer (key_of), for the printers of the project that are not selected.
    std::map<std::string, Filaments> m_filaments;
};

inline PlatePrinters& plate_printers() { return PlatePrinters::get(); }

}}} // namespace Slic3r::GUI::Kermit
