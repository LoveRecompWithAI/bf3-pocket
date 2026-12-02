// C++20, runtime/online/p2p.cpp, Linux x86_64 & iOS ARM64
// Peer-to-peer UDP tunnel over a single host UDP socket on a dedicated network thread.
// Wire format (12-byte header + Frostbite UDP payload, max 1400 bytes):
//   [0..1]  magic 'B', '3'
//   [2]     type: 1=DATA, 2=PING, 3=PONG, 4=PUNCH, 5=PUNCH_ACK, 6=BYE
//   [3]     flags (0)
//   [4..7]  32-bit session token (big-endian)
//   [8..9]  srcPort (big-endian, title port)
//   [10..11] dstPort (big-endian, title port)
#include "p2p.h"
#include "../log.h"
#include "../signin.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace
{
    constexpr uint8_t kMagic0 = 'B', kMagic1 = '3';
    constexpr size_t  kHdrSize = 12;
    constexpr size_t  kMaxPayload = 1400;
    constexpr uint8_t kTypeData = 1, kTypePing = 2, kTypePong = 3, kTypePunch = 4, kTypePunchAck = 5, kTypeBye = 6;
    constexpr uint64_t kRemotePeerId = 2;   // mapped to virtual 10.0.0.2 in kernel/net.cpp

    enum State : int { kIdle = 0, kConnecting = 1, kDirectUdp = 2, kRelay = 3, kDisconnected = 4 };

    bool ParseEndpoint(const char* s, sockaddr_in& out)
    {
        if (!s || !*s) return false;
        const char* colon = std::strrchr(s, ':');
        if (!colon || colon == s) return false;
        std::string host(s, size_t(colon - s));
        const int port = std::atoi(colon + 1);
        if (port <= 0 || port > 65535) return false;
        std::memset(&out, 0, sizeof(out));
        out.sin_family = AF_INET;
        out.sin_port = htons(uint16_t(port));
        if (inet_pton(AF_INET, host.c_str(), &out.sin_addr) == 1) return true;
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(host.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
        out.sin_addr = reinterpret_cast<sockaddr_in*>(res->ai_addr)->sin_addr;
        freeaddrinfo(res);
        return true;
    }

    std::string FormatEndpoint(const sockaddr_in& a)
    {
        char ip[INET_ADDRSTRLEN]{};
        inet_ntop(AF_INET, &a.sin_addr, ip, sizeof(ip));
        char buf[64];
        std::snprintf(buf, sizeof(buf), "%s:%u", ip, unsigned(ntohs(a.sin_port)));
        return buf;
    }

    // Best-effort local LAN IP by connecting a UDP socket to a public IP (sends zero packets).
    std::string DetectLocalIp()
    {
        int s = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) return "127.0.0.1";
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(53);
        inet_pton(AF_INET, "1.1.1.1", &dst.sin_addr);
        std::string out = "127.0.0.1";
        if (::connect(s, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) == 0)
        {
            sockaddr_in me{};
            socklen_t len = sizeof(me);
            if (::getsockname(s, reinterpret_cast<sockaddr*>(&me), &len) == 0)
            {
                char ip[INET_ADDRSTRLEN]{};
                if (inet_ntop(AF_INET, &me.sin_addr, ip, sizeof(ip))) out = ip;
            }
        }
        ::close(s);
        return out;
    }

    // Minimal RFC 5389 STUN Binding Request on an already-bound UDP socket.
    bool StunBindingRequest(int sock, const char* stunHost, uint16_t stunPort, sockaddr_in& outMapped)
    {
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_DGRAM;
        if (getaddrinfo(stunHost, nullptr, &hints, &res) != 0 || !res) return false;
        sockaddr_in srv = *reinterpret_cast<sockaddr_in*>(res->ai_addr);
        srv.sin_port = htons(stunPort);
        freeaddrinfo(res);

        uint8_t req[20]{};
        req[0] = 0x00; req[1] = 0x01; // Binding Request
        req[4] = 0x21; req[5] = 0x12; req[6] = 0xA4; req[7] = 0x42; // RFC 5389 magic cookie
        for (int i = 8; i < 20; ++i) req[i] = uint8_t((i * 73 + 19) & 0xFF);

        for (int attempt = 0; attempt < 2; ++attempt)
        {
            ::sendto(sock, req, sizeof(req), 0, reinterpret_cast<sockaddr*>(&srv), sizeof(srv));
            pollfd pfd{ sock, POLLIN, 0 };
            if (::poll(&pfd, 1, 450) <= 0) continue;
            uint8_t resp[256];
            sockaddr_in from{};
            socklen_t flen = sizeof(from);
            ssize_t n = ::recvfrom(sock, resp, sizeof(resp), 0, reinterpret_cast<sockaddr*>(&from), &flen);
            if (n < 20 || resp[0] != 0x01 || resp[1] != 0x01) continue;
            if (std::memcmp(resp + 8, req + 8, 12) != 0) continue;
            size_t pos = 20;
            while (pos + 4 <= size_t(n))
            {
                const uint16_t attrType = uint16_t((resp[pos] << 8) | resp[pos + 1]);
                const uint16_t attrLen  = uint16_t((resp[pos + 2] << 8) | resp[pos + 3]);
                pos += 4;
                if (pos + attrLen > size_t(n)) break;
                if ((attrType == 0x0020 || attrType == 0x0001) && attrLen >= 8 && resp[pos + 1] == 0x01)
                {
                    uint16_t port = uint16_t((resp[pos + 2] << 8) | resp[pos + 3]);
                    uint32_t ip   = (uint32_t(resp[pos + 4]) << 24) | (uint32_t(resp[pos + 5]) << 16)
                                  | (uint32_t(resp[pos + 6]) << 8)  | uint32_t(resp[pos + 7]);
                    if (attrType == 0x0020) { port ^= 0x2112u; ip ^= 0x2112A442u; }
                    std::memset(&outMapped, 0, sizeof(outMapped));
                    outMapped.sin_family = AF_INET;
                    outMapped.sin_port = htons(port);
                    outMapped.sin_addr.s_addr = htonl(ip);
                    return true;
                }
                pos += (attrLen + 3u) & ~3u;
            }
        }
        return false;
    }

    uint64_t NowMs()
    {
        return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    class P2PService;
    std::mutex g_instLock;
    P2PService* g_inst = nullptr;
    bf3_p2p_relay_send_fn g_relaySend = nullptr;
    void* g_relayUser = nullptr;

    class P2PService final : public online::Service
    {
    public:
        ~P2PService() override { Stop(); }

        bool Start() override
        {
            const char* mode = std::getenv("BF3_ONLINE_MODE");
            if (!mode || (std::strcmp(mode, "host") != 0 && std::strcmp(mode, "client") != 0))
                return false;
            m_isHost = (std::strcmp(mode, "host") == 0);
            if (const char* tok = std::getenv("BF3_ONLINE_TOKEN"); tok && *tok)
                m_token = uint32_t(std::strtoul(tok, nullptr, 16));
            else
                m_token = 0xBF300001u;

            const int bindPort = std::getenv("BF3_ONLINE_BIND_PORT") ? std::atoi(std::getenv("BF3_ONLINE_BIND_PORT")) : 0;
            m_sock = ::socket(AF_INET, SOCK_DGRAM, 0);
            if (m_sock < 0) { LOGW("p2p: socket() failed"); return false; }
            int reuse = 1;
            ::setsockopt(m_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
            sockaddr_in bindAddr{};
            bindAddr.sin_family = AF_INET;
            bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
            bindAddr.sin_port = htons(uint16_t(std::clamp(bindPort, 0, 65535)));
            if (::bind(m_sock, reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr)) != 0)
            {
                bindAddr.sin_port = 0;
                if (::bind(m_sock, reinterpret_cast<sockaddr*>(&bindAddr), sizeof(bindAddr)) != 0)
                { ::close(m_sock); m_sock = -1; return false; }
            }
            socklen_t blen = sizeof(bindAddr);
            ::getsockname(m_sock, reinterpret_cast<sockaddr*>(&bindAddr), &blen);
            m_localPort = ntohs(bindAddr.sin_port);

            AddPeerEndpoints(std::getenv("BF3_ONLINE_PEER_LOCAL"), std::getenv("BF3_ONLINE_PEER_PUBLIC"));
            m_state.store(kConnecting, std::memory_order_release);
            m_startMs = NowMs();
            m_running.store(true, std::memory_order_release);
            {
                std::lock_guard g(g_instLock);
                g_inst = this;
            }
            m_thread = std::thread([this] { NetLoop(); });
            LOGI("p2p: started as %s on UDP port %u (token %08X)", m_isHost ? "HOST" : "CLIENT", unsigned(m_localPort), m_token);
            return true;
        }

        void Stop()
        {
            if (m_running.exchange(false, std::memory_order_acq_rel))
            {
                SendControl(kTypeBye, 0, 0);
                if (m_thread.joinable()) m_thread.join();
            }
            {
                std::lock_guard g(g_instLock);
                if (g_inst == this) g_inst = nullptr;
            }
            if (m_sock >= 0) { ::close(m_sock); m_sock = -1; }
            m_state.store(kIdle, std::memory_order_release);
        }

        uint64_t LocalId() override { return m_isHost ? 1ull : 2ull; }
        uint64_t Account() override { return signin::First().id; }
        std::string LocalName() override { return {}; }
        bool Lobbies() override { return false; }

        bool Send(uint64_t peer, uint16_t fromPort, uint16_t toPort, const void* bytes, size_t size) override
        {
            if (!bytes || size == 0 || size > kMaxPayload) return false;
            if (peer != kRemotePeerId && peer != 1ull) return false;
            uint8_t pkt[kHdrSize + kMaxPayload];
            BuildHeader(pkt, kTypeData, fromPort, toPort);
            std::memcpy(pkt + kHdrSize, bytes, size);
            return TransmitFrame(pkt, kHdrSize + size);
        }

        bool Broadcast(uint16_t fromPort, uint16_t toPort, const void* bytes, size_t size) override
        {
            return Send(kRemotePeerId, fromPort, toPort, bytes, size);
        }

        bool Receive(uint16_t port, online::Datagram& out) override
        {
            std::lock_guard g(m_rxLock);
            for (auto it = m_rx.begin(); it != m_rx.end(); ++it)
            {
                if (it->toPort == port)
                {
                    out = std::move(*it);
                    m_rx.erase(it);
                    return true;
                }
            }
            return false;
        }

        void AddPeerEndpoints(const char* localEp, const char* publicEp)
        {
            std::lock_guard g(m_peerLock);
            sockaddr_in a{};
            if (ParseEndpoint(localEp, a))  AddCandidateLocked(a);
            if (ParseEndpoint(publicEp, a)) AddCandidateLocked(a);
        }

        void OnRelayPacket(const uint8_t* data, size_t len)
        {
            HandleIncomingFrame(data, len, nullptr);
        }

        int GetState() const { return m_state.load(std::memory_order_acquire); }
        int GetPingMs() const { return m_pingMs.load(std::memory_order_acquire); }

    private:
        void AddCandidateLocked(const sockaddr_in& a)
        {
            for (const auto& c : m_candidates)
                if (c.sin_addr.s_addr == a.sin_addr.s_addr && c.sin_port == a.sin_port) return;
            m_candidates.push_back(a);
        }

        void BuildHeader(uint8_t* hdr, uint8_t type, uint16_t srcPort, uint16_t dstPort) const
        {
            hdr[0] = kMagic0; hdr[1] = kMagic1;
            hdr[2] = type; hdr[3] = 0;
            hdr[4] = uint8_t(m_token >> 24); hdr[5] = uint8_t(m_token >> 16);
            hdr[6] = uint8_t(m_token >> 8);  hdr[7] = uint8_t(m_token);
            hdr[8] = uint8_t(srcPort >> 8);  hdr[9] = uint8_t(srcPort);
            hdr[10] = uint8_t(dstPort >> 8); hdr[11] = uint8_t(dstPort);
        }

        bool TransmitFrame(const uint8_t* frame, size_t len)
        {
            const int st = m_state.load(std::memory_order_acquire);
            if (st == kRelay)
            {
                std::lock_guard g(g_instLock);
                if (g_relaySend) { g_relaySend(frame, len, g_relayUser); return true; }
                return false;
            }
            std::lock_guard g(m_peerLock);
            if (m_haveActivePeer && m_sock >= 0)
            {
                ::sendto(m_sock, frame, len, 0, reinterpret_cast<const sockaddr*>(&m_activePeer), sizeof(m_activePeer));
                return true;
            }
            if (m_sock >= 0 && !m_candidates.empty())
            {
                for (const auto& c : m_candidates)
                    ::sendto(m_sock, frame, len, 0, reinterpret_cast<const sockaddr*>(&c), sizeof(c));
                return true;
            }
            return false;
        }

        void SendControl(uint8_t type, uint16_t a, uint16_t b)
        {
            uint8_t pkt[kHdrSize];
            BuildHeader(pkt, type, a, b);
            TransmitFrame(pkt, sizeof(pkt));
        }

        void HandleIncomingFrame(const uint8_t* buf, size_t len, const sockaddr_in* fromUdp)
        {
            if (len < kHdrSize || len > kHdrSize + kMaxPayload) return;
            if (buf[0] != kMagic0 || buf[1] != kMagic1) return;
            const uint32_t tok = (uint32_t(buf[4]) << 24) | (uint32_t(buf[5]) << 16) | (uint32_t(buf[6]) << 8) | uint32_t(buf[7]);
            if (tok != m_token) return;

            const uint8_t type = buf[2];
            const uint16_t srcPort = uint16_t((buf[8] << 8) | buf[9]);
            const uint16_t dstPort = uint16_t((buf[10] << 8) | buf[11]);
            const uint64_t now = NowMs();
            m_lastRxMs.store(now, std::memory_order_relaxed);

            if (fromUdp)
            {
                std::lock_guard g(m_peerLock);
                if (!m_haveActivePeer)
                {
                    m_activePeer = *fromUdp;
                    m_haveActivePeer = true;
                    m_state.store(kDirectUdp, std::memory_order_release);
                    LOGI("p2p: direct UDP link established with %s", FormatEndpoint(*fromUdp).c_str());
                }
            }
            else if (m_state.load(std::memory_order_acquire) == kConnecting)
            {
                m_state.store(kRelay, std::memory_order_release);
                LOGI("p2p: connected via WebSocket relay fallback");
            }

            switch (type)
            {
            case kTypePunch:
                SendControl(kTypePunchAck, 0, 0);
                break;
            case kTypePunchAck:
                break;
            case kTypePing:
                SendControl(kTypePong, srcPort, dstPort);
                break;
            case kTypePong:
                if (m_lastPingSentMs > 0 && now >= m_lastPingSentMs)
                    m_pingMs.store(int(std::min<uint64_t>(now - m_lastPingSentMs, 9999)), std::memory_order_relaxed);
                break;
            case kTypeBye:
                m_state.store(kDisconnected, std::memory_order_release);
                LOGI("p2p: peer disconnected (BYE)");
                break;
            case kTypeData:
            {
                if (len <= kHdrSize) break;
                online::Datagram dg;
                dg.from = kRemotePeerId;
                dg.fromPort = srcPort;
                dg.toPort = dstPort;
                dg.bytes.assign(buf + kHdrSize, buf + len);
                std::lock_guard g(m_rxLock);
                if (m_rx.size() < 2048) m_rx.push_back(std::move(dg));
                break;
            }
            default:
                break;
            }
        }

        void NetLoop()
        {
            uint64_t lastPunch = 0, lastPing = 0;
            uint8_t buf[kHdrSize + kMaxPayload + 32];
            while (m_running.load(std::memory_order_acquire))
            {
                pollfd pfd{ m_sock, POLLIN, 0 };
                if (::poll(&pfd, 1, 20) > 0 && (pfd.revents & POLLIN))
                {
                    for (int burst = 0; burst < 32; ++burst)
                    {
                        sockaddr_in from{};
                        socklen_t flen = sizeof(from);
                        ssize_t n = ::recvfrom(m_sock, buf, sizeof(buf), MSG_DONTWAIT,
                                               reinterpret_cast<sockaddr*>(&from), &flen);
                        if (n <= 0) break;
                        HandleIncomingFrame(buf, size_t(n), &from);
                    }
                }
                const uint64_t now = NowMs();
                const int st = m_state.load(std::memory_order_acquire);
                if (st == kConnecting && now >= lastPunch + 120)
                {
                    lastPunch = now;
                    SendControl(kTypePunch, 0, 0);
                    // Switch to relay fallback if direct UDP punch did not succeed after 2.5 s
                    if (now > m_startMs + 2500)
                    {
                        std::lock_guard g(g_instLock);
                        if (g_relaySend)
                        {
                            m_state.store(kRelay, std::memory_order_release);
                            LOGI("p2p: UDP punch timed out, switching to WebSocket relay fallback");
                        }
                    }
                }
                else if ((st == kDirectUdp || st == kRelay) && now >= lastPing + 1000)
                {
                    lastPing = now;
                    m_lastPingSentMs = now;
                    SendControl(kTypePing, 0, 0);
                    const uint64_t lastRx = m_lastRxMs.load(std::memory_order_relaxed);
                    if (lastRx > 0 && now > lastRx + 12000)
                    {
                        m_state.store(kDisconnected, std::memory_order_release);
                        LOGW("p2p: peer timed out (12 s without packets)");
                    }
                }
            }
        }

        bool m_isHost = false;
        uint32_t m_token = 0;
        int m_sock = -1;
        uint16_t m_localPort = 0;
        std::atomic<bool> m_running{ false };
        std::atomic<int>  m_state{ kIdle };
        std::atomic<int>  m_pingMs{ -1 };
        std::atomic<uint64_t> m_lastRxMs{ 0 };
        uint64_t m_startMs = 0, m_lastPingSentMs = 0;
        std::thread m_thread;

        std::mutex m_peerLock;
        std::vector<sockaddr_in> m_candidates;
        sockaddr_in m_activePeer{};
        bool m_haveActivePeer = false;

        std::mutex m_rxLock;
        std::deque<online::Datagram> m_rx;
    };
}

std::unique_ptr<online::Service> online::MakeP2P()
{
    return std::make_unique<P2PService>();
}

extern "C"
{
    int bf3_p2p_probe_stun(int preferredPort, char* localOut, int localCap, char* publicOut, int publicCap)
    {
        if (localOut && localCap > 0) localOut[0] = 0;
        if (publicOut && publicCap > 0) publicOut[0] = 0;
        int s = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s < 0) return 0;
        int reuse = 1;
        ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(uint16_t(std::clamp(preferredPort, 0, 65535)));
        if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0)
        {
            addr.sin_port = 0;
            if (::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) { ::close(s); return 0; }
        }
        socklen_t len = sizeof(addr);
        ::getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len);
        const int port = int(ntohs(addr.sin_port));

        const std::string localIp = DetectLocalIp();
        if (localOut && localCap > 0)
            std::snprintf(localOut, size_t(localCap), "%s:%d", localIp.c_str(), port);

        sockaddr_in mapped{};
        if (StunBindingRequest(s, "stun.l.google.com", 19302, mapped) ||
            StunBindingRequest(s, "stun.cloudflare.com", 3478, mapped))
        {
            const std::string pub = FormatEndpoint(mapped);
            if (publicOut && publicCap > 0)
                std::snprintf(publicOut, size_t(publicCap), "%s", pub.c_str());
        }
        ::close(s);
        return port;
    }

    void bf3_p2p_add_peer_endpoints(const char* localEp, const char* publicEp)
    {
        std::lock_guard g(g_instLock);
        if (g_inst) g_inst->AddPeerEndpoints(localEp, publicEp);
    }

    void bf3_p2p_set_relay(bf3_p2p_relay_send_fn sendFn, void* user)
    {
        std::lock_guard g(g_instLock);
        g_relaySend = sendFn;
        g_relayUser = user;
    }

    void bf3_p2p_relay_on_recv(const uint8_t* data, size_t len)
    {
        std::lock_guard g(g_instLock);
        if (g_inst && data && len > 0) g_inst->OnRelayPacket(data, len);
    }

    int bf3_p2p_state(void)
    {
        std::lock_guard g(g_instLock);
        return g_inst ? g_inst->GetState() : 0;
    }

    int bf3_p2p_ping_ms(void)
    {
        std::lock_guard g(g_instLock);
        return g_inst ? g_inst->GetPingMs() : -1;
    }
}
