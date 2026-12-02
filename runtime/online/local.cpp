// C++20, runtime/online/local.cpp, Linux x86_64 & iOS ARM64
// Offline multiplayer "online" backend: everything stays inside this process. It exists so the
// title sees the player as signed in to Xbox LIVE (the soldier, kits and spawn screen refuse to
// work otherwise) while no packet ever leaves the device: datagrams only loop back to this player.
// Starts only in the offline multiplayer mode (BF3_MP=1); the campaign keeps its offline profile.
#include "service.h"
#include "../mp/mp_mode.h"
#include "../signin.h"
#include "../log.h"

#include <cstdlib>
#include <deque>
#include <mutex>

namespace
{
    class LocalService final : public online::Service
    {
    public:
        // Opt-in (BF3_MP_LIVE=1): the multiplayer mode works with the offline profile since the
        // team fix; the Live profile only adds the "account not activated" EA Online prompts.
        bool Start() override { return mp::Active() && std::getenv("BF3_MP_LIVE") != nullptr; }
        uint64_t LocalId() override { return 0x7F000001ull; }   // loopback, unique in a one-machine match
        uint64_t Account() override { return signin::First().id; }
        std::string LocalName() override { return {}; }          // the profile's own name
        bool Send(uint64_t peer, uint16_t fromPort, uint16_t toPort, const void* bytes, size_t size) override
        {
            if (peer != LocalId()) return false;                 // nobody else exists
            online::Datagram d;
            d.from = LocalId(); d.fromPort = fromPort; d.toPort = toPort;
            d.bytes.assign(static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + size);
            std::lock_guard g(m_lock);
            if (m_queue.size() < 4096) m_queue.push_back(std::move(d));
            return true;
        }
        bool Broadcast(uint16_t, uint16_t, const void*, size_t) override { return true; } // never to this player
        bool Receive(uint16_t port, online::Datagram& out) override
        {
            std::lock_guard g(m_lock);
            for (auto it = m_queue.begin(); it != m_queue.end(); ++it)
                if (it->toPort == port) { out = std::move(*it); m_queue.erase(it); return true; }
            return false;
        }
        bool Lobbies() override { return true; }
    private:
        std::mutex m_lock;
        std::deque<online::Datagram> m_queue;
    };
}

std::unique_ptr<online::Service> online::MakeLocal()
{
    return std::make_unique<LocalService>();
}
