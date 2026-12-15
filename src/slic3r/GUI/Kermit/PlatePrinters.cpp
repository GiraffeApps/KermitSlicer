#include "PlatePrinters.hpp"

#include "KermitSession.hpp"

#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Point.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"

#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/CameraUtils.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GLModel.hpp"
#include "slic3r/GUI/GLTexture.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/MsgDialog.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/PresetComboBoxes.hpp"
#include "slic3r/GUI/Tab.hpp"
#include "slic3r/GUI/Widgets/Label.hpp"
#include "libslic3r/Utils.hpp"

#include <glad/gl.h>
#include <imgui/imgui.h>

#include <boost/filesystem/operations.hpp>
#include <boost/filesystem/path.hpp>
#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstring>
#include <functional>
#include <vector>

#include <wx/bitmap.h>
#include <wx/graphics.h>
#include <wx/image.h>
#include <wx/menu.h>

namespace Slic3r { namespace GUI { namespace Kermit {

namespace {

Plater* plater() { return wxGetApp().plater(); }

// The size of a printer's bed, or an undefined box when the printer is not installed.
BoundingBoxf bed_of(const DynamicPrintConfig& config)
{
    const auto* area = config.option<ConfigOptionPoints>("printable_area");
    return area && !area->values.empty() ? BoundingBoxf(area->values) : BoundingBoxf();
}

BoundingBoxf bed_of(const std::string& preset_name)
{
    PresetCollection& printers = wxGetApp().preset_bundle->printers;
    if (preset_name == printers.get_edited_preset().name)
        return bed_of(printers.get_edited_preset().config);
    const Preset* preset = printers.find_preset(preset_name, false);
    return preset ? bed_of(preset->config) : BoundingBoxf();
}

// The photo of a printer preset's model, as the printer list of the setup wizard shows it; empty when there is none.
std::string cover_of(const std::string& preset_name)
{
    const PresetBundle& bundle = *wxGetApp().preset_bundle;
    const Preset*       preset = bundle.printers.find_preset(preset_name, false);
    if (preset == nullptr)
        return {};
    const std::string model = preset->config.opt_string("printer_model");
    if (model.empty())
        return {};
    for (const auto& [id, vendor] : bundle.vendors)
        for (const auto& vendor_model : vendor.models)
            if (vendor_model.name == model || vendor_model.id == model) {
                const boost::filesystem::path path = boost::filesystem::path(resources_dir()) / "profiles" / vendor.id / (model + "_cover.png");
                if (boost::filesystem::exists(path))
                    return path.string();
            }
    return {};
}

// The card colour of a printer: the same printer always gets the same one.
wxColour accent_of(const std::string& name)
{
    static const wxColour palette[] = {{0, 150, 136}, {33, 150, 243}, {156, 39, 176}, {255, 152, 0},
                                       {233, 30, 99}, {76, 175, 80},  {121, 85, 72},  {63, 81, 181}};
    return palette[std::hash<std::string>{}(name) % (sizeof(palette) / sizeof(palette[0]))];
}

// The project settings that hold one value per filament slot (or per pair of slots), which go with a printer's
// filament slots.
const char* const FILAMENT_SLOT_OPTIONS[] = {
    "filament_colour", "filament_colour_type", "filament_multi_colour", "filament_map", "filament_nozzle_map",
    "filament_volume_map", "flush_volumes_matrix", "flush_volumes_vector", "flush_multiplier",
    "filament_is_mixed", "filament_mixed_components", "filament_mixed_sublayer_ratios", "filament_mixed_gradient",
    "filament_mixed_gradient_range", "filament_mixed_gradient_curve", "filament_mixed_gradient_per_part"};

constexpr int    CARD_W      = 512;
constexpr int    CARD_H      = 144;
constexpr double CARD_MARGIN = 4.; // mm from the bed's edges

} // namespace

struct PlatePrinters::Card
{
    double                   x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    std::unique_ptr<GLModel> model;
};

std::string PlatePrinter::label() const
{
    return physical.empty() ? preset : PhysicalPrinter::get_short_name(physical);
}

PlatePrinters& PlatePrinters::get()
{
    // Never destroyed: it holds OpenGL textures, which can't be released once the canvas is gone.
    static PlatePrinters* instance = new PlatePrinters();
    return *instance;
}

PlatePrinter PlatePrinters::selected() const
{
    const PresetBundle& bundle = *wxGetApp().preset_bundle;
    PlatePrinter        printer;
    printer.preset = bundle.printers.get_selected_preset_name();
    if (bundle.physical_printers.has_selection())
        printer.physical = bundle.physical_printers.get_selected_full_printer_name();
    return printer;
}

PlatePrinter PlatePrinters::of(const PartPlate& plate) const
{
    if (plate.printer_preset().empty())
        return selected();
    return {plate.printer_preset(), plate.physical_printer()};
}

bool PlatePrinters::mixed() const
{
    PartPlateList& plates = plater()->get_partplate_list();
    for (int i = 0; i < plates.get_plate_count(); ++i)
        if (!plates.get_plate(i)->printer_preset().empty())
            return true;
    return false;
}

void PlatePrinters::pin_all()
{
    const PlatePrinter sel    = selected();
    PartPlateList&     plates = plater()->get_partplate_list();
    for (int i = 0; i < plates.get_plate_count(); ++i)
        if (PartPlate* plate = plates.get_plate(i); plate->printer_preset().empty())
            plate->set_printer(sel.preset, sel.physical);
}

bool PlatePrinters::switch_to(const PlatePrinter& printer)
{
    if (printer.empty())
        return false;
    PresetBundle& bundle = *wxGetApp().preset_bundle;
    if (bundle.printers.find_preset(printer.preset, false) == nullptr) {
        plater()->get_notification_manager()->push_notification(
            format(_u8L("The printer \"%1%\" this plate uses is not installed. Add it, or choose another printer for the plate."),
                   printer.label()));
        return false;
    }
    const PlatePrinter sel = selected();
    if (sel == printer)
        return true;

    // Looking at another plate is not an edit: a project without changes stays without them.
    const bool was_dirty = plater()->is_project_dirty();
    ++m_switching;
    remember_filaments();
    // Size the plates for the printer about to be selected, so that the plates are laid out once, around its bed.
    size_plates(printer);
    PhysicalPrinterCollection& physical = bundle.physical_printers;
    if (!printer.physical.empty() && physical.find_printer(PhysicalPrinter::get_short_name(printer.physical)) != nullptr)
        physical.select_printer(printer.physical);
    else
        physical.unselect_printer();
    Tab* tab = wxGetApp().get_tab(Preset::TYPE_PRINTER);
    if (sel.preset != printer.preset) {
        plater()->update_objects_position_when_select_preset([&] {
            tab->select_preset(printer.preset);
            restore_filaments();
            plater()->on_config_change(bundle.full_config());
        });
    } else {
        // The same preset on another physical printer: the print host and the loaded filaments change.
        tab->update_preset_choice();
        plater()->sidebar().update_presets(Preset::TYPE_PRINTER);
        if (restore_filaments())
            plater()->on_config_change(bundle.full_config());
    }
    --m_switching;
    if (!was_dirty) {
        plater()->reset_project_dirty_initial_presets();
        plater()->update_project_dirty_from_presets();
        plater()->set_plater_dirty(false);
    }

    // Selecting another printer is not an edit of the printer's settings, so it is not sent to others.
    session().rebase_presets();
    const bool done = selected().preset == printer.preset;
    if (!done)
        BOOST_LOG_TRIVIAL(warning) << "Kermit: could not select the plate's printer " << printer.preset;
    return done;
}

void PlatePrinters::assign(int plate_index, const PlatePrinter& printer)
{
    PartPlateList& plates = plater()->get_partplate_list();
    if (plate_index < 0 || plate_index >= plates.get_plate_count() || printer.empty())
        return;
    if (plates.get_plate_count() == 1) {
        assign_all(printer);
        return;
    }
    pin_all();
    plates.get_plate(plate_index)->set_printer(printer.preset, printer.physical);
    if (plate_index == plates.get_curr_plate_index())
        switch_to(printer);
    refresh();
}

void PlatePrinters::assign_all(const PlatePrinter& printer)
{
    if (!switch_to(printer))
        return;
    PartPlateList& plates = plater()->get_partplate_list();
    for (int i = 0; i < plates.get_plate_count(); ++i)
        plates.get_plate(i)->set_printer({}, {});
    refresh();
}

void PlatePrinters::activate_current_plate()
{
    Plater* p = plater();
    if (switching() || p == nullptr || p->is_loading_project() || !mixed())
        return;
    const PlatePrinter want = of(*p->get_partplate_list().get_curr_plate());
    if (want != selected()) {
        switch_to(want);
        refresh();
    }
}

bool PlatePrinters::confirm_sidebar_change(const std::string& new_printer_label)
{
    m_scope            = Scope::CurrentPlate;
    PartPlateList& plates = plater()->get_partplate_list();
    if (switching() || plates.get_plate_count() <= 1)
        return true;
    // The printer being left keeps its filament slots, whichever plates the new one goes to.
    remember_filaments();
    const int plate = plates.get_curr_plate_index() + 1;
    // TRN %1% is a printer name, %2% the number of the plate that is selected.
    MessageDialog dialog(wxGetApp().mainframe,
                         format_wxstr(_L("Use %1% for plate %2% only, or for every plate in the project?"), new_printer_label, plate),
                         _L("Change Printer"), wxYES_NO | wxCANCEL | wxICON_QUESTION);
    // TRN %1% is the number of a plate.
    dialog.SetButtonLabel(wxID_YES, format_wxstr(_L("Plate %1% only"), plate), true);
    dialog.SetButtonLabel(wxID_NO, _L("All plates"));
    const int answer = dialog.ShowModal();
    if (answer == wxID_YES) {
        pin_all();
        return true;
    }
    if (answer == wxID_NO) {
        m_scope = Scope::AllPlates;
        return true;
    }
    return false;
}

void PlatePrinters::on_printer_selected()
{
    Plater* p = plater();
    if (switching() || p == nullptr || p->is_loading_project())
        return;
    const Scope scope = m_scope;
    m_scope           = Scope::CurrentPlate;
    PartPlateList& plates = p->get_partplate_list();
    if (scope == Scope::AllPlates) {
        for (int i = 0; i < plates.get_plate_count(); ++i)
            plates.get_plate(i)->set_printer({}, {});
    } else if (mixed()) {
        const PlatePrinter sel = selected();
        plates.get_curr_plate()->set_printer(sel.preset, sel.physical);
        // A printer that another plate already uses brings its filament slots; applied once the selection
        // in progress has finished.
        if (m_filaments.count(key_of(sel)) != 0)
            wxGetApp().CallAfter([this] {
                if (mixed() && restore_filaments())
                    plater()->on_config_change(wxGetApp().preset_bundle->full_config());
            });
    }
    refresh();
}

PlatePrinters::Filaments PlatePrinters::current_filaments()
{
    const PresetBundle& bundle = *wxGetApp().preset_bundle;
    Filaments           filaments;
    filaments.presets = bundle.filament_presets;
    for (const char* key : FILAMENT_SLOT_OPTIONS)
        if (bundle.project_config.has(key))
            filaments.options[key] = bundle.project_config.opt_serialize(key);
    return filaments;
}

void PlatePrinters::apply_filaments(const Filaments& filaments)
{
    PresetBundle& bundle = *wxGetApp().preset_bundle;
    if (filaments.presets.empty())
        return;
    // A filament preset removed since keeps its slot with the filament selected now.
    std::vector<std::string> presets;
    for (const std::string& name : filaments.presets)
        presets.push_back(bundle.filaments.find_preset(name, false) != nullptr ? name : bundle.filaments.get_selected_preset_name());
    const size_t count = presets.size();
    bundle.filament_presets = std::move(presets);
    ConfigSubstitutionContext substitutions{ForwardCompatibilitySubstitutionRule::Enable};
    for (const auto& [key, value] : filaments.options)
        if (bundle.project_config.has(key)) {
            try {
                bundle.project_config.set_deserialize(key, value, substitutions);
            } catch (const std::exception& e) {
                BOOST_LOG_TRIVIAL(warning) << "Kermit: could not restore " << key << " of a printer's filaments: " << e.what();
            }
        }
    bundle.ams_multi_color_filment.resize(count);
    // Reconciles the purge volumes with the slot count and the printer's nozzles.
    bundle.update_multi_material_filament_presets();
    bundle.filaments.select_preset_by_name(bundle.filament_presets.front(), false);

    // The same steps as a printer switch that changes the slot count (Tab::select_preset): objects keep their
    // filament numbers and paint, so the slots of another printer don't overwrite them.
    Plater* p = plater();
    p->sidebar().on_filament_count_change(count);
    PartPlateList& plates = p->get_partplate_list();
    plates.set_filament_count(count);
    for (int i = 0; i < plates.get_plate_count(); ++i)
        plates.get_plate(i)->update_first_layer_print_sequence(count);
    p->update_filament_colors_in_full_config();
    for (PlaterPresetComboBox* combo : p->sidebar().combos_filament())
        combo->update();
    p->sidebar().obj_list()->update_filament_colors();
    p->sidebar().update_dynamic_filament_list();
    wxGetApp().get_tab(Preset::TYPE_FILAMENT)->select_preset(bundle.filament_presets.front());
}

bool PlatePrinters::restore_filaments()
{
    const auto it = m_filaments.find(key_of(selected()));
    if (it == m_filaments.end())
        return false;
    apply_filaments(it->second);
    return true;
}

bool PlatePrinters::keeps_filaments(const ModelObject& object) const
{
    Plater* p = plater();
    if (p == nullptr || !mixed())
        return false;
    // While a plate's printer is selected, the slots in the sidebar pass through the new printer's defaults before
    // its own are put back, so no object's filament numbers follow them.
    if (switching())
        return true;
    const ModelObjectPtrs& objects = p->model().objects;
    const auto             it      = std::find(objects.begin(), objects.end(), &object);
    if (it == objects.end() || object.instances.empty())
        return false;
    PartPlateList& plates  = p->get_partplate_list();
    const int      current = plates.get_curr_plate_index();
    const int      index   = int(it - objects.begin());
    for (int i = 0; i < int(object.instances.size()); ++i) {
        const int plate = plates.find_instance_belongs(index, i);
        if (plate < 0 || plate == current)
            return false;
    }
    return true;
}

std::string PlatePrinters::filaments_of(const PartPlate& plate) const
{
    if (!mixed())
        return {};
    const PlatePrinter printer = of(plate);
    Filaments          filaments;
    if (printer == selected())
        filaments = current_filaments();
    else if (const auto it = m_filaments.find(key_of(printer)); it != m_filaments.end())
        filaments = it->second;
    else
        return {};
    nlohmann::json json;
    json["filaments"] = filaments.presets;
    json["options"]   = filaments.options;
    return json.dump();
}

void PlatePrinters::load_filaments(const PartPlate& plate, const std::string& serialized)
{
    if (serialized.empty() || plate.printer_preset().empty())
        return;
    try {
        const nlohmann::json json = nlohmann::json::parse(serialized);
        Filaments            filaments;
        filaments.presets = json.at("filaments").get<std::vector<std::string>>();
        filaments.options = json.value("options", std::map<std::string, std::string>{});
        if (!filaments.presets.empty())
            m_filaments.emplace(key_of(of(plate)), std::move(filaments));
    } catch (const std::exception& e) {
        BOOST_LOG_TRIVIAL(warning) << "Kermit: ignoring the unreadable filaments of a plate's printer: " << e.what();
    }
}

void PlatePrinters::refresh()
{
    Plater* p = plater();
    if (p == nullptr)
        return;
    m_refresh_pending     = false;
    PartPlateList& plates = p->get_partplate_list();
    m_known_plates        = plates.get_plate_count();
    const PlatePrinter sel = selected();

    if (mixed()) {
        // New plates take the printer selected when they were added.
        pin_all();
        // Plates that all went back to one printer are stored as before.
        bool same = true;
        for (int i = 0; i < plates.get_plate_count() && same; ++i)
            same = of(*plates.get_plate(i)) == sel;
        if (same)
            for (int i = 0; i < plates.get_plate_count(); ++i)
                plates.get_plate(i)->set_printer({}, {});
    }

    if (size_plates(sel)) {
        plates.apply_plate_size_overrides();
        // The bed graphic goes to the current plate, which may have moved.
        p->set_bed_shape();
    }
    if (GLCanvas3D* canvas = p->get_view3D_canvas3D())
        canvas->set_as_dirty();
}

bool PlatePrinters::size_plates(const PlatePrinter& sel)
{
    // A plate for a printer with another bed takes that bed's size; the others take the selected printer's bed.
    PartPlateList&     plates  = plater()->get_partplate_list();
    const BoundingBoxf sel_bed = bed_of(sel.preset);
    bool               changed = false;
    for (int i = 0; i < plates.get_plate_count(); ++i) {
        const PartPlate* plate = plates.get_plate(i);
        Vec2d            size  = Vec2d::Zero();
        if (!plate->printer_preset().empty() && plate->printer_preset() != sel.preset) {
            const BoundingBoxf bed = bed_of(plate->printer_preset());
            if (bed.defined && (!sel_bed.defined || !bed.size().isApprox(sel_bed.size())))
                size = bed.size();
        }
        changed |= plates.set_plate_size_override(i, size.x(), size.y());
    }
    return changed;
}

void PlatePrinters::show_menu(int plate_index)
{
    Plater*        p      = plater();
    PartPlateList& plates = p->get_partplate_list();
    if (plate_index < 0 || plate_index >= plates.get_plate_count())
        return;
    const PlatePrinter  current = of(*plates.get_plate(plate_index));
    const PresetBundle& bundle  = *wxGetApp().preset_bundle;

    std::vector<PlatePrinter> choices;
    for (const PhysicalPrinter& printer : bundle.physical_printers)
        for (const std::string& preset : printer.get_preset_names())
            choices.push_back({preset, printer.get_full_name(preset)});
    const size_t physical_count = choices.size();
    for (const Preset& preset : bundle.printers)
        if (preset.is_visible && !preset.is_default && preset.printer_technology() == ptFFF)
            choices.push_back({preset.name, {}});

    wxMenu menu;
    // TRN %1% is the number of a plate.
    menu.Append(wxID_ANY, format_wxstr(_L("Printer for plate %1%"), plate_index + 1))->Enable(false);
    menu.AppendSeparator();
    const int first_id = wxID_HIGHEST + 4000;
    for (size_t i = 0; i < choices.size(); ++i) {
        if (i == physical_count && physical_count > 0)
            menu.AppendSeparator();
        wxMenuItem* item = menu.AppendCheckItem(first_id + int(i), from_u8(choices[i].physical.empty() ? choices[i].preset : choices[i].physical));
        item->Check(choices[i] == current);
    }
    const int all_id = first_id + int(choices.size());
    if (plates.get_plate_count() > 1) {
        menu.AppendSeparator();
        // TRN %1% is a printer name.
        menu.Append(all_id, format_wxstr(_L("Use %1% for every plate"), current.label()))->Enable(mixed());
    }
    menu.Bind(wxEVT_MENU, [this, choices, current, plate_index, first_id, all_id](wxCommandEvent& e) {
        if (e.GetId() == all_id)
            assign_all(current);
        else if (const int i = e.GetId() - first_id; i >= 0 && i < int(choices.size()) && choices[i] != current)
            assign(plate_index, choices[i]);
    });
    p->PopupMenu(&menu);
}

bool PlatePrinters::card_rect(const PartPlate& plate, double aspect, double& x0, double& y0, double& x1, double& y1)
{
    // The card sits off the bed, behind its back-left corner and above the plate name, so it
    // never covers the bed's own markings (a textured plate's name runs along its back-left
    // edge). It fits in the gap behind the plate, after the plate name (about ten icon units)
    // and the bed borders that reach into the gap.
    // get_bounding_box() isn't const, though it only reads.
    const BoundingBoxf3& bb     = const_cast<PartPlate&>(plate).get_bounding_box();
    const double         name   = 10. * plate.icon_scale_factor() + plate.bed_model_margin_back();
    const double         room   = plate.room_behind() - name - 2 * CARD_MARGIN;
    const double         height = std::min(room, bb.size().x() * 0.15);
    const double         width  = std::min(height * aspect, bb.size().x());
    if (height < 8.)
        return false;
    x0 = bb.min.x();
    x1 = x0 + width;
    y0 = bb.max.y() + name + CARD_MARGIN;
    y1 = y0 + width / aspect;
    return true;
}

GLTexture* PlatePrinters::card_texture(const PlatePrinter& printer)
{
    const bool        dark = wxGetApp().dark_mode();
    const std::string key  = printer.preset + "|" + printer.physical + (dark ? "|dark" : "|light");
    if (auto it = m_card_textures.find(key); it != m_card_textures.end())
        return it->second.get();

    wxImage image(CARD_W, CARD_H);
    image.InitAlpha();
    std::memset(image.GetAlpha(), 0, size_t(CARD_W) * CARD_H);
    std::memset(image.GetData(), 0, size_t(CARD_W) * CARD_H * 3);
    if (std::unique_ptr<wxGraphicsContext> gc{wxGraphicsContext::Create(image)}) {
        gc->SetAntialiasMode(wxANTIALIAS_DEFAULT);
        const wxColour accent = accent_of(printer.label());
        gc->SetPen(*wxTRANSPARENT_PEN);
        gc->SetBrush(wxBrush(dark ? wxColour(54, 54, 60, 235) : wxColour(255, 255, 255, 235)));
        gc->DrawRoundedRectangle(0, 0, CARD_W, CARD_H, 22);
        gc->SetBrush(wxBrush(accent));
        gc->DrawRoundedRectangle(0, 0, 18, CARD_H, 9);
        gc->DrawRectangle(9, 0, 9, CARD_H);

        // The printer's photo, or a dot in its colour when its model has none.
        const int   photo = CARD_H - 24;
        const int   left  = 34;
        wxImage     cover;
        const auto  path  = cover_of(printer.preset);
        if (!path.empty() && cover.LoadFile(from_u8(path), wxBITMAP_TYPE_PNG)) {
            const double k = std::min(double(photo) / cover.GetWidth(), double(photo) / cover.GetHeight());
            cover.Rescale(std::max(1, int(cover.GetWidth() * k)), std::max(1, int(cover.GetHeight() * k)), wxIMAGE_QUALITY_HIGH);
            gc->DrawBitmap(wxBitmap(cover), left + (photo - cover.GetWidth()) / 2, 12 + (photo - cover.GetHeight()) / 2, cover.GetWidth(),
                           cover.GetHeight());
        } else {
            gc->SetBrush(wxBrush(accent));
            gc->DrawEllipse(left + photo / 4, 12 + photo / 4, photo / 2, photo / 2);
        }

        // The name, on up to two lines, then what it is when the name is a physical printer's.
        const wxColour text = dark ? wxColour(240, 240, 240) : wxColour(40, 40, 40);
        const double   tx   = left + photo + 18, tw = CARD_W - tx - 16;
        wxFont         bold = Label::sysFont(34, true);
        gc->SetFont(bold, text);
        std::vector<wxString> lines;
        wxString              line;
        for (const wxString& word : wxSplit(from_u8(printer.label()), ' ')) {
            const wxString next = line.empty() ? word : line + " " + word;
            double         w = 0, h = 0;
            gc->GetTextExtent(next, &w, &h);
            if (w > tw && !line.empty()) {
                lines.push_back(line);
                line = word;
            } else
                line = next;
        }
        lines.push_back(line);
        if (lines.size() > 2) {
            lines.resize(2);
            lines.back() += wxString::FromUTF8("\xE2\x80\xA6");
        }
        double y = lines.size() == 1 ? (printer.physical.empty() ? 46 : 30) : 16;
        for (const wxString& l : lines) {
            gc->DrawText(l, tx, y);
            y += 46;
        }
        if (!printer.physical.empty()) {
            wxFont small_font = Label::sysFont(22, false);
            gc->SetFont(small_font, dark ? wxColour(180, 180, 180) : wxColour(110, 110, 110));
            gc->DrawText(from_u8(printer.preset), tx, std::min(y + 2, double(CARD_H - 36)));
        }
    }

    std::vector<unsigned char> rgba(size_t(CARD_W) * CARD_H * 4);
    const unsigned char*       rgb   = image.GetData();
    const unsigned char*       alpha = image.GetAlpha();
    for (size_t i = 0; i < size_t(CARD_W) * CARD_H; ++i) {
        rgba[i * 4 + 0] = rgb[i * 3 + 0];
        rgba[i * 4 + 1] = rgb[i * 3 + 1];
        rgba[i * 4 + 2] = rgb[i * 3 + 2];
        rgba[i * 4 + 3] = alpha[i];
    }
    auto texture = std::make_unique<GLTexture>();
    if (!texture->load_from_raw_data(std::move(rgba), CARD_W, CARD_H, true, true))
        return nullptr;
    return (m_card_textures[key] = std::move(texture)).get();
}

void PlatePrinters::render_card(const PartPlate& plate, bool bottom)
{
    Plater* p = plater();
    if (bottom || p == nullptr || p->is_loading_project())
        return;
    GLTexture* texture = card_texture(of(plate));
    double     x0, y0, x1, y1;
    if (texture == nullptr || !card_rect(plate, double(CARD_W) / CARD_H, x0, y0, x1, y1))
        return;
    std::unique_ptr<Card>& card = m_cards[&plate];
    if (!card)
        card = std::make_unique<Card>();
    if (!card->model || card->x0 != x0 || card->y0 != y0 || card->x1 != x1 || card->y1 != y1) {
        GLModel::Geometry geometry;
        geometry.format = {GLModel::Geometry::EPrimitiveType::Triangles, GLModel::Geometry::EVertexLayout::P3T2};
        geometry.reserve_vertices(4);
        geometry.reserve_indices(6);
        const float z = 0.02f; // just above the bed, like the plate's other markings
        geometry.add_vertex(Vec3f(float(x0), float(y0), z), Vec2f(0.f, 1.f));
        geometry.add_vertex(Vec3f(float(x1), float(y0), z), Vec2f(1.f, 1.f));
        geometry.add_vertex(Vec3f(float(x1), float(y1), z), Vec2f(1.f, 0.f));
        geometry.add_vertex(Vec3f(float(x0), float(y1), z), Vec2f(0.f, 0.f));
        geometry.add_triangle(0, 1, 2);
        geometry.add_triangle(0, 2, 3);
        card->model = std::make_unique<GLModel>();
        card->model->init_from(std::move(geometry));
        card->x0 = x0, card->y0 = y0, card->x1 = x1, card->y1 = y1;
    }
    glsafe(::glBindTexture(GL_TEXTURE_2D, GLuint(texture->get_id())));
    card->model->render();
    glsafe(::glBindTexture(GL_TEXTURE_2D, 0));
}

void PlatePrinters::render(GLCanvas3D& canvas)
{
    Plater* p = plater();
    if (p == nullptr || &canvas != p->get_view3D_canvas3D() || p->is_loading_project())
        return;
    PartPlateList& plates = p->get_partplate_list();
    if (plates.get_plate_count() != m_known_plates && !m_refresh_pending) {
        // Plates were added or removed: give the new ones a printer once this frame is drawn.
        m_refresh_pending = true;
        wxGetApp().CallAfter([this] { refresh(); });
    }

    // An invisible button over each card makes it clickable.
    const Camera& camera = p->get_camera();
    const Size    size   = canvas.get_canvas_size();
    ImGuiWrapper& imgui  = *wxGetApp().imgui();
    for (int i = 0; i < plates.get_plate_count(); ++i) {
        double x0, y0, x1, y1;
        if (!card_rect(*plates.get_plate(i), double(CARD_W) / CARD_H, x0, y0, x1, y1))
            continue;
        float min_x = 1e9f, min_y = 1e9f, max_x = -1e9f, max_y = -1e9f;
        for (const Vec3d& corner : {Vec3d(x0, y0, 0.), Vec3d(x1, y0, 0.), Vec3d(x1, y1, 0.), Vec3d(x0, y1, 0.)}) {
            const Point s = CameraUtils::project(camera, corner);
            min_x = std::min(min_x, float(s.x())), max_x = std::max(max_x, float(s.x()));
            min_y = std::min(min_y, float(s.y())), max_y = std::max(max_y, float(s.y()));
        }
        if (max_x < 0 || max_y < 0 || min_x > size.get_width() || min_y > size.get_height() || max_x - min_x < 4 || max_y - min_y < 4)
            continue;
        imgui.set_next_window_pos(min_x, min_y, ImGuiCond_Always, 0.f, 0.f);
        ImGui::SetNextWindowSize(ImVec2(max_x - min_x, max_y - min_y), ImGuiCond_Always);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowMinSize, ImVec2(1, 1));
        imgui.begin("##kermit_plate_printer_" + std::to_string(i),
                    ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
                        ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground |
                        ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav | ImGuiWindowFlags_NoBringToFrontOnFocus);
        if (ImGui::InvisibleButton("##card", ImVec2(max_x - min_x, max_y - min_y)))
            wxGetApp().CallAfter([this, i] { show_menu(i); });
        if (ImGui::IsItemHovered()) {
            ImGui::SetMouseCursor(ImGuiMouseCursor_Hand);
            // TRN Tooltip of the printer card drawn on each plate. %1% is a printer name.
            ImGui::SetTooltip("%s", format(_u8L("Printer: %1%. Click to choose another printer for this plate."),
                                           of(*plates.get_plate(i)).label()).c_str());
        }
        imgui.end();
        ImGui::PopStyleVar(3);
    }
}

}}} // namespace Slic3r::GUI::Kermit
