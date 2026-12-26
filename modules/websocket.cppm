// Re-export the public header under the stable WebSocket module name.

module;

#include <typeinfo>
#include <huxerui/websocket.h>

export module huxerui.websocket;

export import huxerui;

export namespace huxerui::websocket {
    using huxerui::websocket::CapabilityStatus;
    using huxerui::websocket::Capabilities;
    using huxerui::websocket::GetCapabilities;
    namespace CloseCode {
        using huxerui::websocket::CloseCode::Normal;
        using huxerui::websocket::CloseCode::GoingAway;
        using huxerui::websocket::CloseCode::ProtocolError;
        using huxerui::websocket::CloseCode::UnsupportedData;
        using huxerui::websocket::CloseCode::NoStatusReceived;
        using huxerui::websocket::CloseCode::AbnormalClosure;
        using huxerui::websocket::CloseCode::InvalidPayload;
        using huxerui::websocket::CloseCode::PolicyViolation;
        using huxerui::websocket::CloseCode::MessageTooBig;
        using huxerui::websocket::CloseCode::MandatoryExtension;
        using huxerui::websocket::CloseCode::InternalError;
    }
    using huxerui::websocket::WebSocketErrorCode;
    using huxerui::websocket::WebSocketError;
    using huxerui::websocket::WebSocketResult;
    using huxerui::websocket::Limits;
    using huxerui::websocket::ProtocolHeartbeat;
    using huxerui::websocket::ConnectOptions;
    using huxerui::websocket::HandshakeInfo;
    using huxerui::websocket::CloseInfo;
    using huxerui::websocket::MessageKind;
    using huxerui::websocket::Message;
    using huxerui::websocket::ReceiveEvent;
    using huxerui::websocket::WebSocket;
    using huxerui::websocket::BackoffPolicy;
    using huxerui::websocket::ApplicationHeartbeat;
    using huxerui::websocket::SessionState;
    using huxerui::websocket::ReconnectPolicy;
    using huxerui::websocket::ConnectedEvent;
    using huxerui::websocket::DisconnectedEvent;
    using huxerui::websocket::ReconnectingEvent;
    using huxerui::websocket::SessionEvent;
    using huxerui::websocket::ReconnectingWebSocket;
    using huxerui::websocket::WebSocketClient;
    using huxerui::websocket::Install;
    using huxerui::websocket::ConnectAsync;
    using huxerui::websocket::CreateSession;
}
