#include "KermitFilaments.hpp"

#include "KermitApi.hpp"
#include "KermitSession.hpp"
#include "slic3r/GUI/DeviceCore/DevFilaSystem.h"
#include "slic3r/GUI/DeviceCore/DevManager.h"
#include "slic3r/GUI/DeviceManager.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/Widgets/WebView.hpp"

#include <cstdlib>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <boost/log/trivial.hpp>
#include <nlohmann/json.hpp>
#include <wx/sizer.h>
#include <wx/webview.h>

namespace Slic3r { namespace GUI { namespace Kermit {

namespace {

constexpr int SYNC_INTERVAL_MS = 60 * 1000;

// The slot name Bambu Studio shows: AMS units A-D with trays 1-4, AMS HT units as HTA, HTB..., and the
// external spool holders as Ext (main) and Ext2 (the second nozzle's).
std::string slot_name(const std::string& ams_id, const std::string& tray_id)
{
    const int ams  = std::atoi(ams_id.c_str());
    const int tray = std::atoi(tray_id.c_str());
    if (ams == 255 || ams == 254)
        return ams == 255 ? "Ext" : "Ext2";
    if (ams >= 128)
        return "HT" + std::string(1, char('A' + (ams - 128) % 26));
    return std::string(1, char('A' + ams % 26)) + std::to_string(tray + 1);
}

Json tray_json(const std::string& slot, const DevAmsTray& tray)
{
    Json t = {{"slot", slot},
              {"type", tray.is_exists ? tray.m_fila_type : ""},
              {"setting_id", tray.is_exists ? tray.setting_id : ""},
              {"color", tray.is_exists ? tray.color : ""},
              {"uuid", tray.is_exists ? tray.uuid : ""},
              {"remain", -1},
              {"weight", 0}};
    // Only Bambu Lab RFID spools report what is left, and only when the printer measures it.
    if (tray.is_exists && DevFilaSystem::IsBBL_Filament(tray.tag_uid) && tray.remain >= 0 && tray.remain <= 100) {
        const double weight = std::atof(tray.weight.c_str());
        if (weight > 0) {
            t["remain"] = tray.remain;
            t["weight"] = weight;
        }
    }
    return t;
}

// What this slicer knows of each printer's AMS trays, or an empty list.
Json printers_json()
{
    Json printers = Json::array();
    DeviceManager* dev = wxGetApp().getDeviceManager();
    if (dev == nullptr)
        return printers;
    for (const auto& [dev_id, obj] : dev->get_my_machine_list()) {
        if (obj == nullptr || !obj->is_online())
            continue;
        Json trays = Json::array();
        if (std::shared_ptr<DevFilaSystem> fila = obj->GetFilaSystem()) {
            for (const auto& [ams_id, ams] : fila->GetAmsList()) {
                if (ams == nullptr)
                    continue;
                for (const auto& [tray_id, tray] : ams->GetTrays())
                    if (tray != nullptr)
                        trays.push_back(tray_json(slot_name(ams_id, tray_id), *tray));
            }
        }
        for (const DevAmsTray& tray : obj->vt_slot)
            trays.push_back(tray_json(slot_name(tray.id, "0"), tray));
        if (trays.empty())
            continue; // never heard its trays (not subscribed): leave what the server has
        printers.push_back({{"dev_id", dev_id},
                            {"name", obj->get_dev_name()},
                            {"model", obj->get_printer_type_display_str().ToUTF8().data()},
                            {"trays", trays}});
    }
    return printers;
}

void subscribe_all_printers(bool on)
{
    DeviceManager* dev = wxGetApp().getDeviceManager();
    if (dev == nullptr || wxGetApp().getAgent() == nullptr)
        return;
    std::vector<std::string> ids;
    if (on)
        for (const auto& [dev_id, obj] : dev->get_my_machine_list())
            if (obj != nullptr && !obj->is_lan_mode_printer())
                ids.push_back(dev_id);
    dev->subscribe_device_list(ids);
}

const char* SIGNED_OUT_PAGE = R"(<!DOCTYPE html><html><head><meta charset="utf-8"><style>
body{font-family:system-ui,"Segoe UI",sans-serif;color:#1d2a1d;background:#f4f6f3;display:flex;align-items:center;
justify-content:center;height:90vh;margin:0;text-align:center}@media(prefers-color-scheme:dark){body{background:#151a16;color:#e6ece5}}
h2{margin:0 0 .5rem}</style></head><body><div><h2>%s</h2><p>%s</p></div></body></html>)";

} // namespace

// -- FilamentsPanel ----------------------------------------------------------------------------------

FilamentsPanel::FilamentsPanel(wxWindow* parent) : wxPanel(parent, wxID_ANY)
{
    auto* sizer = new wxBoxSizer(wxVERTICAL);
    m_browser   = WebView::CreateWebView(this, "");
    if (m_browser != nullptr)
        sizer->Add(m_browser, 1, wxEXPAND);
    SetSizer(sizer);
}

FilamentsPanel::~FilamentsPanel() { subscribe_all_printers(false); }

std::string FilamentsPanel::page_url() const
{
    Session& session = Session::get();
    if (!session.signed_in())
        return {};
    const Api& api = session.api();
    return api.server() + "/m/?embed=1#token=" + Api::url_escape(api.token());
}

void FilamentsPanel::load()
{
    if (m_browser == nullptr)
        return;
    const std::string url = page_url();
    if (url == m_loaded && !m_loaded.empty())
        return;
    m_loaded = url;
    if (url.empty()) {
        m_browser->SetPage(wxString::Format(SIGNED_OUT_PAGE, _L("Sign in to track filaments"),
                                            _L("Sign in from the Home tab, then open Filaments again.")),
                           "");
    } else {
        m_browser->LoadURL(wxString::FromUTF8(url));
    }
}

bool FilamentsPanel::Show(bool show)
{
    const bool changed = wxPanel::Show(show);
    if (show) {
        load();
        subscribe_all_printers(true);
        FilamentSync::get().sync_soon(8000); // once the printers have answered the subscription
    } else {
        subscribe_all_printers(false);
    }
    return changed;
}

void FilamentsPanel::account_changed()
{
    if (IsShownOnScreen())
        load();
    else
        m_loaded.clear(); // loaded again when shown
}

// -- FilamentSync ------------------------------------------------------------------------------------

FilamentSync& FilamentSync::get()
{
    static FilamentSync* instance = new FilamentSync(); // lives as long as the app; never destroyed after wx
    return *instance;
}

FilamentSync::FilamentSync()
{
    m_timer.SetOwner(this);
    m_soon.SetOwner(this);
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { sync(); });
}

void FilamentSync::account_changed()
{
    if (Session::get().signed_in()) {
        m_timer.Start(SYNC_INTERVAL_MS);
        sync_soon(5000);
    } else {
        stop();
    }
}

void FilamentSync::sync_soon(int ms)
{
    if (Session::get().signed_in())
        m_soon.StartOnce(ms);
}

void FilamentSync::stop()
{
    m_timer.Stop();
    m_soon.Stop();
}

void FilamentSync::sync()
{
    if (m_busy || !Session::get().signed_in())
        return;
    Json printers = printers_json();
    if (printers.empty())
        return;
    m_busy = true;
    Session::get().api().post("/api/filaments/printers/sync", {{"printers", printers}}, [this](const Reply& r) {
        m_busy = false;
        if (!r.ok)
            BOOST_LOG_TRIVIAL(warning) << "Kermit: filament sync failed: " << r.error;
    });
}

void on_account_changed()
{
    FilamentSync::get().account_changed();
    if (FilamentsPanel* panel = FilamentsPanel::if_built())
        panel->account_changed();
}

}}} // namespace Slic3r::GUI::Kermit
