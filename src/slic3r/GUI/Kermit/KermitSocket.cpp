#include "KermitSocket.hpp"

#include "slic3r/Utils/Http.hpp"

#include <atomic>
#include <chrono>
#include <deque>
#include <future>
#include <mutex>
#include <optional>
#include <regex>
#include <thread>
#include <utility>

#include <boost/asio/connect.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/address.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/host_name_verification.hpp>
#include <boost/asio/ssl/stream_base.hpp>
#include <boost/asio/ssl/verify_mode.hpp>
#include <boost/beast/core/buffers_to_string.hpp>
#include <boost/beast/core/error.hpp>
#include <boost/beast/core/flat_buffer.hpp>
#include <boost/beast/core/stream_traits.hpp>
#include <boost/beast/core/tcp_stream.hpp>
#include <boost/beast/http/field.hpp>
#include <boost/beast/ssl/ssl_stream.hpp>
#include <boost/beast/websocket/error.hpp>
#include <boost/beast/websocket/rfc6455.hpp>
#include <boost/beast/websocket/ssl.hpp>
#include <boost/beast/websocket/stream.hpp>
#include <boost/beast/websocket/stream_base.hpp>
#include <boost/log/trivial.hpp>
#include <openssl/err.h>
#include <openssl/ssl.h>

namespace Slic3r { namespace GUI { namespace Kermit {

namespace net       = boost::asio;
namespace ssl       = boost::asio::ssl;
namespace beast     = boost::beast;
namespace websocket = boost::beast::websocket;
using tcp           = boost::asio::ip::tcp;

namespace {

struct Endpoint
{
    bool        secure = false;
    std::string host;
    std::string port;
    std::string target; // path and query
};

std::optional<Endpoint> parse_url(const std::string& url)
{
    static const std::regex re(R"(^(wss?)://(\[[^\]]+\]|[^/:?#]+)(?::(\d+))?([^#]*)$)", std::regex::icase);
    std::smatch m;
    if (!std::regex_match(url, m, re))
        return std::nullopt;
    Endpoint ep;
    ep.secure = m[1].str().size() == 3;
    ep.host   = m[2].str();
    if (ep.host.size() > 2 && ep.host.front() == '[')
        ep.host = ep.host.substr(1, ep.host.size() - 2);
    ep.port   = m[3].matched ? m[3].str() : (ep.secure ? "443" : "80");
    ep.target = m[4].str().empty() ? "/" : m[4].str();
    if (ep.target.front() != '/')
        ep.target = "/" + ep.target;
    return ep;
}

// One connection. Every member is touched on the io_context thread only, except through post().
class Connection : public std::enable_shared_from_this<Connection>
{
public:
    virtual ~Connection()                 = default;
    virtual void start()                  = 0;
    virtual void send(std::string text)   = 0;
    virtual void close()                  = 0;
    std::atomic<bool> open{false};
};

template<bool Secure> class ConnectionT : public Connection
{
    using Next   = std::conditional_t<Secure, beast::ssl_stream<beast::tcp_stream>, beast::tcp_stream>;
    using Stream = websocket::stream<Next>;

public:
    ConnectionT(net::io_context& ioc, ssl::context* ctx, Endpoint ep, Socket::OpenFn on_open, Socket::MessageFn on_message, Socket::ClosedFn on_closed)
        : m_resolver(ioc), m_ws(make_stream(ioc, ctx)), m_ep(std::move(ep))
        , m_on_open(std::move(on_open)), m_on_message(std::move(on_message)), m_on_closed(std::move(on_closed))
    {}

    void start() override
    {
        auto self = shared_from_this();
        m_resolver.async_resolve(m_ep.host, m_ep.port, [this, self](beast::error_code ec, tcp::resolver::results_type results) {
            if (ec)
                return fail(ec, "resolve");
            beast::get_lowest_layer(m_ws).expires_after(std::chrono::seconds(10));
            beast::get_lowest_layer(m_ws).async_connect(results, [this, self](beast::error_code ec, const tcp::endpoint&) {
                if (ec)
                    return fail(ec, "connect");
                if constexpr (Secure) {
                    // Server name indication carries a host name only, never an address.
                    beast::error_code not_address;
                    net::ip::make_address(m_ep.host, not_address);
                    if (not_address && !SSL_set_tlsext_host_name(m_ws.next_layer().native_handle(), m_ep.host.c_str()))
                        return fail(beast::error_code(static_cast<int>(::ERR_get_error()), net::error::get_ssl_category()), "tls");
                    m_ws.next_layer().set_verify_callback(ssl::host_name_verification(m_ep.host));
                    m_ws.next_layer().async_handshake(ssl::stream_base::client, [this, self](beast::error_code ec) {
                        if (ec)
                            return fail(ec, "tls handshake");
                        handshake();
                    });
                } else {
                    handshake();
                }
            });
        });
    }

    void send(std::string text) override
    {
        m_queue.push_back(std::move(text));
        if (m_queue.size() == 1 && open)
            write_next();
    }

    void close() override
    {
        if (m_closing)
            return;
        m_closing = true;
        m_on_message = nullptr;
        if (!open) {
            beast::error_code ignored;
            beast::get_lowest_layer(m_ws).socket().close(ignored);
            return;
        }
        auto self = shared_from_this();
        m_ws.async_close(websocket::close_code::normal, [self](beast::error_code) {});
    }

private:
    static Stream make_stream(net::io_context& ioc, ssl::context* ctx)
    {
        if constexpr (Secure)
            return Stream(ioc, *ctx);
        else
            return Stream(ioc);
    }

    void handshake()
    {
        auto self = shared_from_this();
        beast::get_lowest_layer(m_ws).expires_never();
        websocket::stream_base::timeout timeouts = websocket::stream_base::timeout::suggested(beast::role_type::client);
        timeouts.handshake_timeout = std::chrono::seconds(10);
        timeouts.idle_timeout      = std::chrono::seconds(45);
        timeouts.keep_alive_pings  = true;
        m_ws.set_option(timeouts);
        m_ws.set_option(websocket::stream_base::decorator(
            [](websocket::request_type& req) { req.set(beast::http::field::user_agent, "KermitSlicer"); }));
        m_ws.read_message_max(8 * 1024 * 1024);
        std::string host = m_ep.host.find(':') == std::string::npos ? m_ep.host : "[" + m_ep.host + "]";
        if (m_ep.port != (Secure ? "443" : "80"))
            host += ":" + m_ep.port;
        m_ws.async_handshake(host, m_ep.target, [this, self](beast::error_code ec) {
            if (ec)
                return fail(ec, "websocket handshake");
            m_ws.text(true);
            open = true;
            if (m_on_open)
                m_on_open();
            if (!m_queue.empty())
                write_next();
            read_next();
        });
    }

    void read_next()
    {
        auto self = shared_from_this();
        m_ws.async_read(m_buffer, [this, self](beast::error_code ec, std::size_t) {
            if (ec)
                return fail(ec, "read");
            std::string text = beast::buffers_to_string(m_buffer.data());
            m_buffer.consume(m_buffer.size());
            if (m_on_message)
                m_on_message(std::move(text));
            read_next();
        });
    }

    void write_next()
    {
        auto self = shared_from_this();
        m_ws.async_write(net::buffer(m_queue.front()), [this, self](beast::error_code ec, std::size_t) {
            if (ec)
                return fail(ec, "write");
            m_queue.pop_front();
            if (!m_queue.empty())
                write_next();
        });
    }

    void fail(beast::error_code ec, const char* what)
    {
        const bool was_open = open.exchange(false);
        if (m_reported)
            return;
        m_reported = true;
        int code = 0;
        std::string reason;
        if (ec == websocket::error::closed) {
            code   = int(m_ws.reason().code);
            reason = std::string(m_ws.reason().reason.c_str());
        } else {
            reason = std::string(what) + ": " + ec.message();
        }
        BOOST_LOG_TRIVIAL(info) << "Kermit socket closed (" << code << ") " << reason << (was_open ? "" : " before opening");
        beast::error_code ignored;
        beast::get_lowest_layer(m_ws).socket().close(ignored);
        if (m_on_closed && !m_closing)
            m_on_closed(code, reason);
    }

    tcp::resolver           m_resolver;
    Stream                  m_ws;
    Endpoint                m_ep;
    beast::flat_buffer      m_buffer;
    std::deque<std::string> m_queue;
    bool                    m_closing  = false;
    bool                    m_reported = false;
    Socket::OpenFn          m_on_open;
    Socket::MessageFn       m_on_message;
    Socket::ClosedFn        m_on_closed;
};

} // namespace

struct Socket::Impl
{
    std::unique_ptr<net::io_context>                                     ioc;
    std::optional<net::executor_work_guard<net::io_context::executor_type>> work;
    std::unique_ptr<ssl::context>                                        ssl_ctx;
    std::shared_ptr<Connection>                                          conn;
    std::thread                                                          thread;
    std::shared_future<void>                                             finished;
    mutable std::mutex                                                   mutex;
};

Socket::Socket() : m_impl(std::make_unique<Impl>()) {}

Socket::~Socket() { close(); }

void Socket::connect(const std::string& url, OpenFn on_open, MessageFn on_message, ClosedFn on_closed)
{
    close();
    const std::optional<Endpoint> ep = parse_url(url);
    if (!ep) {
        if (on_closed)
            on_closed(0, "invalid server address");
        return;
    }
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->ioc = std::make_unique<net::io_context>();
    m_impl->work.emplace(net::make_work_guard(*m_impl->ioc));
    if (ep->secure) {
        m_impl->ssl_ctx = std::make_unique<ssl::context>(ssl::context::tls_client);
        m_impl->ssl_ctx->set_default_verify_paths();
        Http::add_platform_root_certificates(m_impl->ssl_ctx->native_handle());
        m_impl->ssl_ctx->set_verify_mode(ssl::verify_peer);
        m_impl->conn = std::make_shared<ConnectionT<true>>(*m_impl->ioc, m_impl->ssl_ctx.get(), *ep, std::move(on_open), std::move(on_message), std::move(on_closed));
    } else {
        m_impl->conn = std::make_shared<ConnectionT<false>>(*m_impl->ioc, nullptr, *ep, std::move(on_open), std::move(on_message), std::move(on_closed));
    }
    net::post(*m_impl->ioc, [conn = m_impl->conn] { conn->start(); });
    auto done        = std::make_shared<std::promise<void>>();
    m_impl->finished = done->get_future().share();
    m_impl->thread   = std::thread([ioc = m_impl->ioc.get(), done] {
        try {
            ioc->run();
        } catch (const std::exception& ex) {
            BOOST_LOG_TRIVIAL(error) << "Kermit socket thread: " << ex.what();
        }
        done->set_value();
    });
}

void Socket::send(std::string text)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->ioc || !m_impl->conn)
        return;
    net::post(*m_impl->ioc, [conn = m_impl->conn, text = std::move(text)]() mutable { conn->send(std::move(text)); });
}

void Socket::close()
{
    std::thread              thread;
    std::shared_future<void> finished;
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        if (!m_impl->ioc)
            return;
        net::post(*m_impl->ioc, [conn = m_impl->conn] { conn->close(); });
        m_impl->work.reset();
        thread   = std::move(m_impl->thread);
        finished = m_impl->finished;
    }
    if (thread.joinable()) {
        // The polite close normally completes at once; don't hold the caller longer than two seconds.
        if (finished.valid() && finished.wait_for(std::chrono::seconds(2)) != std::future_status::ready)
            m_impl->ioc->stop();
        thread.join();
    }
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    m_impl->conn.reset();
    m_impl->ssl_ctx.reset();
    m_impl->ioc.reset();
}

bool Socket::is_open() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->conn && m_impl->conn->open;
}

}}} // namespace Slic3r::GUI::Kermit
