#pragma once

#include "KermitApi.hpp"
#include "KermitSocket.hpp"

#include "libslic3r/Point.hpp"
#include "libslic3r/PrintConfig.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <wx/event.h>
#include <wx/timer.h>

namespace Slic3r {
class ModelObject;
namespace GUI {
class GLCanvas3D;
class PartPlate;
namespace Kermit {

struct User
{
    int         id = 0;
    std::string username;
    std::string display_name;
    std::string color; // #rrggbb
    std::string provider;

    static User from_json(const Json& j);
    std::string label() const { return display_name.empty() ? username : display_name; }
};

// A printer the project prints on: a specific machine, any printer of a model, or any printer of a type.
struct ProjectPrinter
{
    int         id = 0;
    std::string name;
    std::string target_kind; // printer | model | type
    std::string printer_preset;
    std::string printer_model;
    std::string printer_type;
    double      bed_width = 0, bed_depth = 0, bed_height = 0;
    std::string print_host;

    static ProjectPrinter from_json(const Json& j);
};

// The server's record of one plate, matched to a local plate by the id stored in the project file.
struct PlateRecord
{
    int                       id       = 0;
    int                       position = 0;
    std::string               name;
    std::string               target_kind; // printer | model | type, empty when unassigned
    std::string               target_value;
    std::optional<int>        printer_id;
    double                    bed_width = 0, bed_depth = 0, bed_height = 0;
    bool                      printed = false;
    std::optional<int>        printed_by;
    std::string               printed_at;

    static PlateRecord from_json(const Json& j);
    // A short description of the target, such as "Printer: Bambu X1C #2" or "Model: Bambu Lab P1S".
    std::string target_label(const std::vector<ProjectPrinter>& printers) const;
};

struct ProjectInfo
{
    int         id = 0;
    std::string name;
    std::string description;
    std::string role;
    int         file_version = 0;
};

// Another person in the open project, as this client draws them.
struct Peer
{
    std::string      session_id;
    User             user;
    bool             has_cursor = false;
    Vec3d            cursor_target{0, 0, 0}; // latest sample, world mm
    Vec3d            cursor_shown{0, 0, 0};  // eased position drawn on screen
    std::vector<int> selection;
    std::chrono::steady_clock::time_point last_seen;
};

// The collaboration session: sign-in, the open project, its realtime connection and the bridge between
// the project and the plater. One instance for the app's lifetime, used on the UI thread only.
class Session : public wxEvtHandler
{
public:
    static Session& get();

    Api&        api() { return m_api; }
    bool        signed_in() const { return m_me.id != 0; }
    const User& me() const { return m_me; }

    // Restores the saved server and token and checks them with the server. Called once at startup.
    void restore();
    void sign_in(const std::string& server, const std::string& username, const std::string& password, bool create_account,
                 std::function<void(const std::string& error)> done);
    // Starts a sign-in in the browser and polls until it completes, fails or is cancelled. `provider` is
    // the server's sign-in route: "printsphere" or "sso" (the office single sign-on). `on_code` gets the
    // code the browser asks the user to compare, for providers that show one.
    void sign_in_browser(const std::string& server, const std::string& provider,
                         std::function<void(const std::string& code)> on_code, std::function<void(const std::string& error)> done);
    void cancel_browser_sign_in();
    // Opens the browser on the sign-in in progress again, for when the first tab was closed or lost.
    void reopen_browser_sign_in() const;
    void sign_out();
    // Leaves the project and stops every timer and the socket. Called when the main window closes, so
    // nothing fires into the plater after it is gone.
    void shutdown();
    // Shows the signed-in account, or the sign-in prompt, in the account row of the Home page.
    void publish_account() const;

    // Project lifecycle.
    bool               in_project() const { return m_project.id != 0; }
    const ProjectInfo& project() const { return m_project; }
    bool               can_edit() const { return m_project.role == "owner" || m_project.role == "editor"; }
    bool               connected() const { return m_connected; }
    void               open_project(int project_id);
    // Creates a project and publishes the current plater content as its first version.
    void               create_project(const std::string& name, const std::string& description);
    void               leave_project();

    const std::vector<ProjectPrinter>& printers() const { return m_printers; }
    const std::map<int, PlateRecord>&  plate_records() const { return m_plates; }
    const std::map<std::string, Peer>& peers() const { return m_peers; }
    // The server record of a local plate, or nullptr.
    const PlateRecord* record_of(const PartPlate& plate) const;
    const User*        user_by_id(int user_id) const;

    // Plate actions.
    void set_plate_printed(int plate_index, bool printed);
    void set_plate_target(int plate_index, const std::string& kind, const std::string& value, std::optional<int> printer_id,
                          double bed_width, double bed_depth, double bed_height);
    void add_printer(const ProjectPrinter& printer, std::function<void(const std::string& error)> done);
    void remove_printer(int printer_id);

    // Hooks called by the canvas and the plater.
    void on_canvas_mouse(GLCanvas3D& canvas, const Point& mouse_pos, bool inside);
    void render_presence(GLCanvas3D& canvas);
    // True while a change from another person is being applied, so local hooks don't echo it back.
    bool applying_remote() const { return m_applying_remote > 0; }

private:
    Session();

    void persist_login();
    void set_me(const Json& user);
    void fetch_project_details(std::function<void()> then = nullptr);
    void connect_socket();
    void on_socket_message(const std::string& text);
    void on_socket_closed(int code, const std::string& reason);
    void send(const Json& frame);
    void send_op(Json op);
    void apply_op(const Json& op);
    void apply_preview(const Json& objects);
    void apply_meta(const std::string& kind, const Json& data);
    void apply_plate_records(const Json& list);

    // Project file sync.
    void download_and_load(int version, std::function<void()> then);
    void publish_file();
    void schedule_publish();
    void sync_plate_records(std::function<void()> then);

    // Change detection: the session compares the plater with what it last sent or received.
    void on_tick(wxTimerEvent&);
    void take_baseline();
    void detect_local_changes();
    std::string structure_signature() const;
    void send_cursor_and_preview();

    void notify(const std::string& text, bool error = false) const;

    Api                         m_api;
    std::unique_ptr<Socket>     m_socket;
    User                        m_me;
    ProjectInfo                 m_project;
    std::vector<ProjectPrinter> m_printers;
    std::map<int, PlateRecord>  m_plates; // by server plate id
    std::vector<User>           m_members;
    std::map<std::string, Peer> m_peers;
    std::string                 m_session_id;
    bool                        m_connected        = false;
    bool                        m_loading_file     = false;
    int                         m_applying_remote  = 0;
    int                         m_client_seq       = 0;
    int                         m_reconnect_delay  = 1;
    wxTimer                     m_tick;
    wxTimer                     m_reconnect;
    wxTimer                     m_printsphere_poll;
    Api                         m_ps_api; // the server a browser sign-in in progress talks to
    std::string                 m_ps_provider;
    int                         m_ps_generation = 0;
    std::string                 m_ps_login_id, m_ps_poll_secret, m_ps_url;
    std::function<void(const std::string&)> m_ps_done;

    // Baseline of what everyone already has.
    std::vector<std::vector<Transform3d>> m_base_transforms;
    std::vector<uint64_t>                 m_base_object_config;
    std::map<int, DynamicPrintConfig>     m_base_presets; // by Preset::Type
    std::string                           m_base_structure;
    std::vector<int>                      m_sent_selection;
    std::chrono::steady_clock::time_point m_structure_changed_at;
    bool                                  m_structure_dirty = false;
    bool                                  m_publishing      = false;

    // Pointer state, sent at most every 33 ms.
    bool  m_cursor_dirty  = false;
    bool  m_cursor_inside = false;
    Vec3d m_cursor_world{0, 0, 0};
    bool  m_was_dragging  = false;
    std::chrono::steady_clock::time_point m_last_cursor_sent;
    std::chrono::steady_clock::time_point m_last_frame;
};

inline Session& session() { return Session::get(); }

}}} // namespace Slic3r::GUI::Kermit
