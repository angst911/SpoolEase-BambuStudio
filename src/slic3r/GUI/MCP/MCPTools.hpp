#ifndef slic3r_MCP_Tools_hpp_
#define slic3r_MCP_Tools_hpp_

#include <string>
#include "nlohmann/json.hpp"

namespace Slic3r {
namespace GUI {
namespace MCPTools {

// Tools added on top of the MCPDispatcher set: plates, objects, presets, per-object settings,
// slice results, warnings, project open/save, G-code export and plate images.
// Everything here runs on the wx main thread, called from MCPDispatcher::handle_tools_call().

using ToolFn = nlohmann::json (*)(const nlohmann::json& args);

// Appends this file's tool definitions to the tools/list array.
void append_tool_definitions(nlohmann::json& tools);

// The tool with this name, or nullptr when it is not one of this file's tools.
ToolFn find_tool(const std::string& name);

// Why a plate cannot be sliced, naming the objects: outside the plate, taller than the printer,
// and the warnings Bambu Studio shows for it. Empty array when nothing was found.
nlohmann::json plate_problems(int plate_index);

// A tool result may carry a PNG under this key; the dispatcher returns it as MCP image content.
extern const char* const IMAGE_KEY;

} // namespace MCPTools
} // namespace GUI
} // namespace Slic3r

#endif // slic3r_MCP_Tools_hpp_
