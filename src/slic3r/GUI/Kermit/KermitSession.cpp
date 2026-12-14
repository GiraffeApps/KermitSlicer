#include "KermitSession.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/BoundingBox.hpp"
#include "libslic3r/Geometry.hpp"
#include "libslic3r/Model.hpp"
#include "libslic3r/Preset.hpp"
#include "libslic3r/PresetBundle.hpp"
#include "libslic3r/Utils.hpp"
#include "libslic3r_version.h"

#include "slic3r/GUI/3DScene.hpp"
#include "slic3r/GUI/Camera.hpp"
#include "slic3r/GUI/CameraUtils.hpp"
#include "slic3r/GUI/GLCanvas3D.hpp"
#include "slic3r/GUI/GUI.hpp"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/ImGuiWrapper.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/GUI_ObjectList.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/Operations/ObjectOps.hpp"
#include "slic3r/GUI/Operations/Outcome.hpp"
#include "slic3r/GUI/PartPlate.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/GUI/Selection.hpp"
#include "slic3r/GUI/Tab.hpp"

#include <imgui/imgui.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <set>
#include <sstream>
#include <utility>

#include <boost/filesystem/operations.hpp>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <thread>
#include <wx/secretstore.h>
#include <wx/utils.h>

#ifdef _WIN32
#include <objbase.h>
#include <shellapi.h>
#endif

namespace Slic3r { namespace GUI { namespace Kermit {

namespace {

constexpr const char* CONFIG_SECTION = "kermit";
constexpr int         TICK_MS        = 33;   // cursor and preview rate, about 30 per second
constexpr int         DETECT_EVERY   = 3;    // look for finished edits every third tick
constexpr double      PUBLISH_DELAY  = 1.5;  // seconds of quiet after a structural edit before it is published

const std::pair<Preset::Type, const char*> CONFIG_SCOPES[] = {
    {Preset::TYPE_PRINT, "print"}, {Preset::TYPE_FILAMENT, "filament"}, {Preset::TYPE_PRINTER, "printer"}};

std::string json_str(const Json& j, const char* key)
{
    auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

double json_num(const Json& j, const char* key)
{
    auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : 0.;
}

std::optional<int> json_opt_int(const Json& j, const char* key)
{
    auto it = j.find(key);
    return it != j.end() && it->is_number_integer() ? std::optional<int>(it->get<int>()) : std::nullopt;
}

Json matrix_json(const Transform3d& t)
{
    Json m = Json::array();
    for (int i = 0; i < 16; ++i)
        m.push_back(t.data()[i]);
    return m;
}

std::optional<Transform3d> matrix_from_json(const Json& m)
{
    if (!m.is_array() || m.size() != 16)
        return std::nullopt;
    Transform3d t;
    for (int i = 0; i < 16; ++i) {
        if (!m[i].is_number())
            return std::nullopt;
        t.data()[i] = m[i].get<double>();
    }
    return t;
}

bool same_matrix(const Transform3d& a, const Transform3d& b) { return a.matrix().isApprox(b.matrix(), 1e-9); }

ImU32 color_of(const std::string& hex, int alpha = 255)
{
    unsigned r = 0x4c, g = 0x9a, b = 0xff;
    if (hex.size() == 7 && hex[0] == '#')
        std::sscanf(hex.c_str() + 1, "%02x%02x%02x", &r, &g, &b);
    return IM_COL32(r, g, b, alpha);
}

std::string secret_key(const std::string& server) { return "KermitSlicer/" + server; }

Plater* plater() { return wxGetApp().plater(); }

uint64_t config_stamp(const ModelConfig& config) { return config.timestamp(); }

const DynamicPrintConfig& edited_config(Preset::Type type)
{
    PresetBundle& bundle = *wxGetApp().preset_bundle;
    switch (type) {
    case Preset::TYPE_FILAMENT: return bundle.filaments.get_edited_preset().config;
    case Preset::TYPE_PRINTER: return bundle.printers.get_edited_preset().config;
    default: return bundle.prints.get_edited_preset().config;
    }
}

} // namespace

// -- data -----------------------------------------------------------------------------------------

User User::from_json(const Json& j)
{
    User u;
    if (!j.is_object())
        return u;
    u.id           = json_opt_int(j, "id").value_or(0);
    u.username     = json_str(j, "username");
    u.display_name = json_str(j, "display_name");
    u.color        = json_str(j, "color");
    u.provider     = json_str(j, "provider");
    return u;
}

ProjectPrinter ProjectPrinter::from_json(const Json& j)
{
    ProjectPrinter p;
    p.id             = json_opt_int(j, "id").value_or(0);
    p.name           = json_str(j, "name");
    p.target_kind    = json_str(j, "target_kind");
    p.printer_preset = json_str(j, "printer_preset");
    p.printer_model  = json_str(j, "printer_model");
    p.printer_type   = json_str(j, "printer_type");
    p.bed_width      = json_num(j, "bed_width");
    p.bed_depth      = json_num(j, "bed_depth");
    p.bed_height     = json_num(j, "bed_height");
    p.print_host     = json_str(j, "print_host");
    return p;
}

PlateRecord PlateRecord::from_json(const Json& j)
{
    PlateRecord p;
    p.id           = json_opt_int(j, "id").value_or(0);
    p.position     = json_opt_int(j, "position").value_or(0);
    p.name         = json_str(j, "name");
    p.target_kind  = json_str(j, "target_kind");
    p.target_value = json_str(j, "target_value");
    p.printer_id   = json_opt_int(j, "printer_id");
    p.bed_width    = json_num(j, "bed_width");
    p.bed_depth    = json_num(j, "bed_depth");
    p.bed_height   = json_num(j, "bed_height");
    p.printed      = j.value("printed", false);
    p.printed_by   = json_opt_int(j, "printed_by");
    p.printed_at   = json_str(j, "printed_at");
    return p;
}

std::string PlateRecord::target_label(const std::vector<ProjectPrinter>& printers) const
{
    if (target_kind == "printer") {
        for (const ProjectPrinter& p : printers)
            if (printer_id && p.id == *printer_id)
                return (boost::format(_u8L("Printer: %1%")) % p.name).str();
        return (boost::format(_u8L("Printer: %1%")) % target_value).str();
    }
    if (target_kind == "model")
        return (boost::format(_u8L("Printer model: %1%")) % (target_value.empty() ? _u8L("Any") : target_value)).str();
    if (target_kind == "type")
        return (boost::format(_u8L("Printer type: %1%")) % target_value).str();
    return {};
}

// -- lifetime -------------------------------------------------------------------------------------

Session& Session::get()
{
    static Session* instance = new Session(); // lives as long as the app; never destroyed during static teardown
    return *instance;
}

Session::Session() : m_socket(std::make_unique<Socket>())
{
    m_tick.SetOwner(this);
    m_reconnect.SetOwner(this);
    m_printsphere_poll.SetOwner(this);
    Bind(wxEVT_TIMER, &Session::on_tick, this, m_tick.GetId());
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) { if (in_project()) connect_socket(); }, m_reconnect.GetId());
    Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        if (m_ps_login_id.empty())
            return;
        Json body = {{"login_id", m_ps_login_id}, {"poll_secret", m_ps_poll_secret}};
        m_ps_api.post("/api/auth/" + m_ps_provider + "/poll", body, [this, generation = m_ps_generation](const Reply& r) {
            if (m_ps_login_id.empty() || generation != m_ps_generation)
                return;
            if (r.status == 202)
                return;
            BOOST_LOG_TRIVIAL(info) << "Kermit sign-in: finished, HTTP " << r.status << (r.ok ? "" : " " + r.error);
            m_printsphere_poll.Stop();
            m_ps_login_id.clear();
            auto done = std::move(m_ps_done);
            m_ps_done = nullptr;
            if (r.ok) {
                leave_project();
                m_api = m_ps_api;
                m_api.set_token(json_str(r.body, "token"));
                set_me(r.body["user"]);
                persist_login();
            }
            if (done)
                done(r.ok ? std::string() : r.error);
        });
    }, m_printsphere_poll.GetId());
}

void Session::notify(const std::string& text, bool error) const
{
    if (Plater* p = plater(); p && p->get_notification_manager())
        p->get_notification_manager()->push_notification(NotificationType::CustomNotification,
            error ? NotificationManager::NotificationLevel::ErrorNotificationLevel : NotificationManager::NotificationLevel::RegularNotificationLevel,
            text);
}

// -- sign-in --------------------------------------------------------------------------------------

void Session::set_me(const Json& user)
{
    m_me = User::from_json(user);
    publish_account();
}

void Session::publish_account() const
{
    Json message = {{"command", signed_in() ? "kermit_userlogin" : "kermit_useroffline"}};
    if (signed_in())
        message["data"] = {{"name", m_me.label()}, {"account", m_me.username}, {"server", m_api.server()}};
    wxGetApp().run_script(wxString::Format("window.postMessage(%s)", wxString::FromUTF8(message.dump())));
}

void Session::persist_login()
{
    AppConfig* cfg = wxGetApp().app_config;
    cfg->set(CONFIG_SECTION, "server", m_api.server());
    cfg->set(CONFIG_SECTION, "username", m_me.username);
    wxSecretStore store = wxSecretStore::GetDefault();
    wxString      err;
    if (store.IsOk(&err))
        store.Save(wxString::FromUTF8(secret_key(m_api.server())), wxString::FromUTF8(m_me.username),
                   wxSecretValue(wxString::FromUTF8(m_api.token())));
    else
        BOOST_LOG_TRIVIAL(warning) << "Kermit: no secret store, the sign-in is not remembered: " << err.ToUTF8();
}

void Session::restore()
{
    AppConfig* cfg = wxGetApp().app_config;
    m_api.set_server(cfg->get(CONFIG_SECTION, "server"));
    if (m_api.server().empty())
        return;
    wxSecretStore store = wxSecretStore::GetDefault();
    wxString      username;
    wxSecretValue secret;
    if (!store.IsOk() || !store.Load(wxString::FromUTF8(secret_key(m_api.server())), username, secret) || !secret.IsOk())
        return;
    m_api.set_token(secret.GetAsString().ToStdString());
    m_api.get("/api/me", [this](const Reply& r) {
        if (r.ok)
            set_me(r.body);
        else if (r.status == 401)
            m_api.set_token({});
    });
}

void Session::sign_in(const std::string& server, const std::string& username, const std::string& password, bool create_account,
                      std::function<void(const std::string&)> done)
{
    // The current sign-in stays until the new one succeeds.
    Api api;
    api.set_server(server);
    Json body = {{"username", username}, {"password", password}};
    if (create_account)
        body["display_name"] = username;
    api.post(create_account ? "/api/auth/register" : "/api/auth/login", body, [this, api, done](const Reply& r) {
        if (r.ok) {
            leave_project();
            m_api = api;
            m_api.set_token(json_str(r.body, "token"));
            set_me(r.body["user"]);
            persist_login();
        }
        done(r.ok ? std::string() : r.error);
    });
}

namespace {

// Opens `url` in the default browser without blocking the UI: on Windows, a browser that is
// starting up can hold ShellExecute for half a minute, during which the sign-in must keep polling.
void open_in_browser(const std::string& url)
{
    BOOST_LOG_TRIVIAL(info) << "Kermit sign-in: opening the browser";
#ifdef _WIN32
    std::thread([wurl = wxString::FromUTF8(url).ToStdWstring()] {
        const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        const auto    rc  = reinterpret_cast<INT_PTR>(ShellExecuteW(nullptr, L"open", wurl.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
        if (rc <= 32)
            BOOST_LOG_TRIVIAL(error) << "Kermit sign-in: could not open the browser (" << rc << ")";
        if (SUCCEEDED(com))
            CoUninitialize();
    }).detach();
#else
    if (!wxLaunchDefaultBrowser(wxString::FromUTF8(url)))
        BOOST_LOG_TRIVIAL(error) << "Kermit sign-in: could not open the browser";
#endif
}

} // namespace

void Session::reopen_browser_sign_in() const
{
    if (!m_ps_login_id.empty() && !m_ps_url.empty())
        open_in_browser(m_ps_url);
}

void Session::sign_in_browser(const std::string& server, const std::string& provider,
                              std::function<void(const std::string&)> on_code, std::function<void(const std::string&)> done)
{
    cancel_browser_sign_in();
    m_ps_api.set_server(server);
    m_ps_api.set_token({});
    m_ps_provider = provider;
    const int generation = ++m_ps_generation;
    m_ps_api.post("/api/auth/" + provider + "/start", Json::object(), [this, generation, on_code, done](const Reply& r) {
        if (generation != m_ps_generation)
            return; // cancelled while the request was out
        if (!r.ok) {
            BOOST_LOG_TRIVIAL(warning) << "Kermit sign-in: start failed: " << r.status << " " << r.error;
            done(r.status == 404 ? _u8L("This server does not offer this sign-in.") : r.error);
            return;
        }
        BOOST_LOG_TRIVIAL(info) << "Kermit sign-in: started with " << m_ps_provider;
        m_ps_login_id    = json_str(r.body, "login_id");
        m_ps_poll_secret = json_str(r.body, "poll_secret");
        m_ps_url         = json_str(r.body, "url");
        m_ps_done        = done;
        if (on_code)
            on_code(json_str(r.body, "code"));
        m_printsphere_poll.Start(1500);
        open_in_browser(m_ps_url);
    });
}

void Session::cancel_browser_sign_in()
{
    if (!m_ps_login_id.empty())
        BOOST_LOG_TRIVIAL(info) << "Kermit sign-in: cancelled";
    ++m_ps_generation;
    m_printsphere_poll.Stop();
    m_ps_login_id.clear();
    m_ps_done = nullptr;
}

void Session::shutdown()
{
    cancel_browser_sign_in();
    leave_project();
    m_tick.Stop();
    m_reconnect.Stop();
    m_socket->close();
}

void Session::sign_out()
{
    leave_project();
    wxSecretStore store = wxSecretStore::GetDefault();
    if (store.IsOk())
        store.Delete(wxString::FromUTF8(secret_key(m_api.server())));
    m_api.set_token({});
    m_me = User();
    publish_account();
}

// -- projects -------------------------------------------------------------------------------------

void Session::fetch_project_details(std::function<void()> then)
{
    const int id = m_project.id;
    m_api.get("/api/projects/" + std::to_string(id), [this, id, then](const Reply& r) {
        if (id != m_project.id)
            return;
        if (!r.ok) {
            notify(r.error, true);
            return;
        }
        const Json& p          = r.body["project"];
        m_project.name         = json_str(p, "name");
        m_project.description  = json_str(p, "description");
        m_project.file_version = json_opt_int(p, "file_version").value_or(0);
        m_project.role         = json_str(r.body, "role");
        apply_meta("members", r.body["members"]);
        apply_meta("printers", r.body["printers"]);
        apply_plate_records(r.body["plates"]);
        if (then)
            then();
    });
}

void Session::open_project(int project_id)
{
    leave_project();
    m_project.id = project_id;
    fetch_project_details([this] {
        wxGetApp().mainframe->SetTitle(wxString::FromUTF8(m_project.name) + " - KermitSlicer");
        if (m_project.file_version > 0)
            download_and_load(m_project.file_version, [this] { connect_socket(); });
        else {
            // A project nobody has published yet starts from what is on the plater.
            take_baseline();
            connect_socket();
            publish_file();
        }
    });
}

void Session::create_project(const std::string& name, const std::string& description)
{
    m_api.post("/api/projects", {{"name", name}, {"description", description}}, [this](const Reply& r) {
        if (!r.ok) {
            notify(r.error, true);
            return;
        }
        open_project(json_opt_int(r.body, "id").value_or(0));
    });
}

void Session::leave_project()
{
    if (!in_project())
        return;
    m_tick.Stop();
    m_reconnect.Stop();
    m_socket->close();
    m_connected = false;
    m_project   = ProjectInfo();
    m_peers.clear();
    m_printers.clear();
    m_plates.clear();
    m_members.clear();
    m_structure_dirty = false;
    if (Plater* p = plater()) {
        p->get_partplate_list().clear_plate_size_overrides();
        if (GLCanvas3D* canvas = p->get_view3D_canvas3D())
            canvas->set_as_dirty();
    }
}

const PlateRecord* Session::record_of(const PartPlate& plate) const
{
    auto it = m_plates.find(plate.kermit_plate_id());
    return it == m_plates.end() ? nullptr : &it->second;
}

const User* Session::user_by_id(int user_id) const
{
    if (user_id == m_me.id)
        return &m_me;
    for (const User& u : m_members)
        if (u.id == user_id)
            return &u;
    return nullptr;
}

void Session::set_plate_printed(int plate_index, bool printed)
{
    PartPlate* plate = plater()->get_partplate_list().get_plate(plate_index);
    if (!plate || !plate->kermit_plate_id())
        return;
    m_api.patch("/api/projects/" + std::to_string(m_project.id) + "/plates/" + std::to_string(plate->kermit_plate_id()),
                {{"printed", printed}}, [this](const Reply& r) { if (!r.ok) notify(r.error, true); });
}

void Session::set_plate_target(int plate_index, const std::string& kind, const std::string& value, std::optional<int> printer_id,
                               double bed_width, double bed_depth, double bed_height)
{
    PartPlate* plate = plater()->get_partplate_list().get_plate(plate_index);
    if (!plate || !plate->kermit_plate_id())
        return;
    Json body = {{"target_kind", kind.empty() ? Json(nullptr) : Json(kind)}, {"target_value", value},
                 {"printer_id", printer_id ? Json(*printer_id) : Json(nullptr)}};
    body["bed_width"]  = bed_width > 0 ? Json(bed_width) : Json(nullptr);
    body["bed_depth"]  = bed_depth > 0 ? Json(bed_depth) : Json(nullptr);
    body["bed_height"] = bed_height > 0 ? Json(bed_height) : Json(nullptr);
    m_api.patch("/api/projects/" + std::to_string(m_project.id) + "/plates/" + std::to_string(plate->kermit_plate_id()), body,
                [this](const Reply& r) { if (!r.ok) notify(r.error, true); });
}

void Session::add_printer(const ProjectPrinter& p, std::function<void(const std::string&)> done)
{
    Json body = {{"name", p.name}, {"target_kind", p.target_kind}, {"printer_preset", p.printer_preset},
                 {"printer_model", p.printer_model}, {"printer_type", p.printer_type}, {"print_host", p.print_host}};
    if (p.bed_width > 0) body["bed_width"] = p.bed_width;
    if (p.bed_depth > 0) body["bed_depth"] = p.bed_depth;
    if (p.bed_height > 0) body["bed_height"] = p.bed_height;
    m_api.post("/api/projects/" + std::to_string(m_project.id) + "/printers", body,
               [done](const Reply& r) { done(r.ok ? std::string() : r.error); });
}

void Session::remove_printer(int printer_id)
{
    m_api.del("/api/projects/" + std::to_string(m_project.id) + "/printers/" + std::to_string(printer_id),
              [this](const Reply& r) { if (!r.ok) notify(r.error, true); });
}

// -- realtime -------------------------------------------------------------------------------------

void Session::connect_socket()
{
    if (!in_project())
        return;
    const int project_id = m_project.id;
    auto      post_ui    = [](std::function<void()> fn) { wxGetApp().CallAfter(std::move(fn)); };
    m_socket->connect(
        m_api.socket_url(project_id),
        [this, post_ui, project_id] {
            post_ui([this, project_id] {
                if (project_id != m_project.id)
                    return;
                m_connected       = true;
                m_reconnect_delay = 1;
                send({{"type", "hello"}, {"client", std::string("KermitSlicer ") + SLIC3R_VERSION}});
            });
        },
        [this, post_ui, project_id](std::string text) {
            post_ui([this, project_id, text = std::move(text)] {
                if (project_id == m_project.id)
                    on_socket_message(text);
            });
        },
        [this, post_ui, project_id](int code, std::string reason) {
            post_ui([this, project_id, code, reason] {
                if (project_id == m_project.id)
                    on_socket_closed(code, reason);
            });
        });
    m_tick.Start(TICK_MS);
}

void Session::on_socket_closed(int code, const std::string& reason)
{
    m_connected = false;
    m_peers.clear();
    if (GLCanvas3D* canvas = plater()->get_view3D_canvas3D())
        canvas->set_as_dirty();
    if (code == 4401) {
        notify(_u8L("Your sign-in has expired. Sign in again to keep collaborating."), true);
        leave_project();
        return;
    }
    if (code == 4403 || code == 4404) {
        notify(code == 4404 ? _u8L("This project was deleted.") : _u8L("You are no longer a member of this project."), true);
        leave_project();
        return;
    }
    BOOST_LOG_TRIVIAL(info) << "Kermit: reconnecting in " << m_reconnect_delay << " s after " << code << " " << reason;
    m_reconnect.StartOnce(m_reconnect_delay * 1000);
    m_reconnect_delay = std::min(m_reconnect_delay * 2, 30);
}

void Session::send(const Json& frame)
{
    if (m_connected)
        m_socket->send(frame.dump());
}

void Session::send_op(Json op)
{
    send({{"type", "op"}, {"client_seq", ++m_client_seq}, {"file_version", m_project.file_version}, {"op", std::move(op)}});
}

void Session::on_socket_message(const std::string& text)
{
    const Json frame = Json::parse(text, nullptr, false);
    if (!frame.is_object())
        return;
    const std::string type = json_str(frame, "type");
    GLCanvas3D*       canvas = plater()->get_view3D_canvas3D();
    const auto        now    = std::chrono::steady_clock::now();

    auto peer_from_json = [now](const Json& j) {
        Peer p;
        p.session_id = json_str(j, "session_id");
        p.user       = User::from_json(j["user"]);
        p.last_seen  = now;
        const Json& c = j["cursor"];
        if (c.is_object() && c["pos"].is_array() && c["pos"].size() == 3) {
            p.has_cursor    = true;
            p.cursor_target = p.cursor_shown = Vec3d(c["pos"][0].get<double>(), c["pos"][1].get<double>(), c["pos"][2].get<double>());
        }
        if (j["selection"].is_array())
            for (const Json& o : j["selection"])
                if (o.is_number_integer())
                    p.selection.push_back(o.get<int>());
        return p;
    };

    if (type == "welcome") {
        m_session_id = json_str(frame["you"], "session_id");
        m_peers.clear();
        for (const Json& j : frame["peers"]) {
            Peer p = peer_from_json(j);
            m_peers[p.session_id] = p;
        }
        const int version = json_opt_int(frame, "file_version").value_or(0);
        auto replay = [this, state = frame["state"]] {
            ++m_applying_remote;
            for (const Json& entry : state)
                if (json_opt_int(entry, "file_version").value_or(-1) == m_project.file_version)
                    apply_op(entry["op"]);
            --m_applying_remote;
            take_baseline();
            m_sent_selection.clear();
        };
        if (version != m_project.file_version && version > 0)
            download_and_load(version, replay);
        else
            replay();
    } else if (type == "peer_join") {
        Peer p = peer_from_json(frame["peer"]);
        notify((boost::format(_u8L("%1% joined the project.")) % p.user.label()).str());
        m_peers[p.session_id] = p;
    } else if (type == "peer_leave") {
        auto it = m_peers.find(json_str(frame, "session_id"));
        if (it != m_peers.end()) {
            m_peers.erase(it);
            // A preview left behind by a drag that never finished goes back to the model's placement.
            if (canvas)
                canvas->reload_scene(true);
        }
    } else if (type == "cursor") {
        auto it = m_peers.find(json_str(frame, "session_id"));
        if (it != m_peers.end()) {
            const Json& pos = frame["pos"];
            it->second.last_seen = now;
            if (pos.is_array() && pos.size() == 3) {
                Vec3d target(pos[0].get<double>(), pos[1].get<double>(), pos[2].get<double>());
                if (!it->second.has_cursor)
                    it->second.cursor_shown = target;
                it->second.cursor_target = target;
                it->second.has_cursor    = true;
            } else
                it->second.has_cursor = false;
        }
    } else if (type == "selection") {
        auto it = m_peers.find(json_str(frame, "session_id"));
        if (it != m_peers.end()) {
            it->second.selection.clear();
            for (const Json& o : frame["objects"])
                if (o.is_number_integer())
                    it->second.selection.push_back(o.get<int>());
        }
    } else if (type == "preview") {
        if (json_opt_int(frame, "file_version").value_or(-1) == m_project.file_version)
            apply_preview(frame["objects"]);
    } else if (type == "op") {
        if (json_opt_int(frame, "file_version").value_or(-1) == m_project.file_version && !m_loading_file) {
            ++m_applying_remote;
            apply_op(frame["op"]);
            --m_applying_remote;
        }
    } else if (type == "nack") {
        BOOST_LOG_TRIVIAL(info) << "Kermit: edit refused: " << json_str(frame, "reason");
        if (json_str(frame, "reason").rfind("forbidden", 0) == 0)
            notify(_u8L("You can view this project but not edit it."), true);
    } else if (type == "meta") {
        apply_meta(json_str(frame, "kind"), frame["data"]);
    }
    if (canvas)
        canvas->set_as_dirty();
    wxWakeUpIdle();
}

void Session::apply_op(const Json& op)
{
    Model&            model = plater()->model();
    const std::string kind  = json_str(op, "kind");
    const int         obj   = json_opt_int(op, "object").value_or(-1);
    if (kind == "transform") {
        if (obj < 0 || obj >= int(model.objects.size()))
            return;
        ModelObject* mo = model.objects[obj];
        const Json&  instances = op["instances"];
        for (size_t i = 0; i < instances.size() && i < mo->instances.size(); ++i) {
            if (std::optional<Transform3d> t = matrix_from_json(instances[i])) {
                mo->instances[i]->set_transformation(Geometry::Transformation(*t));
                Ops::placed_instance(obj, int(i), false);
                if (size_t(obj) < m_base_transforms.size() && i < m_base_transforms[obj].size())
                    m_base_transforms[obj][i] = mo->instances[i]->get_matrix();
            }
        }
    } else if (kind == "config") {
        const std::string scope = json_str(op, "scope");
        for (const auto& [type, name] : CONFIG_SCOPES) {
            if (scope != name)
                continue;
            Tab* tab = wxGetApp().get_tab(type);
            if (!tab)
                return;
            std::vector<std::pair<std::string, std::string>> values;
            for (auto it = op["values"].begin(); it != op["values"].end(); ++it)
                if (it.value().is_string())
                    values.emplace_back(it.key(), it.value().get<std::string>());
            try {
                tab->apply_preset_config_values(values);
            } catch (const std::exception&) {
                // A setting this version does not know, or a value it refuses: keep the others.
                for (const auto& kv : values) {
                    try {
                        tab->apply_preset_config_value(kv.first, kv.second);
                    } catch (const std::exception& ex) {
                        BOOST_LOG_TRIVIAL(warning) << "Kermit: skipped setting " << kv.first << ": " << ex.what();
                    }
                }
            }
            m_base_presets[int(type)] = edited_config(type);
        }
    } else if (kind == "object_config") {
        if (obj < 0 || obj >= int(model.objects.size()))
            return;
        ModelObject*       mo = model.objects[obj];
        DynamicPrintConfig cfg;
        for (auto it = op["values"].begin(); it != op["values"].end(); ++it) {
            if (it.key() == "__clear__" || !it.value().is_string())
                continue;
            try {
                cfg.set_deserialize_strict(it.key(), it.value().get<std::string>());
            } catch (const std::exception& ex) {
                BOOST_LOG_TRIVIAL(warning) << "Kermit: skipped object setting " << it.key() << ": " << ex.what();
            }
        }
        mo->config.assign_config(std::move(cfg));
        wxGetApp().obj_list()->object_config_options_changed(ObjectVolumeID{mo, nullptr});
        plater()->changed_object(obj);
        if (size_t(obj) < m_base_object_config.size())
            m_base_object_config[obj] = config_stamp(mo->config);
    } else if (kind == "rename") {
        // Names travel with the project file; nothing to do for older clients that send this op.
    }
}

void Session::apply_preview(const Json& objects)
{
    GLCanvas3D* canvas = plater()->get_view3D_canvas3D();
    if (!canvas || !objects.is_array())
        return;
    const Selection& selection = canvas->get_selection();
    for (const Json& entry : objects) {
        const int obj = json_opt_int(entry, "object").value_or(-1);
        if (obj < 0 || (canvas->is_dragging() && selection.get_content().count(obj)))
            continue; // never fight the local user over an object they are dragging
        const Json& instances = entry["instances"];
        for (GLVolume* v : canvas->get_volumes().volumes) {
            if (v->object_idx() != obj || v->instance_idx() < 0 || v->instance_idx() >= int(instances.size()))
                continue;
            if (std::optional<Transform3d> t = matrix_from_json(instances[v->instance_idx()]))
                v->set_instance_transformation(*t);
        }
    }
}

void Session::apply_meta(const std::string& kind, const Json& data)
{
    if (kind == "members") {
        m_members.clear();
        for (const Json& m : data)
            m_members.push_back(User::from_json(m["user"]));
        for (const Json& m : data)
            if (json_opt_int(m, "user_id").value_or(0) == m_me.id)
                m_project.role = json_str(m, "role");
    } else if (kind == "printers") {
        m_printers.clear();
        for (const Json& p : data)
            m_printers.push_back(ProjectPrinter::from_json(p));
    } else if (kind == "plates") {
        apply_plate_records(data);
    } else if (kind == "project") {
        if (data.value("deleted", false))
            return; // the socket closes with 4404 next
        m_project.name        = json_str(data, "name");
        m_project.description = json_str(data, "description");
    } else if (kind == "file") {
        const int version = json_opt_int(data, "version").value_or(0);
        if (version > m_project.file_version && !m_publishing)
            download_and_load(version, nullptr);
    }
}

void Session::apply_plate_records(const Json& list)
{
    m_plates.clear();
    for (const Json& j : list) {
        PlateRecord r = PlateRecord::from_json(j);
        m_plates[r.id] = r;
    }
    // Each plate takes the bed size of the printer it is aimed at.
    PartPlateList& plates  = plater()->get_partplate_list();
    bool           changed = false;
    for (int i = 0; i < plates.get_plate_count(); ++i) {
        const PlateRecord* r = record_of(*plates.get_plate(i));
        changed |= plates.set_plate_size_override(i, r ? r->bed_width : 0., r ? r->bed_depth : 0.);
    }
    if (changed)
        plates.apply_plate_size_overrides();
    if (GLCanvas3D* canvas = plater()->get_view3D_canvas3D())
        canvas->set_as_dirty();
}

// -- project file ---------------------------------------------------------------------------------

void Session::download_and_load(int version, std::function<void()> then)
{
    if (m_loading_file)
        return;
    m_loading_file = true;
    const int                     project_id = m_project.id;
    // Named after the project, as the window title and G-code file names take the project file's name.
    const boost::filesystem::path dir = boost::filesystem::temp_directory_path() /
                                        ("kermit-" + std::to_string(project_id) + "-" + std::to_string(version));
    boost::system::error_code mkdir_ec;
    boost::filesystem::create_directories(dir, mkdir_ec);
    std::string file_name = m_project.name;
    for (char& c : file_name)
        if (std::string("<>:\"/\\|?*").find(c) != std::string::npos || (unsigned char) c < 32)
            c = '_';
    const boost::filesystem::path path = dir / ((file_name.empty() ? std::string("project") : file_name) + ".3mf");
    m_api.download("/api/projects/" + std::to_string(project_id) + "/file", path, [this, project_id, version, path, then](const Reply& r) {
        if (project_id != m_project.id || !r.ok) {
            m_loading_file = false;
            if (!r.ok && project_id == m_project.id)
                notify(r.error, true);
            return;
        }
        Plater* p = plater();
        ++m_applying_remote;
        if (p->is_project_dirty())
            p->new_project(Ops::Prompts::Skip, /*silent=*/true);
        if (wxGetApp().has_current_preset_changes())
            wxGetApp().discard_current_preset_changes();
        // Silently: a project started from an empty plater has no objects, which is no reason to warn. A silent
        // load leaves the project's name alone, so it is named after the file here.
        p->load_project(from_path(path), "<silence>");
        p->set_project_filename(from_path(path));
        --m_applying_remote;
        m_project.file_version = version;
        apply_plate_records(Json::array()); // positions are re-read below
        // Edits are not looked for until the loaded file is the baseline.
        fetch_project_details([this, then] {
            take_baseline();
            m_loading_file = false;
            if (then)
                then();
        });
        boost::system::error_code ec;
        boost::filesystem::remove_all(path.parent_path(), ec);
    });
}

void Session::schedule_publish()
{
    m_structure_dirty      = true;
    m_structure_changed_at = std::chrono::steady_clock::now();
}

// Gives every local plate a server record, in plate order, and drops records of plates that are gone.
void Session::sync_plate_records(std::function<void()> then)
{
    PartPlateList&   plates = plater()->get_partplate_list();
    const std::string base  = "/api/projects/" + std::to_string(m_project.id) + "/plates";
    auto             pending = std::make_shared<int>(1);
    auto             finish  = [pending, then] { if (--*pending == 0 && then) then(); };
    std::set<int>    kept;
    for (int i = 0; i < plates.get_plate_count(); ++i) {
        PartPlate* plate = plates.get_plate(i);
        auto       it    = m_plates.find(plate->kermit_plate_id());
        if (it == m_plates.end()) {
            ++*pending;
            m_api.post(base, {{"position", i}, {"name", plate->get_plate_name().empty() ? Json(nullptr) : Json(plate->get_plate_name())}},
                       [this, i, finish](const Reply& r) {
                           PartPlateList& plates = plater()->get_partplate_list();
                           if (r.ok && i < plates.get_plate_count())
                               plates.get_plate(i)->set_kermit_plate_id(json_opt_int(r.body, "id").value_or(0));
                           finish();
                       });
            continue;
        }
        kept.insert(it->first);
        if (it->second.position != i || it->second.name != plate->get_plate_name()) {
            ++*pending;
            m_api.patch(base + "/" + std::to_string(it->first), {{"position", i}, {"name", plate->get_plate_name()}},
                        [finish](const Reply&) { finish(); });
        }
    }
    for (const auto& [id, record] : m_plates)
        if (!kept.count(id)) {
            ++*pending;
            m_api.del(base + "/" + std::to_string(id), [finish](const Reply&) { finish(); });
        }
    finish();
}

void Session::publish_file()
{
    if (!in_project() || m_publishing || m_loading_file || !can_edit())
        return;
    m_publishing      = true;
    m_structure_dirty = false;
    const int project_id = m_project.id;
    sync_plate_records([this, project_id] {
        if (project_id != m_project.id) {
            m_publishing = false;
            return;
        }
        const boost::filesystem::path path =
            boost::filesystem::temp_directory_path() / ("kermit-upload-" + std::to_string(project_id) + ".3mf");
        if (!plater()->export_3mf_copy(path)) {
            m_publishing = false;
            notify(_u8L("Could not save the project for sharing."), true);
            return;
        }
        const std::string signature = structure_signature();
        m_api.upload("/api/projects/" + std::to_string(project_id) + "/file", path, m_project.file_version,
                     [this, project_id, path, signature](const Reply& r) {
                         m_publishing = false;
                         boost::system::error_code ec;
                         boost::filesystem::remove(path, ec);
                         if (project_id != m_project.id)
                             return;
                         if (r.ok) {
                             m_project.file_version = json_opt_int(r.body, "version").value_or(m_project.file_version + 1);
                             // Placements and settings are in the published file, so everyone starts from it.
                             take_baseline();
                             m_base_structure = signature;
                         } else if (r.status == 409) {
                             notify(_u8L("Someone else changed the project at the same time. Loading their version."), true);
                             download_and_load(json_opt_int(r.body, "version").value_or(0), nullptr);
                         } else
                             notify(r.error, true);
                     });
    });
}

// -- change detection -----------------------------------------------------------------------------

std::string Session::structure_signature() const
{
    std::ostringstream s;
    const Model&       model = plater()->model();
    s << model.objects.size() << ';';
    for (const ModelObject* o : model.objects) {
        s << o->id().id << ':' << o->name << ':' << o->instances.size() << ':';
        for (const ModelVolume* v : o->volumes)
            s << v->id().id << ',' << v->name << ',' << v->mesh().its.indices.size() << ',';
        s << ';';
    }
    PartPlateList& plates = plater()->get_partplate_list();
    s << "|plates:" << plates.get_plate_count() << ';';
    for (int i = 0; i < plates.get_plate_count(); ++i)
        s << plates.get_plate(i)->get_plate_name() << ';';
    return s.str();
}

void Session::take_baseline()
{
    const Model& model = plater()->model();
    m_base_transforms.assign(model.objects.size(), {});
    m_base_object_config.assign(model.objects.size(), 0);
    for (size_t o = 0; o < model.objects.size(); ++o) {
        for (const ModelInstance* inst : model.objects[o]->instances)
            m_base_transforms[o].push_back(inst->get_matrix());
        m_base_object_config[o] = config_stamp(model.objects[o]->config);
    }
    for (const auto& [type, name] : CONFIG_SCOPES)
        m_base_presets[int(type)] = edited_config(type);
    m_base_structure  = structure_signature();
    m_structure_dirty = false;
}

void Session::detect_local_changes()
{
    if (m_loading_file || m_publishing || applying_remote() || !can_edit())
        return;
    const std::string structure = structure_signature();
    if (structure != m_base_structure) {
        if (!m_structure_dirty || structure != m_base_structure)
            schedule_publish();
        m_base_structure = structure;
    }
    if (m_structure_dirty) {
        const double quiet = std::chrono::duration<double>(std::chrono::steady_clock::now() - m_structure_changed_at).count();
        if (quiet >= PUBLISH_DELAY)
            publish_file();
        return; // per-object edits travel in the published file
    }

    const Model& model = plater()->model();
    if (model.objects.size() != m_base_transforms.size())
        return;
    for (size_t o = 0; o < model.objects.size(); ++o) {
        const ModelObject* mo = model.objects[o];
        if (mo->instances.size() != m_base_transforms[o].size())
            continue;
        bool moved = false;
        for (size_t i = 0; i < mo->instances.size(); ++i)
            moved |= !same_matrix(mo->instances[i]->get_matrix(), m_base_transforms[o][i]);
        if (moved) {
            Json instances = Json::array();
            for (size_t i = 0; i < mo->instances.size(); ++i) {
                m_base_transforms[o][i] = mo->instances[i]->get_matrix();
                instances.push_back(matrix_json(m_base_transforms[o][i]));
            }
            send_op({{"kind", "transform"}, {"object", int(o)}, {"instances", std::move(instances)}});
        }
        if (config_stamp(mo->config) != m_base_object_config[o]) {
            m_base_object_config[o] = config_stamp(mo->config);
            Json values             = Json::object();
            for (const std::string& key : mo->config.keys())
                values[key] = mo->config.get().opt_serialize(key);
            if (values.empty())
                values["__clear__"] = "1";
            send_op({{"kind", "object_config"}, {"object", int(o)}, {"values", std::move(values)}});
        }
    }

    for (const auto& [type, scope] : CONFIG_SCOPES) {
        const DynamicPrintConfig& now  = edited_config(type);
        DynamicPrintConfig&       base = m_base_presets[int(type)];
        const t_config_option_keys diff = now.diff(base);
        if (diff.empty())
            continue;
        Json values = Json::object();
        for (const std::string& key : diff)
            if (now.has(key))
                values[key] = now.opt_serialize(key);
        base = now;
        if (!values.empty())
            send_op({{"kind", "config"}, {"scope", scope}, {"values", std::move(values)}});
    }
}

void Session::send_cursor_and_preview()
{
    GLCanvas3D* canvas = plater()->get_view3D_canvas3D();
    if (!canvas)
        return;
    const auto now = std::chrono::steady_clock::now();
    if (now - m_last_cursor_sent < std::chrono::milliseconds(TICK_MS - 3))
        return;

    if (m_cursor_dirty) {
        m_cursor_dirty = false;
        Json pos       = m_cursor_inside ? Json::array({m_cursor_world.x(), m_cursor_world.y(), m_cursor_world.z()}) : Json(nullptr);
        const int plate = plater()->get_partplate_list().get_curr_plate_index();
        send({{"type", "cursor"}, {"pos", pos}, {"plate", plate}});
        m_last_cursor_sent = now;
    }

    const Selection& selection = canvas->get_selection();
    std::vector<int> selected;
    for (const auto& [obj, instances] : selection.get_content())
        selected.push_back(obj);
    if (selected != m_sent_selection) {
        m_sent_selection = selected;
        send({{"type", "selection"}, {"objects", selected}});
    }

    // While the local user drags, others see the objects move with them.
    const bool dragging = canvas->is_dragging() && can_edit();
    if (dragging) {
        std::map<int, std::map<int, Transform3d>> moving;
        for (unsigned int idx : selection.get_volume_idxs()) {
            const GLVolume* v = selection.get_volume(idx);
            if (v && v->object_idx() >= 0 && v->instance_idx() >= 0)
                moving[v->object_idx()][v->instance_idx()] = v->get_instance_transformation().get_matrix();
        }
        const Model& model   = plater()->model();
        Json         objects = Json::array();
        for (const auto& [obj, inst] : moving) {
            if (obj >= int(model.objects.size()))
                continue;
            Json instances = Json::array();
            for (size_t i = 0; i < model.objects[obj]->instances.size(); ++i) {
                auto it = inst.find(int(i));
                instances.push_back(matrix_json(it != inst.end() ? it->second : model.objects[obj]->instances[i]->get_matrix()));
            }
            objects.push_back({{"object", obj}, {"instances", std::move(instances)}});
            if (objects.size() >= 64)
                break;
        }
        if (!objects.empty())
            send({{"type", "preview"}, {"objects", std::move(objects)}});
    }
    m_was_dragging = dragging;
}

void Session::on_tick(wxTimerEvent&)
{
    if (!in_project() || !plater())
        return;
    static int ticks = 0;
    if (m_connected)
        send_cursor_and_preview();
    GLCanvas3D* canvas = plater()->get_view3D_canvas3D();
    if (++ticks % DETECT_EVERY == 0 && m_connected && canvas && !canvas->is_dragging())
        detect_local_changes();
    // Keep the ping inside the server's idle window.
    static auto last_ping = std::chrono::steady_clock::now();
    if (std::chrono::steady_clock::now() - last_ping > std::chrono::seconds(20)) {
        last_ping = std::chrono::steady_clock::now();
        send({{"type", "ping"}});
    }
}

void Session::on_canvas_mouse(GLCanvas3D& canvas, const Point& mouse_pos, bool inside)
{
    if (!in_project() || &canvas != plater()->get_view3D_canvas3D())
        return;
    if (inside) {
        const Vec3d world = canvas.mouse_to_bed(mouse_pos);
        if (!std::isfinite(world.x()) || !std::isfinite(world.y()))
            return;
        m_cursor_world = world;
    }
    m_cursor_inside = inside;
    m_cursor_dirty  = true;
}

// -- presence rendering ---------------------------------------------------------------------------

void Session::render_presence(GLCanvas3D& canvas)
{
    if (!in_project() || &canvas != plater()->get_view3D_canvas3D())
        return;
    const Camera& camera = plater()->get_camera();
    ImDrawList*   draw   = ImGui::GetForegroundDrawList();
    const auto    now    = std::chrono::steady_clock::now();
    const double  dt     = std::clamp(std::chrono::duration<double>(now - m_last_frame).count(), 0., 0.1);
    m_last_frame         = now;
    const Size    size   = canvas.get_canvas_size();
    const float   scale  = wxGetApp().imgui()->get_style_scaling();
    bool          animating = false;

    auto project = [&camera](const Vec3d& p) {
        const Point s = CameraUtils::project(camera, p);
        return ImVec2(float(s.x()), float(s.y()));
    };
    auto on_screen = [&size](const ImVec2& p) {
        return p.x > -50 && p.y > -50 && p.x < size.get_width() + 50 && p.y < size.get_height() + 50;
    };
    auto label = [&](ImVec2 at, const std::string& text, ImU32 bg) {
        const ImVec2 pad(6 * scale, 3 * scale);
        const ImVec2 ts = ImGui::CalcTextSize(text.c_str());
        draw->AddRectFilled(at, ImVec2(at.x + ts.x + 2 * pad.x, at.y + ts.y + 2 * pad.y), bg, 6 * scale);
        draw->AddText(ImVec2(at.x + pad.x, at.y + pad.y), IM_COL32_WHITE, text.c_str());
    };

    const Model& model = plater()->model();
    for (auto& [sid, peer] : m_peers) {
        const ImU32 color = color_of(peer.user.color);

        // Objects this person has selected: a box around each instance in their color.
        for (int obj : peer.selection) {
            if (obj < 0 || obj >= int(model.objects.size()))
                continue;
            for (size_t i = 0; i < model.objects[obj]->instances.size(); ++i) {
                BoundingBoxf3 bb;
                for (const GLVolume* v : canvas.get_volumes().volumes)
                    if (v->object_idx() == obj && v->instance_idx() == int(i) && !v->is_modifier)
                        bb.merge(v->transformed_convex_hull_bounding_box());
                if (!bb.defined)
                    continue;
                ImVec2 c[8];
                for (int k = 0; k < 8; ++k)
                    c[k] = project(Vec3d(k & 1 ? bb.max.x() : bb.min.x(), k & 2 ? bb.max.y() : bb.min.y(), k & 4 ? bb.max.z() : bb.min.z()));
                static const int edges[12][2] = {{0, 1}, {2, 3}, {4, 5}, {6, 7}, {0, 2}, {1, 3}, {4, 6}, {5, 7}, {0, 4}, {1, 5}, {2, 6}, {3, 7}};
                for (const auto& e : edges)
                    draw->AddLine(c[e[0]], c[e[1]], color, 2.f * scale);
                if (i == 0) {
                    ImVec2 top = c[6];
                    for (const ImVec2& p : c)
                        if (p.y < top.y)
                            top = p;
                    label(ImVec2(top.x, top.y - 24 * scale), peer.user.label(), color_of(peer.user.color, 220));
                }
            }
        }

        // The pointer: an arrow that glides to each new sample.
        if (!peer.has_cursor)
            continue;
        const Vec3d delta = peer.cursor_target - peer.cursor_shown;
        peer.cursor_shown += delta * (1. - std::exp(-dt * 18.));
        if (delta.norm() > 0.05)
            animating = true;
        const ImVec2 tip = project(peer.cursor_shown);
        if (!on_screen(tip))
            continue;
        auto at = [&](float x, float y) { return ImVec2(tip.x + x * scale, tip.y + y * scale); };
        const ImVec2 outline[] = {at(0, 0), at(0, 18), at(4.5f, 14), at(8, 21), at(11, 19.5f), at(7.5f, 12.5f), at(13, 12.5f)};
        draw->AddTriangleFilled(at(0, 0), at(0, 18), at(13, 12.5f), color);
        draw->AddQuadFilled(at(4.5f, 14), at(7.5f, 12.5f), at(11, 19.5f), at(8, 21), color);
        draw->AddPolyline(outline, 7, IM_COL32_WHITE, ImDrawFlags_Closed, 1.5f * scale);
        label(at(14, 18), peer.user.label(), color);
    }

    // Plate status: who printed a plate and which printer it is meant for.
    PartPlateList& plates = plater()->get_partplate_list();
    for (int i = 0; i < plates.get_plate_count(); ++i) {
        PartPlate*         plate = plates.get_plate(i);
        const PlateRecord* r     = record_of(*plate);
        if (!r)
            continue;
        const BoundingBoxf3& bb = plate->get_bounding_box();
        ImVec2 at = project(Vec3d(bb.min.x(), bb.min.y(), 0));
        if (!on_screen(at))
            continue;
        at.y += 8 * scale;
        const std::string target = r->target_label(m_printers);
        if (!target.empty()) {
            label(at, target, IM_COL32(60, 60, 70, 220));
            at.y += 26 * scale;
        }
        if (r->printed) {
            const User* by = r->printed_by ? user_by_id(*r->printed_by) : nullptr;
            label(at, by ? (boost::format(_u8L("Printed by %1%")) % by->label()).str() : _u8L("Printed"), IM_COL32(40, 160, 90, 235));
        }
    }

    if (animating)
        canvas.schedule_extra_frame(16);
}

}}} // namespace Slic3r::GUI::Kermit
