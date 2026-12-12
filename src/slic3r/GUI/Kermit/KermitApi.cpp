#include "KermitApi.hpp"

#include "slic3r/GUI/GUI_App.hpp"
#include "slic3r/GUI/I18N.hpp"
#include "slic3r/Utils/Http.hpp"

#include <memory>
#include <string>
#include <utility>

#include <boost/filesystem/fstream.hpp>
#include <boost/format.hpp>
#include <boost/log/trivial.hpp>

namespace Slic3r { namespace GUI { namespace Kermit {

namespace {

Reply make_reply(std::string body, unsigned status, const std::string& transport_error)
{
    Reply r;
    r.status = status;
    r.ok     = transport_error.empty() && status >= 200 && status < 300;
    r.body   = Json::parse(body, nullptr, false);
    if (r.body.is_discarded())
        r.body = nullptr;
    r.raw = std::move(body);
    if (!r.ok) {
        if (r.body.is_object() && r.body.contains("detail") && r.body["detail"].is_string())
            r.error = r.body["detail"].get<std::string>();
        else if (status == 0)
            r.error = (boost::format(_u8L("Could not reach the server: %1%")) % transport_error).str();
        else
            r.error = (boost::format(_u8L("The server answered with status %1%.")) % status).str();
    }
    return r;
}

// Runs `http` and calls `done` on the UI thread once.
void run(Http http, const std::string& token, ReplyFn done, std::function<void(Reply&)> on_ok = nullptr)
{
    if (!token.empty())
        http.header("Authorization", "Bearer " + token);
    auto shared_done = std::make_shared<ReplyFn>(std::move(done));
    http.timeout_connect(10)
        .on_complete([shared_done, on_ok](std::string body, unsigned status) {
            Reply r = make_reply(std::move(body), status, {});
            if (r.ok && on_ok)
                on_ok(r);
            wxGetApp().CallAfter([shared_done, r = std::move(r)] { if (*shared_done) (*shared_done)(r); });
        })
        .on_error([shared_done](std::string body, std::string error, unsigned status) {
            Reply r = make_reply(std::move(body), status, status == 0 ? error : std::string());
            if (r.ok) { // a 2xx with a transport error after it
                r.ok    = false;
                r.error = error;
            }
            BOOST_LOG_TRIVIAL(warning) << "Kermit request failed: " << status << " " << error;
            wxGetApp().CallAfter([shared_done, r = std::move(r)] { if (*shared_done) (*shared_done)(r); });
        })
        .perform();
}

} // namespace

void Api::set_server(std::string url)
{
    while (!url.empty() && (url.back() == '/' || url.back() == ' '))
        url.pop_back();
    while (!url.empty() && url.front() == ' ')
        url.erase(url.begin());
    if (!url.empty() && url.find("://") == std::string::npos)
        url = "https://" + url;
    m_server = std::move(url);
}

std::string Api::socket_url(int project_id) const
{
    std::string base = m_server;
    if (base.rfind("https://", 0) == 0)
        base = "wss://" + base.substr(8);
    else if (base.rfind("http://", 0) == 0)
        base = "ws://" + base.substr(7);
    return base + "/ws/projects/" + std::to_string(project_id) + "?token=" + url_escape(m_token);
}

std::string Api::url_escape(const std::string& text) { return Http::url_encode(text); }

void Api::get(const std::string& path, ReplyFn done) const { run(Http::get(m_server + path), m_token, std::move(done)); }

void Api::post(const std::string& path, const Json& body, ReplyFn done) const
{
    Http http = Http::post(m_server + path);
    http.header("Content-Type", "application/json").set_post_body(body.dump());
    run(std::move(http), m_token, std::move(done));
}

void Api::patch(const std::string& path, const Json& body, ReplyFn done) const
{
    Http http = Http::patch(m_server + path);
    http.header("Content-Type", "application/json").set_post_body(body.dump());
    run(std::move(http), m_token, std::move(done));
}

void Api::del(const std::string& path, ReplyFn done) const { run(Http::del(m_server + path), m_token, std::move(done)); }

void Api::download(const std::string& path, const boost::filesystem::path& dest, ReplyFn done) const
{
    Http http = Http::get(m_server + path);
    http.timeout_max(600);
    // The file is written on the worker thread, before the UI is told.
    run(std::move(http), m_token, std::move(done), [dest](Reply& r) {
        boost::filesystem::ofstream out(dest, std::ios::binary | std::ios::trunc);
        out.write(r.raw.data(), std::streamsize(r.raw.size()));
        out.close();
        if (!out) {
            r.ok    = false;
            r.error = _u8L("Could not write the downloaded project file.");
        }
        r.raw.clear();
    });
}

void Api::upload(const std::string& path, const boost::filesystem::path& src, int base_version, ReplyFn done) const
{
    Http http = Http::put(m_server + path);
    http.header("Content-Type", "application/octet-stream").set_put_body(src).timeout_max(600);
    if (base_version >= 0)
        http.header("X-Kermit-Base-Version", std::to_string(base_version));
    run(std::move(http), m_token, std::move(done));
}

}}} // namespace Slic3r::GUI::Kermit
