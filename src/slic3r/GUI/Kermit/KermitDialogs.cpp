#include "KermitDialogs.hpp"

#include "KermitApi.hpp"
#include "KermitSession.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Config.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/PrintConfig.hpp"

#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/GUI_Utils.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/MsgDialog.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/format.hpp"
#include "slic3r/GUI/wxExtensions.hpp"
#include "slic3r/GUI/Widgets/Button.hpp"
#include "slic3r/GUI/Widgets/ComboBox.hpp"
#include "slic3r/GUI/Widgets/DialogButtons.hpp"
#include "slic3r/GUI/Widgets/Label.hpp"
#include "slic3r/GUI/Widgets/LabeledCheckBox.hpp"
#include "slic3r/GUI/Widgets/RadioGroup.hpp"
#include "slic3r/GUI/Widgets/TextInput.hpp"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <wx/bitmap.h>
#include <wx/colour.h>
#include <wx/datetime.h>
#include <wx/dcmemory.h>
#include <wx/event.h>
#include <wx/gdicmn.h>
#include <wx/imaglist.h>
#include <wx/listctrl.h>
#include <wx/menu.h>
#include <wx/sizer.h>
#include <wx/string.h>
#include <wx/textctrl.h>
#include <wx/timer.h>
#include <wx/window.h>

namespace Slic3r { namespace GUI { namespace Kermit {

namespace {

constexpr const char* CONFIG_SECTION = "kermit";

// -- JSON and formatting helpers ------------------------------------------------------------------

std::string jstr(const Json& j, const char* key)
{
    if (!j.is_object())
        return {};
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

int jint(const Json& j, const char* key)
{
    if (!j.is_object())
        return 0;
    auto it = j.find(key);
    return it != j.end() && it->is_number_integer() ? it->get<int>() : 0;
}

const Json& jobj(const Json& j, const char* key)
{
    static const Json empty = Json::object();
    if (!j.is_object())
        return empty;
    auto it = j.find(key);
    return it != j.end() && it->is_object() ? *it : empty;
}

const Json& jarr(const Json& j, const char* key)
{
    static const Json empty = Json::array();
    if (!j.is_object())
        return empty;
    auto it = j.find(key);
    return it != j.end() && it->is_array() ? *it : empty;
}

std::string project_path(int project_id) { return "/api/projects/" + std::to_string(project_id); }

wxString role_label(const std::string& role)
{
    if (role == "owner")
        return _L_CONTEXT("Owner", "Project role");
    if (role == "editor")
        return _L_CONTEXT("Editor", "Project role");
    if (role == "viewer")
        return _L_CONTEXT("Viewer", "Project role");
    return from_u8(role);
}

// The server writes times as UTC, "2026-01-31T12:00:00Z"; shows them in local time.
wxString format_time(const std::string& iso)
{
    wxDateTime time;
    const wxString text = from_u8(iso.substr(0, 19));
    if (iso.size() < 19 || !time.ParseISOCombined(text, 'T'))
        return from_u8(iso);
    return time.FromTimezone(wxDateTime::UTC).Format("%Y-%m-%d %H:%M");
}

wxString format_mm(double v) { return v > 0 ? wxString::Format("%g", v) : wxString(); }

// A millimetre value typed by the user: empty is 0, anything that is not a positive number is nullopt.
std::optional<double> parse_mm(const wxString& text)
{
    wxString t = text;
    t.Trim(true).Trim(false);
    if (t.empty())
        return 0.;
    t.Replace(",", ".");
    double v = 0;
    if (!t.ToCDouble(&v) || v <= 0)
        return std::nullopt;
    return v;
}

struct BedSize
{
    double width = 0, depth = 0, height = 0;
};

BedSize bed_of(const Preset& preset)
{
    BedSize bed;
    if (const auto* shape = preset.config.option<ConfigOptionPoints>("printable_area"); shape && !shape->values.empty()) {
        const BoundingBoxf box(shape->values);
        bed.width = box.size().x();
        bed.depth = box.size().y();
    }
    if (const auto* height = preset.config.option<ConfigOptionFloat>("printable_height"))
        bed.height = height->value;
    return bed;
}

std::string config_string(const DynamicPrintConfig& config, const char* key)
{
    const auto* opt = config.option<ConfigOptionString>(key);
    return opt ? opt->value : std::string();
}

// A printer type for grouping printers, from the preset's kinematics and bed, such as "CoreXY 256" or "I3 250x210".
std::string printer_type_of(const Preset& preset)
{
    const BedSize bed = bed_of(preset);
    if (bed.width <= 0 || bed.depth <= 0)
        return {};
    const std::string size = into_u8(bed.width == bed.depth ? format_mm(bed.width) : format_mm(bed.width) + "x" + format_mm(bed.depth));
    const auto* structure = preset.config.option<ConfigOptionEnum<PrinterStructure>>("printer_structure");
    switch (structure ? structure->value : psUndefine) {
    case psCoreXY: return "CoreXY " + size;
    case psI3: return "I3 " + size;
    case psHbot: return "Hbot " + size;
    case psDelta: return "Delta " + size;
    default: return size;
    }
}

std::vector<const Preset*> visible_printer_presets()
{
    std::vector<const Preset*> out;
    for (const Preset& preset : wxGetApp().preset_bundle->printers)
        if (preset.is_visible)
            out.push_back(&preset);
    return out;
}

// The print host of a printer preset, or of a physical printer that uses it.
std::string print_host_of(const Preset& preset)
{
    std::string host = config_string(preset.config, "print_host");
    if (!host.empty())
        return host;
    for (const PhysicalPrinter& printer : wxGetApp().preset_bundle->physical_printers)
        if (printer.preset_names.count(preset.name) != 0)
            if (host = config_string(printer.config, "print_host"); !host.empty())
                return host;
    return {};
}

// -- widget helpers -------------------------------------------------------------------------------

Label* make_label(wxWindow* parent, const wxString& text, const wxFont& font = Label::Body_14)
{
    return new Label(parent, font, text);
}

TextInput* make_input(wxWindow* parent, int width, const wxString& value = {}, const wxString& hint = {}, long style = 0)
{
    auto* input = new TextInput(parent, value, "", "", wxDefaultPosition, wxSize(width, -1), style);
    if (!hint.empty())
        input->GetTextCtrl()->SetHint(hint);
    return input;
}

::ComboBox* make_choice(wxWindow* parent, int width, const std::vector<wxString>& items = {})
{
    auto* combo = new ::ComboBox(parent, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(width, -1), 0, nullptr, wxCB_READONLY);
    for (const wxString& item : items)
        combo->Append(item);
    return combo;
}

Button* make_button(wxWindow* parent, const wxString& label, ButtonStyle style = ButtonStyle::Regular)
{
    auto* button = new Button(parent, label);
    button->SetStyle(style, ButtonType::Choice);
    return button;
}

wxString input_text(TextInput* input)
{
    wxString text = input->GetTextCtrl()->GetValue();
    return text.Trim(true).Trim(false);
}

wxListCtrl* make_list(wxWindow* parent, const wxSize& size, const std::vector<std::pair<wxString, int>>& columns)
{
    auto* list = new wxListCtrl(parent, wxID_ANY, wxDefaultPosition, size, wxLC_REPORT | wxLC_SINGLE_SEL | wxBORDER_SIMPLE);
    list->SetBackgroundColour(*wxWHITE);
    for (size_t i = 0; i < columns.size(); ++i)
        list->AppendColumn(columns[i].first, wxLIST_FORMAT_LEFT, columns[i].second);
    return list;
}

long selected_row(wxListCtrl* list) { return list->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_SELECTED); }

wxColour colour_of(const std::string& hex)
{
    wxColour colour(from_u8(hex));
    return colour.IsOk() ? colour : wxColour(0x4c, 0x9a, 0xff);
}

void rescale_widgets(wxWindow* window)
{
    for (wxWindow* child : window->GetChildren()) {
        if (dynamic_cast<DialogButtons*>(child))
            continue; // rescales itself on wxEVT_DPI_CHANGED
        if (auto* button = dynamic_cast<Button*>(child))
            button->Rescale();
        else if (auto* input = dynamic_cast<TextInput*>(child))
            input->Rescale();
        else if (auto* check = dynamic_cast<LabeledCheckBox*>(child))
            check->Rescale();
        rescale_widgets(child);
    }
}

// -- base dialog ----------------------------------------------------------------------------------

// The common frame of the collaboration dialogs: an inline error line and a guard for server replies that
// arrive after the dialog is gone.
class KermitDialog : public DPIDialog
{
public:
    // Centred again when shown: a dialog opened from the Home page could otherwise appear off the main window.
    int ShowModal() override
    {
        CenterOnParent();
        return DPIDialog::ShowModal();
    }

    KermitDialog(wxWindow* parent, const wxString& title)
        : DPIDialog(parent ? parent : static_cast<wxWindow*>(wxGetApp().mainframe), wxID_ANY, title, wxDefaultPosition,
                    wxDefaultSize, wxCAPTION | wxCLOSE_BOX)
    {
        SetBackgroundColour(*wxWHITE);
        SetFont(Label::Body_14);
        m_error = make_label(this, wxEmptyString, Label::Body_13);
        m_error->Hide();
    }
    ~KermitDialog() override { *m_alive = false; }

protected:
    // Wraps a reply handler so that it is dropped once the dialog is closed.
    ReplyFn guarded(ReplyFn fn) const
    {
        return [alive = m_alive, fn = std::move(fn)](const Reply& reply) {
            if (*alive)
                fn(reply);
        };
    }

    void set_error(const wxString& text)
    {
        m_error->SetForegroundColour(wxColour("#E14747"));
        m_error->SetLabel(text);
        m_error->Wrap(FromDIP(420));
        m_error->Show(!text.empty());
        relayout();
    }

    void relayout()
    {
        Layout();
        GetSizer()->SetSizeHints(this);
    }

    void finish(wxSizer* sizer)
    {
        SetSizerAndFit(sizer);
        CenterOnParent();
        wxGetApp().UpdateDlgDarkUI(this);
    }

    void on_dpi_changed(const wxRect&) override
    {
        rescale_widgets(this);
        GetSizer()->SetSizeHints(this);
        Refresh();
    }

    std::shared_ptr<bool> m_alive = std::make_shared<bool>(true);
    Label*                m_error = nullptr;
};

// -- sign-in --------------------------------------------------------------------------------------

class SignInDialog : public KermitDialog
{
public:
    // The team's own server, offered until the user signs in to another one.
    static constexpr const char* DEFAULT_SERVER = KERMIT_DEFAULT_SERVER;

    explicit SignInDialog(wxWindow* parent) : KermitDialog(parent, _L("Sign In")), m_probe_timer(this)
    {
        std::string server = session().api().server();
        if (server.empty())
            server = wxGetApp().app_config->get(CONFIG_SECTION, "server");
        if (server.empty())
            server = DEFAULT_SERVER;

        const int width = FromDIP(340);
        m_server   = make_input(this, width, from_u8(server), "https://kermit.example.com");
        m_username = make_input(this, width);
        m_password = make_input(this, width, {}, {}, wxTE_PASSWORD);

        m_printsphere = make_button(this, _L("Sign in with PrintSphere"));
        m_printsphere->SetStyle(ButtonStyle::Regular, ButtonType::Expanded);
        m_printsphere->Hide();
        // Labelled with the provider's name once the server says it offers single sign-on.
        m_sso = make_button(this, _L("Sign in with single sign-on"));
        m_sso->SetStyle(ButtonStyle::Confirm, ButtonType::Expanded);
        m_sso->Hide();

        m_buttons = new DialogButtons(this, {L("Create account"), L("Sign in"), "Cancel"}, _L("Sign in"), 1);

        // Form.
        m_form = new wxBoxSizer(wxVERTICAL);
        m_form->Add(make_label(this, _L("Sign in to a KermitSlicer server to share projects with others."), Label::Body_13), 0, wxBOTTOM,
                    FromDIP(12));
        m_form->Add(make_label(this, _L("Server address")), 0, wxBOTTOM, FromDIP(4));
        m_form->Add(m_server, 0, wxEXPAND | wxBOTTOM, FromDIP(10));
        m_form->Add(m_sso, 0, wxEXPAND | wxBOTTOM, FromDIP(10));
        m_password_form = new wxBoxSizer(wxVERTICAL);
        m_password_form->Add(make_label(this, _L("Username")), 0, wxBOTTOM, FromDIP(4));
        m_password_form->Add(m_username, 0, wxEXPAND | wxBOTTOM, FromDIP(10));
        m_password_form->Add(make_label(this, _L("Password")), 0, wxBOTTOM, FromDIP(4));
        m_password_form->Add(m_password, 0, wxEXPAND | wxBOTTOM, FromDIP(10));
        m_form->Add(m_password_form, 0, wxEXPAND);
        m_form->Add(m_printsphere, 0, wxEXPAND | wxTOP, FromDIP(4));

        // Waiting for the browser.
        m_wait_cancel = make_button(this, _L("Cancel"));
        m_wait_reopen = make_button(this, _L("Open the browser again"));
        m_wait        = new wxBoxSizer(wxVERTICAL);
        m_wait->Add(make_label(this, _L("Waiting for you to finish signing in in your browser…")), 0, wxBOTTOM, FromDIP(6));
        m_wait->Add(make_label(this, _L("Return here once the browser says you are signed in."), Label::Body_13), 0, wxBOTTOM,
                    FromDIP(6));
        m_code = make_label(this, wxEmptyString, Label::Body_13);
        m_wait->Add(m_code, 0, wxBOTTOM, FromDIP(16));
        auto* wait_buttons = new wxBoxSizer(wxHORIZONTAL);
        wait_buttons->Add(m_wait_reopen, 0, wxRIGHT, FromDIP(8));
        wait_buttons->Add(m_wait_cancel, 0);
        m_wait->Add(wait_buttons, 0, wxALIGN_RIGHT);

        auto* content = new wxBoxSizer(wxVERTICAL);
        content->Add(m_form, 0, wxEXPAND);
        content->Add(m_wait, 0, wxEXPAND);
        content->Add(m_error, 0, wxEXPAND | wxTOP, FromDIP(6));

        m_sizer = new wxBoxSizer(wxVERTICAL);
        m_sizer->Add(content, 1, wxEXPAND | wxALL, FromDIP(16));
        m_sizer->Add(m_buttons, 0, wxEXPAND);
        m_sizer->Show(m_wait, false, true);

        m_buttons->GetFIRST()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { sign_in(true); });
        m_buttons->GetButtonFromIndex(1)->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { sign_in(false); });
        m_buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
        m_password->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { sign_in(false); });
        m_printsphere->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { sign_in_browser("printsphere"); });
        m_sso->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { sign_in_browser("sso"); });
        m_wait_reopen->Bind(wxEVT_BUTTON, [](wxCommandEvent&) { session().reopen_browser_sign_in(); });
        m_wait_cancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            session().cancel_browser_sign_in();
            set_waiting(false);
        });

        // Which sign-ins the server offers: asked now, a moment after the address changes and when it loses focus.
        Bind(wxEVT_TIMER, [this](wxTimerEvent&) { probe_providers(); }, m_probe_timer.GetId());
        m_server->GetTextCtrl()->Bind(wxEVT_TEXT, [this](wxCommandEvent& e) {
            m_probe_timer.StartOnce(700);
            e.Skip();
        });
        m_server->GetTextCtrl()->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent& e) {
            m_probe_timer.Stop();
            probe_providers();
            e.Skip();
        });

        finish(m_sizer);
        (server.empty() ? m_server : m_username)->GetTextCtrl()->SetFocus();
        probe_providers();
    }

    ~SignInDialog() override
    {
        if (m_waiting)
            session().cancel_browser_sign_in(); // closed by ESC or the close box while the browser sign-in runs
    }

private:
    std::string server() const { return into_u8(input_text(m_server)); }

    void probe_providers()
    {
        Api probe;
        probe.set_server(server());
        if (probe.server() == m_probed)
            return;
        m_probed       = probe.server();
        const int seq  = ++m_probe_seq;
        if (m_probed.empty()) {
            show_providers(true, false, {});
            return;
        }
        probe.get("/api/auth/providers", guarded([this, seq](const Reply& r) {
            if (seq != m_probe_seq)
                return;
            auto flag = [&r](const Json& node) {
                return node.is_object() && node.contains("enabled") && node["enabled"].is_boolean() && node["enabled"].get<bool>();
            };
            const bool password = !r.ok || !r.body.contains("password") || !r.body["password"].is_boolean() ||
                                  r.body["password"].get<bool>();
            const Json& sso = jobj(r.body, "sso");
            const bool  sso_on = r.ok && flag(sso);
            m_sso_name = sso_on && sso.contains("name") && sso["name"].is_string() ? sso["name"].get<std::string>() : std::string();
            show_providers(password, r.ok && flag(jobj(r.body, "printsphere")), sso_on ? std::optional<std::string>(m_sso_name) : std::nullopt);
        }));
    }

    // Shows the sign-ins the server offers. Without password sign-in only the browser buttons remain.
    void show_providers(bool password, bool printsphere, const std::optional<std::string>& sso)
    {
        if (sso)
            m_sso->SetLabel(sso->empty() ? _L("Sign in with single sign-on") :
                                           // TRN %1% is the name of the office sign-in, such as WZMH.
                                           wxString::Format(_L("Sign in with %s"), from_u8(*sso)));
        m_sso->Show(sso.has_value());
        m_printsphere->Show(printsphere);
        m_sizer->Show(m_password_form, password, true);
        m_buttons->Show(password && !m_waiting);
        m_password_shown = password;
        relayout();
    }

    void set_busy(bool busy)
    {
        for (Button* button : {m_buttons->GetFIRST(), m_buttons->GetButtonFromIndex(1), m_printsphere, m_sso})
            button->Enable(!busy);
        for (TextInput* input : {m_server, m_username, m_password})
            input->Enable(!busy);
    }

    void set_waiting(bool waiting)
    {
        m_waiting = waiting;
        m_sizer->Show(m_form, !waiting, true);
        if (!waiting) {
            m_printsphere->Show(m_printsphere_shown);
            m_sso->Show(m_sso_shown);
            m_sizer->Show(m_password_form, m_password_shown, true);
            m_code->SetLabel(wxEmptyString);
        }
        m_sizer->Show(m_wait, waiting, true);
        m_buttons->Show(!waiting && m_password_shown);
        set_busy(false);
        relayout();
    }

    bool check_server()
    {
        if (server().empty()) {
            set_error(_L("Enter the address of the server."));
            m_server->GetTextCtrl()->SetFocus();
            return false;
        }
        return true;
    }

    void sign_in(bool create_account)
    {
        if (!check_server())
            return;
        const std::string username = into_u8(input_text(m_username));
        const std::string password = into_u8(m_password->GetTextCtrl()->GetValue());
        if (username.empty() || password.empty()) {
            set_error(_L("Enter your username and password."));
            return;
        }
        set_error({});
        set_busy(true);
        session().sign_in(server(), username, password, create_account, [this, alive = m_alive](const std::string& error) {
            if (!*alive)
                return;
            if (error.empty()) {
                EndModal(wxID_OK);
                return;
            }
            set_busy(false);
            set_error(from_u8(error));
        });
    }

    void sign_in_browser(const std::string& provider)
    {
        if (!check_server())
            return;
        set_error({});
        m_printsphere_shown = m_printsphere->IsShown();
        m_sso_shown         = m_sso->IsShown();
        set_waiting(true);
        const int attempt = ++m_attempt;
        auto on_code = [this, alive = m_alive, attempt](const std::string& code) {
            if (!*alive || attempt != m_attempt || !m_waiting || code.empty())
                return;
            // TRN %1% is a short code such as K7Q-M2X that the browser page also shows.
            m_code->SetLabel(wxString::Format(_L("Your browser will ask you to confirm the code %s."), from_u8(code)));
            relayout();
        };
        session().sign_in_browser(server(), provider, on_code, [this, alive = m_alive, attempt](const std::string& error) {
            if (!*alive || attempt != m_attempt || !m_waiting)
                return;
            m_waiting = false;
            if (error.empty()) {
                EndModal(wxID_OK);
                return;
            }
            set_waiting(false);
            set_error(from_u8(error));
        });
    }

    TextInput*     m_server      = nullptr;
    TextInput*     m_username    = nullptr;
    TextInput*     m_password    = nullptr;
    Button*        m_printsphere = nullptr;
    Button*        m_sso         = nullptr;
    Button*        m_wait_cancel = nullptr;
    Button*        m_wait_reopen = nullptr;
    Label*         m_code        = nullptr;
    wxBoxSizer*    m_password_form = nullptr;
    std::string    m_sso_name;
    bool           m_sso_shown      = false;
    bool           m_password_shown = true;
    DialogButtons* m_buttons     = nullptr;
    wxBoxSizer*    m_sizer       = nullptr;
    wxBoxSizer*    m_form        = nullptr;
    wxBoxSizer*    m_wait        = nullptr;
    wxTimer        m_probe_timer;
    std::string    m_probed{"\n"}; // never a server, so the first probe always runs
    int            m_probe_seq         = 0;
    int            m_attempt           = 0;
    bool           m_waiting           = false;
    bool           m_printsphere_shown = false;
};

// -- new project ----------------------------------------------------------------------------------

class NewProjectDialog : public KermitDialog
{
public:
    explicit NewProjectDialog(wxWindow* parent) : KermitDialog(parent, _L("New Project"))
    {
        const int width = FromDIP(380);
        m_name          = make_input(this, width);
        m_description   = new wxTextCtrl(this, wxID_ANY, wxEmptyString, wxDefaultPosition, wxSize(width, FromDIP(70)),
                                         wxTE_MULTILINE | wxBORDER_SIMPLE);
        m_start         = new RadioGroup(this, {_L("Start from what is on the plater now"), _L("Start with an empty plater")}, wxVERTICAL);
        m_start->SetSelection(0);
        auto* note = make_label(this,
                                // TRN Shown when creating a shared project from the current plater.
                                _L("The objects, plates and presets on the plater become the project's first version, and everyone "
                                   "you add to the project will see them."),
                                Label::Body_13);
        note->Wrap(width);

        auto* content = new wxBoxSizer(wxVERTICAL);
        content->Add(make_label(this, _L("Name")), 0, wxBOTTOM, FromDIP(4));
        content->Add(m_name, 0, wxEXPAND | wxBOTTOM, FromDIP(10));
        content->Add(make_label(this, _L("Description")), 0, wxBOTTOM, FromDIP(4));
        content->Add(m_description, 0, wxEXPAND | wxBOTTOM, FromDIP(10));
        content->Add(m_start, 0, wxEXPAND | wxBOTTOM, FromDIP(6));
        content->Add(note, 0, wxEXPAND);
        content->Add(m_error, 0, wxEXPAND | wxTOP, FromDIP(6));

        auto* buttons = new DialogButtons(this, {L("Create"), "Cancel"}, _L("Create"));
        buttons->GetFIRST()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (name().empty()) {
                set_error(_L("Enter a name for the project."));
                return;
            }
            EndModal(wxID_OK);
        });
        buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });

        auto* sizer = new wxBoxSizer(wxVERTICAL);
        sizer->Add(content, 1, wxEXPAND | wxALL, FromDIP(16));
        sizer->Add(buttons, 0, wxEXPAND);
        finish(sizer);
        m_name->GetTextCtrl()->SetFocus();
    }

    std::string name() const { return into_u8(input_text(m_name)); }
    std::string description() const { return into_u8(m_description->GetValue().Strip(wxString::both)); }
    bool        from_current_plater() const { return m_start->GetSelection() == 0; }

private:
    TextInput*  m_name        = nullptr;
    wxTextCtrl* m_description = nullptr;
    RadioGroup* m_start       = nullptr;
};

// -- projects -------------------------------------------------------------------------------------

class ProjectsDialog : public KermitDialog
{
public:
    explicit ProjectsDialog(wxWindow* parent) : KermitDialog(parent, _L("Projects"))
    {
        // TRN %1% is the name of the signed-in user.
        auto* who      = make_label(this, format_wxstr(_L("Signed in as %1%"), session().me().label()), Label::Head_14);
        auto* sign_out = make_button(this, _L("Sign Out"));
        auto* header   = new wxBoxSizer(wxHORIZONTAL);
        header->Add(who, 1, wxALIGN_CENTER_VERTICAL);
        header->Add(sign_out, 0, wxALIGN_CENTER_VERTICAL);

        m_list = make_list(this, wxSize(FromDIP(600), FromDIP(300)),
                           {{_L("Name"), FromDIP(300)}, {_L("Your role"), FromDIP(110)}, {_L("Last updated"), FromDIP(160)}});

        m_new     = make_button(this, _L("New Project") + dots);
        m_members = make_button(this, _L("Members") + dots);
        m_printers = make_button(this, _L("Printers") + dots);
        m_delete  = make_button(this, _L("Delete"));
        m_delete->SetStyle(ButtonStyle::Alert, ButtonType::Choice);
        auto* actions = new wxBoxSizer(wxHORIZONTAL);
        actions->Add(m_new, 0, wxRIGHT, FromDIP(8));
        actions->Add(m_members, 0, wxRIGHT, FromDIP(8));
        actions->Add(m_printers, 0, wxRIGHT, FromDIP(8));
        actions->AddStretchSpacer();
        actions->Add(m_delete, 0);

        auto* content = new wxBoxSizer(wxVERTICAL);
        content->Add(header, 0, wxEXPAND | wxBOTTOM, FromDIP(10));
        if (session().in_project()) {
            // TRN %1% is the name of the project that is open now.
            content->Add(make_label(this, format_wxstr(_L("Open now: %1%"), session().project().name), Label::Body_13), 0,
                         wxBOTTOM, FromDIP(8));
        }
        content->Add(m_list, 1, wxEXPAND);
        content->Add(m_error, 0, wxEXPAND | wxTOP, FromDIP(6));
        content->Add(actions, 0, wxEXPAND | wxTOP, FromDIP(10));

        auto* buttons = new DialogButtons(this, {"Refresh", "Open", L("Close")}, _L("Open"), 1);
        m_open        = buttons->GetButtonFromIndex(1);
        buttons->GetFIRST()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { reload(); });
        m_open->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { open_selected(); });
        buttons->GetLAST()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });

        sign_out->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            session().sign_out();
            EndModal(wxID_CANCEL);
        });
        m_new->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { new_project(); });
        m_members->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (const Row* row = selected())
                show_members_dialog(this, row->id);
        });
        m_printers->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            if (const Row* row = selected())
                show_printers_dialog(this, row->id);
        });
        m_delete->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { delete_selected(); });
        m_list->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) { update_buttons(); e.Skip(); });
        m_list->Bind(wxEVT_LIST_ITEM_DESELECTED, [this](wxListEvent& e) { update_buttons(); e.Skip(); });
        m_list->Bind(wxEVT_LIST_ITEM_ACTIVATED, [this](wxListEvent&) { CallAfter([this] { open_selected(); }); });

        auto* sizer = new wxBoxSizer(wxVERTICAL);
        sizer->Add(content, 1, wxEXPAND | wxALL, FromDIP(16));
        sizer->Add(buttons, 0, wxEXPAND);
        finish(sizer);
        update_buttons();
        reload();
    }

private:
    struct Row
    {
        int         id = 0;
        std::string name;
        std::string role;
    };

    const Row* selected() const
    {
        const long row = selected_row(m_list);
        return row >= 0 && size_t(row) < m_rows.size() ? &m_rows[size_t(m_list->GetItemData(row))] : nullptr;
    }

    void update_buttons()
    {
        const Row* row = selected();
        m_open->Enable(row != nullptr);
        m_members->Enable(row != nullptr);
        m_printers->Enable(row != nullptr);
        m_delete->Enable(row != nullptr && row->role == "owner");
    }

    void reload()
    {
        set_error({});
        session().api().get("/api/projects", guarded([this](const Reply& r) {
            if (!r.ok) {
                set_error(from_u8(r.error));
                return;
            }
            const int keep = selected() ? selected()->id : session().project().id;
            m_list->DeleteAllItems();
            m_rows.clear();
            if (r.body.is_array())
                for (const Json& p : r.body)
                    m_rows.push_back({jint(p, "id"), jstr(p, "name"), jstr(p, "role")});
            for (size_t i = 0; i < m_rows.size(); ++i) {
                const Json& p   = r.body[i];
                const long  row = m_list->InsertItem(long(i), from_u8(m_rows[i].name));
                m_list->SetItem(row, 1, role_label(m_rows[i].role));
                m_list->SetItem(row, 2, format_time(jstr(p, "updated_at")));
                m_list->SetItemData(row, long(i));
                if (m_rows[i].id == keep)
                    m_list->SetItemState(row, wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED, wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED);
            }
            if (m_rows.empty())
                set_error(_L("You have no projects yet. Create one, or ask a project owner to add you."));
            update_buttons();
        }));
    }

    void open_selected()
    {
        const Row* row = selected();
        if (!row)
            return;
        if (session().project().id != row->id)
            session().open_project(row->id);
        EndModal(wxID_OK);
    }

    void new_project()
    {
        NewProjectDialog dlg(this);
        if (dlg.ShowModal() != wxID_OK)
            return;
        if (!dlg.from_current_plater()) {
            // Leave first, so that clearing the plater is not published to the project that is open now.
            session().leave_project();
            if (wxGetApp().plater()->new_project() == wxID_CANCEL)
                return;
        }
        session().create_project(dlg.name(), dlg.description());
        EndModal(wxID_OK);
    }

    void delete_selected()
    {
        const Row* row = selected();
        if (!row || row->role != "owner")
            return;
        const int id = row->id;
        MessageDialog confirm(this,
                              // TRN %1% is a project name.
                              format_wxstr(_L("Delete the project \"%1%\" for everyone? Its file, plates and printers are removed "
                                              "from the server, and this cannot be undone."),
                                           row->name),
                              _L("Delete Project"), wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
        if (confirm.ShowModal() != wxID_YES)
            return;
        session().api().del(project_path(id), guarded([this, id](const Reply& r) {
            if (!r.ok) {
                set_error(from_u8(r.error));
                return;
            }
            if (session().project().id == id)
                session().leave_project();
            reload();
        }));
    }

    wxListCtrl*      m_list     = nullptr;
    Button*          m_open     = nullptr;
    Button*          m_new      = nullptr;
    Button*          m_members  = nullptr;
    Button*          m_printers = nullptr;
    Button*          m_delete   = nullptr;
    std::vector<Row> m_rows;
};

// -- members --------------------------------------------------------------------------------------

class MembersDialog : public KermitDialog
{
public:
    MembersDialog(wxWindow* parent, int project_id) : KermitDialog(parent, _L("Project Members")), m_project_id(project_id)
    {
        m_title = make_label(this, wxEmptyString, Label::Head_14);
        m_list  = make_list(this, wxSize(FromDIP(480), FromDIP(240)),
                            {{_L("Name"), FromDIP(200)}, {_L("Username"), FromDIP(160)}, {_L("Role"), FromDIP(100)}});

        const std::vector<wxString> roles = {role_label("editor"), role_label("viewer")};

        // Owner controls: add a member, change or remove the selected one.
        m_owner_panel = new wxBoxSizer(wxVERTICAL);
        m_username    = make_input(this, FromDIP(200), {}, _L("Username"));
        m_add_role    = make_choice(this, FromDIP(120), roles);
        m_add_role->SetSelection(0);
        m_add = make_button(this, _L("Add"), ButtonStyle::Confirm);
        auto* add_row = new wxBoxSizer(wxHORIZONTAL);
        add_row->Add(m_username, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        add_row->Add(m_add_role, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        add_row->Add(m_add, 0, wxALIGN_CENTER_VERTICAL);

        m_sel_role = make_choice(this, FromDIP(120), roles);
        m_set_role = make_button(this, _L("Change Role"));
        m_remove   = make_button(this, _L("Remove"));
        m_remove->SetStyle(ButtonStyle::Alert, ButtonType::Choice);
        auto* sel_row = new wxBoxSizer(wxHORIZONTAL);
        sel_row->Add(make_label(this, _L("Selected member:")), 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        sel_row->Add(m_sel_role, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        sel_row->Add(m_set_role, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, FromDIP(8));
        sel_row->AddStretchSpacer();
        sel_row->Add(m_remove, 0, wxALIGN_CENTER_VERTICAL);

        m_owner_panel->Add(make_label(this, _L("Add a member by username or email")), 0, wxBOTTOM, FromDIP(4));
        m_owner_panel->Add(add_row, 0, wxEXPAND | wxBOTTOM, FromDIP(10));
        m_owner_panel->Add(sel_row, 0, wxEXPAND);

        m_read_only = make_label(this, _L("Only the project owner can add, change or remove members."), Label::Body_13);

        auto* content = new wxBoxSizer(wxVERTICAL);
        content->Add(m_title, 0, wxBOTTOM, FromDIP(8));
        content->Add(m_list, 1, wxEXPAND);
        content->Add(m_error, 0, wxEXPAND | wxTOP, FromDIP(6));
        content->Add(m_owner_panel, 0, wxEXPAND | wxTOP, FromDIP(10));
        content->Add(m_read_only, 0, wxEXPAND | wxTOP, FromDIP(10));

        auto* buttons = new DialogButtons(this, {L("Close")});
        buttons->GetFIRST()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });

        m_add->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { add_member(); });
        m_username->GetTextCtrl()->Bind(wxEVT_TEXT_ENTER, [this](wxCommandEvent&) { add_member(); });
        m_set_role->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { change_role(); });
        m_remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { remove_member(); });
        m_list->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) { update_buttons(); e.Skip(); });
        m_list->Bind(wxEVT_LIST_ITEM_DESELECTED, [this](wxListEvent& e) { update_buttons(); e.Skip(); });

        m_sizer = new wxBoxSizer(wxVERTICAL);
        m_sizer->Add(content, 1, wxEXPAND | wxALL, FromDIP(16));
        m_sizer->Add(buttons, 0, wxEXPAND);
        m_sizer->Show(m_owner_panel, false, true);
        m_read_only->Hide();
        finish(m_sizer);
        update_buttons();
        reload();
    }

private:
    struct Member
    {
        int         user_id = 0;
        std::string username;
        std::string role;
    };

    const Member* selected() const
    {
        const long row = selected_row(m_list);
        return row >= 0 && size_t(row) < m_members.size() ? &m_members[size_t(row)] : nullptr;
    }

    void update_buttons()
    {
        const Member* m          = selected();
        const bool    changeable = m_owner && m != nullptr && m->role != "owner";
        m_sel_role->Enable(changeable);
        m_set_role->Enable(changeable);
        m_remove->Enable(changeable);
        if (changeable)
            m_sel_role->SetSelection(m->role == "viewer" ? 1 : 0);
    }

    static wxBitmap swatch(const wxColour& colour, int size)
    {
        wxBitmap   bmp(size, size);
        wxMemoryDC dc(bmp);
        dc.SetBackground(wxBrush(colour));
        dc.Clear();
        dc.SelectObject(wxNullBitmap);
        return bmp;
    }

    void reload()
    {
        session().api().get(project_path(m_project_id), guarded([this](const Reply& r) {
            if (!r.ok) {
                set_error(from_u8(r.error));
                return;
            }
            const std::string role = jstr(r.body, "role");
            m_owner                = role == "owner";
            m_title->SetLabel(from_u8(jstr(jobj(r.body, "project"), "name")));

            const int  size   = FromDIP(12);
            const long keep   = selected() ? selected()->user_id : 0;
            auto*      images = new wxImageList(size, size, false);
            m_list->DeleteAllItems();
            m_members.clear();
            for (const Json& m : jarr(r.body, "members")) {
                const User u = User::from_json(jobj(m, "user"));
                m_members.push_back({jint(m, "user_id"), u.username, jstr(m, "role")});
                const int  image = images->Add(swatch(colour_of(u.color), size));
                const long row   = m_list->InsertItem(m_list->GetItemCount(), from_u8(u.label()), image);
                m_list->SetItem(row, 1, from_u8(u.username));
                m_list->SetItem(row, 2, role_label(m_members.back().role));
                if (m_members.back().user_id == keep)
                    m_list->SetItemState(row, wxLIST_STATE_SELECTED, wxLIST_STATE_SELECTED);
            }
            m_list->AssignImageList(images, wxIMAGE_LIST_SMALL);

            m_sizer->Show(m_owner_panel, m_owner, true);
            m_read_only->Show(!m_owner);
            update_buttons();
            relayout();
        }));
    }

    void post_member(const std::string& username, const std::string& role, std::function<void()> on_ok)
    {
        set_error({});
        session().api().post(project_path(m_project_id) + "/members", {{"username", username}, {"role", role}},
                             guarded([this, on_ok](const Reply& r) {
                                 if (!r.ok) {
                                     set_error(from_u8(r.error));
                                     return;
                                 }
                                 if (on_ok)
                                     on_ok();
                                 reload();
                             }));
    }

    void add_member()
    {
        const std::string username = into_u8(input_text(m_username));
        if (username.empty()) {
            set_error(_L("Enter the username of the person to add."));
            return;
        }
        post_member(username, m_add_role->GetSelection() == 1 ? "viewer" : "editor",
                    [this] { m_username->GetTextCtrl()->ChangeValue(wxEmptyString); });
    }

    void change_role()
    {
        if (const Member* m = selected(); m && m->role != "owner")
            post_member(m->username, m_sel_role->GetSelection() == 1 ? "viewer" : "editor", nullptr);
    }

    void remove_member()
    {
        const Member* m = selected();
        if (!m || m->role == "owner")
            return;
        const int user_id = m->user_id;
        // TRN %1% is a username.
        MessageDialog confirm(this, format_wxstr(_L("Remove %1% from the project?"), m->username), _L("Remove Member"),
                              wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION);
        if (confirm.ShowModal() != wxID_YES)
            return;
        set_error({});
        session().api().del(project_path(m_project_id) + "/members/" + std::to_string(user_id), guarded([this](const Reply& r) {
            if (!r.ok)
                set_error(from_u8(r.error));
            reload();
        }));
    }

    int                 m_project_id;
    bool                m_owner = false;
    std::vector<Member> m_members;
    Label*              m_title       = nullptr;
    wxListCtrl*         m_list        = nullptr;
    wxBoxSizer*         m_sizer       = nullptr;
    wxBoxSizer*         m_owner_panel = nullptr;
    Label*              m_read_only   = nullptr;
    TextInput*          m_username    = nullptr;
    ::ComboBox*         m_add_role    = nullptr;
    Button*             m_add         = nullptr;
    ::ComboBox*         m_sel_role    = nullptr;
    Button*             m_set_role    = nullptr;
    Button*             m_remove      = nullptr;
};

// -- printers -------------------------------------------------------------------------------------

const char* const TARGET_KINDS[] = {"printer", "model", "type"};

class AddPrinterDialog : public KermitDialog
{
public:
    AddPrinterDialog(wxWindow* parent, int project_id) : KermitDialog(parent, _L("Add Printer")), m_project_id(project_id)
    {
        const int wide   = FromDIP(300);
        const int narrow = FromDIP(90);

        m_name = make_input(this, wide);
        m_kind = make_choice(this, wide, {_L("A specific printer"), _L("Any printer of a model"), _L("Any printer of a type")});
        m_kind->SetSelection(0);
        m_preset = make_choice(this, wide, {_L("None")});
        m_presets.push_back(nullptr);
        for (const Preset* preset : visible_printer_presets()) {
            m_preset->Append(from_u8(preset->name));
            m_presets.push_back(preset);
        }
        m_preset->SetSelection(0);
        const std::string current = wxGetApp().preset_bundle->printers.get_selected_preset_name();
        for (size_t i = 1; i < m_presets.size(); ++i)
            if (m_presets[i]->name == current)
                m_preset->SetSelection(int(i));
        m_model  = make_input(this, wide, {}, _L("Such as Bambu Lab X1 Carbon"));
        m_type   = make_input(this, wide, {}, _L("Such as CoreXY 256"));
        m_width  = make_input(this, narrow);
        m_depth  = make_input(this, narrow);
        m_height = make_input(this, narrow);
        m_host   = make_input(this, wide, {}, _L("Optional, for reference"));

        auto* bed = new wxBoxSizer(wxHORIZONTAL);
        for (TextInput* input : {m_width, m_depth, m_height})
            bed->Add(input, 0, wxRIGHT, FromDIP(6));

        auto* grid = new wxFlexGridSizer(2, FromDIP(8), FromDIP(12));
        grid->AddGrowableCol(1);
        auto add_row = [this, grid](const wxString& label, wxWindow* control) {
            grid->Add(make_label(this, label), 0, wxALIGN_CENTER_VERTICAL);
            grid->Add(control, 0, wxEXPAND);
        };
        add_row(_L("Name"), m_name);
        add_row(_L("Prints on"), m_kind);
        add_row(_L("Printer preset"), m_preset);
        add_row(_L("Printer model"), m_model);
        add_row(_L("Printer type"), m_type);
        grid->Add(make_label(this, _L("Bed width, depth and height (mm)")), 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(bed, 0);
        add_row(_L("Print host"), m_host);

        auto* content = new wxBoxSizer(wxVERTICAL);
        content->Add(grid, 0, wxEXPAND);
        content->Add(m_error, 0, wxEXPAND | wxTOP, FromDIP(8));

        m_buttons = new DialogButtons(this, {"Add", "Cancel"}, _L("Add"));
        m_buttons->GetFIRST()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { submit(); });
        m_buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
        m_preset->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e) {
            fill_from_preset();
            e.Skip();
        });

        auto* sizer = new wxBoxSizer(wxVERTICAL);
        sizer->Add(content, 1, wxEXPAND | wxALL, FromDIP(16));
        sizer->Add(m_buttons, 0, wxEXPAND);
        fill_from_preset();
        finish(sizer);
        m_name->GetTextCtrl()->SetFocus();
    }

private:
    // A printer preset already knows the model, the bed and the kinematics: fill them in and lock what the
    // preset fully determines, so only a printer without a preset is typed in by hand.
    void fill_from_preset()
    {
        const int     sel    = m_preset->GetSelection();
        const Preset* preset = sel > 0 && size_t(sel) < m_presets.size() ? m_presets[size_t(sel)] : nullptr;
        const bool    from_preset_model = preset && !config_string(preset->config, "printer_model").empty();
        const BedSize bed               = preset ? bed_of(*preset) : BedSize{};
        const bool    from_preset_bed   = bed.width > 0 && bed.depth > 0 && bed.height > 0;
        m_model->Enable(!from_preset_model);
        for (TextInput* input : {m_width, m_depth, m_height})
            input->Enable(!from_preset_bed);
        if (!preset)
            return;

        // A name typed by the user is kept; one filled from the previous preset follows the new preset.
        if (input_text(m_name).empty() || input_text(m_name) == m_filled_name)
            m_name->GetTextCtrl()->ChangeValue(from_u8(preset->name));
        m_filled_name = from_u8(preset->name);
        m_model->GetTextCtrl()->ChangeValue(from_u8(config_string(preset->config, "printer_model")));
        m_type->GetTextCtrl()->ChangeValue(from_u8(printer_type_of(*preset)));
        m_width->GetTextCtrl()->ChangeValue(format_mm(bed.width));
        m_depth->GetTextCtrl()->ChangeValue(format_mm(bed.depth));
        m_height->GetTextCtrl()->ChangeValue(format_mm(bed.height));
        if (const std::string host = print_host_of(*preset); !host.empty())
            m_host->GetTextCtrl()->ChangeValue(from_u8(host));
    }

    void submit()
    {
        const std::string name  = into_u8(input_text(m_name));
        const std::string kind  = TARGET_KINDS[std::clamp(m_kind->GetSelection(), 0, 2)];
        const std::string model = into_u8(input_text(m_model));
        const std::string type  = into_u8(input_text(m_type));
        if (name.empty())
            return set_error(_L("Enter a name for the printer."));
        if (kind == "model" && model.empty())
            return set_error(_L("Enter the printer model."));
        if (kind == "type" && type.empty())
            return set_error(_L("Enter the printer type."));
        const std::optional<double> w = parse_mm(m_width->GetTextCtrl()->GetValue());
        const std::optional<double> d = parse_mm(m_depth->GetTextCtrl()->GetValue());
        const std::optional<double> h = parse_mm(m_height->GetTextCtrl()->GetValue());
        if (!w || !d || !h)
            return set_error(_L("The bed sizes must be positive numbers of millimetres."));

        const int sel  = m_preset->GetSelection();
        Json      body = {{"name", name},
                          {"target_kind", kind},
                          {"printer_preset", sel > 0 ? m_presets[size_t(sel)]->name : std::string()},
                          {"printer_model", model},
                          {"printer_type", type},
                          {"print_host", into_u8(input_text(m_host))}};
        if (*w > 0) body["bed_width"] = *w;
        if (*d > 0) body["bed_depth"] = *d;
        if (*h > 0) body["bed_height"] = *h;

        set_error({});
        m_buttons->GetFIRST()->Enable(false);
        session().api().post(project_path(m_project_id) + "/printers", body, guarded([this](const Reply& r) {
            m_buttons->GetFIRST()->Enable(true);
            if (!r.ok)
                return set_error(from_u8(r.error));
            EndModal(wxID_OK);
        }));
    }

    int                        m_project_id;
    TextInput*                 m_name    = nullptr;
    ::ComboBox*                m_kind    = nullptr;
    ::ComboBox*                m_preset  = nullptr;
    TextInput*                 m_model   = nullptr;
    TextInput*                 m_type    = nullptr;
    TextInput*                 m_width   = nullptr;
    TextInput*                 m_depth   = nullptr;
    TextInput*                 m_height  = nullptr;
    TextInput*                 m_host    = nullptr;
    DialogButtons*             m_buttons = nullptr;
    wxString                   m_filled_name; // the name last filled in from a preset
    std::vector<const Preset*> m_presets; // by m_preset item; [0] is "None"
};

wxString printer_target_text(const ProjectPrinter& p)
{
    if (p.target_kind == "model")
        // TRN %1% is a printer model, such as "Bambu Lab X1 Carbon".
        return format_wxstr(_L("Any printer of model %1%"), p.printer_model);
    if (p.target_kind == "type")
        // TRN %1% is a printer type typed by the user, such as "CoreXY 256".
        return format_wxstr(_L("Any printer of type %1%"), p.printer_type);
    if (!p.printer_preset.empty())
        // TRN %1% is the name of a printer preset.
        return format_wxstr(_L("A specific printer (%1%)"), p.printer_preset);
    return _L("A specific printer");
}

wxString bed_text(double w, double d, double h)
{
    if (w <= 0 || d <= 0)
        return {};
    return h > 0 ? wxString::Format(wxString::FromUTF8("%g × %g × %g mm"), w, d, h) : wxString::Format(wxString::FromUTF8("%g × %g mm"), w, d);
}

class PrintersDialog : public KermitDialog
{
public:
    PrintersDialog(wxWindow* parent, int project_id) : KermitDialog(parent, _L("Project Printers")), m_project_id(project_id)
    {
        m_title = make_label(this, wxEmptyString, Label::Head_14);
        m_list  = make_list(this, wxSize(FromDIP(680), FromDIP(240)),
                            {{_L("Name"), FromDIP(160)}, {_L("Prints on"), FromDIP(240)}, {_L("Bed size"), FromDIP(140)},
                             {_L("Print host"), FromDIP(130)}});

        m_add    = make_button(this, _L("Add Printer") + dots, ButtonStyle::Confirm);
        m_remove = make_button(this, _L("Remove"));
        m_remove->SetStyle(ButtonStyle::Alert, ButtonType::Choice);
        m_actions = new wxBoxSizer(wxHORIZONTAL);
        m_actions->Add(m_add, 0);
        m_actions->AddStretchSpacer();
        m_actions->Add(m_remove, 0);
        m_read_only = make_label(this, _L("Only the owner and editors of the project can change its printers."), Label::Body_13);

        auto* content = new wxBoxSizer(wxVERTICAL);
        content->Add(m_title, 0, wxBOTTOM, FromDIP(8));
        content->Add(m_list, 1, wxEXPAND);
        content->Add(m_error, 0, wxEXPAND | wxTOP, FromDIP(6));
        content->Add(m_actions, 0, wxEXPAND | wxTOP, FromDIP(10));
        content->Add(m_read_only, 0, wxEXPAND | wxTOP, FromDIP(10));

        auto* buttons = new DialogButtons(this, {L("Close")});
        buttons->GetFIRST()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });
        m_add->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
            AddPrinterDialog dlg(this, m_project_id);
            if (dlg.ShowModal() == wxID_OK)
                reload();
        });
        m_remove->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { remove_selected(); });
        m_list->Bind(wxEVT_LIST_ITEM_SELECTED, [this](wxListEvent& e) { update_buttons(); e.Skip(); });
        m_list->Bind(wxEVT_LIST_ITEM_DESELECTED, [this](wxListEvent& e) { update_buttons(); e.Skip(); });

        m_sizer = new wxBoxSizer(wxVERTICAL);
        m_sizer->Add(content, 1, wxEXPAND | wxALL, FromDIP(16));
        m_sizer->Add(buttons, 0, wxEXPAND);
        m_sizer->Show(m_actions, false, true);
        m_read_only->Hide();
        finish(m_sizer);
        update_buttons();
        reload();
    }

private:
    const ProjectPrinter* selected() const
    {
        const long row = selected_row(m_list);
        return row >= 0 && size_t(row) < m_printers.size() ? &m_printers[size_t(row)] : nullptr;
    }

    void update_buttons() { m_remove->Enable(m_can_edit && selected() != nullptr); }

    void reload()
    {
        session().api().get(project_path(m_project_id), guarded([this](const Reply& r) {
            if (!r.ok)
                return set_error(from_u8(r.error));
            const std::string role = jstr(r.body, "role");
            m_can_edit             = role == "owner" || role == "editor";
            m_title->SetLabel(from_u8(jstr(jobj(r.body, "project"), "name")));
            m_list->DeleteAllItems();
            m_printers.clear();
            for (const Json& p : jarr(r.body, "printers")) {
                m_printers.push_back(ProjectPrinter::from_json(p));
                const ProjectPrinter& printer = m_printers.back();
                const long            row     = m_list->InsertItem(m_list->GetItemCount(), from_u8(printer.name));
                m_list->SetItem(row, 1, printer_target_text(printer));
                m_list->SetItem(row, 2, bed_text(printer.bed_width, printer.bed_depth, printer.bed_height));
                m_list->SetItem(row, 3, from_u8(printer.print_host));
            }
            m_sizer->Show(m_actions, m_can_edit, true);
            m_read_only->Show(!m_can_edit);
            update_buttons();
            relayout();
        }));
    }

    void remove_selected()
    {
        const ProjectPrinter* p = selected();
        if (!p || !m_can_edit)
            return;
        const int id = p->id;
        MessageDialog confirm(this,
                              // TRN %1% is the name of a printer of the project.
                              format_wxstr(_L("Remove the printer \"%1%\" from the project? Plates aimed at it are no longer "
                                              "assigned to a printer."),
                                           p->name),
                              _L("Remove Printer"), wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION);
        if (confirm.ShowModal() != wxID_YES)
            return;
        set_error({});
        session().api().del(project_path(m_project_id) + "/printers/" + std::to_string(id), guarded([this](const Reply& r) {
            if (!r.ok)
                set_error(from_u8(r.error));
            reload();
        }));
    }

    int                         m_project_id;
    bool                        m_can_edit = false;
    std::vector<ProjectPrinter> m_printers;
    Label*                      m_title     = nullptr;
    wxListCtrl*                 m_list      = nullptr;
    wxBoxSizer*                 m_sizer     = nullptr;
    wxBoxSizer*                 m_actions   = nullptr;
    Label*                      m_read_only = nullptr;
    Button*                     m_add       = nullptr;
    Button*                     m_remove    = nullptr;
};

// -- plate target ---------------------------------------------------------------------------------

class PlateTargetDialog : public KermitDialog
{
public:
    PlateTargetDialog(wxWindow* parent, int plate_index)
        // TRN %1% is the number of a plate.
        : KermitDialog(parent, format_wxstr(_L("Printer for Plate %1%"), plate_index + 1))
        , m_plate_index(plate_index)
        , m_printers(session().printers())
    {
        const int wide   = FromDIP(300);
        const int narrow = FromDIP(90);

        m_kind = make_choice(this, wide,
                             {_L("Not assigned"), _L("A project printer"), _L("Any printer of a model"), _L("Any printer of a type")});
        m_printer = make_choice(this, wide);
        for (const ProjectPrinter& p : m_printers)
            m_printer->Append(from_u8(p.name));
        m_model = make_choice(this, wide, {_L("Any model")});
        for (const std::string& model : models())
            m_model->Append(from_u8(model));
        m_type   = make_input(this, wide, {}, _L("Such as CoreXY 256"));
        m_width  = make_input(this, narrow);
        m_depth  = make_input(this, narrow);
        m_height = make_input(this, narrow);

        m_printer_label = make_label(this, _L("Printer"));
        m_model_label   = make_label(this, _L("Printer model"));
        m_type_label    = make_label(this, _L("Printer type"));

        auto* bed = new wxBoxSizer(wxHORIZONTAL);
        for (TextInput* input : {m_width, m_depth, m_height})
            bed->Add(input, 0, wxRIGHT, FromDIP(6));

        auto* grid = new wxFlexGridSizer(2, FromDIP(8), FromDIP(12));
        grid->AddGrowableCol(1);
        grid->Add(make_label(this, _L("Aim this plate at")), 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(m_kind, 0, wxEXPAND);
        grid->Add(m_printer_label, 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(m_printer, 0, wxEXPAND);
        grid->Add(m_model_label, 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(m_model, 0, wxEXPAND);
        grid->Add(m_type_label, 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(m_type, 0, wxEXPAND);
        grid->Add(make_label(this, _L("Bed width, depth and height (mm)")), 0, wxALIGN_CENTER_VERTICAL);
        grid->Add(bed, 0);

        auto* content = new wxBoxSizer(wxVERTICAL);
        content->Add(grid, 0, wxEXPAND);
        content->Add(m_error, 0, wxEXPAND | wxTOP, FromDIP(8));

        m_buttons = new DialogButtons(this, {"OK", "Cancel"});
        m_buttons->GetOK()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { submit(); });
        m_buttons->GetCANCEL()->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { EndModal(wxID_CANCEL); });

        m_kind->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e) {
            show_kind_rows();
            fill_bed();
            e.Skip();
        });
        m_printer->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e) {
            fill_bed();
            e.Skip();
        });
        m_model->Bind(wxEVT_COMBOBOX, [this](wxCommandEvent& e) {
            fill_bed();
            e.Skip();
        });

        auto* sizer = new wxBoxSizer(wxVERTICAL);
        sizer->Add(content, 1, wxEXPAND | wxALL, FromDIP(16));
        sizer->Add(m_buttons, 0, wxEXPAND);

        load_record();
        show_kind_rows();
        finish(sizer);

        const PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(m_plate_index);
        if (!session().in_project())
            disable(_L("Open a shared project to choose printers for its plates."));
        else if (!session().can_edit())
            disable(_L("Viewers cannot change the printer of a plate."));
        else if (!plate || !plate->kermit_plate_id())
            disable(_L("This plate is not shared with the project yet. Try again in a moment."));
    }

private:
    enum Kind { None, Printer, Model, Type };

    // Distinct printer models of the installed printer presets and of the project's printers.
    std::vector<std::string> models() const
    {
        std::set<std::string> out;
        for (const Preset* preset : visible_printer_presets())
            if (std::string model = config_string(preset->config, "printer_model"); !model.empty())
                out.insert(model);
        for (const ProjectPrinter& p : m_printers)
            if (!p.printer_model.empty())
                out.insert(p.printer_model);
        return {out.begin(), out.end()};
    }

    void load_record()
    {
        m_kind->SetSelection(None);
        if (!m_printers.empty())
            m_printer->SetSelection(0);
        m_model->SetSelection(0);

        PartPlate* plate = wxGetApp().plater()->get_partplate_list().get_plate(m_plate_index);
        const PlateRecord* record = plate ? session().record_of(*plate) : nullptr;
        if (!record)
            return;
        if (record->target_kind == "printer") {
            m_kind->SetSelection(Printer);
            for (size_t i = 0; i < m_printers.size(); ++i)
                if (record->printer_id && m_printers[i].id == *record->printer_id)
                    m_printer->SetSelection(int(i));
        } else if (record->target_kind == "model") {
            m_kind->SetSelection(Model);
            if (!record->target_value.empty()) {
                const wxString value = from_u8(record->target_value);
                int            index = m_model->FindString(value, true);
                if (index == wxNOT_FOUND)
                    index = m_model->Append(value);
                m_model->SetSelection(index);
            }
        } else if (record->target_kind == "type") {
            m_kind->SetSelection(Type);
            m_type->GetTextCtrl()->ChangeValue(from_u8(record->target_value));
        }
        m_width->GetTextCtrl()->ChangeValue(format_mm(record->bed_width));
        m_depth->GetTextCtrl()->ChangeValue(format_mm(record->bed_depth));
        m_height->GetTextCtrl()->ChangeValue(format_mm(record->bed_height));
    }

    void show_kind_rows()
    {
        const int kind = m_kind->GetSelection();
        m_printer_label->Show(kind == Printer);
        m_printer->Show(kind == Printer);
        m_model_label->Show(kind == Model);
        m_model->Show(kind == Model);
        m_type_label->Show(kind == Type);
        m_type->Show(kind == Type);
        if (GetSizer())
            relayout();
    }

    void set_bed(double w, double d, double h)
    {
        m_width->GetTextCtrl()->ChangeValue(format_mm(w));
        m_depth->GetTextCtrl()->ChangeValue(format_mm(d));
        m_height->GetTextCtrl()->ChangeValue(format_mm(h));
    }

    void fill_bed()
    {
        const int kind = m_kind->GetSelection();
        if (kind == Printer) {
            const int sel = m_printer->GetSelection();
            if (sel >= 0 && size_t(sel) < m_printers.size()) {
                const ProjectPrinter& p = m_printers[size_t(sel)];
                set_bed(p.bed_width, p.bed_depth, p.bed_height);
            }
        } else if (kind == Model && m_model->GetSelection() > 0) {
            const std::string model = into_u8(m_model->GetString(unsigned(m_model->GetSelection())));
            for (const Preset* preset : visible_printer_presets())
                if (config_string(preset->config, "printer_model") == model) {
                    const BedSize bed = bed_of(*preset);
                    set_bed(bed.width, bed.depth, bed.height);
                    return;
                }
            for (const ProjectPrinter& p : m_printers)
                if (p.printer_model == model && p.bed_width > 0) {
                    set_bed(p.bed_width, p.bed_depth, p.bed_height);
                    return;
                }
        }
    }

    void disable(const wxString& reason)
    {
        set_error(reason);
        m_buttons->GetOK()->Enable(false);
    }

    void submit()
    {
        const int          kind = m_kind->GetSelection();
        std::string        kind_name, value;
        std::optional<int> printer_id;
        if (kind == Printer) {
            const int sel = m_printer->GetSelection();
            if (sel < 0 || size_t(sel) >= m_printers.size())
                return set_error(_L("This project has no printers yet. Add them in Projects > Printers."));
            kind_name  = "printer";
            value      = m_printers[size_t(sel)].name;
            printer_id = m_printers[size_t(sel)].id;
        } else if (kind == Model) {
            kind_name = "model";
            if (m_model->GetSelection() > 0)
                value = into_u8(m_model->GetString(unsigned(m_model->GetSelection())));
        } else if (kind == Type) {
            kind_name = "type";
            value     = into_u8(input_text(m_type));
            if (value.empty())
                return set_error(_L("Enter the printer type."));
        }
        const std::optional<double> w = parse_mm(m_width->GetTextCtrl()->GetValue());
        const std::optional<double> d = parse_mm(m_depth->GetTextCtrl()->GetValue());
        const std::optional<double> h = parse_mm(m_height->GetTextCtrl()->GetValue());
        if (!w || !d || !h)
            return set_error(_L("The bed sizes must be positive numbers of millimetres."));
        session().set_plate_target(m_plate_index, kind_name, value, printer_id, *w, *d, *h);
        EndModal(wxID_OK);
    }

    int                         m_plate_index;
    std::vector<ProjectPrinter> m_printers;
    ::ComboBox*                 m_kind          = nullptr;
    ::ComboBox*                 m_printer       = nullptr;
    ::ComboBox*                 m_model         = nullptr;
    TextInput*                  m_type          = nullptr;
    TextInput*                  m_width         = nullptr;
    TextInput*                  m_depth         = nullptr;
    TextInput*                  m_height        = nullptr;
    Label*                      m_printer_label = nullptr;
    Label*                      m_model_label   = nullptr;
    Label*                      m_type_label    = nullptr;
    DialogButtons*              m_buttons       = nullptr;
};

} // namespace

// -- entry points ---------------------------------------------------------------------------------

bool show_sign_in_dialog(wxWindow* parent)
{
    SignInDialog dlg(parent);
    return dlg.ShowModal() == wxID_OK && session().signed_in();
}

void show_projects_dialog(wxWindow* parent)
{
    if (!session().signed_in() && !show_sign_in_dialog(parent))
        return;
    ProjectsDialog dlg(parent);
    dlg.ShowModal();
}

void show_members_dialog(wxWindow* parent, int project_id)
{
    MembersDialog dlg(parent, project_id);
    dlg.ShowModal();
}

void show_printers_dialog(wxWindow* parent, int project_id)
{
    PrintersDialog dlg(parent, project_id);
    dlg.ShowModal();
}

void show_plate_target_dialog(wxWindow* parent, int plate_index)
{
    PlateTargetDialog dlg(parent, plate_index);
    dlg.ShowModal();
}

wxMenu* create_projects_menu(wxWindow* frame)
{
    auto* menu = new wxMenu();
    append_menu_item(
        menu, wxID_ANY, _L("Projects") + dots, _L("Open, create and share collaborative projects"),
        [frame](wxCommandEvent&) { show_projects_dialog(frame); }, "", frame, [] { return true; }, frame);
    menu->AppendSeparator();
    append_menu_item(
        menu, wxID_ANY, _L("Sign In") + dots, _L("Sign in to a KermitSlicer server"),
        [frame](wxCommandEvent&) { show_sign_in_dialog(frame); }, "", frame, [] { return !session().signed_in(); }, frame);
    append_menu_item(
        menu, wxID_ANY, _L("Sign Out"), _L("Sign out of the KermitSlicer server"), [](wxCommandEvent&) { session().sign_out(); }, "",
        frame, [] { return session().signed_in(); }, frame);
    menu->AppendSeparator();
    append_menu_item(
        menu, wxID_ANY, _L("Leave Project"), _L("Stop working in the shared project and keep a local copy on the plater"),
        [](wxCommandEvent&) { session().leave_project(); }, "", frame, [] { return session().in_project(); }, frame);
    return menu;
}

}}} // namespace Slic3r::GUI::Kermit
