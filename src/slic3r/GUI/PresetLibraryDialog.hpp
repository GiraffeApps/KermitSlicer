#pragma once

#include "GUI_Utils.hpp"
#include "Operations/InstallOps.hpp"
#include "libslic3r/Preset.hpp"

#include <atomic>
#include <memory>
#include <string>
#include <vector>

#include <wx/string.h>

class wxDataViewListCtrl;
class wxSimplebook;
class wxStaticText;
class wxWindow;
class Button;
class ComboBox;
class TabCtrl;
class TextInput;

namespace Slic3r { namespace GUI {

// The Preset Library: one window for every printer, filament and process preset the app has, wherever
// it comes from (the shipped vendor profiles, the user's own presets, preset bundles and the open
// project), and for the printer catalog the Printer Selection dialog lists. From it a person uses a
// preset, copies presets into the project and back into their own presets, imports and exports preset
// files, and adds or removes printer models with their filament and process presets.
// docs/HLSD/preset-library.md has the design.
class PresetLibraryDialog : public DPIDialog
{
public:
    enum class Page { Presets, Printers };

    explicit PresetLibraryDialog(wxWindow* parent, Page page = Page::Presets);
    ~PresetLibraryDialog() override;

protected:
    void on_dpi_changed(const wxRect& suggested_rect) override;

private:
    wxWindow* create_presets_page(wxWindow* parent);
    wxWindow* create_printers_page(wxWindow* parent);
    void      select_page(Page page);

    // ---- Presets page ----
    Preset::Type      selected_type() const;
    PresetCollection& collection() const;
    // The preset the list's selected row names, or null.
    const Preset* selected_preset() const;
    void          rebuild_preset_list();
    void          update_preset_buttons();
    // Shows the changes to the collection of `type` in its tab and the sidebar.
    void refresh_presets(Preset::Type type);
    // Adds the project server's presets to the project; reports in the status line.
    void pull_project_presets();
    void update_project_status(const wxString& extra = wxString());

    void on_use();
    void on_save_to_project();
    void on_copy_to_user();
    void on_remove_from_project();
    void on_import();
    void on_export();

    // ---- Printers page ----
    void load_printer_models();
    void rebuild_printer_list();
    void update_printer_buttons();
    // The model the list's selected row names, or null.
    const Ops::PrinterModel* selected_model() const;
    void on_change_printer(bool install);

    TabCtrl*      m_tabs = nullptr;
    wxSimplebook* m_book = nullptr;

    ComboBox*           m_type_choice   = nullptr;
    ComboBox*           m_source_choice = nullptr;
    TextInput*          m_preset_search = nullptr;
    wxDataViewListCtrl* m_preset_list   = nullptr;
    std::vector<std::string> m_row_presets; // the preset each row of m_preset_list names
    Button*             m_btn_use       = nullptr;
    Button*             m_btn_to_project = nullptr;
    Button*             m_btn_to_user   = nullptr;
    Button*             m_btn_remove    = nullptr;
    Button*             m_btn_import    = nullptr;
    Button*             m_btn_export    = nullptr;
    wxStaticText*       m_project_status = nullptr;
    wxString            m_status_extra; // the outcome of the last action, under the status line

    ComboBox*           m_vendor_choice  = nullptr;
    TextInput*          m_printer_search = nullptr;
    wxDataViewListCtrl* m_printer_list   = nullptr;
    std::vector<size_t> m_row_models; // the index in m_models of each row of m_printer_list
    Button*             m_btn_add_printer    = nullptr;
    Button*             m_btn_remove_printer = nullptr;
    Button*             m_btn_wizard         = nullptr;
    wxStaticText*       m_printer_status     = nullptr;

    std::vector<Ops::PrinterModel> m_models;
    bool                           m_models_loading = false;
    // Set while the dialog lives; the catalog load's thread checks it before it touches the dialog.
    std::shared_ptr<std::atomic<bool>> m_alive  = std::make_shared<std::atomic<bool>>(true);
    std::shared_ptr<std::atomic<bool>> m_cancel = std::make_shared<std::atomic<bool>>(false);
};

}} // namespace Slic3r::GUI
