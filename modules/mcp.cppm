module;

#include <mcp/apps.hpp>
#include <mcp/client.hpp>
#include <mcp/json_text.hpp>
#include <mcp/stdio.hpp>

export module mcp;

export namespace mcp {
using ::mcp::apply_modifiers;
using ::mcp::AudioContent;
using ::mcp::AuthContext;
using ::mcp::BlobResourceContents;
using ::mcp::BoundTool;
using ::mcp::CallError;
using ::mcp::CallModifier;
using ::mcp::CallOptions;
using ::mcp::CallOutcome;
#if defined(__cpp_lib_expected) && __cpp_lib_expected >= 202202L
using ::mcp::call_outcome_as_expected;
#endif
using ::mcp::CatalogLimits;
using ::mcp::InitializedObserver;
using ::mcp::InputContinuationLimits;
using ::mcp::CatalogModifier;
using ::mcp::CacheHint;
using ::mcp::CacheOperation;
using ::mcp::CacheScope;
using ::mcp::read_cache_hint;
using ::mcp::Client;
using ::mcp::ClientMetadata;
using ::mcp::ClientMetadataModifier;
using ::mcp::ClientCapabilitiesView;
using ::mcp::ClientExecutor;
using ::mcp::ClientInfo;
using ::mcp::ClientInfoView;
using ::mcp::ClientTransport;
using ::mcp::Compatibility;
using ::mcp::CompletionArguments;
using ::mcp::CompletionReference;
using ::mcp::CompletionRequest;
using ::mcp::CompletionResult;
using ::mcp::compose_configuration;
using ::mcp::ConfigurationModifier;
using ::mcp::Content;
using ::mcp::ContentAnnotations;
using ::mcp::ContentMetadata;
using ::mcp::ContentRole;
using ::mcp::default_protocol_version;
using ::mcp::ElicitationAnswer;
using ::mcp::ElicitationCallback;
using ::mcp::EmbeddedResource;
using ::mcp::enum_entry;
using ::mcp::enum_traits;
using ::mcp::expected_traits;
using ::mcp::FormElicitation;
using ::mcp::Icon;
using ::mcp::IconTheme;
using ::mcp::ImageContent;
using ::mcp::InputRequired;
using ::mcp::InteractiveResult;
using ::mcp::Json;
using ::mcp::make_tool;
using ::mcp::MultimodalResult;
using ::mcp::Structured;
using ::mcp::result;
using ::mcp::decode_content;
using ::mcp::decode_resource_contents;
using ::mcp::multimodal_result;
using ::mcp::parse_message;
using ::mcp::parse_protocol_version;
using ::mcp::ParseError;
using ::mcp::ProgressCallback;
using ::mcp::NotificationCallback;
using ::mcp::ProgressUpdate;
using ::mcp::LogCallback;
using ::mcp::LogMessage;
using ::mcp::PromptArgument;
using ::mcp::PromptDescriptor;
using ::mcp::PromptMessage;
using ::mcp::PromptReference;
using ::mcp::PromptResult;
using ::mcp::PromptsListChanged;
using ::mcp::protocol_version;
using ::mcp::protocol_version_name;
using ::mcp::ProtocolVersion;
using ::mcp::RemoteTask;
using ::mcp::RemoteTool;
using ::mcp::RequestContext;
using ::mcp::RequestObservation;
using ::mcp::RequestObserver;
using ::mcp::RequestOutcome;
using ::mcp::TraceContext;
using ::mcp::Root;
using ::mcp::RootsRequest;
using ::mcp::RootsCallback;
using ::mcp::SamplingRequest;
using ::mcp::SamplingCallback;
using ::mcp::LegacyInputHandlers;
using ::mcp::LogLevel;
using ::mcp::RequestId;
using ::mcp::ResourceContents;
using ::mcp::ResourceLink;
using ::mcp::ResourcesListChanged;
using ::mcp::ResourceTemplate;
using ::mcp::ResourceTemplateReference;
using ::mcp::ResourceUpdated;
using ::mcp::ResourceUpdateCallback;
using ::mcp::rpc_error;
using ::mcp::run_stdio;
using ::mcp::SchemaCompatibility;
using ::mcp::Server;
using ::mcp::ServerInfo;
using ::mcp::ServerInfoPublication;
using ::mcp::ServerInfoView;
using ::mcp::ServerMetadata;
using ::mcp::ServerMetadataModifier;
using ::mcp::Session;
using ::mcp::SessionContext;
using ::mcp::stdio_client_transport;
using ::mcp::StdioExecutor;
using ::mcp::StdioAuthorization;
using ::mcp::StdioModifier;
using ::mcp::StdioOptions;
using ::mcp::StdioRequestObservation;
using ::mcp::StdioRequestObserver;
using ::mcp::StdioRequestOutcome;
using ::mcp::SubscriptionAcknowledged;
using ::mcp::SubscriptionCallback;
using ::mcp::SubscriptionEnd;
using ::mcp::SubscriptionEvent;
using ::mcp::SubscriptionFilter;
using ::mcp::SubscriptionOptions;
using ::mcp::SubscriptionModifier;
using ::mcp::OperationScopeModifier;
using ::mcp::OperationModifier;
using ::mcp::TaskExecution;
using ::mcp::TaskCompletionStatus;
using ::mcp::TaskHandle;
using ::mcp::TaskInputRequest;
using ::mcp::valid_task_input_response;
using ::mcp::TaskStorage;
using ::mcp::TaskStore;
using ::mcp::TaskStoreModifier;
using ::mcp::TaskStoreOptions;
using ::mcp::TextContent;
using ::mcp::TextResourceContents;
using ::mcp::tool_error_traits;
using ::mcp::ToolAnnotations;
using ::mcp::ToolCompatibility;
using ::mcp::ToolContract;
using ::mcp::ToolDefinition;
using ::mcp::ToolError;
using ::mcp::ToolErrorDetails;
using ::mcp::ToolExecution;
using ::mcp::ToolGroup;
using ::mcp::ToolImplementation;
using ::mcp::ToolInput;
using ::mcp::ToolListPage;
using ::mcp::ResourceReadResult;
using ::mcp::RemotePromptMessage;
using ::mcp::PromptReadResult;
using ::mcp::ToolModifier;
using ::mcp::ToolOutput;
using ::mcp::ToolRegistration;
using ::mcp::ToolResult;
using ::mcp::ToolsListChanged;
using ::mcp::TypedCallResult;
using ::mcp::TypedTaskCall;
using ::mcp::TypedTaskHandle;
using ::mcp::TypedTaskSnapshot;
using ::mcp::untagged_variant;
using ::mcp::UrlElicitation;
using ::mcp::UrlElicitationCallback;
using ::mcp::user_message;
using ::mcp::ValidationError;
using ::mcp::variant_tags;
using ::mcp::variant_traits;

using ::mcp::accessed_field;
using ::mcp::accessor_descriptor;
using ::mcp::container_traits;
using ::mcp::ContainerKind;
using ::mcp::describe;
using ::mcp::field;
using ::mcp::field_count_v;
using ::mcp::field_descriptor;
using ::mcp::field_list_t;
using ::mcp::field_t;
using ::mcp::field_value_t;
using ::mcp::FieldAccessor;
using ::mcp::find_field_index;
using ::mcp::for_each_type;
using ::mcp::get_field;
using ::mcp::indexed_accessor;
using ::mcp::indexed_field;
using ::mcp::indexed_fields;
using ::mcp::IndexedReflectionProvider;
using ::mcp::is_optional_v;
using ::mcp::member_accessor;
using ::mcp::member_pointer_traits;
using ::mcp::optional_traits;
using ::mcp::presence;
using ::mcp::reflect;
using ::mcp::Reflected;
using ::mcp::reflected_type_traits;
using ::mcp::type_list;
using ::mcp::type_list_contains;
using ::mcp::type_list_contains_v;
using ::mcp::visit_fields;

using ::mcp::arg;
using ::mcp::args;
using ::mcp::argument_descriptor;
using ::mcp::argument_names;
using ::mcp::argument_pack;
using ::mcp::arguments;
using ::mcp::ArraySchema;
using ::mcp::BooleanSchema;
using ::mcp::callable_traits;
using ::mcp::ChoiceSchema;
using ::mcp::codec;
using ::mcp::Decodable;
using ::mcp::decode;
using ::mcp::decode_output;
using ::mcp::Encodable;
using ::mcp::encode;
using ::mcp::encode_input;
using ::mcp::encode_json_text;
using ::mcp::function_traits;
using ::mcp::LegacyJsonSchema;
using ::mcp::NullSchema;
using ::mcp::NumberSchema;
using ::mcp::ObjectSchema;
using ::mcp::param;
using ::mcp::params;
using ::mcp::PropertySchema;
using ::mcp::read_value;
using ::mcp::ReferenceSchema;
using ::mcp::Schema;
using ::mcp::schema;
using ::mcp::schema_json;
using ::mcp::schema_model;
using ::mcp::SchemaDefinition;
using ::mcp::SchemaDirection;
using ::mcp::SchemaDocument;
using ::mcp::SchemaNumber;
using ::mcp::SchemaProvider;
using ::mcp::SchemaPtr;
using ::mcp::StringSchema;
using ::mcp::TaggedAlternativeSchema;
using ::mcp::TaggedVariantSchema;
using ::mcp::write_value;
} // namespace mcp

export namespace mcp::call_args {
using ::mcp::call_args::Deadline;
using ::mcp::call_args::MaxResponseSize;
using ::mcp::call_args::Metadata;
using ::mcp::call_args::OnElicitation;
using ::mcp::call_args::OnProgress;
using ::mcp::call_args::OnNotification;
using ::mcp::call_args::OnLog;
using ::mcp::call_args::LogLevel;
using ::mcp::call_args::OnRoots;
using ::mcp::call_args::OnSampling;
using ::mcp::call_args::OnUrlElicitation;
using ::mcp::call_args::RequestCapabilities;
using ::mcp::call_args::StopToken;
using ::mcp::call_args::Timeout;
using ::mcp::call_args::Trace;
} // namespace mcp::call_args

export namespace mcp::tool_args {
using ::mcp::tool_args::Concurrent;
using ::mcp::tool_args::Description;
using ::mcp::tool_args::Destructive;
using ::mcp::tool_args::Execution;
using ::mcp::tool_args::Icons;
using ::mcp::tool_args::Idempotent;
using ::mcp::tool_args::Metadata;
using ::mcp::tool_args::OpenWorld;
using ::mcp::tool_args::ReadOnly;
using ::mcp::tool_args::RequireClientCapability;
using ::mcp::tool_args::RequireClientExtension;
using ::mcp::tool_args::RequireScope;
using ::mcp::tool_args::Title;
} // namespace mcp::tool_args

export namespace mcp::stdio_args {
using ::mcp::stdio_args::ObserveRequests;
using ::mcp::stdio_args::Authorize;
using ::mcp::stdio_args::DiscoveryTimeout;
using ::mcp::stdio_args::LegacyInputTimeout;
using ::mcp::stdio_args::Executor;
using ::mcp::stdio_args::Identity;
using ::mcp::stdio_args::MaxConcurrentRequests;
using ::mcp::stdio_args::MaxInFlightBytes;
using ::mcp::stdio_args::MaxJsonDepth;
using ::mcp::stdio_args::MaxMessageBytes;
using ::mcp::stdio_args::MaxParallelClientRequests;
using ::mcp::stdio_args::MaxResponseBytes;
} // namespace mcp::stdio_args

export namespace mcp::server_args {
using ::mcp::server_args::Description;
using ::mcp::server_args::Icons;
using ::mcp::server_args::Instructions;
using ::mcp::server_args::Metadata;
using ::mcp::server_args::PublishServerInfo;
using ::mcp::server_args::Title;
using ::mcp::server_args::WebsiteUrl;
} // namespace mcp::server_args

export namespace mcp::client_args {
using ::mcp::client_args::Description;
using ::mcp::client_args::Icons;
using ::mcp::client_args::Title;
using ::mcp::client_args::WebsiteUrl;
} // namespace mcp::client_args

export namespace mcp::subscription_args {
using ::mcp::subscription_args::MaxActive;
using ::mcp::subscription_args::MaxPendingBytes;
using ::mcp::subscription_args::MaxPendingEvents;
using ::mcp::subscription_args::MaxResourceUris;
} // namespace mcp::subscription_args

export namespace mcp::task_store_args {
using ::mcp::task_store_args::Capacity;
using ::mcp::task_store_args::MaxInputRequests;
using ::mcp::task_store_args::MaxResultBytes;
using ::mcp::task_store_args::MaxStoredBytes;
using ::mcp::task_store_args::Ttl;
} // namespace mcp::task_store_args

export namespace mcp::catalog_args {
using ::mcp::catalog_args::MaxBytesPerPage;
using ::mcp::catalog_args::MaxItemsPerPage;
} // namespace mcp::catalog_args

export namespace mcp::apps {
using ::mcp::apps::add_resource;
using ::mcp::apps::client_extensions;
using ::mcp::apps::read_tool_ui;
using ::mcp::apps::supports;
using ::mcp::apps::ToolUi;
using ::mcp::apps::ToolVisibility;
using ::mcp::apps::extension_id;
using ::mcp::apps::mime_type;
using ::mcp::apps::read_resource;
using ::mcp::apps::Resource;
using ::mcp::apps::ResourceRenderer;
using ::mcp::apps::ResourceCsp;
using ::mcp::apps::ResourceMetadata;
using ::mcp::apps::ResourcePermissions;
} // namespace mcp::apps
