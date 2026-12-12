#include "PresetLibraryDialog.hpp"

#include "ConfigWizardTypes.hpp"
#include "GUI.hpp"
#include "GUI_App.hpp"
#include "I18N.hpp"
#include "MainFrame.hpp"
#include "MsgDialog.hpp"
#include "Plater.hpp"
#include "Tab.hpp"
#include "format.hpp"
#include "Operations/Outcome.hpp"
#include "Operations/PresetOps.hpp"
#include "Widgets/Button.hpp"
#include "Widgets/ComboBox.hpp"
#include "Widgets/DialogButtons.hpp"
#include "Widgets/Label.hpp"
#include "Widgets/StateColor.hpp"
#include "Widgets/TabCtrl.hpp"
#include "Widgets/TextInput.hpp"
#include "slic3r/Utils/NetworkAgent.hpp"

#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/ProjectPresets.hpp"

#include <boost/algorithm/string/predicate.hpp>
#include <boost/log/trivial.hpp>

#include <algorithm>
#include <set>
#include <thread>
#include <utility>

#include <wx/dataview.h>
#include <wx/simplebook.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include <wx/textctrl.h>
#include <wx/variant.h>

namespace Slic3r { namespace GUI {

namespace {

// The rows of the source filter, in its order.
enum class SourceFilter { All, System, Mine, Project, Bundle };

// The source a preset is listed under.
SourceFilter source_of(const Preset& preset)
{
    if (preset.is_project_embedded)
        return SourceFilter::Project;
    if (preset.is_system)
        return SourceFilter::System;
    if (preset.is_from_bundle())
        return SourceFilter::Bundle;
    return SourceFilter::Mine;
}

wxString source_label(const Preset& preset)
{
    switch (source_of(preset)) {
    case SourceFilter::Project: return _L("Project");
    // TRN Preset Library: the source of a preset that ships with a printer vendor's profiles.
    case SourceFilter::System: return preset.vendor != nullptr ? from_u8(preset.vendor->name) : _L("System");
    case SourceFilter::Bundle: return _L("Preset bundle");
    // TRN Preset Library: the source of a preset the user made.
    default: return _L("My presets");
    }
}

// Whether `haystack` holds every word of `query`, in any case.
bool matches(const std::string& haystack, const std::string& query)
{
    std::string lower = haystack;
    std::transform(lower.begin(), lower.end(), lower.begin(), ::tolower);
    size_t start = 0;
    while (start < query.size()) {
        size_t end = query.find(' ', start);
        if (end == std::string::npos)
            end = query.size();
        std::string word = query.substr(start, end - start);
        std::transform(word.begin(), word.end(), word.begin(), ::tolower);
        if (!word.empty() && lower.find(word) == std::string::npos)
            return false;
        start = end + 1;
    }
    return true;
}

void append_text_column(wxDataViewListCtrl* list, const wxString& label, int width)
{
    list->AppendTextColumn(label, wxDATAVIEW_CELL_INERT, width, wxALIGN_LEFT, wxDATAVIEW_COL_RESIZABLE | wxDATAVIEW_COL_SORTABLE);
}

Button* make_button(wxWindow* parent, const wxString& label, const wxString& tooltip)
{
    auto* button = new Button(parent, label);
    button->SetStyle(ButtonStyle::Regular, ButtonType::Window);
    button->SetToolTip(tooltip);
    return button;
}

wxString join(const std::vector<std::string>& items)
{
    wxString out;
    for (const std::string& item : items) {
        if (!out.empty())
            out += ", ";
        out += from_u8(item);
    }
    return out;
}

void show_refusal(wxWindow* parent, const Ops::Refusal& refusal)
{
    MessageDialog(parent, refusal.translated(), _L("Preset Library"), wxOK | wxICON_WARNING).ShowModal();
}

void show_error_text(wxWindow* parent, const std::string& error)
{
    MessageDialog(parent, from_u8(error), _L("Preset Library"), wxOK | wxICON_WARNING).ShowModal();
}

} // namespace

PresetLibraryDialog::PresetLibraryDialog(wxWindow* parent, Page page)
    : DPIDialog(parent ? parent : static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY, _L("Preset Library"), wxDefaultPosition,
                wxDefaultSize, wxCAPTION | wxCLOSE_BOX | wxRESIZE_BORDER)
{
    SetBackgroundColour(*wxWHITE);
    SetFont(Label::Body_14);

    auto* sizer = new wxBoxSizer(wxVERTICAL);

    m_tabs = new TabCtrl(this, wxID_ANY);
    m_tabs->AppendItem(_L("Presets"));
    // TRN Preset Library: the tab that lists the printer models a person can add, with their presets.
    m_tabs->AppendItem(_L("Printer catalog"));
    sizer->Add(m_tabs, 0, wxEXPAND | wxLEFT | wxRIGHT | wxTOP, FromDIP(10));

    m_book = new wxSimplebook(this, wxID_ANY);
    m_book->SetBackgroundColour(*wxWHITE);
    m_book->AddPage(create_presets_page(m_book), wxEmptyString);
    m_book->AddPage(create_printers_page(m_book), wxEmptyString);
    sizer->Add(m_book, 1, wxEXPAND | wxALL, FromDIP(10));

    m_tabs->Bind(wxEVT_TAB_SEL_CHANGED, [this](wxCommandEvent& event) {
        select_page(m_tabs->GetSelection() == 1 ? Page::Printers : Page::Presets);
        event.Skip();
    });

    auto* buttons = new DialogButtons(this, {"OK"});
    buttons->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_OK); });
    sizer->Add(buttons, 0, wxEXPAND);

    SetSizerAndFit(sizer);
    SetMinSize(wxSize(FromDIP(760), FromDIP(560)));
    SetSize(wxSize(FromDIP(860), FromDIP(640)));
    CenterOnParent();

    pull_project_presets();
    rebuild_preset_list();
    select_page(page);
    wxGetApp().UpdateDlgDarkUI(this);
}

PresetLibraryDialog::~PresetLibraryDialog()
{
    m_alive->store(false);
    m_cancel->store(true);
}

void PresetLibraryDialog::on_dpi_changed(const wxRect&)
{
    for (Button* button : {m_btn_use, m_btn_to_project, m_btn_to_user, m_btn_remove, m_btn_import, m_btn_export, m_btn_add_printer,
                           m_btn_remove_printer, m_btn_wizard})
        if (button != nullptr)
            button->Rescale();
    m_tabs->Rescale();
    SetMinSize(wxSize(FromDIP(760), FromDIP(560)));
    GetSizer()->SetSizeHints(this);
    Refresh();
}

void PresetLibraryDialog::select_page(Page page)
{
    const int index = page == Page::Printers ? 1 : 0;
    if (m_tabs->GetSelection() != index)
        m_tabs->SelectItem(index);
    m_book->ChangeSelection(index);
    if (page == Page::Printers && m_models.empty() && !m_models_loading)
        load_printer_models();
}

// ---- Presets page ----

wxWindow* PresetLibraryDialog::create_presets_page(wxWindow* parent)
{
    auto* page = new wxPanel(parent);
    page->SetBackgroundColour(*wxWHITE);
    auto* sizer = new wxBoxSizer(wxVERTICAL);

    auto* filters = new wxBoxSizer(wxHORIZONTAL);
    m_type_choice = new ::ComboBox(page, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(140), -1), 0, nullptr, wxCB_READONLY);
    m_type_choice->Append(_L("Printers"));
    m_type_choice->Append(_L("Filaments"));
    // TRN Preset Library: the presets of print settings, which the app calls processes.
    m_type_choice->Append(_L("Processes"));
    m_type_choice->SetSelection(1);
    filters->Add(m_type_choice, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));

    m_source_choice = new ::ComboBox(page, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(160), -1), 0, nullptr, wxCB_READONLY);
    // TRN Preset Library: a filter that lists presets from every source.
    m_source_choice->Append(_L("All sources"));
    m_source_choice->Append(_L("System"));
    m_source_choice->Append(_L("My presets"));
    m_source_choice->Append(_L("Project"));
    m_source_choice->Append(_L("Preset bundles"));
    m_source_choice->SetSelection(0);
    filters->Add(m_source_choice, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));

    m_preset_search = new TextInput(page, wxEmptyString, wxEmptyString, "search", wxDefaultPosition, wxSize(FromDIP(220), -1));
    m_preset_search->GetTextCtrl()->SetHint(_L("Search"));
    filters->Add(m_preset_search, 1, wxALIGN_CENTER_VERTICAL);
    sizer->Add(filters, 0, wxEXPAND | wxBOTTOM, FromDIP(8));

    m_preset_list = new wxDataViewListCtrl(page, wxID_ANY, wxDefaultPosition, wxSize(-1, FromDIP(320)), wxDV_SINGLE | wxDV_ROW_LINES);
    append_text_column(m_preset_list, _L("Name"), FromDIP(360));
    // TRN Preset Library: the column naming where a preset comes from (a vendor, the user, the project).
    append_text_column(m_preset_list, _L("Source"), FromDIP(160));
    // TRN Preset Library: the column saying whether a preset fits the selected printer.
    append_text_column(m_preset_list, _L("Fits printer"), FromDIP(100));
    sizer->Add(m_preset_list, 1, wxEXPAND | wxBOTTOM, FromDIP(8));

    auto* actions = new wxBoxSizer(wxHORIZONTAL);
    m_btn_use        = make_button(page, _L("Use"), _L("Select this preset. A filament goes to the first filament slot."));
    m_btn_to_project = make_button(page, _L("Save to project"), _L("Keep a copy of this preset in the project, so it travels with it."));
    m_btn_to_user    = make_button(page, _L("Copy to my presets"), _L("Add a copy of this project preset to your own presets."));
    m_btn_remove     = make_button(page, _L("Remove from project"), _L("Remove this preset from the project."));
    m_btn_import     = make_button(page, _L("Import") + dots, _L("Import preset files: .json, .zip, .orca_printer, .orca_filament or .orca_bundle."));
    m_btn_export     = make_button(page, _L("Export") + dots, _L("Export presets as a preset bundle."));
    for (Button* button : {m_btn_use, m_btn_to_project, m_btn_to_user, m_btn_remove})
        actions->Add(button, 0, wxRIGHT, FromDIP(6));
    actions->AddStretchSpacer();
    actions->Add(m_btn_import, 0, wxRIGHT, FromDIP(6));
    actions->Add(m_btn_export, 0);
    sizer->Add(actions, 0, wxEXPAND | wxBOTTOM, FromDIP(8));

    m_project_status = new wxStaticText(page, wxID_ANY, wxEmptyString);
    m_project_status->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#6B6B6B")));
    sizer->Add(m_project_status, 0, wxEXPAND);

    page->SetSizer(sizer);

    m_type_choice->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { rebuild_preset_list(); });
    m_source_choice->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { rebuild_preset_list(); });
    m_preset_search->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent& event) {
        rebuild_preset_list();
        event.Skip();
    });
    m_preset_list->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, [this](wxDataViewEvent&) { update_preset_buttons(); });
    m_preset_list->Bind(wxEVT_DATAVIEW_ITEM_ACTIVATED, [this](wxDataViewEvent&) { CallAfter([this] { on_use(); }); });
    m_btn_use->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_use(); });
    m_btn_to_project->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_save_to_project(); });
    m_btn_to_user->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_copy_to_user(); });
    m_btn_remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_remove_from_project(); });
    m_btn_import->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_import(); });
    m_btn_export->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_export(); });
    return page;
}

Preset::Type PresetLibraryDialog::selected_type() const
{
    switch (m_type_choice->GetSelection()) {
    case 0: return Preset::TYPE_PRINTER;
    case 2: return Preset::TYPE_PRINT;
    default: return Preset::TYPE_FILAMENT;
    }
}

PresetCollection& PresetLibraryDialog::collection() const
{
    PresetBundle& bundle = *wxGetApp().preset_bundle;
    switch (selected_type()) {
    case Preset::TYPE_PRINTER: return bundle.printers;
    case Preset::TYPE_PRINT: return bundle.prints;
    default: return bundle.filaments;
    }
}

const Preset* PresetLibraryDialog::selected_preset() const
{
    const int row = m_preset_list->GetSelectedRow();
    if (row == wxNOT_FOUND || size_t(row) >= m_row_presets.size())
        return nullptr;
    return collection().find_preset(m_row_presets[row], false, true);
}

void PresetLibraryDialog::rebuild_preset_list()
{
    const Preset*     selected      = selected_preset();
    const std::string selected_name = selected != nullptr ? selected->name : std::string();
    const auto        filter        = SourceFilter(std::max(0, m_source_choice->GetSelection()));
    const std::string query         = into_u8(m_preset_search->GetTextCtrl()->GetValue());

    m_preset_list->DeleteAllItems();
    m_row_presets.clear();
    int reselect = wxNOT_FOUND;
    for (const Preset& preset : collection()) {
        if (preset.is_default)
            continue;
        // A system preset of a printer that is not installed is reached through the printer catalog.
        if (preset.is_system && !preset.is_visible)
            continue;
        if (filter != SourceFilter::All && source_of(preset) != filter)
            continue;
        const std::string& shown = preset.alias.empty() ? preset.name : preset.alias;
        if (!query.empty() && !matches(preset.name + " " + shown, query))
            continue;
        wxVector<wxVariant> row;
        row.push_back(wxVariant(from_u8(preset.name)));
        row.push_back(wxVariant(source_label(preset)));
        row.push_back(wxVariant(preset.is_compatible ? _L("Yes") : _L("No")));
        m_preset_list->AppendItem(row);
        if (preset.name == selected_name)
            reselect = int(m_row_presets.size());
        m_row_presets.push_back(preset.name);
    }
    if (reselect != wxNOT_FOUND)
        m_preset_list->SelectRow(reselect);
    update_preset_buttons();
    update_project_status();
}

void PresetLibraryDialog::update_preset_buttons()
{
    const Preset* preset     = selected_preset();
    const bool    in_project = preset != nullptr && preset->is_project_embedded;
    m_btn_use->Enable(preset != nullptr && preset->is_compatible);
    m_btn_to_project->Enable(preset != nullptr && !in_project);
    m_btn_to_user->Enable(in_project);
    m_btn_remove->Enable(in_project);
}

void PresetLibraryDialog::refresh_presets(Preset::Type type)
{
    wxGetApp().preset_bundle->update_compatible(PresetSelectCompatibleType::Never);
    if (Tab* tab = wxGetApp().get_tab(type))
        tab->update_tab_ui(true);
    if (Plater* plater = wxGetApp().plater())
        plater->sidebar().update_presets(type);
    rebuild_preset_list();
}

void PresetLibraryDialog::update_project_status(const wxString& extra)
{
    wxString text;
    if (auto store = project_preset_store())
        text = format_wxstr(_L("Project presets are shared with everyone on the project \"%1%\"."), from_u8(store->project_name()));
    else
        text = _L("Project presets are saved in the project file (.3mf) the next time you save the project.");
    // The outcome of the last action stays shown until the next one.
    if (!extra.empty())
        m_status_extra = extra;
    if (!m_status_extra.empty())
        text += "\n" + m_status_extra;
    m_project_status->SetLabelText(text);
    m_project_status->GetParent()->Layout();
}

void PresetLibraryDialog::pull_project_presets()
{
    auto store = project_preset_store();
    if (!store)
        return;
    std::string                           error;
    const std::vector<ProjectPresetEntry> entries = store->list(error);
    if (!error.empty()) {
        update_project_status(format_wxstr(_L("The project's presets could not be loaded: %1%"), from_u8(error)));
        return;
    }
    PresetBundle&        bundle = *wxGetApp().preset_bundle;
    std::set<Preset::Type> changed;
    for (const ProjectPresetEntry& entry : entries) {
        PresetCollection* presets = entry.type == Preset::TYPE_PRINTER  ? static_cast<PresetCollection*>(&bundle.printers) :
                                    entry.type == Preset::TYPE_FILAMENT ? &bundle.filaments :
                                    entry.type == Preset::TYPE_PRINT    ? &bundle.prints :
                                                                          nullptr;
        if (presets == nullptr)
            continue;
        std::string entry_error;
        if (add_project_preset_entry(*presets, entry, entry_error).empty())
            BOOST_LOG_TRIVIAL(warning) << "Preset Library: project preset " << entry.name << " not added: " << entry_error;
        else
            changed.insert(entry.type);
    }
    for (Preset::Type type : changed)
        refresh_presets(type);
}

void PresetLibraryDialog::on_use()
{
    const Preset* preset = selected_preset();
    if (preset == nullptr || !preset->is_compatible)
        return;
    const std::string name = preset->name;
    const Preset::Type type = selected_type();
    if (type == Preset::TYPE_FILAMENT) {
        Ops::AssignFilamentArgs args;
        args.filament_slot                = 1;
        args.preset                       = name;
        const Ops::Outcome<std::string> done = Ops::assign_filament_preset(args);
        if (!done)
            show_refusal(this, done.refusal());
    } else {
        Ops::SelectPresetArgs args;
        args.kind                  = type == Preset::TYPE_PRINTER ? Ops::PresetKind::Printer : Ops::PresetKind::Process;
        args.preset                = name;
        const Ops::Outcome<Ops::Done> done = Ops::select_preset(args);
        if (!done)
            show_refusal(this, done.refusal());
    }
    rebuild_preset_list();
}

void PresetLibraryDialog::on_save_to_project()
{
    const Preset* preset = selected_preset();
    if (preset == nullptr)
        return;
    const Preset::Type type = selected_type();
    PresetCollection&  presets = collection();
    std::string        error;
    const std::string  name = copy_preset_to_project(presets, preset->name, error);
    if (name.empty()) {
        show_error_text(this, error);
        return;
    }
    wxString extra = format_wxstr(_L("\"%1%\" was added to the project."), from_u8(name));
    if (auto store = project_preset_store()) {
        if (const Preset* copy = presets.find_preset(name, false, true); copy != nullptr && !store->save(project_preset_entry(*copy), error))
            extra = format_wxstr(_L("\"%1%\" was added to the project file, but not shared with the project: %2%"), from_u8(name),
                                 from_u8(error));
    }
    if (Plater* plater = wxGetApp().plater())
        plater->set_plater_dirty(true);
    refresh_presets(type);
    update_project_status(extra);
}

void PresetLibraryDialog::on_copy_to_user()
{
    const Preset* preset = selected_preset();
    if (preset == nullptr)
        return;
    const Preset::Type type    = selected_type();
    PresetCollection&  presets = collection();
    std::string        error;
    const std::string  name = copy_project_preset_to_user(presets, preset->name, error);
    if (name.empty()) {
        show_error_text(this, error);
        return;
    }
    save_user_preset(presets, name);
    // Sync it with the cloud account as a preset saved in its tab is.
    if (Preset* copy = presets.find_preset(name, false, true)) {
        copy->sync_info = "create";
        if (wxGetApp().is_user_login())
            copy->user_id = wxGetApp().getAgent()->get_user_id();
        copy->save_info();
    }
    refresh_presets(type);
    update_project_status(format_wxstr(_L("\"%1%\" was added to your presets."), from_u8(name)));
}

void PresetLibraryDialog::on_remove_from_project()
{
    const Preset* preset = selected_preset();
    if (preset == nullptr)
        return;
    const std::string name = preset->name;
    MessageDialog     ask(this, format_wxstr(_L("Remove \"%1%\" from the project?"), from_u8(name)), _L("Preset Library"),
                          wxYES_NO | wxICON_QUESTION);
    if (ask.ShowModal() != wxID_YES)
        return;
    const Preset::Type type = selected_type();
    std::string        error;
    if (!remove_project_preset(collection(), name, error)) {
        show_error_text(this, error);
        return;
    }
    wxString extra = format_wxstr(_L("\"%1%\" was removed from the project."), from_u8(name));
    if (auto store = project_preset_store(); store && !store->remove(type, name, error))
        extra = format_wxstr(_L("\"%1%\" was removed from the project file, but not from the shared project: %2%"), from_u8(name),
                             from_u8(error));
    if (Plater* plater = wxGetApp().plater())
        plater->set_plater_dirty(true);
    refresh_presets(type);
    update_project_status(extra);
}

void PresetLibraryDialog::on_import()
{
    if (MainFrame* frame = wxGetApp().mainframe)
        frame->load_config_file();
    rebuild_preset_list();
}

void PresetLibraryDialog::on_export()
{
    if (MainFrame* frame = wxGetApp().mainframe)
        frame->export_config();
}

// ---- Printers page ----

wxWindow* PresetLibraryDialog::create_printers_page(wxWindow* parent)
{
    auto* page = new wxPanel(parent);
    page->SetBackgroundColour(*wxWHITE);
    auto* sizer = new wxBoxSizer(wxVERTICAL);

    auto* intro = new wxStaticText(page, wxID_ANY,
                                   _L("Add a printer model to get its printer, filament and process presets. Pick a brand or search, "
                                      "then add the models you use."));
    intro->Wrap(FromDIP(800));
    sizer->Add(intro, 0, wxEXPAND | wxBOTTOM, FromDIP(8));

    auto* filters   = new wxBoxSizer(wxHORIZONTAL);
    m_vendor_choice = new ::ComboBox(page, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(FromDIP(200), -1), 0, nullptr, wxCB_READONLY);
    // TRN Preset Library: a filter that lists the printer models of every brand.
    m_vendor_choice->Append(_L("All brands"));
    m_vendor_choice->SetSelection(0);
    filters->Add(m_vendor_choice, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
    m_printer_search = new TextInput(page, wxEmptyString, wxEmptyString, "search", wxDefaultPosition, wxSize(FromDIP(260), -1));
    m_printer_search->GetTextCtrl()->SetHint(_L("Search printer models"));
    filters->Add(m_printer_search, 1, wxALIGN_CENTER_VERTICAL);
    sizer->Add(filters, 0, wxEXPAND | wxBOTTOM, FromDIP(8));

    m_printer_list = new wxDataViewListCtrl(page, wxID_ANY, wxDefaultPosition, wxSize(-1, FromDIP(320)), wxDV_SINGLE | wxDV_ROW_LINES);
    // TRN Preset Library: the column naming a printer's manufacturer.
    append_text_column(m_printer_list, _L("Brand"), FromDIP(140));
    append_text_column(m_printer_list, _L("Model"), FromDIP(300));
    // TRN Preset Library: the column listing a printer model's nozzle diameters.
    append_text_column(m_printer_list, _L("Nozzles"), FromDIP(160));
    // TRN Preset Library: the column listing the nozzles of a printer model that the user has added.
    append_text_column(m_printer_list, _L("Added"), FromDIP(160));
    sizer->Add(m_printer_list, 1, wxEXPAND | wxBOTTOM, FromDIP(8));

    auto* actions        = new wxBoxSizer(wxHORIZONTAL);
    m_btn_add_printer    = make_button(page, _L("Add printer"), _L("Add every nozzle of this model, with its filament and process presets."));
    m_btn_remove_printer = make_button(page, _L("Remove printer"), _L("Remove this model's printer presets."));
    m_btn_wizard         = make_button(page, _L("Printer selection") + dots, _L("Open the Printer Selection dialog to pick models and nozzles one by one."));
    actions->Add(m_btn_add_printer, 0, wxRIGHT, FromDIP(6));
    actions->Add(m_btn_remove_printer, 0, wxRIGHT, FromDIP(6));
    actions->AddStretchSpacer();
    actions->Add(m_btn_wizard, 0);
    sizer->Add(actions, 0, wxEXPAND | wxBOTTOM, FromDIP(8));

    m_printer_status = new wxStaticText(page, wxID_ANY, wxEmptyString);
    m_printer_status->SetForegroundColour(StateColor::darkModeColorFor(wxColour("#6B6B6B")));
    sizer->Add(m_printer_status, 0, wxEXPAND);

    page->SetSizer(sizer);

    m_vendor_choice->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent&) { rebuild_printer_list(); });
    m_printer_search->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent& event) {
        rebuild_printer_list();
        event.Skip();
    });
    m_printer_list->Bind(wxEVT_DATAVIEW_SELECTION_CHANGED, [this](wxDataViewEvent&) { update_printer_buttons(); });
    m_btn_add_printer->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_change_printer(true); });
    m_btn_remove_printer->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { on_change_printer(false); });
    m_btn_wizard->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
        EndModal(wxID_OK);
        wxGetApp().CallAfter([] { wxGetApp().run_wizard(RunReason::RR_USER, StartPage::SP_PRINTERS); });
    });
    update_printer_buttons();
    return page;
}

void PresetLibraryDialog::load_printer_models()
{
    m_models_loading = true;
    m_printer_status->SetLabelText(_L("Loading the printer catalog..."));
    update_printer_buttons();

    Ops::PrinterModelsArgs args;
    args.installed = Ops::installed_set();
    std::thread([this, args, alive = m_alive, cancel = m_cancel]() mutable {
        args.cancel = cancel.get();
        auto models = std::make_shared<Ops::Outcome<std::vector<Ops::PrinterModel>>>(Ops::printer_models(args));
        wxGetApp().CallAfter([this, alive, models] {
            if (!alive->load())
                return;
            m_models_loading = false;
            if (!*models) {
                m_printer_status->SetLabelText(models->refusal().translated());
                return;
            }
            m_models = models->value();
            std::set<std::string> vendors;
            for (const Ops::PrinterModel& model : m_models)
                vendors.insert(model.vendor);
            const wxString chosen = m_vendor_choice->GetValue();
            m_vendor_choice->Clear();
            m_vendor_choice->Append(_L("All brands"));
            for (const std::string& vendor : vendors)
                m_vendor_choice->Append(from_u8(vendor));
            const int found = m_vendor_choice->FindString(chosen);
            m_vendor_choice->SetSelection(found == wxNOT_FOUND ? 0 : found);
            rebuild_printer_list();
        });
    }).detach();
}

void PresetLibraryDialog::rebuild_printer_list()
{
    const Ops::PrinterModel* selected = selected_model();
    const std::string selected_key = selected != nullptr ? selected->vendor + "/" + selected->model : std::string();
    const std::string vendor       = m_vendor_choice->GetSelection() > 0 ? into_u8(m_vendor_choice->GetValue()) : std::string();
    const std::string query        = into_u8(m_printer_search->GetTextCtrl()->GetValue());

    m_printer_list->DeleteAllItems();
    m_row_models.clear();
    int reselect = wxNOT_FOUND;
    for (size_t i = 0; i < m_models.size(); ++i) {
        const Ops::PrinterModel& model = m_models[i];
        if (!vendor.empty() && model.vendor != vendor)
            continue;
        if (!query.empty() && !matches(model.vendor + " " + model.model, query))
            continue;
        wxVector<wxVariant> row;
        row.push_back(wxVariant(from_u8(model.vendor)));
        row.push_back(wxVariant(from_u8(model.model)));
        row.push_back(wxVariant(join(model.nozzles)));
        row.push_back(wxVariant(join(model.installed_nozzles)));
        m_printer_list->AppendItem(row);
        if (model.vendor + "/" + model.model == selected_key)
            reselect = int(m_row_models.size());
        m_row_models.push_back(i);
    }
    if (reselect != wxNOT_FOUND)
        m_printer_list->SelectRow(reselect);
    m_printer_status->SetLabelText(format_wxstr(_L_PLURAL("%1% printer model", "%1% printer models", m_row_models.size()),
                                                m_row_models.size()));
    update_printer_buttons();
}

const Ops::PrinterModel* PresetLibraryDialog::selected_model() const
{
    const int row = m_printer_list->GetSelectedRow();
    if (row == wxNOT_FOUND || size_t(row) >= m_row_models.size())
        return nullptr;
    return &m_models[m_row_models[row]];
}

void PresetLibraryDialog::update_printer_buttons()
{
    const Ops::PrinterModel* model = selected_model();
    m_btn_add_printer->Enable(!m_models_loading && model != nullptr && model->installed_nozzles.size() < model->nozzles.size());
    m_btn_remove_printer->Enable(!m_models_loading && model != nullptr && !model->installed_nozzles.empty());
}

void PresetLibraryDialog::on_change_printer(bool install)
{
    const Ops::PrinterModel* model = selected_model();
    if (model == nullptr)
        return;
    Ops::InstallPrintersArgs args;
    args.models.push_back({model->vendor, model->model, {}});
    args.known   = m_models;
    args.changes = Ops::PresetChanges::Ask;
    const Ops::Outcome<Ops::InstalledPrinters> done = install ? Ops::install_printers(args) : Ops::uninstall_printers(args);
    if (!done) {
        show_refusal(this, done.refusal());
        return;
    }
    // The installed nozzles changed: read them again from the app configuration.
    const Ops::InstallSet installed = Ops::installed_set();
    for (Ops::PrinterModel& known : m_models) {
        known.installed_nozzles.clear();
        if (auto vendor = installed.printers.find(known.vendor); vendor != installed.printers.end())
            if (auto nozzles = vendor->second.find(known.model); nozzles != vendor->second.end())
                known.installed_nozzles.assign(nozzles->second.begin(), nozzles->second.end());
    }
    rebuild_printer_list();
    rebuild_preset_list();
    const std::string& name = done.value().models.empty() ? std::string() : done.value().models.front().model;
    m_printer_status->SetLabelText(install ? format_wxstr(_L("\"%1%\" was added with its presets."), from_u8(name)) :
                                             format_wxstr(_L("\"%1%\" was removed."), from_u8(name)));
}

}} // namespace Slic3r::GUI
