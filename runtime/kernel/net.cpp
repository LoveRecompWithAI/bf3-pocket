// XNet / Winsock over host UDP sockets, enough for system link on one machine,
// or over the online service (online/service.h) when one is built in. Every
// call answers definitively rather than leave the title polling --
// single-player spins on XNetGetTitleXnAddr until the address stops being
// "pending".
//
// With a service, a player is the service's peer id. The console's XNADDR is
// opaque to the title, so the id travels inside it, and the title's sockets
// reach a peer through a stand-in address in 10.0.0.0/8 that XNetXnAddrToInAddr
// hands out, as the console's secure network layer hands out addresses of its
// own. The title's sockets are then the service's: nothing is bound on the
// host, so any number of copies can run on one machine. Datagrams to a stand-in
// address or to the broadcast address go to the service, and ones to this
// machine's own address come straight back.
#include "import_trace.h"
#include <ppc_recomp_shared.h>
#include "kernel.h"
#include "objects.h"
#include "../guest.h"
#include "../log.h"
#include "../env.h"
#include "../diagnostics.h"
#include "../online/service.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <array>
#include <chrono>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <thread>
#include <vector>

#ifdef _WIN32
#  include <winsock2.h>
#  include <ws2tcpip.h>
   using socket_t = SOCKET;
#  define MW2_CLOSESOCKET closesocket
#else
#  include <sys/socket.h>
#  include <netinet/in.h>
#  include <arpa/inet.h>
#  include <poll.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <errno.h>
   using socket_t = int;
#  define INVALID_SOCKET (-1)
#  define MW2_CLOSESOCKET ::close
#endif

namespace
{
    // The title tests these as a bitfield.
    constexpr uint32_t XNET_GET_XNADDR_PENDING  = 0x00000000;
    constexpr uint32_t XNET_GET_XNADDR_STATIC   = 0x00000004;
    constexpr uint32_t XNET_GET_XNADDR_ETHERNET = 0x00000002;
    constexpr uint32_t XNET_GET_XNADDR_GATEWAY  = 0x00000020;
    constexpr uint32_t XNET_GET_XNADDR_DNS      = 0x00000040;
    constexpr uint32_t XNET_GET_XNADDR_ONLINE   = 0x00000080;

    constexpr uint32_t X_WSAENETDOWN = 10050;

    // The title's default net_port is 1000, and ports below 1024 need privileges
    // this process lacks. Everything it sends stays on the loopback, so shifting
    // the whole privileged range keeps it self-consistent.
    constexpr uint16_t kPrivilegedPortBase = 1024;
    constexpr uint16_t kPortShift = 30000;

    uint16_t ShiftPort(uint16_t networkOrderPort)
    {
        uint16_t host = ntohs(networkOrderPort);
        if (host == 0 || host >= kPrivilegedPortBase) return networkOrderPort;
        return htons(uint16_t(host + kPortShift));
    }

    uint16_t UnshiftPort(uint16_t networkOrderPort)
    {
        uint16_t host = ntohs(networkOrderPort);
        if (host < kPortShift || host >= kPortShift + kPrivilegedPortBase) return networkOrderPort;
        return htons(uint16_t(host - kPortShift));
    }

    // The title only ever hands back what it was given, so a small table keyed by
    // a synthetic descriptor is enough.
    struct Socket
    {
        socket_t host = socket_t(INVALID_SOCKET);
        uint16_t port = 0;   // the title's, as it bound it; 0 until then
        bool isStream = false;
        bool pending = false;
        bool completed = false;
        uint32_t pendingOverlapped = 0;
        uint32_t pendingEvent = 0;
        uint32_t pendingBuf = 0;
        uint32_t pendingLen = 0;
        uint32_t pendingFrom = 0;
        uint32_t pendingFromLen = 0;
        uint32_t completedBytes = 0;
    };
    std::mutex g_socketLock;
    std::map<uint32_t, Socket> g_sockets;
    uint32_t g_nextSocket = 1;
    thread_local uint32_t t_lastError = 0;   // WSAGetLastError is per thread

    Socket FindSocket(uint32_t guestSocket)
    {
        std::lock_guard g(g_socketLock);
        auto it = g_sockets.find(guestSocket);
        return it == g_sockets.end() ? Socket{} : it->second;
    }

    socket_t HostSocket(uint32_t guestSocket) { return FindSocket(guestSocket).host; }

    // The guest is big-endian, so its sin_port and sin_addr already hold network
    // byte order -- copy those through untouched and translate only the address
    // family, which is a plain big-endian word.
    bool ReadSockAddr(uint32_t address, sockaddr_in& out)
    {
        auto* p = GuestPtr<uint8_t>(address);
        if (!p) return false;
        std::memset(&out, 0, sizeof out);
        out.sin_family = AF_INET;
        std::memcpy(&out.sin_port, p + 2, 2);
        out.sin_port = ShiftPort(out.sin_port);
        std::memcpy(&out.sin_addr, p + 4, 4);
        return true;
    }

    void WriteSockAddr(uint32_t address, const sockaddr_in& in)
    {
        auto* p = GuestPtr<uint8_t>(address);
        if (!p) return;
        *reinterpret_cast<be16*>(p) = AF_INET;
        uint16_t port = UnshiftPort(in.sin_port);
        std::memcpy(p + 2, &port, 2);
        std::memcpy(p + 4, &in.sin_addr, 4);
        std::memset(p + 8, 0, 8);
    }

    uint32_t LastHostError()
    {
#ifdef _WIN32
        return uint32_t(WSAGetLastError());
#else
        switch (errno)
        {
        case EWOULDBLOCK:  return 10035;   // WSAEWOULDBLOCK
        case EACCES:       return 10013;   // WSAEACCES
        case EADDRINUSE:   return 10048;   // WSAEADDRINUSE
        case EADDRNOTAVAIL:return 10049;   // WSAEADDRNOTAVAIL
        case ECONNREFUSED: return 10061;   // WSAECONNREFUSED
        case EBADF:
        case ENOTSOCK:     return 10038;   // WSAENOTSOCK
        case EINVAL:       return 10022;   // WSAEINVAL
        default:           return 10004;   // WSAEINTR
        }
#endif
    }


    struct XNADDR
    {
        be32 inaOnline;      // 0
        be32 ina;            // 4
        be16 wPortOnline;    // 8
        uint8_t abEnet[6];   // 10
        uint8_t abOnline[20];// 16
    };
    static_assert(sizeof(XNADDR) == 36, "XNADDR is 36 bytes on the console");

    constexpr uint32_t kLoopback = 0x7F000001;
    constexpr uint32_t kBroadcast = 0xFFFFFFFF;

    // A peer's id, in the part of the XNADDR the console fills in from Xbox
    // Live, behind a tag so an address that did not come from here is refused.
    constexpr uint8_t kPeerTag[4] = { 'M', 'W', '2', 'O' };

    void WritePeer(XNADDR& addr, uint64_t id)
    {
        std::memcpy(addr.abOnline, kPeerTag, 4);
        for (int i = 0; i < 8; i++) addr.abOnline[4 + i] = uint8_t(id >> (56 - 8 * i));
        // The title tells machines apart by their Ethernet address too.
        for (int i = 0; i < 6; i++) addr.abEnet[i] = uint8_t(id >> (40 - 8 * i));
        addr.abEnet[0] = (addr.abEnet[0] & 0xFE) | 0x02;   // locally administered, unicast
    }

    bool ReadPeer(const XNADDR& addr, uint64_t& id)
    {
        if (std::memcmp(addr.abOnline, kPeerTag, 4) != 0) return false;
        id = 0;
        for (int i = 0; i < 8; i++) id = (id << 8) | addr.abOnline[4 + i];
        return true;
    }

    // Every peer the title has been given an address for, both ways, and the
    // session key it named with it.
    struct Peers
    {
        std::mutex lock;
        std::map<uint64_t, uint32_t> address;
        std::map<uint32_t, uint64_t> peer;
        std::map<uint32_t, std::array<uint8_t, 8>> sessionId;
        uint32_t next = 1;
    };
    Peers g_peers;
    std::array<uint8_t, 8> g_sessionId{};   // the session this machine is in

    uint32_t StandIn(uint64_t id)
    {
        if (id >= 2 && id <= 254) return 0x0A000000u | uint32_t(id);   // direct virtual P2P peer 10.0.0.<id>
        std::lock_guard g(g_peers.lock);
        auto it = g_peers.address.find(id);
        if (it != g_peers.address.end()) return it->second;
        const uint32_t address = 0x0A000000 | (g_peers.next++ & 0x00FFFFFF);
        g_peers.address[id] = address;
        g_peers.peer[address] = id;
        return address;
    }

    // MW2_TRACE_ONLINE: every datagram through the service, with the start of
    // its text -- the title's out-of-band packets begin FF FF FF FF and a word.
    void Trace(const char* what, uint64_t peer, uint16_t from, uint16_t to,
               const void* bytes, size_t size)
    {
        static const bool traced = diag::Flag("MW2_TRACE_ONLINE");
        if (!traced) return;
        char text[401];
        size_t n = 0;
        for (size_t i = 0; i < size && n + 1 < sizeof text; i++)
        {
            const uint8_t c = static_cast<const uint8_t*>(bytes)[i];
            text[n++] = (c >= 32 && c < 127) ? char(c) : '.';
        }
        text[n] = 0;
        LOGI("online: %s %012llx %u->%u %zu bytes '%s'", what, (unsigned long long)peer, from, to,
             size, text);
    }

    // What the title sends to itself while a service carries its sockets.
    struct ToSelf
    {
        std::mutex lock;
        std::map<uint16_t, std::deque<online::Datagram>> waiting;
    };
    ToSelf g_toSelf;
    constexpr size_t kSelfQueued = 512;

    bool PeerAt(uint32_t address, uint64_t& id)
    {
        if ((address & 0xFFFFFF00u) == 0x0A000000u && (address & 0xFFu) >= 2 && (address & 0xFFu) <= 254)
        {
            id = uint64_t(address & 0xFFu);
            return true;
        }
        std::lock_guard g(g_peers.lock);
        auto it = g_peers.peer.find(address);
        if (it == g_peers.peer.end()) return false;
        id = it->second;
        return true;
    }
}

void kernel::NoteSessionId(const void* id8)
{
    std::lock_guard g(g_peers.lock);
    std::memcpy(g_sessionId.data(), id8, 8);
}

// A resolved local address with no online component. Returning "pending"
// instead makes the title poll for one for ever.
void kernel::TitleXnAddr(void* out36)
{
    auto* addr = static_cast<XNADDR*>(out36);
    std::memset(addr, 0, sizeof(XNADDR));
    addr->ina = kLoopback;
    addr->inaOnline = 0;
    addr->abEnet[0] = 0x00; addr->abEnet[1] = 0x22; addr->abEnet[2] = 0x48;
    addr->abEnet[3] = 0x01; addr->abEnet[4] = 0x02; addr->abEnet[5] = 0x03;
    if (auto* service = online::Get()) WritePeer(*addr, service->LocalId());
}

// Signed in to Live, the address says so: the title's party refuses to add a
// player -- itself included -- whose address has no online part.
PPC_FUNC(__imp__NetDll_XNetGetTitleXnAddr)
{ BF3_TRACE_IMPORT("NetDll_XNetGetTitleXnAddr");
    // NetDll entry points take the interface as r3.
    if (auto* addr = GuestPtr<XNADDR>(ctx.r4.u32)) kernel::TitleXnAddr(addr);
    ctx.r3.u64 = XNET_GET_XNADDR_STATIC | XNET_GET_XNADDR_ETHERNET |
                 (online::Live() ? XNET_GET_XNADDR_GATEWAY | XNET_GET_XNADDR_DNS | XNET_GET_XNADDR_ONLINE : 0);
}

PPC_FUNC(__imp__XNetLogonGetTitleID) { BF3_TRACE_IMPORT("XNetLogonGetTitleID"); ctx.r3.u64 = 0x45410950; }

PPC_FUNC(__imp__NetDll_XNetStartup)  { BF3_TRACE_IMPORT("NetDll_XNetStartup"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__NetDll_WSACleanup)   { BF3_TRACE_IMPORT("NetDll_WSACleanup"); ctx.r3.u64 = 0; }
PPC_FUNC(__imp__NetDll_WSAGetLastError) { BF3_TRACE_IMPORT("NetDll_WSAGetLastError"); ctx.r3.u64 = t_lastError; }

// The title reads the version words straight back out, so leaving the block
// untouched makes it report the nonsense it found there and restart itself.
PPC_FUNC(__imp__NetDll_WSAStartup)
{ BF3_TRACE_IMPORT("NetDll_WSAStartup");
#ifdef _WIN32
    // The host's Winsock too: without an online service the sockets below are
    // real ones, and every call fails until it is started.
    static const bool started = [] { WSADATA wsa; return WSAStartup(MAKEWORD(2, 2), &wsa) == 0; }();
    if (!started) { ctx.r3.u64 = X_WSAENETDOWN; return; }
#endif
    uint16_t requested = uint16_t(ctx.r4.u32);
    if (auto* data = GuestPtr<uint8_t>(ctx.r5.u32))
    {
        std::memset(data, 0, 400);
        *reinterpret_cast<be16*>(data + 0) = requested ? requested : 0x0202;   // wVersion
        *reinterpret_cast<be16*>(data + 2) = 0x0202;                           // wHighVersion
        std::snprintf(reinterpret_cast<char*>(data) + 4, 256, "mw2recomp sockets");
        std::snprintf(reinterpret_cast<char*>(data) + 261, 128, "Running");
        *reinterpret_cast<be16*>(data + 390) = 64;      // iMaxSockets
        *reinterpret_cast<be16*>(data + 392) = 1264;    // iMaxUdpDg
    }
    ctx.r3.u64 = 0;
}

// 0 means "no link", which the campaign handles: it never needs one. The
// multiplayer refuses to start any match without one -- "You must have an
// active network connection to play online or systemlink matches" -- and a
// system-link match is the only way it has of reaching a map, so that build
// reports a 100 Mb/s full-duplex link. MW2_NET_LINK=0|1 overrides either.
namespace
{
    bool EthernetLinkUp()
    {
        static const bool up = [] {
#ifdef MW2_TITLE_MP
            bool value = true;
#else
            bool value = false;
#endif
            if (env::Text("MW2_NET_LINK")) value = env::Flag("MW2_NET_LINK");
            return value;
        }();
        return up;
    }
    constexpr uint32_t XNET_ETHERNET_LINK_ACTIVE = 1, XNET_ETHERNET_LINK_100MBPS = 2,
                       XNET_ETHERNET_LINK_FULL_DUPLEX = 8;
}
PPC_FUNC(__imp__NetDll_XNetGetEthernetLinkStatus)
{ BF3_TRACE_IMPORT("NetDll_XNetGetEthernetLinkStatus");
    ctx.r3.u64 = EthernetLinkUp()
        ? (XNET_ETHERNET_LINK_ACTIVE | XNET_ETHERNET_LINK_100MBPS | XNET_ETHERNET_LINK_FULL_DUPLEX) : 0;
}

PPC_FUNC(__imp__NetDll_XNetRandom)
{ BF3_TRACE_IMPORT("NetDll_XNetRandom");
    uint32_t length = ctx.r5.u32;
    if (auto* p = GuestPtr<uint8_t>(ctx.r4.u32))
    {
        thread_local std::mt19937 rng{ std::random_device{}() };
        for (uint32_t i = 0; i < length; i++) p[i] = uint8_t(rng());
    }
    ctx.r3.u64 = 0;
}

// (xnet, XNADDR*, XNKID*, IN_ADDR* out). How the title reaches a host it
// found: the address names the peer, and this machine's own is the loopback,
// which the host's sockets carry.
PPC_FUNC(__imp__NetDll_XNetXnAddrToInAddr)
{ BF3_TRACE_IMPORT("NetDll_XNetXnAddrToInAddr");
    auto* service = online::Get();
    const auto* addr = GuestPtr<XNADDR>(ctx.r4.u32);
    auto* out = GuestPtr<be32>(ctx.r6.u32);
    uint64_t id;
    if (!service || !addr || !out || !ReadPeer(*addr, id)) { ctx.r3.u64 = X_WSAENETDOWN; return; }
    const uint32_t address = id == service->LocalId() ? kLoopback : StandIn(id);
    if (const auto* kid = GuestPtr<uint8_t>(ctx.r5.u32))
    {
        std::lock_guard g(g_peers.lock);
        std::memcpy(g_peers.sessionId[address].data(), kid, 8);
    }
    *out = address;
    ctx.r3.u64 = 0;
}

// (xnet, IN_ADDR, XNADDR* out, XNKID* out). Who a datagram came from.
PPC_FUNC(__imp__NetDll_XNetInAddrToXnAddr)
{ BF3_TRACE_IMPORT("NetDll_XNetInAddrToXnAddr");
    auto* service = online::Get();
    const uint32_t address = ctx.r4.u32;
    auto* addr = GuestPtr<XNADDR>(ctx.r5.u32);
    uint64_t id = 0;
    const bool self = address == kLoopback;
    if (!service || !addr || !(self || PeerAt(address, id))) { ctx.r3.u64 = X_WSAENETDOWN; return; }
    kernel::TitleXnAddr(addr);
    if (!self)
    {
        WritePeer(*addr, id);
        addr->ina = address;
    }
    if (auto* kid = GuestPtr<uint8_t>(ctx.r6.u32))
    {
        std::lock_guard g(g_peers.lock);
        auto it = g_peers.sessionId.find(address);
        std::memcpy(kid, it != g_peers.sessionId.end() ? it->second.data() : g_sessionId.data(), 8);
    }
    ctx.r3.u64 = 0;
}

// The service is already a connection to everyone it can name.
PPC_FUNC(__imp__NetDll_XNetConnect)
{ BF3_TRACE_IMPORT("NetDll_XNetConnect");
    ctx.r3.u64 = online::Get() ? 0 : X_WSAENETDOWN;
}
PPC_FUNC(__imp__NetDll_XNetGetConnectStatus)  { BF3_TRACE_IMPORT("NetDll_XNetGetConnectStatus"); ctx.r3.u64 = 2; }   // XNET_CONNECT_STATUS_CONNECTED
PPC_FUNC(__imp__NetDll_XNetUnregisterInAddr)  { BF3_TRACE_IMPORT("NetDll_XNetUnregisterInAddr"); ctx.r3.u64 = 0; }

// Xbox Live's own servers, which nothing here stands in for.
PPC_FUNC(__imp__NetDll_XNetServerToInAddr)    { BF3_TRACE_IMPORT("NetDll_XNetServerToInAddr"); ctx.r3.u64 = X_WSAENETDOWN; }
PPC_FUNC(__imp__NetDll_XNetXnAddrToMachineId) { BF3_TRACE_IMPORT("NetDll_XNetXnAddrToMachineId"); ctx.r3.u64 = X_WSAENETDOWN; }

// (xnet, flags, event, XNQOS** out). Signed in to Live, the title measures its
// line to Live's own service once it is told the connection is up; there is no
// such service, and nothing here stands between the players, so the answer is
// one probe, complete, with a short round trip and a wide line.
//
// XNQOS { cxnqos, cxnqosPending, XNQOSINFO[1] }; XNQOSINFO { bFlags, bReserved,
// cProbesXmit, cProbesRecv, cbData, pbData, wRttMin, wRttMed, dwUpBps, dwDnBps }.
PPC_FUNC(__imp__NetDll_XNetQosServiceLookup)
{ BF3_TRACE_IMPORT("NetDll_XNetQosServiceLookup");
    auto* out = GuestPtr<be32>(ctx.r6.u32);
    if (!online::Live() || !out) { ctx.r3.u64 = X_WSAENETDOWN; return; }
    constexpr uint32_t kSize = 8 + 24;
    const uint32_t qos = kernel::AllocateGuest(kSize, 16);
    if (!qos) { ctx.r3.u64 = X_WSAENETDOWN; return; }
    auto* p = GuestPtr<uint8_t>(qos);
    std::memset(p, 0, kSize);
    *reinterpret_cast<be32*>(p + 0) = 1;                 // cxnqos
    uint8_t* info = p + 8;
    info[0] = 0x01 | 0x02 | 0x10;                        // COMPLETE | TARGETCONTACTED | PARTIALCOMPLETE
    *reinterpret_cast<be16*>(info + 2) = 1;              // probes sent
    *reinterpret_cast<be16*>(info + 4) = 1;              // and answered
    *reinterpret_cast<be16*>(info + 12) = 10;            // ms
    *reinterpret_cast<be16*>(info + 14) = 10;
    *reinterpret_cast<be32*>(info + 16) = 100000000;     // bits a second, up
    *reinterpret_cast<be32*>(info + 20) = 100000000;     // and down
    *out = qos;
    if (const uint32_t event = ctx.r5.u32)
        if (auto signal = kernel::LookupHandleAs<kernel::Event>(event)) signal->Set();
    ctx.r3.u64 = 0;
}

// (xnet, XNQOS*): what a lookup handed out.
PPC_FUNC(__imp__NetDll_XNetQosRelease)
{ BF3_TRACE_IMPORT("NetDll_XNetQosRelease");
    if (ctx.r4.u32) kernel::FreeGuest(ctx.r4.u32);
    ctx.r3.u64 = 0;
}
// A host offering its session's details to machines that probe it before
// joining. Nothing probes: invitations and the party's own join do not.
PPC_FUNC(__imp__NetDll_XNetQosListen)         { BF3_TRACE_IMPORT("NetDll_XNetQosListen"); ctx.r3.u64 = 0; }

// Even offline single-player binds a local UDP port and talks to itself over
// it, and refuses to start if that fails.
PPC_FUNC(__imp__NetDll_socket)
{ BF3_TRACE_IMPORT("NetDll_socket");
    const bool isStream = (ctx.r5.u32 == 1);
    socket_t s = ::socket(AF_INET, isStream ? SOCK_STREAM : SOCK_DGRAM, 0);
    if (s == socket_t(INVALID_SOCKET)) { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }
#ifndef _WIN32
    int one = 1;
    ::setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif

    std::lock_guard g(g_socketLock);
    uint32_t handle = g_nextSocket++;
    Socket entry{};
    entry.host = s;
    entry.isStream = isStream;
    g_sockets[handle] = entry;
    ctx.r3.u64 = handle;
}

PPC_FUNC(__imp__NetDll_closesocket)
{ BF3_TRACE_IMPORT("NetDll_closesocket");
    std::lock_guard g(g_socketLock);
    auto it = g_sockets.find(ctx.r4.u32);
    if (it != g_sockets.end()) { MW2_CLOSESOCKET(it->second.host); g_sockets.erase(it); }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NetDll_bind)
{ BF3_TRACE_IMPORT("NetDll_bind");
    socket_t s = HostSocket(ctx.r4.u32);
    sockaddr_in addr{};
    if (s == socket_t(INVALID_SOCKET) || !ReadSockAddr(ctx.r5.u32, addr))
    { t_lastError = 10022; ctx.r3.u64 = uint32_t(-1); return; }

    if (!online::Get() && ::bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0)
    {
        t_lastError = LastHostError();
        if (t_lastError != 10048) { ctx.r3.u64 = uint32_t(-1); return; }
        LOGW("net: port %u is taken by another copy of the game on this machine; this copy has no network",
             unsigned(ntohs(UnshiftPort(addr.sin_port))));
    }
    sockaddr_in bound = addr;
    socklen_t boundLen = sizeof(bound);
    if (!online::Get() && ::getsockname(s, reinterpret_cast<sockaddr*>(&bound), &boundLen) == 0)
        addr.sin_port = bound.sin_port;
    {
        std::lock_guard g(g_socketLock);
        g_sockets[ctx.r4.u32].port = ntohs(UnshiftPort(addr.sin_port));
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NetDll_connect)
{ BF3_TRACE_IMPORT("NetDll_connect");
    socket_t s = HostSocket(ctx.r4.u32);
    sockaddr_in addr{};
    if (s == socket_t(INVALID_SOCKET) || !ReadSockAddr(ctx.r5.u32, addr))
    { t_lastError = 10022; ctx.r3.u64 = uint32_t(-1); return; }
    // Only the socket for Xbox Live's servers connects, and there are none.
    if (online::Get()) { t_lastError = 10061; ctx.r3.u64 = uint32_t(-1); return; }
    ctx.r3.u64 = ::connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) == 0 ? 0 : uint32_t(-1);
    if (ctx.r3.u64) t_lastError = LastHostError();
}

PPC_FUNC(__imp__NetDll_ioctlsocket)
{ BF3_TRACE_IMPORT("NetDll_ioctlsocket");
    // Only FIONBIO is used.
    socket_t s = HostSocket(ctx.r4.u32);
    if (s == socket_t(INVALID_SOCKET)) { t_lastError = 10038; ctx.r3.u64 = uint32_t(-1); return; }

    constexpr uint32_t kFionbio = 0x8004667E;
    if (ctx.r5.u32 == kFionbio)
    {
        uint32_t nonBlocking = 0;
        if (auto* p = GuestPtr<be32>(ctx.r6.u32)) nonBlocking = *p;
#ifdef _WIN32
        u_long value = nonBlocking;
        ioctlsocket(s, FIONBIO, &value);
#else
        int flags = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, nonBlocking ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
#endif
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NetDll_setsockopt)
{ BF3_TRACE_IMPORT("NetDll_setsockopt");
    // The title sets broadcast and buffer sizes; accepting them is enough.
    ctx.r3.u64 = 0;
}

namespace
{
    struct XWsaBuf
    {
        be32 len;
        be32 buf;
    };

    bool HasPendingOverlapped()
    {
        std::lock_guard g(g_socketLock);
        for (const auto& [id, sk] : g_sockets)
            if (sk.pending && sk.host != socket_t(INVALID_SOCKET)) return true;
        return false;
    }

    bool PumpOverlappedSockets(int waitMs)
    {
#ifdef _WIN32
        (void)waitMs;
        return false;
#else
        struct PendingItem
        {
            uint32_t guestId;
            socket_t host;
        };
        std::vector<PendingItem> items;
        std::vector<pollfd> pfds;
        {
            std::lock_guard g(g_socketLock);
            for (const auto& [id, sk] : g_sockets)
            {
                if (sk.pending && sk.host != socket_t(INVALID_SOCKET))
                {
                    items.push_back({ id, sk.host });
                    pfds.push_back(pollfd{ sk.host, POLLIN, 0 });
                }
            }
        }
        if (pfds.empty()) return false;

        int ready = ::poll(pfds.data(), nfds_t(pfds.size()), waitMs);
        if (ready <= 0) return false;

        bool anyCompleted = false;
        thread_local std::vector<char> bounce;
        for (size_t i = 0; i < pfds.size(); ++i)
        {
            if (!(pfds[i].revents & (POLLIN | POLLERR | POLLHUP))) continue;

            uint32_t evToSignal = 0;
            {
                std::lock_guard g(g_socketLock);
                auto it = g_sockets.find(items[i].guestId);
                if (it == g_sockets.end() || !it->second.pending) continue;
                Socket& sk = it->second;
                if (bounce.size() < sk.pendingLen) bounce.resize(sk.pendingLen);

                sockaddr_in from{};
                socklen_t fromLen = sizeof(from);
                ssize_t got = sk.isStream
                    ? ::recv(sk.host, bounce.data(), sk.pendingLen, 0)
                    : ::recvfrom(sk.host, bounce.data(), sk.pendingLen, 0,
                                 reinterpret_cast<sockaddr*>(&from), &fromLen);
                if (got < 0)
                {
                    if (errno == EWOULDBLOCK || errno == EAGAIN) continue;
                    got = 0;
                }
                if (got > 0 && sk.pendingBuf)
                    std::memcpy(GuestPtr<char>(sk.pendingBuf), bounce.data(), size_t(got));
                if (!sk.isStream && sk.pendingFrom)
                {
                    WriteSockAddr(sk.pendingFrom, from);
                    if (sk.pendingFromLen) *GuestPtr<be32>(sk.pendingFromLen) = 16;
                }
                if (sk.pendingOverlapped)
                {
                    *GuestPtr<be32>(sk.pendingOverlapped + 0) = 0;
                    *GuestPtr<be32>(sk.pendingOverlapped + 4) = uint32_t(got);
                }
                sk.pending = false;
                sk.completed = true;
                sk.completedBytes = uint32_t(got);
                evToSignal = sk.pendingEvent;
                anyCompleted = true;
            }
            if (evToSignal)
                if (auto ev = kernel::LookupHandleAs<kernel::Event>(evToSignal)) ev->Set();
        }
        return anyCompleted;
#endif
    }
}

// (socket, buffer, length, flags, to, toLength)
PPC_FUNC(__imp__NetDll_sendto)
{ BF3_TRACE_IMPORT("NetDll_sendto");
    const Socket socket = FindSocket(ctx.r4.u32);
    socket_t s = socket.host;
    sockaddr_in addr{};
    if (s == socket_t(INVALID_SOCKET) || !ReadSockAddr(ctx.r8.u32, addr))
    { t_lastError = 10022; ctx.r3.u64 = uint32_t(-1); return; }

    auto* buffer = GuestPtr<const char>(ctx.r5.u32);
    if (auto* service = online::Get())
    {
        const uint32_t to = ntohl(addr.sin_addr.s_addr);
        const uint16_t port = ntohs(UnshiftPort(addr.sin_port));
        // Like UDP, a datagram that could not go is lost, not an error.
        uint64_t peer;
        if (to == kBroadcast)
        {
            service->Broadcast(socket.port, port, buffer, ctx.r6.u32);
            Trace("broadcast", 0, socket.port, port, buffer, ctx.r6.u32);
        }
        else if (PeerAt(to, peer))
        {
            service->Send(peer, socket.port, port, buffer, ctx.r6.u32);
            Trace("send", peer, socket.port, port, buffer, ctx.r6.u32);
        }
        else if (to == kLoopback)
        {
            online::Datagram datagram;
            datagram.fromPort = socket.port;
            datagram.toPort = port;
            datagram.bytes.assign(buffer, buffer + ctx.r6.u32);
            std::lock_guard g(g_toSelf.lock);
            auto& queue = g_toSelf.waiting[port];
            if (queue.size() < kSelfQueued) queue.push_back(std::move(datagram));
        }
        else
            Trace("dropped, no such peer", 0, socket.port, port, buffer, ctx.r6.u32);
        ctx.r3.u64 = ctx.r6.u32;
        return;
    }
    ssize_t sent = ::sendto(s, buffer, ctx.r6.u32, 0,
                            reinterpret_cast<sockaddr*>(&addr), sizeof addr);
    if (sent < 0) { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }
    PumpOverlappedSockets(0);
    ctx.r3.u64 = uint32_t(sent);
}

PPC_FUNC(__imp__NetDll_recvfrom)
{ BF3_TRACE_IMPORT("NetDll_recvfrom");
    socket_t s = HostSocket(ctx.r4.u32);
    if (s == socket_t(INVALID_SOCKET)) { t_lastError = 10038; ctx.r3.u64 = uint32_t(-1); return; }

    if (auto* service = online::Get())
    {
        const uint16_t port = FindSocket(ctx.r4.u32).port;
        online::Datagram datagram;
        bool self = false;
        {
            std::lock_guard g(g_toSelf.lock);
            auto it = g_toSelf.waiting.find(port);
            if (it != g_toSelf.waiting.end() && !it->second.empty())
            {
                datagram = std::move(it->second.front());
                it->second.pop_front();
                self = true;
            }
        }
        if (!self && !(port && service->Receive(port, datagram)))
        {
            t_lastError = 10035;   // WSAEWOULDBLOCK: the title's sockets never block
            ctx.r3.u64 = uint32_t(-1);
            return;
        }
        if (!self)
            Trace("receive", datagram.from, datagram.fromPort, datagram.toPort,
                  datagram.bytes.data(), datagram.bytes.size());
        const uint32_t got = std::min<uint32_t>(uint32_t(datagram.bytes.size()), ctx.r6.u32);
        std::memcpy(GuestPtr<char>(ctx.r5.u32), datagram.bytes.data(), got);
        if (ctx.r8.u32)
        {
            sockaddr_in from{};
            from.sin_family = AF_INET;
            from.sin_addr.s_addr = htonl(self ? kLoopback : StandIn(datagram.from));
            from.sin_port = htons(datagram.fromPort);
            WriteSockAddr(ctx.r8.u32, from);
            if (ctx.r9.u32) *GuestPtr<be32>(ctx.r9.u32) = 16;
        }
        ctx.r3.u64 = got;
        return;
    }

    // Through a buffer of our own, as file reads are: the kernel fails a
    // receive into a page the GPU's shadow has made read-only.
    thread_local std::vector<char> bounce;
    if (bounce.size() < ctx.r6.u32) bounce.resize(ctx.r6.u32);
    sockaddr_in from{};
    socklen_t fromLength = sizeof from;
    ssize_t got = ::recvfrom(s, bounce.data(), ctx.r6.u32, 0,
                             reinterpret_cast<sockaddr*>(&from), &fromLength);
    if (got < 0) { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }
    std::memcpy(GuestPtr<char>(ctx.r5.u32), bounce.data(), size_t(got));
    if (ctx.r8.u32)
    {
        WriteSockAddr(ctx.r8.u32, from);
        if (ctx.r9.u32) *GuestPtr<be32>(ctx.r9.u32) = 16;
    }
    ctx.r3.u64 = uint32_t(got);
}

PPC_FUNC(__imp__NetDll_send)
{ BF3_TRACE_IMPORT("NetDll_send");
    socket_t s = HostSocket(ctx.r4.u32);
    if (s == socket_t(INVALID_SOCKET)) { t_lastError = 10038; ctx.r3.u64 = uint32_t(-1); return; }
    ssize_t sent = ::send(s, GuestPtr<const char>(ctx.r5.u32), ctx.r6.u32, 0);
    if (sent < 0) { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }
    PumpOverlappedSockets(0);
    ctx.r3.u64 = uint32_t(sent);
}

PPC_FUNC(__imp__NetDll_recv)
{ BF3_TRACE_IMPORT("NetDll_recv");
    socket_t s = HostSocket(ctx.r4.u32);
    if (s == socket_t(INVALID_SOCKET)) { t_lastError = 10038; ctx.r3.u64 = uint32_t(-1); return; }
    thread_local std::vector<char> bounce;
    if (bounce.size() < ctx.r6.u32) bounce.resize(ctx.r6.u32);
    ssize_t got = ::recv(s, bounce.data(), ctx.r6.u32, 0);
    if (got < 0) { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }
    if (got > 0) std::memcpy(GuestPtr<char>(ctx.r5.u32), bounce.data(), size_t(got));
    ctx.r3.u64 = uint32_t(got);
}

PPC_FUNC(__imp__NetDll_shutdown)
{ BF3_TRACE_IMPORT("NetDll_shutdown");
    socket_t s = HostSocket(ctx.r4.u32);
    if (s != socket_t(INVALID_SOCKET)) ::shutdown(s, int(ctx.r5.u32));
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NetDll_getsockname)
{ BF3_TRACE_IMPORT("NetDll_getsockname");
    socket_t s = HostSocket(ctx.r4.u32);
    if (s == socket_t(INVALID_SOCKET) || !ctx.r5.u32)
    { t_lastError = 10038; ctx.r3.u64 = uint32_t(-1); return; }
    sockaddr_in sa{};
    socklen_t len = sizeof(sa);
    if (::getsockname(s, reinterpret_cast<sockaddr*>(&sa), &len) != 0)
    { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }
    if (sa.sin_addr.s_addr == 0) sa.sin_addr.s_addr = htonl(kLoopback);
    WriteSockAddr(ctx.r5.u32, sa);
    if (ctx.r6.u32) *GuestPtr<be32>(ctx.r6.u32) = 16;
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NetDll_getpeername)
{ BF3_TRACE_IMPORT("NetDll_getpeername");
    socket_t s = HostSocket(ctx.r4.u32);
    if (s == socket_t(INVALID_SOCKET) || !ctx.r5.u32)
    { t_lastError = 10038; ctx.r3.u64 = uint32_t(-1); return; }
    sockaddr_in sa{};
    socklen_t len = sizeof(sa);
    if (::getpeername(s, reinterpret_cast<sockaddr*>(&sa), &len) != 0)
    { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }
    WriteSockAddr(ctx.r5.u32, sa);
    if (ctx.r6.u32) *GuestPtr<be32>(ctx.r6.u32) = 16;
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NetDll_getsockopt)
{ BF3_TRACE_IMPORT("NetDll_getsockopt");
    const uint32_t optname = ctx.r6.u32;
    const uint32_t optval = ctx.r7.u32;
    const uint32_t optlen = ctx.r8.u32;
    if (optval && optlen && *GuestPtr<be32>(optlen) >= 4)
    {
        uint32_t val = (optname == 0x1001u || optname == 0x1002u) ? 65536u : 0u;
        *GuestPtr<be32>(optval) = val;
        *GuestPtr<be32>(optlen) = 4;
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NetDll_listen)
{ BF3_TRACE_IMPORT("NetDll_listen");
    socket_t s = HostSocket(ctx.r4.u32);
    if (s == socket_t(INVALID_SOCKET)) { t_lastError = 10038; ctx.r3.u64 = uint32_t(-1); return; }
    if (::listen(s, int(ctx.r5.u32)) != 0) { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NetDll_accept)
{ BF3_TRACE_IMPORT("NetDll_accept");
    socket_t s = HostSocket(ctx.r4.u32);
    if (s == socket_t(INVALID_SOCKET)) { t_lastError = 10038; ctx.r3.u64 = uint32_t(-1); return; }
    sockaddr_in peer{};
    socklen_t peerLen = sizeof(peer);
    socket_t c = ::accept(s, reinterpret_cast<sockaddr*>(&peer), &peerLen);
    if (c == socket_t(INVALID_SOCKET)) { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }
    if (ctx.r5.u32)
    {
        WriteSockAddr(ctx.r5.u32, peer);
        if (ctx.r6.u32) *GuestPtr<be32>(ctx.r6.u32) = 16;
    }
    std::lock_guard g(g_socketLock);
    uint32_t handle = g_nextSocket++;
    Socket entry{};
    entry.host = c;
    entry.isStream = true;
    g_sockets[handle] = entry;
    ctx.r3.u64 = handle;
}

PPC_FUNC(__imp__NetDll_select)
{ BF3_TRACE_IMPORT("NetDll_select");
    const uint32_t readAddr = ctx.r5.u32;
    const uint32_t writeAddr = ctx.r6.u32;
    const uint32_t exceptAddr = ctx.r7.u32;
    const uint32_t timeoutAddr = ctx.r8.u32;

    int waitMs = -1;
    if (timeoutAddr)
    {
        const uint32_t sec = *GuestPtr<be32>(timeoutAddr + 0);
        const uint32_t usec = *GuestPtr<be32>(timeoutAddr + 4);
        waitMs = int(sec * 1000u + (usec + 999u) / 1000u);
    }

#ifndef _WIN32
    struct Entry { uint32_t guest; socket_t host; short events; size_t idx; };
    std::vector<Entry> map;
    std::vector<pollfd> pfds;
    auto addSet = [&](uint32_t setAddr, short ev)
    {
        if (!setAddr) return;
        const uint32_t n = std::min<uint32_t>(*GuestPtr<be32>(setAddr), 64u);
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t gs = *GuestPtr<be32>(setAddr + 4 + i * 4);
            socket_t hs = HostSocket(gs);
            if (hs == socket_t(INVALID_SOCKET)) continue;
            bool merged = false;
            for (auto& e : map)
            {
                if (e.guest == gs) { pfds[e.idx].events |= ev; merged = true; break; }
            }
            if (!merged)
            {
                map.push_back({ gs, hs, ev, pfds.size() });
                pfds.push_back(pollfd{ hs, ev, 0 });
            }
        }
    };
    addSet(readAddr, POLLIN);
    addSet(writeAddr, POLLOUT);
    addSet(exceptAddr, POLLPRI);

    int rc = pfds.empty() ? 0 : ::poll(pfds.data(), nfds_t(pfds.size()), waitMs);
    if (rc < 0) { t_lastError = LastHostError(); ctx.r3.u64 = uint32_t(-1); return; }

    auto filterSet = [&](uint32_t setAddr, short mask) -> uint32_t
    {
        if (!setAddr) return 0;
        const uint32_t n = std::min<uint32_t>(*GuestPtr<be32>(setAddr), 64u);
        uint32_t outCount = 0;
        for (uint32_t i = 0; i < n; ++i)
        {
            const uint32_t gs = *GuestPtr<be32>(setAddr + 4 + i * 4);
            for (const auto& e : map)
            {
                if (e.guest == gs && (pfds[e.idx].revents & mask))
                {
                    *GuestPtr<be32>(setAddr + 4 + outCount * 4) = gs;
                    ++outCount;
                    break;
                }
            }
        }
        *GuestPtr<be32>(setAddr) = outCount;
        return outCount;
    };
    uint32_t total = 0;
    total += filterSet(readAddr, POLLIN | POLLHUP | POLLERR);
    total += filterSet(writeAddr, POLLOUT);
    total += filterSet(exceptAddr, POLLPRI | POLLERR);
    ctx.r3.u64 = total;
#else
    (void)waitMs;
    ctx.r3.u64 = 0;
#endif
}

// Direct WinSock event & fd_set helpers (NO XNCALLER_TITLE in r3!)
PPC_FUNC(__imp__NetDll___WSAFDIsSet)
{ BF3_TRACE_IMPORT("NetDll___WSAFDIsSet");
    const uint32_t gs = ctx.r3.u32;
    const uint32_t setAddr = ctx.r4.u32;
    if (!setAddr) { ctx.r3.u64 = 0; return; }
    const uint32_t n = std::min<uint32_t>(*GuestPtr<be32>(setAddr), 64u);
    for (uint32_t i = 0; i < n; ++i)
        if (uint32_t(*GuestPtr<be32>(setAddr + 4 + i * 4)) == gs) { ctx.r3.u64 = 1; return; }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NetDll_WSACreateEvent)
{ BF3_TRACE_IMPORT("NetDll_WSACreateEvent");
    auto ev = std::make_shared<kernel::Event>();
    ev->manualReset = true;
    ev->signalled = false;
    ctx.r3.u64 = kernel::InsertHandle(ev);
}

PPC_FUNC(__imp__NetDll_WSACloseEvent)
{ BF3_TRACE_IMPORT("NetDll_WSACloseEvent");
    ctx.r3.u64 = kernel::CloseHandle(ctx.r3.u32) ? 1 : 0;
}

PPC_FUNC(__imp__NetDll_WSASetEvent)
{ BF3_TRACE_IMPORT("NetDll_WSASetEvent");
    auto ev = kernel::LookupHandleAs<kernel::Event>(ctx.r3.u32);
    if (ev) ev->Set();
    ctx.r3.u64 = ev ? 1 : 0;
}

PPC_FUNC(__imp__NetDll_WSAResetEvent)
{ BF3_TRACE_IMPORT("NetDll_WSAResetEvent");
    auto ev = kernel::LookupHandleAs<kernel::Event>(ctx.r3.u32);
    if (ev) ev->Reset();
    ctx.r3.u64 = ev ? 1 : 0;
}

PPC_FUNC(__imp__NetDll_WSAWaitForMultipleEvents)
{ BF3_TRACE_IMPORT("NetDll_WSAWaitForMultipleEvents");
    // Direct ABI (no XNCALLER_TITLE): r3=cEvents, r4=lphEvents, r5=fWaitAll, r6=dwTimeout, r7=fAlertable
    const uint32_t count = ctx.r3.u32;
    const uint32_t eventsAddr = ctx.r4.u32;
    const bool waitAll = ctx.r5.u32 != 0;
    const uint32_t timeoutMs = ctx.r6.u32;

    if (!count || count > 64 || !eventsAddr)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        t_lastError = 10022;
        ctx.r3.u64 = 0xFFFFFFFFu;
        return;
    }

    std::vector<std::shared_ptr<kernel::Object>> keep;
    std::vector<kernel::Dispatcher*> objs;
    keep.reserve(count);
    objs.reserve(count);
    for (uint32_t i = 0; i < count; ++i)
    {
        const uint32_t h = *GuestPtr<be32>(eventsAddr + i * 4);
        auto o = kernel::LookupHandle(h);
        auto* d = dynamic_cast<kernel::Dispatcher*>(o.get());
        if (!d)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            t_lastError = 6;   // WSA_INVALID_HANDLE
            ctx.r3.u64 = 0xFFFFFFFFu;
            return;
        }
        keep.push_back(std::move(o));
        objs.push_back(d);
    }

    PumpOverlappedSockets(0);
    int64_t zeroRel = 0;
    uint32_t st = kernel::Wait(objs.data(), count, waitAll, &zeroRel);
    if (st != X_STATUS_TIMEOUT || timeoutMs == 0)
    {
        ctx.r3.u64 = (st == X_STATUS_TIMEOUT) ? 0x00000102u : st;
        return;
    }

    const auto start = std::chrono::steady_clock::now();
    for (;;)
    {
        PumpOverlappedSockets(0);
        uint32_t sliceMs = HasPendingOverlapped() ? 1u : 10u;
        if (timeoutMs != 0xFFFFFFFFu)
        {
            const auto elapsedMs = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - start).count());
            if (elapsedMs >= timeoutMs)
            {
                ctx.r3.u64 = 0x00000102u;   // WSA_WAIT_TIMEOUT
                return;
            }
            const uint32_t rem = uint32_t(timeoutMs - elapsedMs);
            if (rem < sliceMs) sliceMs = rem;
        }
        int64_t rel100ns = -int64_t(uint64_t(sliceMs) * 10000ull);
        st = kernel::Wait(objs.data(), count, waitAll, &rel100ns);
        if (st != X_STATUS_TIMEOUT)
        {
            ctx.r3.u64 = st;
            return;
        }
    }
}

// Overlapped socket receives (WITH XNCALLER_TITLE in r3!)
PPC_FUNC(__imp__NetDll_WSARecvFrom)
{ BF3_TRACE_IMPORT("NetDll_WSARecvFrom");
    const uint32_t guestSock = ctx.r4.u32;
    const uint32_t buffersAddr = ctx.r5.u32;
    const uint32_t bufferCount = ctx.r6.u32;
    const uint32_t bytesRecvdAddr = ctx.r7.u32;
    const uint32_t flagsAddr = ctx.r8.u32;
    const uint32_t fromAddr = ctx.r9.u32;
    const uint32_t fromLenAddr = ctx.r10.u32;
    const uint32_t overlappedAddr = kernel::StackArgument(ctx, 8);

    const Socket skSnap = FindSocket(guestSock);
    if (skSnap.host == socket_t(INVALID_SOCKET) || !buffersAddr || !bufferCount)
    {
        t_lastError = 10038;
        ctx.r3.u64 = 0xFFFFFFFFu;
        return;
    }

    const auto* wsaBuf = GuestPtr<XWsaBuf>(buffersAddr);
    const uint32_t bufLen = wsaBuf->len;
    const uint32_t bufPtr = wsaBuf->buf;

    thread_local std::vector<char> bounce;
    if (bounce.size() < bufLen) bounce.resize(bufLen);
    sockaddr_in from{};
    socklen_t fromLen = sizeof(from);
    ssize_t got = ::recvfrom(skSnap.host, bounce.data(), bufLen, 0,
                             reinterpret_cast<sockaddr*>(&from), &fromLen);
    if (got >= 0)
    {
        if (got > 0 && bufPtr) std::memcpy(GuestPtr<char>(bufPtr), bounce.data(), size_t(got));
        if (fromAddr)
        {
            WriteSockAddr(fromAddr, from);
            if (fromLenAddr) *GuestPtr<be32>(fromLenAddr) = 16;
        }
        if (flagsAddr) *GuestPtr<be32>(flagsAddr) = 0;
        if (bytesRecvdAddr) *GuestPtr<be32>(bytesRecvdAddr) = uint32_t(got);
        uint32_t evHandle = 0;
        if (overlappedAddr)
        {
            *GuestPtr<be32>(overlappedAddr + 0) = 0;
            *GuestPtr<be32>(overlappedAddr + 4) = uint32_t(got);
            evHandle = *GuestPtr<be32>(overlappedAddr + 16);
        }
        {
            std::lock_guard g(g_socketLock);
            auto it = g_sockets.find(guestSock);
            if (it != g_sockets.end())
            {
                it->second.pending = false;
                it->second.completed = true;
                it->second.completedBytes = uint32_t(got);
            }
        }
        if (evHandle)
            if (auto ev = kernel::LookupHandleAs<kernel::Event>(evHandle)) ev->Set();
        t_lastError = 0;
        ctx.r3.u64 = 0;
        return;
    }

    const uint32_t err = LastHostError();
    if (err == 10035 && overlappedAddr)
    {
        const uint32_t evHandle = *GuestPtr<be32>(overlappedAddr + 16);
        *GuestPtr<be32>(overlappedAddr + 0) = 0x00000103u;   // STATUS_PENDING
        *GuestPtr<be32>(overlappedAddr + 4) = 0;
        if (evHandle)
            if (auto ev = kernel::LookupHandleAs<kernel::Event>(evHandle)) ev->Reset();
        {
            std::lock_guard g(g_socketLock);
            auto it = g_sockets.find(guestSock);
            if (it != g_sockets.end())
            {
                it->second.pending = true;
                it->second.completed = false;
                it->second.pendingOverlapped = overlappedAddr;
                it->second.pendingEvent = evHandle;
                it->second.pendingBuf = bufPtr;
                it->second.pendingLen = bufLen;
                it->second.pendingFrom = fromAddr;
                it->second.pendingFromLen = fromLenAddr;
            }
        }
        t_lastError = 997;   // WSA_IO_PENDING
        ctx.r3.u64 = 0xFFFFFFFFu;
        return;
    }

    t_lastError = err;
    ctx.r3.u64 = 0xFFFFFFFFu;
}

PPC_FUNC(__imp__NetDll_WSARecv)
{ BF3_TRACE_IMPORT("NetDll_WSARecv");
    const uint32_t guestSock = ctx.r4.u32;
    const uint32_t buffersAddr = ctx.r5.u32;
    const uint32_t bufferCount = ctx.r6.u32;
    const uint32_t bytesRecvdAddr = ctx.r7.u32;
    const uint32_t flagsAddr = ctx.r8.u32;
    const uint32_t overlappedAddr = ctx.r9.u32;

    const Socket skSnap = FindSocket(guestSock);
    if (skSnap.host == socket_t(INVALID_SOCKET) || !buffersAddr || !bufferCount)
    {
        t_lastError = 10038;
        ctx.r3.u64 = 0xFFFFFFFFu;
        return;
    }

    const auto* wsaBuf = GuestPtr<XWsaBuf>(buffersAddr);
    const uint32_t bufLen = wsaBuf->len;
    const uint32_t bufPtr = wsaBuf->buf;

    thread_local std::vector<char> bounce;
    if (bounce.size() < bufLen) bounce.resize(bufLen);
    ssize_t got = ::recv(skSnap.host, bounce.data(), bufLen, 0);
    if (got >= 0)
    {
        if (got > 0 && bufPtr) std::memcpy(GuestPtr<char>(bufPtr), bounce.data(), size_t(got));
        if (flagsAddr) *GuestPtr<be32>(flagsAddr) = 0;
        if (bytesRecvdAddr) *GuestPtr<be32>(bytesRecvdAddr) = uint32_t(got);
        uint32_t evHandle = 0;
        if (overlappedAddr)
        {
            *GuestPtr<be32>(overlappedAddr + 0) = 0;
            *GuestPtr<be32>(overlappedAddr + 4) = uint32_t(got);
            evHandle = *GuestPtr<be32>(overlappedAddr + 16);
        }
        {
            std::lock_guard g(g_socketLock);
            auto it = g_sockets.find(guestSock);
            if (it != g_sockets.end())
            {
                it->second.pending = false;
                it->second.completed = true;
                it->second.completedBytes = uint32_t(got);
            }
        }
        if (evHandle)
            if (auto ev = kernel::LookupHandleAs<kernel::Event>(evHandle)) ev->Set();
        t_lastError = 0;
        ctx.r3.u64 = 0;
        return;
    }

    const uint32_t err = LastHostError();
    if (err == 10035 && overlappedAddr)
    {
        const uint32_t evHandle = *GuestPtr<be32>(overlappedAddr + 16);
        *GuestPtr<be32>(overlappedAddr + 0) = 0x00000103u;
        *GuestPtr<be32>(overlappedAddr + 4) = 0;
        if (evHandle)
            if (auto ev = kernel::LookupHandleAs<kernel::Event>(evHandle)) ev->Reset();
        {
            std::lock_guard g(g_socketLock);
            auto it = g_sockets.find(guestSock);
            if (it != g_sockets.end())
            {
                it->second.pending = true;
                it->second.completed = false;
                it->second.pendingOverlapped = overlappedAddr;
                it->second.pendingEvent = evHandle;
                it->second.pendingBuf = bufPtr;
                it->second.pendingLen = bufLen;
                it->second.pendingFrom = 0;
                it->second.pendingFromLen = 0;
            }
        }
        t_lastError = 997;   // WSA_IO_PENDING
        ctx.r3.u64 = 0xFFFFFFFFu;
        return;
    }

    t_lastError = err;
    ctx.r3.u64 = 0xFFFFFFFFu;
}

PPC_FUNC(__imp__NetDll_WSAGetOverlappedResult)
{ BF3_TRACE_IMPORT("NetDll_WSAGetOverlappedResult");
    const uint32_t guestSock = ctx.r4.u32;
    const uint32_t overlappedAddr = ctx.r5.u32;
    const uint32_t transferAddr = ctx.r6.u32;
    const bool wait = ctx.r7.u32 != 0;
    const uint32_t flagsAddr = ctx.r8.u32;

    if (!overlappedAddr)
    {
        t_lastError = 10022;
        ctx.r3.u64 = 0;
        return;
    }

    PumpOverlappedSockets(0);
    while (wait)
    {
        const Socket sk = FindSocket(guestSock);
        if (!sk.pending) break;
        PumpOverlappedSockets(2);
    }

    std::lock_guard g(g_socketLock);
    auto it = g_sockets.find(guestSock);
    if (it == g_sockets.end())
    {
        t_lastError = 10038;
        ctx.r3.u64 = 0;
        return;
    }
    if (it->second.pending)
    {
        t_lastError = 996;   // WSA_IO_INCOMPLETE
        ctx.r3.u64 = 0;
        return;
    }
    if (transferAddr) *GuestPtr<be32>(transferAddr) = it->second.completedBytes;
    if (flagsAddr) *GuestPtr<be32>(flagsAddr) = 0;
    t_lastError = 0;
    ctx.r3.u64 = 1;
}

PPC_FUNC(__imp__NetDll_inet_addr)
{ BF3_TRACE_IMPORT("NetDll_inet_addr");
    std::string text = GuestAnsi(ctx.r3.u32);
    in_addr addr{};
    if (text.empty() || inet_pton(AF_INET, text.c_str(), &addr) != 1)
    { ctx.r3.u64 = uint32_t(-1); return; }
    uint32_t network;
    std::memcpy(&network, &addr, 4);
    // The guest wants network byte order as a big-endian word, the same byte
    // sequence -- swap so the be32 store puts it back.
    ctx.r3.u64 = __builtin_bswap32(network);
}
