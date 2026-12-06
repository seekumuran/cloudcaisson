// RpcGuard on bb-wire connections (built only where bb-wire has a reactor backend).

#include "blackbox/policy/rpc_guard.hpp"
#include "blackbox/wire/connection.hpp"

namespace blackbox::policy {

void attach(const std::shared_ptr<RpcGuard>& guard, wire::Connection& connection) {
    connection.on_stream([guard](const std::shared_ptr<wire::Stream>& stream) {
        stream->on_message([guard](wire::Stream& s, const wire::Message& message) {
            if (message.response()) {
                // Peers send requests on streams they open; a response here is a protocol misuse.
                RpcResponse refused;
                refused.status = RpcStatus::bad_request;
                refused.decision = DecisionCode::invalid_request;
                refused.message = "expected a request";
                (void)s.reply_error(message, wire::BufferSlice::adopt(encode(refused)));
                return;
            }
            std::vector<std::byte> reply = guard->dispatch(message.payload.bytes());
            const std::optional<RpcResponse> decoded = decode_response(reply);
            const bool ok = decoded && decoded->status == RpcStatus::ok;
            if (ok) {
                (void)s.reply(message, wire::BufferSlice::adopt(std::move(reply)), message.end_of_stream());
            } else {
                (void)s.reply_error(message, wire::BufferSlice::adopt(std::move(reply)));
            }
        });
    });
}

}  // namespace blackbox::policy
