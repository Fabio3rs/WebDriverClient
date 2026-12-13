export module webdriverclient.bidi.message_types;

import std;
export import webdriverclient.bidi.types.core;

export namespace bidi::core {

// Spec: BiDi message ID type (safe integer range 2^53-1)
using id_type = std::uint64_t;

// Spec: Parsed response structure
struct ParsedResponse {
    id_type id{};
    bool is_success{};
    boost::json::object result;
    std::optional<bidi::ErrorCode>
        error_code;             // Strong-typed W3C BiDi error code
    std::string error_code_raw; // Raw error string for unknown/future codes
    std::string error_message;
    std::string stacktrace; // W3C BiDi: optional, execution stack on errors
    // Additional fields for traceability/telemetry
    std::string method;   // original command method
    std::string trace_id; // locally generated trace id for correlation
    std::string raw_json; // raw received payload
    std::source_location trace_location; // where send_command was called
    std::chrono::steady_clock::duration
        latency{};               // duration between send and response
    bool timeout_expired{false}; // true if locally constructed due to timeout
    bool has_id{true}; // False for protocol errors with a null wire ID
};

// Spec: Parsed event structure
struct ParsedEvent {
    std::string method;
    boost::json::object params;
};

} // namespace bidi::core
