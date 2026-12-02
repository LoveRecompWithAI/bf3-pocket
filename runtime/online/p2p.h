// C++20, runtime/online/p2p.h, Linux x86_64 & iOS ARM64
// Peer-to-peer UDP tunnel (STUN RFC 5389 + simultaneous UDP hole punching + optional WebSocket
// relay fallback) implementing online::Service. Active ONLY when BF3_ONLINE_MODE=host|client.
#pragma once

#include "service.h"
#include <cstddef>
#include <cstdint>
#include <memory>

namespace online
{
    std::unique_ptr<Service> MakeP2P();
}

extern "C"
{
    // Discovers the local LAN IP:port and STUN reflexive public IP:port on a bound UDP socket.
    // Returns the bound local UDP port (0 on error). Safe to call from UI before starting the match.
    int bf3_p2p_probe_stun(int preferredPort, char* localOut, int localCap, char* publicOut, int publicCap);

    // Supplies a joining peer's endpoints while running (host heartbeat received a client).
    void bf3_p2p_add_peer_endpoints(const char* localEp, const char* publicEp);

    // Relay fallback bridge (implemented on iOS with NSURLSessionWebSocketTask, no OpenSSL needed).
    typedef void (*bf3_p2p_relay_send_fn)(const uint8_t* data, size_t len, void* user);
    void bf3_p2p_set_relay(bf3_p2p_relay_send_fn sendFn, void* user);
    void bf3_p2p_relay_on_recv(const uint8_t* data, size_t len);

    // Live telemetry for HUD / UI: state (0 idle, 1 connecting, 2 P2P UDP, 3 relay, 4 disconnected), RTT ms.
    int bf3_p2p_state(void);
    int bf3_p2p_ping_ms(void);
}
