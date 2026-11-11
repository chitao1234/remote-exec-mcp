#include "mux/mux_session.h"

#include <cstddef>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "core/blocking_pool.h"
#include "core/event_loop.h"
#include "core/json_value.h"
#include "core/logging.h"
#include "exec/exec_service.h"
#include "generated/wire_codecs.h"
#include "mux/envelope.h"
#include "mux/mux_forward.h"
#include "platform/platform.h"
#include "rpc/reactor_router.h"

namespace {

const std::size_t MAX_STREAM_INPUT_BYTES =
    static_cast<std::size_t>(remote_exec::contract::limits::kMaxEnvelopeBytes) + 10U;

std::string bytes_to_string(const std::vector<std::uint8_t>& bytes) {
    return std::string(bytes.begin(), bytes.end());
}

std::vector<std::uint8_t> string_to_bytes(const std::string& value) {
    return std::vector<std::uint8_t>(value.begin(), value.end());
}

std::string hex_instance_id(const std::string& value) {
    static const char* const digits = "0123456789abcdef";
    std::string output;
    output.reserve(32U);
    for (std::size_t i = 0U; i < 16U; ++i) {
        const unsigned char byte = i < value.size() ? static_cast<unsigned char>(value[i]) : 0U;
        output.push_back(digits[byte >> 4U]);
        output.push_back(digits[byte & 0x0fU]);
    }
    return output;
}

std::string make_connection_id(std::uint64_t connection_id) {
    std::ostringstream out;
    out << "mux_" << connection_id << "_" << platform::monotonic_ms();
    return out.str();
}

std::uint32_t clamp_u32(unsigned long value) {
    return value > 0xffffffffUL ? 0xffffffffU : static_cast<std::uint32_t>(value);
}

bool is_success_status(int status) {
    return status >= 200 && status < 300;
}

remote_exec::contract::ErrorKind error_kind_for_status(int status) {
    using remote_exec::contract::ErrorKind;
    if (status == 400 || status == 405 || status == 413 || status == 422 || status == 431) {
        return ErrorKind::InvalidInput;
    }
    if (status == 401 || status == 403) {
        return ErrorKind::PermissionDenied;
    }
    if (status == 404) {
        return ErrorKind::NotFound;
    }
    if (status == 408) {
        return ErrorKind::Timeout;
    }
    if (status == 409) {
        return ErrorKind::Conflict;
    }
    if (status == 429) {
        return ErrorKind::ResourceExhausted;
    }
    if (status == 501) {
        return ErrorKind::Unsupported;
    }
    if (status == 503) {
        return ErrorKind::Unavailable;
    }
    return ErrorKind::Internal;
}

bool kind_is_retryable(remote_exec::contract::ErrorKind kind) {
    using remote_exec::contract::ErrorKind;
    return kind == ErrorKind::Unavailable || kind == ErrorKind::Timeout
           || kind == ErrorKind::ResourceExhausted;
}

bool route_for_request(
    remote_exec::contract::MessageKind kind,
    remote_exec::contract::MessageKind* response_kind,
    server_contract::RouteId* route
) {
    using remote_exec::contract::MessageKind;
    switch (kind) {
    case MessageKind::TargetInfoRequest:
        *response_kind = MessageKind::TargetInfoResponse;
        *route = server_contract::ROUTE_TARGET_INFO;
        return true;
    case MessageKind::ExecStartRequest:
        *response_kind = MessageKind::ExecStartResponse;
        *route = server_contract::ROUTE_EXEC_START;
        return true;
    case MessageKind::ExecWriteRequest:
        *response_kind = MessageKind::ExecWriteResponse;
        *route = server_contract::ROUTE_EXEC_WRITE;
        return true;
    case MessageKind::PatchApplyRequest:
        *response_kind = MessageKind::PatchApplyResponse;
        *route = server_contract::ROUTE_PATCH_APPLY;
        return true;
    case MessageKind::ImageReadRequest:
        *response_kind = MessageKind::ImageReadResponse;
        *route = server_contract::ROUTE_IMAGE_READ;
        return true;
    case MessageKind::FileReadRequest:
        *response_kind = MessageKind::FileReadResponse;
        *route = server_contract::ROUTE_FILE_READ;
        return true;
    case MessageKind::FileWriteRequest:
        *response_kind = MessageKind::FileWriteResponse;
        *route = server_contract::ROUTE_FILE_WRITE;
        return true;
    case MessageKind::FileEditRequest:
        *response_kind = MessageKind::FileEditResponse;
        *route = server_contract::ROUTE_FILE_EDIT;
        return true;
    default:
        return false;
    }
}

} // namespace

MuxSession::Options::Options()
    : config(nullptr), metadata(nullptr), router(nullptr), exec(nullptr), pool(nullptr),
      loop(nullptr), connection_id(0U), send(), reset(), open_stream(), queued_bytes(), hello(),
      close() {
}

MuxSession::MuxSession(const Options& options)
    : options_(options), closed_(false), control_stream_seen_(false), hello_complete_(false),
      control_stream_id_(0U), control_input_(), broker_id_(), streams_(), raw_streams_(),
      forward_() {
    MuxForwardManager::Options forward_options;
    forward_options.limits =
        options_.config != nullptr ? &options_.config->port_forward_limits : nullptr;
    forward_options.loop = options_.loop;
    forward_options.pool = options_.pool;
    forward_options.open_stream = options_.open_stream;
    forward_options.queued_bytes = options_.queued_bytes;
    forward_options.send =
        [this](std::uint32_t stream_id, const std::vector<std::uint8_t>& bytes, bool finish) {
            send_raw(stream_id, bytes, finish);
        };
    forward_options.reset = [this](std::uint32_t stream_id) {
        if (options_.reset) {
            options_.reset(stream_id);
        }
    };
    forward_options.mark_raw = [this](std::uint32_t stream_id) { mark_raw_stream(stream_id); };
    forward_options.forget_raw = [this](std::uint32_t stream_id) { forget_raw_stream(stream_id); };
    forward_.reset(new MuxForwardManager(forward_options));
}

MuxSession::~MuxSession() {
    if (forward_) {
        forward_->close();
    }
}

void MuxSession::on_stream_opened(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    if (!control_stream_seen_) {
        control_stream_seen_ = true;
        control_stream_id_ = stream_id;
        return;
    }
    streams_[stream_id] = StreamState();
}

void MuxSession::on_stream_data(std::uint32_t stream_id, const std::vector<std::uint8_t>& data) {
    if (closed_) {
        return;
    }
    if (control_stream_seen_ && stream_id == control_stream_id_) {
        if (control_input_.size() > MAX_STREAM_INPUT_BYTES
            || data.size() > MAX_STREAM_INPUT_BYTES - control_input_.size()) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::InvalidInput,
                "bad_request",
                "mux control envelope is too large",
                false
            );
            request_close();
            return;
        }
        control_input_.insert(control_input_.end(), data.begin(), data.end());
        process_control_stream();
        return;
    }

    if (is_raw_stream(stream_id)) {
        if (forward_) {
            forward_->on_stream_data(stream_id, data);
        }
        return;
    }

    std::map<std::uint32_t, StreamState>::iterator it = streams_.find(stream_id);
    if (it == streams_.end()) {
        it = streams_.insert(std::make_pair(stream_id, StreamState())).first;
    }
    StreamState& stream = it->second;
    if (stream.handled) {
        return;
    }
    if (stream.input.size() > MAX_STREAM_INPUT_BYTES
        || data.size() > MAX_STREAM_INPUT_BYTES - stream.input.size()) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "mux request envelope is too large",
            false
        );
        streams_.erase(stream_id);
        return;
    }
    stream.input.insert(stream.input.end(), data.begin(), data.end());
    process_request_stream(stream_id);
}

void MuxSession::on_stream_closed(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    if (control_stream_seen_ && stream_id == control_stream_id_) {
        request_close();
        return;
    }
    if (is_raw_stream(stream_id)) {
        raw_streams_.erase(stream_id);
        if (forward_) {
            forward_->on_stream_closed(stream_id);
        }
        return;
    }
    // A request stream may half-close after writing its request; the response is
    // still sent on the same stream.
    std::map<std::uint32_t, StreamState>::iterator it = streams_.find(stream_id);
    if (it != streams_.end() && !it->second.handled) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "mux request stream closed before a complete envelope",
            false
        );
        streams_.erase(it);
    }
}

void MuxSession::on_stream_reset(std::uint32_t stream_id) {
    if (closed_) {
        return;
    }
    if (stream_id == control_stream_id_) {
        request_close();
        return;
    }
    if (is_raw_stream(stream_id)) {
        raw_streams_.erase(stream_id);
        if (forward_) {
            forward_->on_stream_reset(stream_id);
        }
        return;
    }
    streams_.erase(stream_id);
}

void MuxSession::on_connection_closed() {
    closed_ = true;
    if (forward_) {
        forward_->close();
    }
}

bool MuxSession::closed() const {
    return closed_;
}

void MuxSession::process_control_stream() {
    for (;;) {
        remote_exec::contract::MessageKind kind = remote_exec::contract::MessageKind::Error;
        std::vector<std::uint8_t> body;
        std::size_t consumed = 0U;
        const remote_exec::mux::EnvelopeStatus status =
            remote_exec::mux::decode_envelope_status(control_input_, &kind, &body, &consumed);
        if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
            return;
        }
        if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
            send_error(
                control_stream_id_,
                remote_exec::contract::ErrorKind::InvalidInput,
                "bad_request",
                "invalid mux control envelope",
                false
            );
            request_close();
            return;
        }
        control_input_.erase(
            control_input_.begin(),
            control_input_.begin() + static_cast<std::ptrdiff_t>(consumed)
        );

        if (!hello_complete_) {
            if (!handle_hello(body)) {
                return;
            }
            continue;
        }
        handle_control_message(kind, body);
        if (closed_) {
            return;
        }
    }
}

bool MuxSession::handle_hello(const std::vector<std::uint8_t>& body) {
    if (options_.config == nullptr || options_.metadata == nullptr) {
        request_close();
        return false;
    }

    Json hello = Json::parse(bytes_to_string(body), nullptr, false);
    if (hello.is_discarded() || !hello.is_object()) {
        send_error(
            control_stream_id_,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid mux hello body",
            false
        );
        request_close();
        return false;
    }

    unsigned long protocol_version = 0UL;
    std::string broker_id;
    try {
        protocol_version = hello.value("protocol_version", 0UL);
        broker_id = hello.value("broker_id", std::string());
    } catch (const Json::exception&) {
        send_error(
            control_stream_id_,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid mux hello fields",
            false
        );
        request_close();
        return false;
    }

    if (protocol_version != remote_exec::contract::kProtocolVersion) {
        log_message(LOG_WARN, "mux", "mux hello protocol version mismatch");
        request_close();
        return false;
    }
    if (broker_id.empty()) {
        log_message(LOG_WARN, "mux", "mux hello used an empty broker id");
        request_close();
        return false;
    }

    broker_id_ = broker_id;
    hello_complete_ = true;
    if (options_.hello) {
        options_.hello(broker_id_);
    }

    const std::string welcome = welcome_body();
    send_stream(
        remote_exec::contract::MessageKind::Welcome,
        control_stream_id_,
        string_to_bytes(welcome),
        false
    );
    return !closed_;
}

void MuxSession::handle_control_message(
    remote_exec::contract::MessageKind kind,
    const std::vector<std::uint8_t>& body
) {
    using remote_exec::contract::MessageKind;
    switch (kind) {
    case MessageKind::Ping:
        send_control(MessageKind::Pong, body, false);
        return;
    case MessageKind::Pong:
        return;
    case MessageKind::ForwardRegister:
        handle_forward_register(body);
        return;
    case MessageKind::ForwardRemove:
        handle_forward_remove(body);
        return;
    case MessageKind::Error:
        log_message(LOG_WARN, "mux", "broker sent a control-stream error");
        return;
    default:
        log_message(LOG_WARN, "mux", "unexpected mux control message");
        request_close();
        return;
    }
}

void MuxSession::handle_forward_register(const std::vector<std::uint8_t>& body) {
    remote_exec::wire::ForwardRegister registration;
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    std::string decode_error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &registration, &decode_error)) {
        send_error(
            control_stream_id_,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid forward registration",
            false
        );
        return;
    }

    std::string error;
    std::string bound_endpoint;
    bool registered = false;
    if (forward_) {
        registered = forward_->register_forward(registration, &error, &bound_endpoint);
    } else {
        error = "forwarding is unavailable";
    }

    remote_exec::wire::ForwardRegisterAck ack;
    ack.forward_id = registration.forward_id;
    if (registered && !bound_endpoint.empty()) {
        ack.listen_endpoint.has = true;
        ack.listen_endpoint.value = bound_endpoint;
    }
    if (!registered) {
        ack.error.has = true;
        ack.error.value.kind = "internal";
        ack.error.value.code = "port_bind_failed";
        ack.error.value.message = error.empty() ? "forward registration failed" : error;
        ack.error.value.retryable = false;
    }
    send_control(
        remote_exec::contract::MessageKind::ForwardRegisterAck,
        string_to_bytes(remote_exec::wire::encode(ack).dump()),
        false
    );
}

void MuxSession::handle_forward_remove(const std::vector<std::uint8_t>& body) {
    remote_exec::wire::ForwardRemove removal;
    const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
    std::string decode_error;
    if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &removal, &decode_error)) {
        send_error(
            control_stream_id_,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid forward removal",
            false
        );
        return;
    }
    if (forward_) {
        forward_->remove_forward(removal.forward_id);
    }

    remote_exec::wire::ForwardRemoveAck ack;
    ack.forward_id = removal.forward_id;
    send_control(
        remote_exec::contract::MessageKind::ForwardRemoveAck,
        string_to_bytes(remote_exec::wire::encode(ack).dump()),
        false
    );
}

void MuxSession::process_request_stream(std::uint32_t stream_id) {
    std::map<std::uint32_t, StreamState>::iterator it = streams_.find(stream_id);
    if (it == streams_.end() || it->second.handled) {
        return;
    }
    StreamState& stream = it->second;

    remote_exec::contract::MessageKind kind = remote_exec::contract::MessageKind::Error;
    std::vector<std::uint8_t> body;
    std::size_t consumed = 0U;
    const remote_exec::mux::EnvelopeStatus status =
        remote_exec::mux::decode_envelope_status(stream.input, &kind, &body, &consumed);
    if (status == remote_exec::mux::EnvelopeStatus::Truncated) {
        return;
    }
    if (status == remote_exec::mux::EnvelopeStatus::Invalid) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "invalid mux request envelope",
            false
        );
        streams_.erase(stream_id);
        return;
    }

    if (kind == remote_exec::contract::MessageKind::ForwardDial) {
        stream.input.erase(
            stream.input.begin(),
            stream.input.begin() + static_cast<std::ptrdiff_t>(consumed)
        );
        const std::vector<std::uint8_t> leftover = stream.input;
        streams_.erase(it);

        remote_exec::wire::ForwardDial dial;
        const Json parsed = Json::parse(bytes_to_string(body), nullptr, false);
        std::string decode_error;
        if (parsed.is_discarded() || !remote_exec::wire::decode(parsed, &dial, &decode_error)
            || !forward_) {
            if (options_.reset) {
                options_.reset(stream_id);
            }
            return;
        }

        mark_raw_stream(stream_id);
        forward_->on_dial(stream_id, dial);
        if (!leftover.empty()) {
            forward_->on_stream_data(stream_id, leftover);
        }
        return;
    }

    stream.handled = true;
    stream.input.clear();
    dispatch_request(stream_id, kind, body);
}

bool MuxSession::is_raw_stream(std::uint32_t stream_id) const {
    return raw_streams_.find(stream_id) != raw_streams_.end();
}

void MuxSession::mark_raw_stream(std::uint32_t stream_id) {
    raw_streams_.insert(stream_id);
}

void MuxSession::forget_raw_stream(std::uint32_t stream_id) {
    raw_streams_.erase(stream_id);
}

void MuxSession::send_raw(
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& bytes,
    bool finish
) {
    if (closed_ || !options_.send) {
        return;
    }
    options_.send(stream_id, bytes, finish);
}

void MuxSession::dispatch_request(
    std::uint32_t stream_id,
    remote_exec::contract::MessageKind kind,
    const std::vector<std::uint8_t>& body
) {
    remote_exec::contract::MessageKind response_kind = remote_exec::contract::MessageKind::Error;
    server_contract::RouteId route = server_contract::ROUTE_UNKNOWN;
    if (!route_for_request(kind, &response_kind, &route)) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::InvalidInput,
            "bad_request",
            "unexpected mux request kind",
            false
        );
        streams_.erase(stream_id);
        return;
    }

    if (route == server_contract::ROUTE_TARGET_INFO) {
        if (options_.router == nullptr) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::Unavailable,
                "unavailable",
                "router unavailable",
                true
            );
            streams_.erase(stream_id);
            return;
        }
        HttpRequest request;
        request.method = "POST";
        request.path = server_contract::route_path(route);
        request.body = bytes_to_string(body);
        request.headers["content-type"] = "application/json";
        if (options_.config != nullptr && !options_.config->http_auth_bearer_token.empty()) {
            request.headers["authorization"] = "Bearer " + options_.config->http_auth_bearer_token;
        }
        const HttpResponse response = options_.router->dispatch(route, request);
        respond(stream_id, response_kind, response);
        streams_.erase(stream_id);
        return;
    }

    if (kind == remote_exec::contract::MessageKind::ExecStartRequest
        || kind == remote_exec::contract::MessageKind::ExecWriteRequest) {
        dispatch_exec(stream_id, kind, response_kind, route, body);
        return;
    }

    dispatch_blocking(stream_id, response_kind, route, body);
}

void MuxSession::dispatch_exec(
    std::uint32_t stream_id,
    remote_exec::contract::MessageKind kind,
    remote_exec::contract::MessageKind response_kind,
    server_contract::RouteId route,
    const std::vector<std::uint8_t>& body
) {
    if (options_.exec == nullptr || options_.loop == nullptr) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "exec service unavailable",
            true
        );
        streams_.erase(stream_id);
        return;
    }

    std::shared_ptr<HttpRequest> request(new HttpRequest());
    request->method = "POST";
    request->path = server_contract::route_path(route);
    request->body = bytes_to_string(body);
    request->headers["content-type"] = "application/json";
    if (options_.config != nullptr && !options_.config->http_auth_bearer_token.empty()) {
        request->headers["authorization"] = "Bearer " + options_.config->http_auth_bearer_token;
    }

    std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    std::function<void(HttpResponse)> done =
        [weak, loop, stream_id, response_kind](HttpResponse response) {
            std::shared_ptr<HttpResponse> held(new HttpResponse(response));
            loop->post([weak, stream_id, response_kind, held]() {
                std::shared_ptr<MuxSession> self = weak.lock();
                if (self) {
                    self->respond(stream_id, response_kind, *held);
                    self->streams_.erase(stream_id);
                }
            });
        };

    if (kind == remote_exec::contract::MessageKind::ExecStartRequest) {
        options_.exec->start_async(request, done);
    } else {
        options_.exec->write_async(request, done);
    }
}

void MuxSession::dispatch_blocking(
    std::uint32_t stream_id,
    remote_exec::contract::MessageKind response_kind,
    server_contract::RouteId route,
    const std::vector<std::uint8_t>& body
) {
    if (options_.pool == nullptr || options_.router == nullptr || options_.loop == nullptr) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "unavailable",
            "route worker unavailable",
            true
        );
        streams_.erase(stream_id);
        return;
    }

    std::shared_ptr<HttpRequest> request(new HttpRequest());
    request->method = "POST";
    request->path = server_contract::route_path(route);
    request->body = bytes_to_string(body);
    request->headers["content-type"] = "application/json";
    if (options_.config != nullptr && !options_.config->http_auth_bearer_token.empty()) {
        request->headers["authorization"] = "Bearer " + options_.config->http_auth_bearer_token;
    }

    std::weak_ptr<MuxSession> weak = shared_from_this();
    EventLoop* loop = options_.loop;
    const ReactorRouter* router = options_.router;
    const bool posted =
        options_.pool->post([weak, loop, router, route, request, stream_id, response_kind]() {
            std::shared_ptr<HttpResponse> response(
                new HttpResponse(router->dispatch(route, *request))
            );
            loop->post([weak, stream_id, response_kind, response]() {
                std::shared_ptr<MuxSession> self = weak.lock();
                if (self) {
                    self->respond(stream_id, response_kind, *response);
                    self->streams_.erase(stream_id);
                }
            });
        });
    if (!posted) {
        send_error(
            stream_id,
            remote_exec::contract::ErrorKind::Unavailable,
            "busy",
            "blocking worker pool is full",
            true
        );
        streams_.erase(stream_id);
    }
}

void MuxSession::respond(
    std::uint32_t stream_id,
    remote_exec::contract::MessageKind response_kind,
    const HttpResponse& response
) {
    if (closed_ || streams_.find(stream_id) == streams_.end()) {
        return;
    }
    if (is_success_status(response.status)) {
        send_stream(response_kind, stream_id, string_to_bytes(response.body), true);
        return;
    }

    std::string code = "http_error";
    std::string message = "daemon request failed";
    Json parsed = Json::parse(response.body, nullptr, false);
    if (!parsed.is_discarded() && parsed.is_object()) {
        const Json::const_iterator code_it = parsed.find("code");
        if (code_it != parsed.end() && code_it->is_string()) {
            code = code_it->get<std::string>();
        }
        const Json::const_iterator message_it = parsed.find("message");
        if (message_it != parsed.end() && message_it->is_string()) {
            message = message_it->get<std::string>();
        }
    }

    const remote_exec::contract::ErrorKind kind = error_kind_for_status(response.status);
    send_error(stream_id, kind, code, message, kind_is_retryable(kind));
}

void MuxSession::send_error(
    std::uint32_t stream_id,
    remote_exec::contract::ErrorKind kind,
    const std::string& code,
    const std::string& message,
    bool retryable
) {
    if (closed_) {
        return;
    }
    Json wire;
    wire["kind"] = remote_exec::contract::error_kind_name(kind);
    wire["code"] = code;
    wire["message"] = message;
    wire["retryable"] = retryable;
    send_stream(
        remote_exec::contract::MessageKind::Error,
        stream_id,
        string_to_bytes(wire.dump()),
        true
    );
}

void MuxSession::send_control(
    remote_exec::contract::MessageKind kind,
    const std::vector<std::uint8_t>& body,
    bool finish
) {
    if (closed_ || !control_stream_seen_) {
        return;
    }
    send_stream(kind, control_stream_id_, body, finish);
}

void MuxSession::send_stream(
    remote_exec::contract::MessageKind kind,
    std::uint32_t stream_id,
    const std::vector<std::uint8_t>& body,
    bool finish
) {
    if (closed_) {
        return;
    }
    const std::vector<std::uint8_t> encoded = remote_exec::mux::encode_envelope(kind, body);
    if (encoded.empty()) {
        if (kind != remote_exec::contract::MessageKind::Error) {
            send_error(
                stream_id,
                remote_exec::contract::ErrorKind::ResourceExhausted,
                "response_too_large",
                "mux response exceeds the envelope limit",
                false
            );
        }
        return;
    }
    if (options_.send) {
        options_.send(stream_id, encoded, finish);
    }
}

void MuxSession::request_close() {
    if (closed_) {
        return;
    }
    closed_ = true;
    if (options_.close) {
        options_.close();
    }
}

std::string MuxSession::welcome_body() const {
    const DaemonConfig& config = *options_.config;
    const AppMetadata& metadata = *options_.metadata;

    std::vector<std::string> capabilities;
    capabilities.push_back("mux");
    capabilities.push_back("file");
    capabilities.push_back("forward");
    if (config.allow_exec) {
        capabilities.push_back("exec");
    }
    if (config.allow_apply_patch) {
        capabilities.push_back("apply_patch");
    }
    if (metadata.capabilities.supports_pty) {
        capabilities.push_back("pty");
    }
    if (config.allow_exec) {
        capabilities.push_back("image");
    }
    capabilities.push_back("transfer_http");

    const std::string daemon_id = config.daemon_id.empty() ? config.target : config.daemon_id;
    Json welcome;
    welcome["protocol_version"] = remote_exec::contract::kProtocolVersion;
    welcome["daemon_id"] = daemon_id;
    welcome["instance_id"] = hex_instance_id(metadata.daemon_instance_id);
    welcome["connection_id"] = make_connection_id(options_.connection_id);
    welcome["capabilities"] = capabilities;
    welcome["max_sessions"] = clamp_u32(config.max_open_sessions);
    welcome["max_forward_streams"] = clamp_u32(config.port_forward_limits.max_active_tcp_streams);
    welcome["max_streams_per_forward"] =
        clamp_u32(config.port_forward_limits.max_active_tcp_streams);
    welcome["max_forward_queued_bytes"] =
        static_cast<std::uint64_t>(config.port_forward_limits.max_tunnel_queued_bytes);
    return welcome.dump();
}
