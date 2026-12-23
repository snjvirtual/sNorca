#pragma once

// Lets AI clients (Claude, Gemini, local models) use this running app over MCP:
// the plate, slicing, and the printer the app is connected to.
// Off until turned on from Help > AI Connector.

class wxWindow;

namespace Slic3r { namespace GUI { namespace McpConnector {

// Call on the UI thread.
void start_if_enabled();
void stop();
void show_dialog(wxWindow *parent);

}}} // namespace Slic3r::GUI::McpConnector
