#pragma once

#include <functional>
#include <string>

#include <boost/filesystem/path.hpp>
#include <nlohmann/json.hpp>

namespace Slic3r { namespace GUI { namespace Kermit {

using Json = nlohmann::json;

// The result of a call to kermit-server. `ok` is true for a 2xx status. `body` is the parsed JSON
// response (null when the response was not JSON), `error` a message for the user when !ok.
struct Reply
{
    bool        ok     = false;
    unsigned    status = 0;
    Json        body;
    std::string raw;
    std::string error;
};

using ReplyFn = std::function<void(const Reply&)>;

// REST client for kermit-server. Every callback runs on the UI thread.
class Api
{
public:
    // The server's base URL, such as https://kermit.example.com, without a trailing slash.
    const std::string& server() const { return m_server; }
    void               set_server(std::string url);
    const std::string& token() const { return m_token; }
    void               set_token(std::string token) { m_token = std::move(token); }

    // The realtime URL of a project, with the token in its query.
    std::string socket_url(int project_id) const;

    void get(const std::string& path, ReplyFn done) const;
    void post(const std::string& path, const Json& body, ReplyFn done) const;
    void patch(const std::string& path, const Json& body, ReplyFn done) const;
    void del(const std::string& path, ReplyFn done) const;
    // Downloads a binary body into `dest`.
    void download(const std::string& path, const boost::filesystem::path& dest, ReplyFn done) const;
    // Uploads `src` as the raw request body of a PUT, with an optional X-Kermit-Base-Version header.
    void upload(const std::string& path, const boost::filesystem::path& src, int base_version, ReplyFn done) const;

    static std::string url_escape(const std::string& text);

private:
    std::string m_server;
    std::string m_token;
};

}}} // namespace Slic3r::GUI::Kermit
