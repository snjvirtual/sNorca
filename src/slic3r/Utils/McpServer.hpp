#pragma once

// A small MCP server (Model Context Protocol, "streamable HTTP" transport) on
// 127.0.0.1, so AI clients can call tools inside the running application.
//
// It knows nothing about the GUI: tools are registered by the caller and run on
// worker threads. Every request must carry the token, either as
// "Authorization: Bearer <token>" or as the last part of the path (/mcp/<token>).

#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

namespace Slic3r { namespace mcp {

struct ToolResult
{
    nlohmann::json content  = nlohmann::json::array();
    bool           is_error = false;

    static ToolResult text(const std::string &value);
    static ToolResult json(const nlohmann::json &value);
    static ToolResult error(const std::string &message);
    static ToolResult image(const std::string &bytes, const std::string &mime_type);
};

struct Tool
{
    std::string    name;
    std::string    description;
    nlohmann::json input_schema;
    bool           read_only = false;
    // Receives the call's "arguments" object. May throw; the text goes to the model.
    std::function<ToolResult(const nlohmann::json &)> run;
};

class Server
{
public:
    Server();
    ~Server();
    Server(const Server &)            = delete;
    Server &operator=(const Server &) = delete;

    // Register all tools before start().
    void add_tool(Tool tool);

    bool start(unsigned short port, const std::string &token, const std::string &name,
               const std::string &version, const std::string &instructions, std::string &error);
    void stop();

    bool           running() const;
    unsigned short port() const;
    // True while stop() is waiting for tool calls: long calls should give up.
    bool stopping() const { return m_stopping.load(); }

    // The JSON-RPC layer, without the network. Returns null for notifications.
    nlohmann::json handle(const nlohmann::json &message) const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
    std::vector<Tool>     m_tools;
    std::string           m_token, m_name, m_version, m_instructions;
    std::atomic<bool>     m_stopping{false};
};

std::string make_token();
std::string base64_encode(const std::string &bytes);

}} // namespace Slic3r::mcp
