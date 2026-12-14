#pragma once

#include <memory>
#include <string>

#include <boost/filesystem/path.hpp>

class wxTimer;

namespace Slic3r { namespace GUI { namespace Kermit {

// Keeps KermitSlicer up to date from the KermitSlicer server.
//
// The server publishes one installer per platform (GET /api/updates/<platform>, see
// kermit-server/kermit_server/updates.py). The updater asks for it shortly after start-up and then
// every few hours, downloads a newer installer in the background, checks its SHA-256 and, on
// Windows, runs it silently once KermitSlicer closes, then starts KermitSlicer again. Elsewhere it
// tells the user where the downloaded installer is.
//
// The server is the one the user signs in to (the "kermit" section of the app config), or the
// build's default server when nobody has signed in yet. Setting "auto_update" to 0 in that section
// turns the updater off.
class Updater
{
public:
    Updater();
    ~Updater();

    // Starts the periodic check. Call once the main window exists.
    void start();
    // Stops checking. Called when the main window closes.
    void stop();
    // Checks now. `by_user` reports "up to date" and errors instead of staying quiet.
    void check(bool by_user = false);
    // Runs the downloaded installer once this process exits, if one is ready (Windows only), and
    // starts KermitSlicer again afterwards when the user chose "Restart and install now".
    bool install_on_exit();
    bool update_ready() const { return !m_ready_installer.empty(); }
    // Installs now: closes KermitSlicer, installs, and starts it again.
    void restart_and_install();

    // The platform name the server files installers under, such as windows-x64.
    static std::string platform();
    static std::string server_url();

private:
    void download(const std::string& server, const std::string& version, const std::string& url,
                  const std::string& sha256, bool by_user);
    void on_ready(const std::string& version, const boost::filesystem::path& installer);

    std::unique_ptr<wxTimer>  m_timer;
    bool                      m_busy = false;
    std::string               m_ready_version;
    boost::filesystem::path   m_ready_installer;
    bool                      m_install_scheduled = false;
    bool                      m_relaunch = false;
};

Updater& updater();

}}} // namespace Slic3r::GUI::Kermit
