module;

#include <mcp/server.hpp>

export module mcp;

export namespace mcp {
using ::mcp::Json;
using ::mcp::ValidationError;
using ::mcp::ParseError;
using ::mcp::ToolError;
using ::mcp::ToolResult;
using ::mcp::Session;
using ::mcp::Server;
using ::mcp::protocol_version;
using ::mcp::parse_message;
using ::mcp::rpc_error;

using ::mcp::reflect;
using ::mcp::Reflected;
using ::mcp::field_descriptor;
using ::mcp::field;
using ::mcp::visit_fields;
using ::mcp::type_list;
using ::mcp::for_each_type;

using ::mcp::codec;
using ::mcp::schema;
using ::mcp::decode;
using ::mcp::encode;
using ::mcp::argument_descriptor;
using ::mcp::argument_pack;
using ::mcp::arg;
using ::mcp::arguments;
}
