#pragma once

#include <functional>
#include <memory>
#include <string>

namespace Slic3r { namespace GUI { namespace Kermit {

// A WebSocket connection to kermit-server's realtime endpoint (ws:// or wss://). The connection runs
// on its own thread; callbacks are invoked on that thread, so callers marshal them to the UI thread.
// Frames are sent in order; send() may be called from any thread.
class Socket
{
public:
    using MessageFn = std::function<void(std::string text)>;
    // Called once when the connection ends: `code` is the WebSocket close code, 0 when the connection
    // failed or dropped without one, and `reason` describes it.
    using ClosedFn = std::function<void(int code, std::string reason)>;
    using OpenFn   = std::function<void()>;

    Socket();
    ~Socket();
    Socket(const Socket&)            = delete;
    Socket& operator=(const Socket&) = delete;

    // Connects to `url` (ws://host[:port]/path?query or wss://...). A previous connection is closed first.
    void connect(const std::string& url, OpenFn on_open, MessageFn on_message, ClosedFn on_closed);
    void send(std::string text);
    // Closes politely and joins the thread. No callback runs after close() returns.
    void close();
    bool is_open() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

}}} // namespace Slic3r::GUI::Kermit
