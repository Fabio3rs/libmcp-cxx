module;

#include <mcp/server.hpp>

export module mcp;

export namespace mcp {
using ::mcp::Json;
using ::mcp::ValidationError;
using ::mcp::ParseError;
using ::mcp::ToolError;
using ::mcp::ToolResult;
using ::mcp::ToolAnnotations;
using ::mcp::ToolDefinition;
using ::mcp::ToolGroup;
using ::mcp::ToolContract;
using ::mcp::expected_traits;
using ::mcp::enum_entry;
using ::mcp::enum_traits;
using ::mcp::variant_traits;
using ::mcp::variant_tags;
using ::mcp::untagged_variant;
using ::mcp::tool_error_traits;
using ::mcp::make_tool;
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
using ::mcp::type_list_contains;
using ::mcp::type_list_contains_v;
using ::mcp::presence;
using ::mcp::optional_traits;
using ::mcp::is_optional_v;
using ::mcp::member_pointer_traits;
using ::mcp::FieldAccessor;
using ::mcp::IndexedReflectionProvider;
using ::mcp::member_accessor;
using ::mcp::indexed_accessor;
using ::mcp::accessor_descriptor;
using ::mcp::accessed_field;
using ::mcp::indexed_field;
using ::mcp::indexed_fields;
using ::mcp::reflected_type_traits;
using ::mcp::field_count_v;
using ::mcp::field_list_t;
using ::mcp::field_t;
using ::mcp::field_value_t;
using ::mcp::describe;
using ::mcp::get_field;
using ::mcp::find_field_index;

using ::mcp::SchemaDirection;
using ::mcp::codec;
using ::mcp::Decodable;
using ::mcp::Encodable;
using ::mcp::SchemaProvider;
using ::mcp::read_value;
using ::mcp::write_value;
using ::mcp::schema;
using ::mcp::decode;
using ::mcp::encode;
using ::mcp::argument_descriptor;
using ::mcp::argument_pack;
using ::mcp::arg;
using ::mcp::arguments;
using ::mcp::argument_names;
using ::mcp::args;
using ::mcp::function_traits;
using ::mcp::callable_traits;
}
