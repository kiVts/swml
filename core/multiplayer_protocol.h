#pragma once
#include <array>
#include <cstdint>
#include <cstring>
#include <map>

namespace swml_gate {
using Nonce = std::array<uint8_t, 16>;
constexpr uint16_t protocol = 1;
constexpr int channel = 0x53574d; // Core-owned; distinct from game 0..7 and Network Fixes 11.
// Deadlines count from the moment the Steam session is connected (or the peer's first SWML packet), not from the
// first send: a first P2P connection can take longer than the answer window, and that is not the peer's fault.
// answer_ms: connected, and not a single SWML packet from the peer: it does not run a compatible SWML.
// finish_ms: the peer speaks SWML but the proof did not complete. connect_ms: the session never connected (the
// game's own join gives up after 60 s and reports its connection failure; SWML stays out of that).
constexpr uint64_t answer_ms = 10000, finish_ms = 30000, connect_ms = 65000;
constexpr uint64_t retry_ms = 500, quiet_ms = 30000, idle_ms = 60000;
constexpr uint64_t timeout_ms = answer_ms; // the answer window, under its original name
constexpr size_t max_peers = 64, wire_size = 48;
// A dedicated server tracks up to twice its max_players (players reconnecting, refused joins waiting out quiet_ms),
// never fewer than a client host, at most server_peers_cap; server_peers_unknown when its max_players can't be read.
constexpr size_t server_peers_cap = 1024, server_peers_unknown = 256;
inline size_t server_peer_limit(int max_players) {
    if (max_players <= 0) return server_peers_unknown;
    const size_t twice = size_t(max_players) * 2;
    return twice < max_peers ? max_peers : twice > server_peers_cap ? server_peers_cap : twice;
}
enum class Kind : uint16_t { hello = 1, answer = 2 };
enum class State { pending, allowed, rejected };
// Why a peer was refused; shown to the player on the joining screen.
// cancelled: the joining player chose Cancel in the join dialog (or left the joining screen). rules: the host's join
// rules (swml.ini [server]) refuse this player; the host says why (multiplayer_join.h).
enum class Reason : uint8_t { none, no_swml, protocol, incomplete, flood, capacity, local, unreachable, cancelled, rules };
struct Packet { uint16_t version = protocol; Kind kind = Kind::hello; Nonce nonce{}, echo{}; };
inline bool nonzero(const Nonce& nonce) { for (auto b : nonce) if (b) return true; return false; }
// The wire format is fixed for protocol 1: every core that speaks it must keep completing it.
inline std::array<uint8_t, wire_size> encode(const Packet& p) {
    std::array<uint8_t, wire_size> out{};
    constexpr char magic[] = "SWMLJOIN";
    std::memcpy(out.data(), magic, 8);
    out[8] = uint8_t(p.version); out[9] = uint8_t(p.version >> 8);
    const auto kind = uint16_t(p.kind);
    out[10] = uint8_t(kind); out[11] = uint8_t(kind >> 8);
    std::memcpy(out.data() + 16, p.nonce.data(), 16);
    std::memcpy(out.data() + 32, p.echo.data(), 16);
    return out;
}
inline bool decode(const void* data, size_t size, Packet& p) {
    if (!data || size != wire_size) return false;
    const auto* bytes = static_cast<const uint8_t*>(data);
    if (std::memcmp(bytes, "SWMLJOIN", 8) || bytes[12] || bytes[13] || bytes[14] || bytes[15]) return false;
    p.version = uint16_t(bytes[8] | (uint16_t(bytes[9]) << 8));
    p.kind = Kind(bytes[10] | (uint16_t(bytes[11]) << 8));
    if (p.kind != Kind::hello && p.kind != Kind::answer) return false;
    std::memcpy(p.nonce.data(), bytes + 16, 16); std::memcpy(p.echo.data(), bytes + 32, 16);
    return nonzero(p.nonce) && (p.kind != Kind::hello || !nonzero(p.echo));
}
struct Peer {
    Nonce local{}, remote{};
    State state = State::pending;
    Reason reason = Reason::none;
    uint16_t remote_version = 0;
    // started: first contact. connected: transport up (0 = not yet). attempt: last game traffic, which keeps a
    // refused peer refused while the game is still trying (see quiet_ms).
    uint64_t started = 0, connected = 0, activity = 0, attempt = 0, last_hello = 0, last_answer = 0;
    uint64_t last_session_check = 0;
    bool sent_hello = false, sent_answer = false, answer_needed = false, rejection_reported = false;
    bool heard = false;          // a valid SWML packet arrived from this peer
    bool game_contacted = false; // the game sent this peer something (we are joining it)
    bool stop_game = false;      // tell the game this join is over (one-shot)
};
class Gate {
public:
    std::map<uint64_t, Peer> peers;
    size_t limit = max_peers; // a dedicated server raises it (server_peer_limit)
    Peer* begin(uint64_t id, uint64_t now, const Nonce& fresh) {
        if (!id || !nonzero(fresh)) return nullptr;
        auto it = peers.find(id);
        if (it != peers.end()) return &it->second;
        if (peers.size() >= limit) return nullptr;
        Peer p; p.local = fresh; p.started = p.activity = p.attempt = now;
        return &peers.emplace(id, p).first->second;
    }
    static void connect(Peer& p, uint64_t now) { if (!p.connected) p.connected = now ? now : 1; }
    // The reason a still-pending peer is overdue, or none.
    static Reason overdue(const Peer& p, uint64_t now) {
        if (p.state != State::pending) return Reason::none;
        if (!p.connected) return now - p.started >= connect_ms ? Reason::unreachable : Reason::none;
        if (!p.heard) return now - p.connected >= answer_ms ? Reason::no_swml : Reason::none;
        return now - p.connected >= finish_ms ? Reason::incomplete : Reason::none;
    }
    static void refuse(Peer& p, Reason reason) { p.state = State::rejected; p.reason = reason; p.answer_needed = false; }
    void expire(uint64_t now) {
        for (auto& [id, p] : peers) if (const auto r = overdue(p, now); r != Reason::none) refuse(p, r);
    }
    bool receive(uint64_t id, const Packet& packet, uint64_t now, const Nonce& fresh) {
        if (!nonzero(packet.nonce) || (packet.kind != Kind::hello && packet.kind != Kind::answer) ||
            (packet.kind == Kind::hello && nonzero(packet.echo))) return false;
        auto* p = begin(id, now, fresh);
        if (!p || p->state == State::rejected) return false;
        connect(*p, now);
        // Expiry is checked before accepting a late response; traffic never extends the deadline.
        if (const auto r = overdue(*p, now); r != Reason::none) { refuse(*p, r); return false; }
        if (packet.version != protocol) {
            p->remote_version = packet.version; refuse(*p, Reason::protocol); return false;
        }
        p->heard = true;
        if (packet.nonce == p->local) return false; // A reflected local packet is not a peer.
        const bool changed = nonzero(p->remote) && p->remote != packet.nonce;
        if (changed && p->state == State::allowed && packet.kind == Kind::hello) {
            // A restarted peer must answer a new challenge; old answers cannot unlock it.
            if (!nonzero(fresh) || fresh == p->local) return false;
            Peer next; next.local = fresh; next.started = next.activity = next.attempt = now;
            next.connected = p->connected; next.heard = true; next.game_contacted = p->game_contacted;
            *p = next;
        }
        // Otherwise a changed challenge is the peer's own restart (new Steam session, a reset on its side). It is
        // adopted: the proof that unlocks us is always the echo of OUR current challenge, which did not change, and
        // the deadline did not move. Ignoring it left both sides waiting for an answer that could never come.
        // An answer must echo OUR current challenge, not just contain a recognizable header.
        if (packet.kind == Kind::answer && packet.echo != p->local) return false;
        const bool first = !nonzero(p->remote);
        p->remote = packet.nonce;
        p->activity = now;
        if (packet.kind == Kind::hello || first || changed) p->answer_needed = true;
        if (packet.kind == Kind::answer) p->state = State::allowed;
        return true;
    }
    bool allowed(uint64_t id) const {
        auto it = peers.find(id); return it != peers.end() && it->second.state == State::allowed;
    }
};
}
