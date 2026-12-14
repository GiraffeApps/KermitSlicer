#include "KermitUpdater.hpp"

#include "KermitApi.hpp"

#include "libslic3r/AppConfig.hpp"
#include "libslic3r/Semver.hpp"
#include "libslic3r_version.h"
#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/GUI/MainFrame.hpp"
#include "slic3r/GUI/MsgDialog.hpp"
#include "slic3r/GUI/NotificationManager.hpp"
#include "slic3r/GUI/Plater.hpp"
#include "slic3r/Utils/Http.hpp"

#include <cctype>
#include <cstdio>
#include <memory>
#include <string>
#include <utility>

#include <boost/filesystem/fstream.hpp>
#include <boost/filesystem/operations.hpp>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>
#include <boost/system/error_code.hpp>
#include <openssl/evp.h>
#include <wx/stdpaths.h>
#include <wx/timer.h>
#include <wx/utils.h>

namespace fs = boost::filesystem;

namespace Slic3r { namespace GUI { namespace Kermit {

namespace {

constexpr const char* CONFIG_SECTION       = "kermit";
constexpr int         FIRST_CHECK_MS       = 15 * 1000;
constexpr int         CHECK_INTERVAL_MS    = 4 * 60 * 60 * 1000;
constexpr size_t      MAX_INSTALLER_BYTES  = size_t(2) * 1024 * 1024 * 1024 - 1;

std::string sha256_hex(const std::string& data)
{
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int  length = 0;
    if (EVP_Digest(data.data(), data.size(), digest, &length, EVP_sha256(), nullptr) != 1)
        return {};
    std::string hex;
    char        byte[3];
    for (unsigned int i = 0; i < length; ++i) {
        std::snprintf(byte, sizeof(byte), "%02x", digest[i]);
        hex += byte;
    }
    return hex;
}

std::string sha256_file(const fs::path& path)
{
    fs::ifstream in(path, std::ios::binary);
    if (!in)
        return {};
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return sha256_hex(data);
}

// Only plain file names from the server are used on disk.
bool safe_file_name(const std::string& name)
{
    if (name.empty() || name.size() > 200 || name.front() == '.')
        return false;
    for (char c : name)
        if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '_' || c == '-' || c == '+'))
            return false;
    return true;
}

fs::path download_dir() { return fs::temp_directory_path() / "KermitSlicer-updates"; }

Http request(const std::string& url)
{
    Http http = Http::get(url);
    // The installer runs with the user's rights: always check the certificate of an https server.
    http.tls_verify(url.rfind("https://", 0) == 0);
    return http;
}

void notify(const std::string& text, const std::string& link = {}, std::function<bool(wxEvtHandler*)> on_link = nullptr)
{
    Plater* plater = wxGetApp().plater();
    if (plater == nullptr || plater->get_notification_manager() == nullptr)
        return;
    plater->get_notification_manager()->push_notification(NotificationType::CustomNotification,
                                                          NotificationManager::NotificationLevel::ImportantNotificationLevel,
                                                          text, link, std::move(on_link));
}

} // namespace

Updater& updater()
{
    static Updater instance;
    return instance;
}

Updater::Updater() = default;
Updater::~Updater() = default;

std::string Updater::platform()
{
#if defined(_WIN32)
#if defined(_M_ARM64) || defined(__aarch64__)
    return "windows-arm64";
#else
    return "windows-x64";
#endif
#elif defined(__APPLE__)
#if defined(__aarch64__) || defined(__arm64__)
    return "macos-arm64";
#else
    return "macos-x64";
#endif
#else
    return "linux-x64";
#endif
}

std::string Updater::server_url()
{
    AppConfig* cfg = wxGetApp().app_config;
    std::string server = cfg->get(CONFIG_SECTION, "update_server");
    if (server.empty())
        server = cfg->get(CONFIG_SECTION, "server");
    if (server.empty())
        server = KERMIT_DEFAULT_SERVER;
    Api api; // normalizes the address the same way sign-in does
    api.set_server(server);
    return api.server();
}

void Updater::start()
{
    if (m_timer)
        return;
    m_timer = std::make_unique<wxTimer>();
    m_timer->Bind(wxEVT_TIMER, [this](wxTimerEvent&) {
        check(false);
        m_timer->Start(CHECK_INTERVAL_MS, wxTIMER_ONE_SHOT);
    });
    m_timer->Start(FIRST_CHECK_MS, wxTIMER_ONE_SHOT);
}

void Updater::stop()
{
    if (m_timer)
        m_timer->Stop();
}

void Updater::check(bool by_user)
{
    if (!by_user && wxGetApp().app_config->get(CONFIG_SECTION, "auto_update") == "0")
        return;
    const std::string server = server_url();
    if (server.empty()) {
        if (by_user)
            notify(_u8L("Sign in to a KermitSlicer server to receive updates."));
        return;
    }
    if (m_busy || m_install_scheduled)
        return;
    m_busy = true;

    auto done = [this, by_user](const std::string& error) {
        m_busy = false;
        if (by_user && !error.empty())
            notify(error);
    };

    request(server + "/api/updates/" + platform())
        .timeout_connect(10)
        .timeout_max(30)
        .on_complete([this, server, by_user, done](std::string body, unsigned) {
            wxGetApp().CallAfter([this, server, by_user, done, body = std::move(body)] {
                Json manifest = Json::parse(body, nullptr, false);
                auto field = [&manifest](const char* key) {
                    return manifest.is_object() && manifest.contains(key) && manifest[key].is_string()
                               ? manifest[key].get<std::string>() : std::string();
                };
                const std::string version = field("version"), url = field("url"), sha256 = field("sha256");
                auto available = Semver::parse(version);
                auto current   = Semver::parse(SoftFever_VERSION);
                if (!available || url.empty() || sha256.size() != 64) {
                    done(_u8L("The KermitSlicer server sent an update that could not be read."));
                    return;
                }
                if (current && *available <= *current) {
                    done({});
                    if (by_user)
                        notify(_u8L("KermitSlicer is up to date."));
                    return;
                }
                if (m_ready_version == version) {
                    done({});
                    on_ready(m_ready_version, m_ready_installer);
                    return;
                }
                download(server, version, url, sha256, by_user);
            });
        })
        .on_error([done, by_user](std::string, std::string error, unsigned status) {
            BOOST_LOG_TRIVIAL(info) << "Kermit update check: HTTP " << status << " " << error;
            wxGetApp().CallAfter([done, status, by_user] {
                // 404: nothing published for this platform yet.
                if (status == 404) {
                    done({});
                    if (by_user)
                        notify(_u8L("KermitSlicer is up to date."));
                } else
                    done(_u8L("Could not check the KermitSlicer server for updates."));
            });
        })
        .perform();
}

void Updater::download(const std::string& server, const std::string& version, const std::string& url,
                       const std::string& sha256, bool by_user)
{
    const std::string file_name = url.substr(url.find_last_of('/') + 1);
    if (!safe_file_name(file_name) || url.front() != '/') {
        m_busy = false;
        BOOST_LOG_TRIVIAL(warning) << "Kermit update: refused installer URL " << url;
        return;
    }
    const fs::path dest = download_dir() / file_name;

    // An earlier run may have downloaded it already.
    boost::system::error_code ec;
    if (fs::exists(dest, ec) && sha256_file(dest) == sha256) {
        m_busy = false;
        on_ready(version, dest);
        return;
    }

    if (by_user)
        notify((boost::format(_u8L("Downloading KermitSlicer %1%…")) % version).str());
    BOOST_LOG_TRIVIAL(info) << "Kermit update: downloading " << version << " from " << server << url;

    request(server + url)
        .timeout_connect(10)
        .timeout_max(60 * 60)
        .size_limit(MAX_INSTALLER_BYTES)
        .on_complete([this, version, sha256, dest](std::string body, unsigned) {
            // Runs on the download thread: hash and write the file before telling the UI.
            std::string error;
            if (sha256_hex(body) != sha256)
                error = "checksum mismatch";
            else {
                boost::system::error_code ec;
                fs::create_directories(dest.parent_path(), ec);
                const fs::path part = dest.string() + ".part";
                {
                    fs::ofstream out(part, std::ios::binary | std::ios::trunc);
                    out.write(body.data(), std::streamsize(body.size()));
                    if (!out)
                        error = "could not write " + part.string();
                }
                if (error.empty()) {
                    fs::rename(part, dest, ec);
                    if (ec)
                        error = ec.message();
                }
            }
            wxGetApp().CallAfter([this, version, dest, error] {
                m_busy = false;
                if (!error.empty()) {
                    BOOST_LOG_TRIVIAL(error) << "Kermit update: " << error;
                    notify(_u8L("A KermitSlicer update failed to download. It will be tried again later."));
                    return;
                }
                on_ready(version, dest);
            });
        })
        .on_error([this](std::string, std::string error, unsigned status) {
            BOOST_LOG_TRIVIAL(error) << "Kermit update download: HTTP " << status << " " << error;
            wxGetApp().CallAfter([this] {
                m_busy = false;
                notify(_u8L("A KermitSlicer update failed to download. It will be tried again later."));
            });
        })
        .perform();
}

void Updater::on_ready(const std::string& version, const fs::path& installer)
{
    m_ready_version   = version;
    m_ready_installer = installer;
    BOOST_LOG_TRIVIAL(info) << "Kermit update: " << version << " ready at " << installer.string();
#ifdef _WIN32
    notify((boost::format(_u8L("KermitSlicer %1% has been downloaded and will be installed when you close KermitSlicer.")) % version).str(),
           _u8L("Restart and install now"), [this](wxEvtHandler*) {
               restart_and_install();
               return true;
           });
#else
    notify((boost::format(_u8L("KermitSlicer %1% has been downloaded. Open the installer to update.")) % version).str(),
           _u8L("Show installer"), [installer](wxEvtHandler*) {
               wxLaunchDefaultApplication(wxString::FromUTF8(installer.parent_path().string()));
               return true;
           });
#endif
}

void Updater::restart_and_install()
{
#ifdef _WIN32
    if (!update_ready())
        return;
    m_relaunch = true;
    if (MainFrame* frame = wxGetApp().mainframe)
        frame->Close(false); // asks to save the project first; OnExit then starts the install
#endif
}

bool Updater::install_on_exit()
{
#ifdef _WIN32
    if (!update_ready() || m_install_scheduled || wxGetApp().app_config->get(CONFIG_SECTION, "auto_update") == "0")
        return false;
    boost::system::error_code ec;
    if (!fs::exists(m_ready_installer, ec))
        return false;

    const fs::path exe         = fs::path(wxStandardPaths::Get().GetExecutablePath().ToStdWstring());
    const fs::path install_dir = exe.parent_path();
    const fs::path script      = download_dir() / "install-update.cmd";
    const unsigned long pid    = wxGetProcessId();

    // Waits for this process to end, installs silently into the same folder, cleans up and,
    // when asked, starts KermitSlicer again. NSIS wants /D= last and unquoted.
    std::string cmd;
    cmd += "@echo off\r\n";
    cmd += ":wait\r\n";
    cmd += "tasklist /FI \"PID eq " + std::to_string(pid) + "\" 2>NUL | find \" " + std::to_string(pid) + " \" >NUL\r\n";
    cmd += "if not errorlevel 1 (timeout /t 1 /nobreak >NUL & goto wait)\r\n";
    cmd += "start \"\" /wait \"" + m_ready_installer.string() + "\" /S /D=" + install_dir.string() + "\r\n";
    cmd += "del \"" + m_ready_installer.string() + "\"\r\n";
    if (m_relaunch)
        cmd += "start \"\" \"" + exe.string() + "\"\r\n";
    cmd += "(goto) 2>NUL & del \"%~f0\"\r\n";
    {
        fs::ofstream out(script, std::ios::binary | std::ios::trunc);
        out << cmd;
        if (!out)
            return false;
    }
    const wxString command = wxString::Format("cmd.exe /c \"%s\"", script.wstring());
    if (wxExecute(command, wxEXEC_ASYNC | wxEXEC_HIDE_CONSOLE | wxEXEC_MAKE_GROUP_LEADER) == 0) {
        BOOST_LOG_TRIVIAL(error) << "Kermit update: could not start the installer script";
        return false;
    }
    m_install_scheduled = true;
    BOOST_LOG_TRIVIAL(info) << "Kermit update: installing " << m_ready_version << " after exit";
    return true;
#else
    return false;
#endif
}

}}} // namespace Slic3r::GUI::Kermit
