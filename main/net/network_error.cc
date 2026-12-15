#include "net/network_error.h"

const char* NetworkError::Name() const {
    switch (code) {
        case NetworkErrc::InvalidArgument: return "InvalidArgument";
        case NetworkErrc::NotInitialized: return "NotInitialized";
        case NetworkErrc::Timeout: return "Timeout";
        case NetworkErrc::DnsFailed: return "DnsFailed";
        case NetworkErrc::ConnectFailed: return "ConnectFailed";
        case NetworkErrc::TlsFailed: return "TlsFailed";
        case NetworkErrc::ProtocolError: return "ProtocolError";
        case NetworkErrc::ServerDisconnected: return "ServerDisconnected";
        case NetworkErrc::NetworkUnavailable: return "NetworkUnavailable";
        case NetworkErrc::TransmitFailed: return "TransmitFailed";
        case NetworkErrc::ReceiveFailed: return "ReceiveFailed";
        case NetworkErrc::HttpFailed: return "HttpFailed";
        case NetworkErrc::Unknown: break;
    }
    return "Unknown";
}

const char* NetworkError::Message() const {
    switch (code) {
        case NetworkErrc::InvalidArgument: return "invalid argument";
        case NetworkErrc::NotInitialized: return "not initialized";
        case NetworkErrc::Timeout: return "operation timed out";
        case NetworkErrc::DnsFailed: return "dns resolution failed";
        case NetworkErrc::ConnectFailed: return "connect failed";
        case NetworkErrc::TlsFailed: return "tls handshake failed";
        case NetworkErrc::ProtocolError: return "protocol error";
        case NetworkErrc::ServerDisconnected: return "peer disconnected";
        case NetworkErrc::NetworkUnavailable: return "network unavailable";
        case NetworkErrc::TransmitFailed: return "transmit failed";
        case NetworkErrc::ReceiveFailed: return "receive failed";
        case NetworkErrc::HttpFailed: return "http error";
        case NetworkErrc::Unknown: break;
    }
    return "unknown error";
}

std::string NetworkError::ToString() const {
    std::string text = Name();
    text += ": ";
    text += Message();
    if (native != 0) {
        text += " (";
        text += std::to_string(native);
        text += ")";
    }
    return text;
}
