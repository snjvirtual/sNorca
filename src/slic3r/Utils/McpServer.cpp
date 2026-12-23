#include "McpServer.hpp"

#include <chrono>
#include <cstdint>
#include <random>
#include <thread>

#include <boost/asio/io_context.hpp>
#include <boost/asio/ip/tcp.hpp>
#include <boost/asio/post.hpp>
#include <boost/asio/thread_pool.hpp>
#include <boost/beast/core.hpp>
#include <boost/beast/http.hpp>

namespace Slic3r { namespace mcp {

namespace beast = boost::beast;
namespace http  = boost::beast::http;
namespace asio  = boost::asio;
using tcp       = boost::asio::ip::tcp;
using json      = nlohmann::json;

ToolResult ToolResult::text(const std::string &value)
{
    ToolResult result;
    result.content.push_back({{"type", "text"}, {"text", value}});
    return result;
}

ToolResult ToolResult::json(const nlohmann::json &value)
{
    // File names and printer messages are not guaranteed to be valid UTF-8.
    return text(value.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
}

ToolResult ToolResult::error(const std::string &message)
{
    ToolResult result = text(message);
    result.is_error   = true;
    return result;
}

ToolResult ToolResult::image(const std::string &bytes, const std::string &mime_type)
{
    ToolResult result;
    result.content.push_back({{"type", "image"}, {"data", base64_encode(bytes)}, {"mimeType", mime_type}});
    return result;
}

std::string base64_encode(const std::string &bytes)
{
    static const char *table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string        out;
    out.reserve((bytes.size() + 2) / 3 * 4);
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const size_t left  = bytes.size() - i;
        uint32_t     chunk = uint32_t(static_cast<unsigned char>(bytes[i])) << 16;
        if (left > 1) chunk |= uint32_t(static_cast<unsigned char>(bytes[i + 1])) << 8;
        if (left > 2) chunk |= uint32_t(static_cast<unsigned char>(bytes[i + 2]));
        out += table[(chunk >> 18) & 63];
        out += table[(chunk >> 12) & 63];
        out += left > 1 ? table[(chunk >> 6) & 63] : '=';
        out += left > 2 ? table[chunk & 63] : '=';
    }
    return out;
}

std::string make_token()
{
    static const char *hex = "0123456789abcdef";
    std::random_device random;
    std::string        token;
    for (int i = 0; i < 32; ++i)
        token += hex[random() & 15];
    return token;
}

namespace {

bool same_secret(const std::string &a, const std::string &b)
{
    if (a.size() != b.size())
        return false;
    unsigned char difference = 0;
    for (size_t i = 0; i < a.size(); ++i)
        difference |= static_cast<unsigned char>(a[i] ^ b[i]);
    return difference == 0;
}

json rpc_error(const json &id, int code, const std::string &message)
{
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

using Request  = http::request<http::string_body>;
using Response = http::response<http::string_body>;

class Session : public std::enable_shared_from_this<Session>
{
public:
    Session(tcp::socket socket, asio::thread_pool &pool, std::function<Response(const Request &)> answer)
        : m_stream(std::move(socket)), m_pool(pool), m_answer(std::move(answer))
    {}

    void read()
    {
        m_parser.emplace();
        m_parser->body_limit(1024 * 1024);
        m_stream.expires_after(std::chrono::seconds(60));
        auto self = shared_from_this();
        http::async_read(m_stream, m_buffer, *m_parser, [self](beast::error_code ec, std::size_t) {
            if (ec)
                return;
            // Tool calls may wait for the GUI or a printer, so no deadline here.
            self->m_stream.expires_never();
            asio::post(self->m_pool, [self]() {
                auto response = std::make_shared<Response>(self->m_answer(self->m_parser->get()));
                asio::post(self->m_stream.get_executor(), [self, response]() { self->write(response); });
            });
        });
    }

private:
    void write(const std::shared_ptr<Response> &response)
    {
        m_stream.expires_after(std::chrono::seconds(60));
        auto self = shared_from_this();
        http::async_write(m_stream, *response, [self, response](beast::error_code ec, std::size_t) {
            if (!ec && response->keep_alive())
                self->read();
        });
    }

    beast::tcp_stream                                          m_stream;
    beast::flat_buffer                                         m_buffer;
    boost::optional<http::request_parser<http::string_body>>   m_parser;
    asio::thread_pool                                         &m_pool;
    std::function<Response(const Request &)>                   m_answer;
};

} // namespace

struct Server::Impl
{
    // Declared so that the pool is joined before the io_context goes away.
    asio::io_context                        io;
    tcp::acceptor                           acceptor{io};
    asio::thread_pool                       pool{4};
    std::thread                             thread;
    unsigned short                          port = 0;
    std::function<Response(const Request &)> answer;

    void accept()
    {
        acceptor.async_accept([this](beast::error_code ec, tcp::socket socket) {
            if (ec == asio::error::operation_aborted)
                return;
            if (!ec)
                std::make_shared<Session>(std::move(socket), pool, answer)->read();
            accept();
        });
    }
};

Server::Server() = default;

Server::~Server() { stop(); }

void Server::add_tool(Tool tool) { m_tools.push_back(std::move(tool)); }

bool Server::running() const { return m_impl != nullptr; }

unsigned short Server::port() const { return m_impl ? m_impl->port : 0; }

json Server::handle(const json &message) const
{
    if (!message.is_object() || !message.contains("method") || !message["method"].is_string()) {
        // A response from the client needs no answer.
        if (message.is_object() && (message.contains("result") || message.contains("error")))
            return nullptr;
        return rpc_error(nullptr, -32600, "Invalid request");
    }
    if (!message.contains("id"))
        return nullptr; // notification

    const json        id     = message["id"];
    const std::string method = message["method"].get<std::string>();
    const json        params = message.contains("params") && message["params"].is_object() ? message["params"] : json::object();
    auto              reply  = [&id](const json &result) { return json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}; };

    if (method == "initialize") {
        std::string version = "2025-06-18";
        if (params.contains("protocolVersion") && params["protocolVersion"].is_string()) {
            const std::string asked = params["protocolVersion"].get<std::string>();
            if (asked == "2024-11-05" || asked == "2025-03-26" || asked == "2025-06-18" || asked == "2025-11-25")
                version = asked;
        }
        return reply({{"protocolVersion", version},
                      {"capabilities", {{"tools", json::object()}}},
                      {"serverInfo", {{"name", m_name}, {"version", m_version}}},
                      {"instructions", m_instructions}});
    }
    if (method == "ping")
        return reply(json::object());
    if (method == "tools/list") {
        json tools = json::array();
        for (const Tool &tool : m_tools)
            tools.push_back({{"name", tool.name},
                             {"description", tool.description},
                             {"inputSchema", tool.input_schema},
                             {"annotations", {{"readOnlyHint", tool.read_only}}}});
        return reply({{"tools", tools}});
    }
    if (method == "tools/call") {
        if (!params.contains("name") || !params["name"].is_string())
            return rpc_error(id, -32602, "Missing tool name");
        const std::string name      = params["name"].get<std::string>();
        const json        arguments = params.contains("arguments") && params["arguments"].is_object() ? params["arguments"] : json::object();
        for (const Tool &tool : m_tools) {
            if (tool.name != name)
                continue;
            ToolResult result;
            try {
                result = tool.run(arguments);
            } catch (const std::exception &ex) {
                result = ToolResult::error(ex.what());
            }
            return reply({{"content", result.content}, {"isError", result.is_error}});
        }
        return rpc_error(id, -32602, "Unknown tool: " + name);
    }
    return rpc_error(id, -32601, "Method not found: " + method);
}

bool Server::start(unsigned short port, const std::string &token, const std::string &name,
                   const std::string &version, const std::string &instructions, std::string &error)
{
    stop();
    if (token.size() < 16) {
        error = "The token is too short";
        return false;
    }
    m_token        = token;
    m_name         = name;
    m_version      = version;
    m_instructions = instructions;
    m_stopping     = false;

    auto impl    = std::make_unique<Impl>();
    impl->answer = [this](const Request &request) {
        Response response{http::status::ok, request.version()};
        response.keep_alive(request.keep_alive());
        auto finish = [&response](http::status status, const std::string &body) {
            response.result(status);
            if (!body.empty())
                response.set(http::field::content_type, "application/json");
            response.body() = body;
            response.prepare_payload();
            return response;
        };

        const std::string target = std::string(request.target());
        const std::string path   = target.substr(0, target.find('?'));
        const std::string prefix = "/mcp/";
        bool              allowed = false;
        if (path.compare(0, prefix.size(), prefix) == 0)
            allowed = same_secret(path.substr(prefix.size()), m_token);
        else if (path == "/mcp")
            allowed = same_secret(std::string(request[http::field::authorization]), "Bearer " + m_token);
        else
            return finish(http::status::not_found, "");
        // 404 rather than 401, so clients do not start an OAuth sign-in.
        if (!allowed)
            return finish(http::status::not_found, "");
        if (request.method() != http::verb::post)
            return finish(http::status::method_not_allowed, "");

        const json message = json::parse(request.body(), nullptr, false);
        if (message.is_discarded())
            return finish(http::status::bad_request, rpc_error(nullptr, -32700, "Parse error").dump());
        const json reply = this->handle(message);
        if (reply.is_null())
            return finish(http::status::accepted, "");
        return finish(http::status::ok, reply.dump(-1, ' ', false, json::error_handler_t::replace));
    };

    beast::error_code ec;
    const tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), port);
    impl->acceptor.open(endpoint.protocol(), ec);
#ifndef _WIN32
    // On Windows this option would let two programs share the port.
    if (!ec) impl->acceptor.set_option(asio::socket_base::reuse_address(true), ec);
#endif
    if (!ec) impl->acceptor.bind(endpoint, ec);
    if (!ec) impl->acceptor.listen(asio::socket_base::max_listen_connections, ec);
    if (ec) {
        error = "Port " + std::to_string(port) + " is not available: " + ec.message();
        return false;
    }
    impl->port = impl->acceptor.local_endpoint().port();
    impl->accept();
    impl->thread = std::thread([io = &impl->io]() { io->run(); });
    m_impl       = std::move(impl);
    return true;
}

void Server::stop()
{
    if (!m_impl)
        return;
    m_stopping = true;
    m_impl->io.stop();
    if (m_impl->thread.joinable())
        m_impl->thread.join();
    m_impl->pool.join();
    m_impl.reset();
}

}} // namespace Slic3r::mcp
