// Steam Messages v002 boundary. No gameplay message is sent/delivered before a
// fresh two-way SWML challenge completes. This is a compatibility gate, not remote attestation.
#include "multiplayer_gate.h"
#include "multiplayer_denial.h"
#include "multiplayer_protocol.h"
#include "multiplayer_join.h"
#include "core.h"
#include "core_v3.h"
#include "health.h"
#include "../launcher/loader_version.h"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <deque>
#include <mutex>

namespace {
struct Identity { int32_t type, size; uint8_t data[128]; };
static_assert(sizeof(Identity) == 136);
struct Message {
    void* data; int32_t size; uint32_t connection; Identity identity;
    int64_t user, received, number;
    void (*free_data)(Message*); void (*release)(Message*);
    int32_t channel, flags;
};
static_assert(offsetof(Message, identity) == 0x10 && offsetof(Message, release) == 0xb8 &&
              offsetof(Message, channel) == 0xc0);
using Get = void*(__cdecl*)();
// Identities are passed by reference in Steam's C++ ABI, i.e. as pointers. They are taken as pointers here so a
// null one can be refused instead of read.
using Send = int(__fastcall*)(void*, const Identity*, const void*, uint32_t, int, int);
using Receive = int(__fastcall*)(void*, int, Message**, int);
using Accept = bool(__fastcall*)(void*, const Identity*);
using Close = bool(__fastcall*)(void*, const Identity*);
using Info = int(__fastcall*)(void*, const Identity*, void*, void*);
using Shutdown = void(__cdecl*)();
Get original_get = nullptr;
Send original_send = nullptr;
Receive original_receive = nullptr;
Accept original_accept = nullptr;
Close original_close = nullptr;
Info session_info = nullptr;
Shutdown original_shutdown = nullptr;
void* messages = nullptr;
bool stopped = false, bound = false, installed = false, bind_failed = false;
std::recursive_mutex mutex;
swml_gate::Gate gate;
struct Held { Message* message; uint64_t peer; };
std::deque<Held> held;
std::map<uint64_t, uint32_t> connections;
size_t held_bytes = 0;
constexpr size_t max_held_bytes = 8 * 1024 * 1024, max_held_messages = 256;
// One peer's share of the held messages: a peer over it is refused itself, so it can't fill the buffer and get other
// players' early messages refused instead.
constexpr size_t max_held_bytes_per_peer = 1024 * 1024, max_held_messages_per_peer = 32;
struct HeldShare { size_t messages = 0, bytes = 0; };
std::map<uint64_t, HeldShare> held_share;
void held_add(uint64_t id, size_t bytes) { auto& s = held_share[id]; ++s.messages; s.bytes += bytes; held_bytes += bytes; }
void held_remove(uint64_t id, size_t bytes)
{
    held_bytes -= bytes;
    auto it = held_share.find(id);
    if (it == held_share.end()) return;
    if (--it->second.messages == 0) held_share.erase(it);
    else it->second.bytes -= bytes;
}
// Refused players: a new session request from one is declined for a while that doubles with each refusal (a player
// that changed its mods or SWML is back well after the first wait). Cancelled joins don't count.
struct Refusals { uint32_t count = 0; uint64_t last = 0; };
std::map<uint64_t, Refusals> refusals;
constexpr uint64_t refusal_wait_ms = 2000, refusal_wait_max_ms = 60000, refusal_memory_ms = 600000;
constexpr size_t max_refusals = 4096;
uint64_t refusal_wait(const Refusals& r)
{
    if (!r.count) return 0;
    const uint32_t shift = std::min<uint32_t>(r.count - 1, 5);
    return std::min(refusal_wait_ms << shift, refusal_wait_max_ms);
}
void note_refusal(uint64_t id, uint64_t now)
{
    std::erase_if(refusals, [&](const auto& e) { return now - e.second.last >= refusal_memory_ms; });
    if (refusals.size() >= max_refusals && !refusals.contains(id)) return;
    auto& r = refusals[id];
    ++r.count;
    r.last = now;
}
// Peers whose session this side accepted (the game's session-request boundary): this PC is their host, never the
// side joining them, even when a peer is created again after a connection change. Cleared when the session closes.
std::map<uint64_t, uint64_t> accepted_from;
constexpr size_t max_accepted = 4096;
constexpr int result_ok = 1, result_no_connection = 3, result_limit = 25;
constexpr int state_connected = 3; // k_ESteamNetworkingConnectionState_Connected
// The game's connection control channel and its "disconnected" byte: delivered to a joining game, it ends that join
// attempt (the game closes the session and stops reconnecting).
constexpr int game_control_channel = 15;
constexpr uint8_t game_disconnect = 2;
std::atomic<int> notice{0}; // 1 waiting, 2 rejected, 3 backend unavailable
std::atomic<swml_gate::Reason> notice_reason{swml_gate::Reason::none};
uint64_t rejection_time = 0;
uint64_t last_pump = 0;
bool have_pumped = false;
uint64_t last_bind_attempt = 0;
// The latest refused join this PC started, for the joining screen. Survives the peer's state being erased when the
// game closes the session; cleared when the game starts another join.
struct Denial { swml_gate::Reason reason = swml_gate::Reason::none; uint16_t version = 0; uint64_t time = 0; std::string text; };
Denial denial;
// After the protocol-1 check, the join details (multiplayer_join.h): the host sends its rules, message of the day and
// mods; the joining player's game shows them (join_notice.cpp) and waits for Connect or Cancel; the host checks its
// rules against what the player sent and answers with a verdict. Gameplay passes only once a peer is cleared.
// A core from before join details sends none: a joining player then shows what it knows (join_wait_ms later), a host
// judges such a player as "SWML version and mods unknown".
constexpr uint64_t join_wait_ms = 2500, join_resend_ms = 1000, verdict_wait_ms = 15000, choice_wait_ms = 120000;
constexpr uint64_t refuse_after_verdict_ms = 1500, game_join_ms = 60000, join_reply_ms = 250;
// password: the server's game wants a password; this PC's game was handed the server's own request for it and is
// showing its password screen (see "password" below).
enum class Choice : uint8_t { none, offered, connect, cancel, password };
enum class PasswordStep : uint8_t { none, asked, typed, hello, done };
constexpr int game_control = 15, game_data = 0;
constexpr uint32_t game_client_handshake = 1, game_fail_handshake = 6;
uint32_t read_u32(const uint8_t* p) { return uint32_t(p[0]) | uint32_t(p[1]) << 8 | uint32_t(p[2]) << 16 | uint32_t(p[3]) << 24; }
// The password of a client handshake: `data` an unfragmented game message stream whose first message is one.
// false: not a handshake (or not one this core can read).
bool handshake_password(const void* data, uint32_t size, std::string& password) {
    const auto* b = static_cast<const uint8_t*>(data);
    if (!b || size < 16 || read_u32(b) != 0 || read_u32(b + 4) != size - 8 || read_u32(b + 8) < 1 ||
        read_u32(b + 12) != game_client_handshake) return false;
    size_t at = 16;
    for (int field = 0; field < 3; ++field) {
        if (at + 2 > size) return false;
        const size_t length = size_t(b[at]) | size_t(b[at + 1]) << 8;
        at += 2;
        if (at + length > size) return false;
        if (field == 2) password.assign(reinterpret_cast<const char*>(b + at), length);
        at += length;
    }
    return true;
}
std::vector<uint8_t> fail_handshake_message(uint32_t status) {
    std::vector<uint8_t> out(8);
    auto u32 = [&](uint32_t v) { for (int i = 0; i < 4; ++i) out.push_back(uint8_t(v >> (8 * i))); };
    u32(1); u32(game_fail_handshake); u32(status);
    out.push_back(0); out.push_back(0); // the version string: empty (the game reads only the status here)
    const uint32_t total = uint32_t(out.size() - 8);
    for (int i = 0; i < 4; ++i) { out[i] = 0; out[4 + i] = uint8_t(total >> (8 * i)); }
    return out;
}
// Messages handed to this PC's game as if they came from a peer (receive_hook delivers them on their channel).
struct Injected { uint64_t peer; int channel; std::vector<uint8_t> data; };
std::deque<Injected> injected;
struct Join {
    bool have_remote = false;
    swml_join::Info remote;
    uint64_t allowed_at = 0, last_info = 0, offered_at = 0, connect_at = 0, refuse_at = 0;
    Choice choice = Choice::none;
    swml_join::Verdict verdict = swml_join::Verdict::none; // host: what it decided
    bool cleared = false; // gameplay passes
    bool vanilla = false; // the other side has no SWML (allowed by the rules, or offered to the joining player)
    bool reply = false;   // host: answer the joiner's latest details with the verdict
    bool reported = false; // host: its refusal is on the console / in the log already
    PasswordStep password = PasswordStep::none;
    // The game's handshake with the typed password, kept until the host lets us in; wiped when it goes.
    struct Secret {
        std::vector<uint8_t> bytes;
        Secret() = default;
        Secret(const Secret& o) : bytes(o.bytes) {}
        Secret& operator=(const Secret& o) { if (this != &o) { wipe(); bytes = o.bytes; } return *this; }
        ~Secret() { wipe(); }
        void wipe() { if (!bytes.empty()) SecureZeroMemory(bytes.data(), bytes.size()); bytes.clear(); }
    } handshake;
    bool password_proven = false; // host: the player's proof matched this server's password (it gets the motd)
    bool proof_sent = false;      // joiner: its details with the password proof went out
    int handshake_flags = 8;
    uint64_t asked_at = 0, hello_at = 0;
    // Which side this PC is, decided once at the join's first step: the side whose game contacted the peer first
    // joins. (A host's game sends to a player too, but only after the player was let in.)
    bool role_known = false, joining = false;
    std::string refusal;
    uint64_t serial = 0;  // changes when what the dialog shows changes
};
std::map<uint64_t, Join> joins;
uint64_t join_serial = 0;
bool passes(uint64_t id) {
    if (!gate.allowed(id)) return false;
    auto it = joins.find(id);
    return it != joins.end() && it->second.cleared;
}
// This side is the one joining (its game contacted the peer first); a dedicated server never is, nor a host that
// accepted the peer's session.
bool joining_side(uint64_t id, const swml_gate::Peer& p)
{
    return !core_dedicated_server() && p.game_contacted && !accepted_from.contains(id);
}
constexpr size_t vtable_slots = 16, max_tables = 4;
void* tables[max_tables][vtable_slots]{}; // never freed: a call may still be on its way through an old one
size_t tables_used = 0;
void** active_table = nullptr;
bool rewrap_reported = false;

uint64_t key(const Identity* identity) {
    // Stormworks Steam peers use SteamID identities. Never key uninitialized padding.
    if (!identity || identity->type != 16 || identity->size != 8) return 0;
    uint64_t id = 0; std::memcpy(&id, identity->data, 8); return id;
}
Identity identity_for(uint64_t id) {
    Identity out{}; out.type = 16; out.size = 8; std::memcpy(out.data, &id, 8); return out;
}
int session_check(uint64_t id) { const auto identity = identity_for(id); return session_info(messages, &identity, nullptr, nullptr); }
swml_gate::Nonce random_nonce() {
    swml_gate::Nonce nonce{};
    if (BCryptGenRandom(nullptr, nonce.data(), ULONG(nonce.size()), BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0)
        nonce.fill(0);
    return nonce;
}
void release_message(Message* m) { if (m && m->release) m->release(m); }
void discard(uint64_t id) {
    for (auto it = held.begin(); it != held.end();) {
        if (it->peer != id) { ++it; continue; }
        held_remove(id, size_t(it->message->size)); release_message(it->message); it = held.erase(it);
    }
}
void forget(uint64_t id) {
    discard(id); connections.erase(id); gate.peers.erase(id); joins.erase(id);
    std::erase_if(injected, [&](const Injected& i) { return i.peer == id; });
}
const char* reason_log(swml_gate::Reason reason) {
    using swml_gate::Reason;
    switch (reason) {
    case Reason::no_swml: return "connected for 10 s and the other side sent no SWML packet (no SWML 4.6+ there)";
    case Reason::protocol: return "the other side uses a different SWML join protocol";
    case Reason::incomplete: return "the other side speaks SWML but the check did not finish 30 s after connecting";
    case Reason::flood: return "pre-handshake message budget exceeded";
    case Reason::capacity: return "handshake capacity reached";
    case Reason::local: return "secure randomness unavailable";
    case Reason::unreachable: return "the Steam session never connected";
    case Reason::cancelled: return "the joining player cancelled in the join dialog";
    case Reason::rules: return "the server's join rules (swml.ini [server]) refuse this player";
    default: return "refused";
    }
}
void reject(uint64_t id, swml_gate::Reason reason, uint64_t now) {
    auto it = gate.peers.find(id);
    const bool tracked = it != gate.peers.end();
    const bool already = tracked && it->second.rejection_reported;
    bool joining = false;
    if (tracked) {
        auto& p = it->second;
        if (p.state != swml_gate::State::rejected || p.reason == swml_gate::Reason::none) swml_gate::Gate::refuse(p, reason);
        reason = p.reason;
        p.rejection_reported = true;
        joining = p.game_contacted;
        // The game is joining this peer: end its attempt instead of letting it keep opening sessions.
        if (!already && joining) p.stop_game = true;
        if (!already && !joining && reason != swml_gate::Reason::cancelled) note_refusal(id, now);
    }
    discard(id);
    if (swml_gate::denial_shown(reason)) {
        notice.store(2); notice_reason.store(reason); rejection_time = now;
        if (joining && !already) {
            denial = {reason, tracked ? it->second.remote_version : uint16_t(0), now, {}};
            if (auto j = joins.find(id); reason == swml_gate::Reason::rules && j != joins.end()) denial.text = j->second.refusal;
        }
    }
    // Log once for tracked peers; capacity floods are summarized at most once per second.
    static uint64_t last_overflow_log = 0;
    if (!already && (tracked || now - last_overflow_log >= 1000)) {
        const bool server = core_dedicated_server();
        const char* side = server ? "dedicated server" : joining ? "joining" : "hosting";
        if (tracked && reason == swml_gate::Reason::protocol)
            corelog("multiplayer blocked (%s): the other side uses SWML join protocol %u, this core %u",
                    side, it->second.remote_version, swml_gate::protocol);
        else if (reason == swml_gate::Reason::rules || reason == swml_gate::Reason::cancelled)
            corelog("multiplayer join ended (%s): %s", side, reason_log(reason));
        else
            corelog("multiplayer blocked (%s): %s; both sides need a compatible SWML core", side, reason_log(reason));
        // The server console is its admin's view: one line per refused player, without the player's Steam ID. A rules
        // refusal was already reported when the server decided it (judge); the player may close first.
        const auto j = joins.find(id);
        const bool reported = j != joins.end() && j->second.reported;
        if (reason == swml_gate::Reason::cancelled) {
            if (server && tracked) core_console_line("SWML: a player cancelled joining");
        } else if (server && tracked && !reported) {
            core_console_line((std::string("SWML: refused a player: ") + reason_log(reason)).c_str());
        }
        if (!tracked) last_overflow_log = now;
    }
    if (messages && original_close) { const auto identity = identity_for(id); original_close(messages, &identity); }
}
// from_game: the game itself is sending to this peer (we are the side joining it).
swml_gate::Peer* touch(uint64_t id, uint64_t now, bool from_game = false) {
    auto it = gate.peers.find(id);
    if (it != gate.peers.end()) {
        auto& p = it->second;
        if (p.state == swml_gate::State::allowed && session_info && now - p.last_session_check >= 100 &&
            session_check(id) != state_connected) {
            forget(id);
        } else {
            if (p.state == swml_gate::State::allowed && now - p.last_session_check >= 100) p.last_session_check = now;
            if (from_game) p.game_contacted = true;
            p.attempt = now;
            return &p;
        }
    }
    auto* p = gate.begin(id, now, random_nonce());
    if (!p) {
        if (id) reject(id, gate.peers.size() >= gate.limit ? swml_gate::Reason::capacity : swml_gate::Reason::local, now);
        return nullptr;
    }
    p->game_contacted = from_game;
    if (from_game) denial = {}; // the game started another join; the old refusal no longer applies
    notice.store(1);
    return p;
}
void observe_connection(uint64_t id, uint32_t connection) {
    if (!id || !connection) return;
    auto found = connections.find(id);
    if (found != connections.end() && found->second != connection) {
        found->second = connection;
        // A new native connection revokes an authorization. A handshake in progress keeps its challenge (the
        // other side adopts a changed one); only messages from the old connection go.
        discard(id);
        if (gate.allowed(id)) { gate.peers.erase(id); joins.erase(id); }
    } else if (found == connections.end() && gate.peers.contains(id) && connections.size() < gate.limit) {
        connections.emplace(id, connection);
    }
}
void send_control(uint64_t id, const swml_gate::Packet& packet) {
    const auto bytes = swml_gate::encode(packet);
    const auto identity = identity_for(id);
    original_send(messages, &identity, bytes.data(), uint32_t(bytes.size()), 8, swml_gate::channel);
}
// --- join details (multiplayer_join.h) ---------------------------------------------------------------------
// The password proof both sides compute: HMAC-SHA256(password, label + host nonce + joiner nonce), 64 hex digits; ""
// when it can't be computed. The password itself never goes into the join details.
std::string join_proof(const std::string& password, const swml_gate::Nonce& host, const swml_gate::Nonce& joiner) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) < 0) return {};
    std::string out;
    BCRYPT_HASH_HANDLE hash = nullptr;
    uint8_t mac[32]{};
    auto* key = reinterpret_cast<PUCHAR>(const_cast<char*>(password.data()));
    if (BCryptCreateHash(alg, &hash, nullptr, 0, key, ULONG(password.size()), 0) >= 0) {
        auto* label = reinterpret_cast<PUCHAR>(const_cast<char*>(swml_join::kProofLabel));
        if (BCryptHashData(hash, label, ULONG(strlen(swml_join::kProofLabel)), 0) >= 0 &&
            BCryptHashData(hash, const_cast<PUCHAR>(reinterpret_cast<const UCHAR*>(host.data())), ULONG(host.size()), 0) >= 0 &&
            BCryptHashData(hash, const_cast<PUCHAR>(reinterpret_cast<const UCHAR*>(joiner.data())), ULONG(joiner.size()), 0) >= 0 &&
            BCryptFinishHash(hash, mac, sizeof mac, 0) >= 0) {
            static const char digits[] = "0123456789abcdef";
            for (uint8_t b : mac) { out += digits[b >> 4]; out += digits[b & 15]; }
        }
        BCryptDestroyHash(hash);
    }
    BCryptCloseAlgorithmProvider(alg, 0);
    SecureZeroMemory(mac, sizeof mac);
    return out;
}
bool same_text(const std::string& a, const std::string& b) { // without an early exit
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    return diff == 0;
}
swml_join::Info own_info(uint64_t id, bool host, const Join& j) {
    swml_join::Info info;
    info.role = host ? swml_join::Role::host : swml_join::Role::joiner;
    info.swml = core_join_version();
    info.mods = core_join_mods();
    const auto peer = gate.peers.find(id);
    if (host) {
        auto settings = core_join_settings();
        // A server whose game wants a password shows its message of the day only to players who proved they know it.
        info.rules = settings.rules; info.password_required = settings.password_required;
        if (!settings.password_required || j.password_proven) info.motd = settings.motd;
        if (!settings.password.empty()) SecureZeroMemory(settings.password.data(), settings.password.size());
        info.verdict = j.verdict; info.refusal = j.refusal;
        // The player's mods this host doesn't run, classed by what the host knows (core_mod_scopes), not by the
        // player's claim: a mod it knows nothing about counts as everyone.
        if (j.have_remote && j.remote.role == swml_join::Role::joiner) {
            info.knows_joiner = true;
            const auto known = core_mod_scopes();
            for (const auto& m : j.remote.mods) {
                if (std::any_of(info.mods.begin(), info.mods.end(), [&](const swml_join::Mod& own) { return own.id == m.id; })) continue;
                const auto found = known.find(m.id);
                info.scopes.emplace_back(m.id, found != known.end() ? found->second : swml_join::Scope::everyone);
            }
        }
    } else {
        info.decision = j.choice == Choice::connect ? swml_join::Decision::connect
                      : j.choice == Choice::cancel ? swml_join::Decision::cancel : swml_join::Decision::none;
        std::string password;
        if (peer != gate.peers.end() && !j.handshake.bytes.empty() &&
            handshake_password(j.handshake.bytes.data(), uint32_t(j.handshake.bytes.size()), password) && !password.empty())
            info.proof = join_proof(password, peer->second.remote, peer->second.local);
        if (!password.empty()) SecureZeroMemory(password.data(), password.size());
    }
    return info;
}
void send_info(uint64_t id, Join& j, bool host, uint64_t now) {
    const auto bytes = swml_join::encode(own_info(id, host, j));
    const auto identity = identity_for(id);
    original_send(messages, &identity, bytes.data(), uint32_t(bytes.size()), 8, swml_gate::channel);
    j.last_info = now;
    if (!host && j.password == PasswordStep::typed) j.proof_sent = true;
}
void receive_info(uint64_t id, const swml_join::Info& info, uint64_t now) {
    auto it = gate.peers.find(id);
    if (it == gate.peers.end() || it->second.state == swml_gate::State::rejected) return;
    auto& j = joins[id];
    const bool changed = !j.have_remote || j.remote.motd != info.motd || j.remote.swml != info.swml ||
                         j.remote.mods != info.mods || j.remote.rules.allow_mismatching_mods != info.rules.allow_mismatching_mods ||
                         j.remote.rules.allow_mismatching_swml != info.rules.allow_mismatching_swml ||
                         j.remote.rules.allow_vanilla_clients != info.rules.allow_vanilla_clients;
    if (!j.have_remote)
        corelog("multiplayer join: the other side runs SWML %s with %zu mods (join details)", info.swml.c_str(), info.mods.size());
    j.have_remote = true; j.remote = info;
    if (changed) j.serial = ++join_serial;
    if (info.role == swml_join::Role::joiner) {
        // Answer at once when the player's mod list is new (it gets the host's classes of its own mods) or it chose
        // Connect (it gets the verdict).
        j.reply = info.decision == swml_join::Decision::connect || changed;
        // A password proof: the message of the day goes to the player once it matches this server's password.
        if (!j.password_proven && !info.proof.empty() && it->second.state == swml_gate::State::allowed) {
            auto settings = core_join_settings();
            if (settings.password_required && !settings.password.empty() &&
                same_text(info.proof, join_proof(settings.password, it->second.local, it->second.remote))) {
                j.password_proven = true;
                j.reply = true;
            }
            if (!settings.password.empty()) SecureZeroMemory(settings.password.data(), settings.password.size());
        }
        if (info.decision == swml_join::Decision::cancel) reject(id, swml_gate::Reason::cancelled, now);
    } else if (info.role == swml_join::Role::host && j.choice == Choice::connect && !j.cleared) {
        if (info.verdict == swml_join::Verdict::accepted && j.password == PasswordStep::typed) {
            // The host's game never got this PC's {0}: send it, and the kept handshake once its {1} is back.
            j.password = PasswordStep::hello; j.hello_at = now;
            const uint8_t hello = 0;
            const auto identity = identity_for(id);
            original_send(messages, &identity, &hello, 1, 9, game_control);
            corelog("multiplayer join: the server accepted the join; connecting its game with the entered password");
        } else if (info.verdict == swml_join::Verdict::accepted) {
            j.cleared = true;
            corelog("multiplayer join: the server accepted the join (%llu ms after Connect)",
                    static_cast<unsigned long long>(now - j.connect_at));
        } else if (info.verdict == swml_join::Verdict::refused) {
            // The server's own words go under this PC's heading, so a server can't write text in SWML's voice.
            static const std::string legacy_heading = "SWML: THIS SERVER'S RULES REFUSED THE JOIN\n\n";
            std::string text = info.refusal;
            if (text.starts_with(legacy_heading)) text.erase(0, legacy_heading.size());
            j.refusal = text.empty() ? swml_gate::denial_text(swml_gate::Reason::rules, 0, SWML_LOADER_VERSION)
                                     : "SWML: THE SERVER REFUSED THE JOIN\nThe server says:\n\n" + text;
            reject(id, swml_gate::Reason::rules, now);
        }
    }
}
// The host's verdict on a joining player: `joiner` null for a core that sends no join details.
void judge(uint64_t id, Join& j, const swml_join::Info* joiner, uint64_t now) {
    const auto host = own_info(id, true, j);
    const auto problems = swml_join::problems(host, swml_join::compare(host, joiner));
    if (problems.empty()) {
        j.verdict = swml_join::Verdict::accepted; j.cleared = true;
        corelog("multiplayer join: player accepted (SWML %s, %zu mods)%s", joiner ? joiner->swml.c_str() : "older than 4.7.15",
                joiner ? joiner->mods.size() : size_t(0), joiner ? "" : " without join details");
    } else {
        j.verdict = swml_join::Verdict::refused; j.refusal = swml_join::refusal_text(problems);
        j.refuse_at = now + (joiner ? refuse_after_verdict_ms : 0); // time for the verdict to reach the player
        j.reported = true;
        std::string rules;
        for (const auto& problem : problems) rules += (rules.empty() ? "" : " ") + problem;
        if (!joiner) rules = "SWML older than 4.7.15 (sends no join details). " + rules;
        corelog("multiplayer join: player refused by the join rules: %s", rules.c_str());
        if (core_dedicated_server()) core_console_line(("SWML: refused a player: " + rules).c_str());
    }
    if (joiner) send_info(id, j, true, now);
}
// One step of a peer's join, after the protocol-1 exchange (pump).
void join_step(uint64_t id, swml_gate::Peer& p, uint64_t now) {
    if (p.state == swml_gate::State::rejected) return;
    auto& j = joins[id];
    if (!j.role_known) { j.role_known = true; j.joining = joining_side(id, p); }
    const bool joining = j.joining;
    if (p.state == swml_gate::State::allowed && !j.allowed_at) j.allowed_at = now ? now : 1;
    // Our details: until the other side's arrived, then as answers (host: the verdict; joiner: Connect).
    if (p.heard && !j.vanilla) {
        const bool due = now - j.last_info >= join_resend_ms;
        // The joining side repeats its details until the host confirms it has them (knows_joiner), and its Connect
        // until the verdict; the host repeats its own until it hears the player, then answers what changes.
        const bool repeat = joining ? !(j.have_remote && j.remote.knows_joiner) || (j.choice == Choice::connect && !j.cleared) ||
                                          (j.password == PasswordStep::typed && !j.proof_sent)
                                    : !j.have_remote;
        // A host answers a player's changes at most every join_reply_ms: each answer reads the join settings.
        if (!joining && j.reply) {
            if (now - j.last_info >= join_reply_ms) { send_info(id, j, true, now); j.reply = false; }
        }
        else if (repeat && due) send_info(id, j, !joining, now);
    }
    if (joining) {
        // The dialog waits for the host's details that class this player's own mods (knows_joiner); an older host
        // sends none (join_wait_ms), and a host that never completes them still gets a dialog (2 * join_wait_ms).
        const bool complete = j.have_remote && j.remote.knows_joiner;
        if (j.choice == Choice::none && p.state == swml_gate::State::allowed && complete && j.remote.password_required &&
            j.password == PasswordStep::none) {
            j.choice = Choice::password; j.password = PasswordStep::asked; j.asked_at = now;
            injected.push_back({id, game_control, {1}});
            injected.push_back({id, game_data, fail_handshake_message(0)});
            corelog("multiplayer join: the server wants a password; the game asks for it before the join dialog");
            return;
        }
        if (j.choice == Choice::password && now - j.asked_at >= choice_wait_ms) { reject(id, swml_gate::Reason::incomplete, now); return; }
        if (j.password == PasswordStep::hello && now - j.hello_at >= verdict_wait_ms) { reject(id, swml_gate::Reason::incomplete, now); return; }
        if (j.choice == Choice::none && p.state == swml_gate::State::allowed &&
            (complete || now - j.allowed_at >= (j.have_remote ? 2 * join_wait_ms : join_wait_ms))) {
            j.choice = Choice::offered; j.offered_at = now; j.serial = ++join_serial;
            corelog("multiplayer join: showing the join dialog (%s)", j.have_remote ? "server details received" : "the server sent no join details");
        }
        if (j.choice == Choice::cancel) { reject(id, swml_gate::Reason::cancelled, now); return; }
        if (j.choice == Choice::offered && now - j.offered_at >= choice_wait_ms) { reject(id, swml_gate::Reason::incomplete, now); return; }
        if (j.choice == Choice::connect && !j.cleared) {
            if (j.vanilla || !j.have_remote) {
                j.cleared = true; p.state = swml_gate::State::allowed;
                corelog("multiplayer join: connecting to a server %s", j.vanilla ? "without SWML" : "whose SWML sends no join details");
            } else if (j.password != PasswordStep::hello && now - j.connect_at >= verdict_wait_ms) {
                reject(id, swml_gate::Reason::incomplete, now);
            }
        }
        return;
    }
    if (j.refuse_at && now >= j.refuse_at) { reject(id, swml_gate::Reason::rules, now); return; }
    if (p.state != swml_gate::State::allowed || j.cleared || j.verdict != swml_join::Verdict::none) return;
    if (j.have_remote && j.remote.role == swml_join::Role::joiner) {
        if (j.remote.decision == swml_join::Decision::connect) judge(id, j, &j.remote, now);
        else if (now - j.allowed_at >= choice_wait_ms) reject(id, swml_gate::Reason::incomplete, now);
    } else if (now - j.allowed_at >= join_wait_ms) {
        judge(id, j, nullptr, now); // a core from before join details
        if (j.refuse_at) reject(id, swml_gate::Reason::rules, now);
    }
}
// A pending peer that sent no SWML packet within the answer window: the other side has no SWML. A host lets it in
// when its rules allow players without SWML; a joining player is asked (the vanilla-server dialog). true: handled.
bool vanilla_peer(uint64_t id, swml_gate::Peer& p, uint64_t now) {
    auto& j = joins[id];
    if (j.vanilla) return true;
    if (!j.role_known) { j.role_known = true; j.joining = joining_side(id, p); }
    if (j.joining) {
        j.vanilla = true; j.choice = Choice::offered; j.offered_at = now; j.serial = ++join_serial;
        corelog("multiplayer join: the server answered no SWML check; asking the player (vanilla server dialog)");
        return true;
    }
    if (!core_join_settings().rules.allow_vanilla_clients) return false;
    j.vanilla = true; j.cleared = true; j.allowed_at = now; p.state = swml_gate::State::allowed;
    corelog("multiplayer join: a player without SWML let in (allow_vanilla_clients=1)");
    if (core_dedicated_server()) core_console_line("SWML: a player without SWML joined (allow_vanilla_clients=1)");
    return true;
}

void pump(uint64_t now, bool force = true) {
    if (stopped || !bound || !messages) return;
    if (!force && have_pumped && now - last_pump < 10) return;
    last_pump = now; have_pumped = true;
    // Bounded draining: a noisy peer cannot monopolize a frame/network call.
    for (int batch = 0; batch < 4; ++batch) {
        Message* incoming[16]{};
        const int count = original_receive(messages, swml_gate::channel, incoming, 16);
        if (count <= 0) break;
        for (int i = 0; i < std::min(count, 16); ++i) {
            auto* m = incoming[i];
            if (!m) continue;
            const auto id = key(&m->identity);
            swml_gate::Packet packet;
            swml_join::Info info;
            if (id && m->size >= 0 && swml_join::is_info(m->data, size_t(m->size))) {
                if (swml_join::decode(m->data, size_t(m->size), info)) { observe_connection(id, m->connection); receive_info(id, info, now); }
            } else if (auto vanilla = joins.find(id); vanilla != joins.end() && vanilla->second.vanilla) {
                // A peer already treated as having no SWML: a late SWML packet changes nothing.
            } else if (id && m->size >= 0 && swml_gate::decode(m->data, size_t(m->size), packet)) {
                observe_connection(id, m->connection);
                auto* peer = touch(id, now);
                if (peer && peer->state != swml_gate::State::rejected) {
                    observe_connection(id, m->connection);
                    const auto before = peer->state;
                    const bool was_connected = peer->connected != 0;
                    // Fresh randomness is needed when a peer advertises a new session challenge.
                    const auto fresh = swml_gate::nonzero(peer->remote) && peer->remote != packet.nonce
                        ? random_nonce() : peer->local;
                    if (!swml_gate::nonzero(fresh)) reject(id, swml_gate::Reason::local, now);
                    else gate.receive(id, packet, now, fresh);
                    if (!was_connected && peer->connected)
                        corelog("multiplayer: Steam session up after %llu ms; SWML check running",
                                static_cast<unsigned long long>(now - peer->started));
                    if (peer->state == swml_gate::State::rejected) reject(id, peer->reason, now);
                    else if (before != swml_gate::State::allowed && peer->state == swml_gate::State::allowed)
                        corelog("multiplayer: peer completed SWML protocol %u handshake (%llu ms after first contact)",
                                swml_gate::protocol, static_cast<unsigned long long>(now - peer->started));
                    else if (before == swml_gate::State::allowed && peer->state != swml_gate::State::allowed)
                        joins.erase(id); // a restarted peer: its join starts over
                }
            }
            release_message(m);
        }
        if (count < 16) break;
    }
    for (auto it = gate.peers.begin(); it != gate.peers.end();) {
        const auto id = it->first;
        auto& p = it->second;
        // The clock starts when the transport is up: ask Steam until it says so.
        if (p.state == swml_gate::State::pending && !p.connected && session_info && now - p.last_session_check >= 100) {
            p.last_session_check = now;
            if (session_check(id) == state_connected) {
                swml_gate::Gate::connect(p, now);
                corelog("multiplayer: Steam session up after %llu ms; SWML check running",
                        static_cast<unsigned long long>(now - p.started));
            }
        }
        if (const auto overdue = swml_gate::Gate::overdue(p, now);
            overdue != swml_gate::Reason::none && !(overdue == swml_gate::Reason::no_swml && vanilla_peer(id, p, now))) {
            // A session request this side only accepted, whose transport never came up and that never sent a SWML
            // packet, has nobody behind it (a game that quit right after asking). Refusing it would close the
            // player's Steam session and send the game "disconnected": a new join from the same player, already on
            // its way, would be ended by it. Dropped without a refusal; the game's own join gives up by itself.
            if (overdue == swml_gate::Reason::unreachable && !p.game_contacted && !p.heard) {
                corelog("multiplayer: dropped a session request that never connected (%llu s, nothing refused)",
                        static_cast<unsigned long long>((now - p.started) / 1000));
                discard(id); connections.erase(id); it = gate.peers.erase(it); continue;
            }
            reject(id, overdue, now);
        }
        // A refused peer stays refused while the game keeps trying, so it cannot open session after session; it is
        // forgotten once the game has been quiet for quiet_ms (or closes the session, see close_hook).
        // A join still waiting for the player's choice or the host's verdict has its own deadlines (join_step).
        const bool deciding = p.state == swml_gate::State::allowed && !passes(id);
        if ((p.state == swml_gate::State::rejected && !p.stop_game && now - p.attempt >= swml_gate::quiet_ms) ||
            (p.state == swml_gate::State::allowed && !deciding && now - p.activity >= swml_gate::idle_ms)) {
            discard(id); connections.erase(id); joins.erase(id); it = gate.peers.erase(it); continue;
        }
        if (p.state == swml_gate::State::allowed && session_info && now - p.last_session_check >= 100 &&
            session_check(id) != state_connected) {
            discard(id); connections.erase(id); joins.erase(id); it = gate.peers.erase(it); continue;
        }
        if (p.state == swml_gate::State::allowed && now - p.last_session_check >= 100) p.last_session_check = now;
        if (p.state != swml_gate::State::rejected) {
            if (p.state == swml_gate::State::pending && (!p.sent_hello || now - p.last_hello >= swml_gate::retry_ms)) {
                send_control(id, {swml_gate::protocol, swml_gate::Kind::hello, p.local, {}});
                p.sent_hello = true; p.last_hello = now;
            }
            if (p.answer_needed && (!p.sent_answer || now - p.last_answer >= 100)) {
                send_control(id, {swml_gate::protocol, swml_gate::Kind::answer, p.local, p.remote});
                p.sent_answer = true; p.last_answer = now; p.answer_needed = false;
            }
            join_step(id, p, now);
        }
        ++it;
    }
    for (auto it = joins.begin(); it != joins.end();) it = gate.peers.contains(it->first) ? std::next(it) : joins.erase(it);
    bool pending = false;
    for (const auto& [id, p] : gate.peers) pending |= p.state == swml_gate::State::pending || (p.state == swml_gate::State::allowed && !passes(id));
    if (pending) notice.store(1);
    else if (!rejection_time || now - rejection_time >= swml_gate::quiet_ms) notice.store(0);
}
void free_injected(Message* m) { delete[] static_cast<uint8_t*>(m->data); delete m; }
// The host's "disconnected" byte, as the game's receive loop reads it (data, size, SteamID identity, release).
Message* game_stop_message(uint64_t id) {
    auto* m = new Message{};
    m->data = new uint8_t[1]{game_disconnect}; m->size = 1;
    m->identity = identity_for(id); m->channel = game_control_channel; m->release = free_injected;
    return m;
}
// The hooks are only reachable through the Messages object's own vptr, so self is that object; the checks
// below stay as a guard against a stale table after shutdown.
int __fastcall send_hook(void* self, const Identity* identity, const void* data, uint32_t size, int flags, int channel) {
    std::lock_guard lock(mutex);
    if (stopped || !bound || self != messages) return result_no_connection;
    // The reserved channel is never available to the game or external mods via this interface.
    if (channel == swml_gate::channel) return result_no_connection;
    const auto now = GetTickCount64(); pump(now, false);
    const auto id = key(identity);
    if (!id) return result_no_connection;
    auto* p = touch(id, now, true);
    if (!p || p->state == swml_gate::State::rejected) return result_no_connection;
    if (auto j = joins.find(id); j != joins.end() && j->second.choice == Choice::password) {
        // The game believes it is connected (it was handed the host's {1}); nothing it sends reaches the host yet.
        // Its handshake with the typed password is kept; the dialog comes next.
        std::string password;
        if (channel != game_control && handshake_password(data, size, password) && !password.empty()) {
            auto& join = j->second;
            const auto* bytes = static_cast<const uint8_t*>(data);
            join.handshake.wipe(); join.handshake.bytes.assign(bytes, bytes + size); join.handshake_flags = flags;
            join.password = PasswordStep::typed;
            join.choice = Choice::offered; join.offered_at = now; join.serial = ++join_serial;
            corelog("multiplayer join: password entered; showing the join dialog");
        }
        if (!password.empty()) SecureZeroMemory(password.data(), password.size());
        return result_ok;
    }
    if (!passes(id)) { pump(now, !p->sent_hello); return result_limit; } // Game retains/retries its own packet.
    p->activity = now;
    return original_send(self, identity, data, size, flags, channel);
}
int __fastcall receive_hook(void* self, int channel, Message** out, int capacity) {
    std::lock_guard lock(mutex);
    if (stopped || !bound || self != messages || !out || capacity <= 0 || channel == swml_gate::channel) return 0;
    const auto now = GetTickCount64(); pump(now, false);
    int delivered = 0;
    for (auto it = injected.begin(); it != injected.end() && delivered < capacity;) {
        if (it->channel != channel) { ++it; continue; }
        auto* m = new Message{};
        m->data = new uint8_t[it->data.size()]; std::memcpy(m->data, it->data.data(), it->data.size());
        m->size = int32_t(it->data.size()); m->identity = identity_for(it->peer); m->channel = channel; m->release = free_injected;
        out[delivered++] = m;
        it = injected.erase(it);
    }
    if (delivered == capacity) return delivered;
    if (channel == game_control_channel) {
        for (auto& [id, p] : gate.peers) {
            if (!p.stop_game || delivered == capacity) continue;
            out[delivered++] = game_stop_message(id);
            p.stop_game = false;
        }
        if (delivered == capacity) return delivered;
    }
    for (auto it = held.begin(); it != held.end() && delivered < capacity;) {
        if (it->message->channel != channel || !passes(it->peer)) { ++it; continue; }
        out[delivered++] = it->message;
        gate.peers[it->peer].activity = now;
        held_remove(it->peer, size_t(it->message->size)); it = held.erase(it);
    }
    if (delivered == capacity) return delivered;
    // Bound native work independently of the caller's capacity.
    Message* incoming[32]{};
    const int requested = std::min(capacity - delivered, 32);
    const int count = original_receive(self, channel, incoming, requested);
    for (int i = 0; i < std::clamp(count, 0, requested); ++i) {
        auto* m = incoming[i];
        if (!m) continue;
        const auto id = key(&m->identity);
        if (!id || m->size < 0 || !m->release) { release_message(m); continue; }
        observe_connection(id, m->connection);
        auto* p = touch(id, now);
        if (!p || p->state == swml_gate::State::rejected) { release_message(m); continue; }
        observe_connection(id, m->connection);
        swml_gate::Gate::connect(*p, now); // a message arrived: the transport is up
        if (auto j = joins.find(id); j != joins.end() && j->second.password == PasswordStep::hello && channel == game_control &&
            m->size == 1 && static_cast<const uint8_t*>(m->data)[0] == 1) {
            // The host's game answered our {0}: its connection to this PC exists. This PC's game is connected
            // already, so the {1} stays here; the kept handshake goes out and the join is through.
            auto& join = j->second;
            const auto identity = identity_for(id);
            original_send(self, &identity, join.handshake.bytes.data(), uint32_t(join.handshake.bytes.size()), join.handshake_flags, game_data);
            join.handshake.wipe(); join.password = PasswordStep::done; join.cleared = true; p->activity = now;
            corelog("multiplayer join: the server's game is connected; the entered password went to it");
            release_message(m);
            continue;
        }
        if (passes(id)) { p->activity = now; out[delivered++] = m; }
        else if (const auto share = held_share.find(id);
                 held.size() < max_held_messages && size_t(m->size) <= max_held_bytes - held_bytes &&
                 (share == held_share.end() || (share->second.messages < max_held_messages_per_peer &&
                                                size_t(m->size) <= max_held_bytes_per_peer - share->second.bytes))) {
            // Hold, never acknowledge to the game and discard: channels can race the final answer.
            held.push_back({m, id}); held_add(id, size_t(m->size));
        } else { release_message(m); reject(id, swml_gate::Reason::flood, now); }
    }
    pump(now, false);
    return delivered;
}
bool __fastcall accept_hook(void* self, const Identity* identity) {
    std::lock_guard lock(mutex);
    if (stopped || !bound || self != messages) return false;
    const auto id = key(identity);
    if (!id) return false;
    const auto now = GetTickCount64();
    if (auto r = refusals.find(id); r != refusals.end() && now - r->second.last < refusal_wait(r->second)) return false;
    if (accepted_from.size() < max_accepted || accepted_from.contains(id)) accepted_from[id] = now;
    if (auto it = gate.peers.find(id); it != gate.peers.end() && it->second.state == swml_gate::State::pending &&
                                       (it->second.connected || it->second.heard)) {
        discard(id); connections.erase(id);
    } else {
        forget(id);
    }
    auto* p = touch(id, now);
    if (!p || p->state == swml_gate::State::rejected) return false;
    // Steam must accept the transport to receive our control channel. Gameplay remains gated.
    const bool accepted = original_accept(self, identity);
    pump(now, true); return accepted;
}
bool __fastcall close_hook(void* self, const Identity* identity) {
    std::lock_guard lock(mutex);
    if (stopped || !original_close) return false;
    if (self == messages) { const auto id = key(identity); if (id) { forget(id); accepted_from.erase(id); } }
    return original_close(self, identity);
}
bool readable(const void* p, size_t bytes) {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!p || !VirtualQuery(p, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)))
        return false;
    return static_cast<const uint8_t*>(p) + bytes <= static_cast<const uint8_t*>(mbi.BaseAddress) + mbi.RegionSize;
}
bool wrap(void* object) {
    auto** current = *static_cast<void***>(object);
    if (tables_used == max_tables || !readable(current, sizeof(void*) * vtable_slots)) return false;
    auto* table = tables[tables_used++];
    std::memcpy(table, current, sizeof(void*) * vtable_slots);
    original_send = reinterpret_cast<Send>(current[0]);
    original_receive = reinterpret_cast<Receive>(current[1]);
    original_accept = reinterpret_cast<Accept>(current[2]);
    original_close = reinterpret_cast<Close>(current[3]);
    session_info = reinterpret_cast<Info>(current[5]);
    table[0] = reinterpret_cast<void*>(&send_hook);
    table[1] = reinterpret_cast<void*>(&receive_hook);
    table[2] = reinterpret_cast<void*>(&accept_hook);
    table[3] = reinterpret_cast<void*>(&close_hook);
    active_table = table;
    InterlockedExchangePointer(static_cast<void**>(object), table);
    return true;
}
void keep_wrapped() {
    auto** current = *static_cast<void***>(messages);
    if (current == active_table || (readable(current, sizeof(void*) * 4) && current[3] == reinterpret_cast<void*>(&close_hook)))
        return;
    if (wrap(messages)) {
        if (!rewrap_reported) corelog("multiplayer: another vtable replacement dropped the gate; wrapped it again");
        rewrap_reported = true;
    } else {
        corelog("multiplayer: the gate was replaced and cannot be restored; multiplayer protection unavailable");
        bind_failed = true; bound = false; notice.store(3); swml_health::note_fault();
    }
}
bool bind(void* object) {
    if (!object || stopped || bind_failed) return false;
    if (bound) return object == messages;
    messages = object;
    bound = wrap(object);
    if (!bound) {
        messages = nullptr;
        corelog("multiplayer: Steam Messages vtable unreadable; multiplayer protection unavailable");
        bind_failed = true; notice.store(3); swml_health::note_fault();
    }
    return bound;
}
void* __cdecl get_hook() {
    std::lock_guard lock(mutex);
    if (stopped) return nullptr;
    auto* object = original_get();
    last_bind_attempt = GetTickCount64();
    return bind(object) ? object : nullptr;
}
void __cdecl shutdown_hook() {
    {
        std::lock_guard lock(mutex);
        stopped = true;
        for (auto& entry : held) release_message(entry.message);
        held.clear(); held_bytes = 0; gate.peers.clear(); connections.clear(); messages = nullptr;
    }
    original_shutdown();
}
}

namespace {
// Dedicated server: the gate wraps the game-server Messages object that Steam's interface lookup hands the game; the
// tick also asks the game-server accessor for the same object (fallback). No shutdown hook: the process exit ends it.
using FindOrCreate = void*(__cdecl*)(int32_t, const char*);
FindOrCreate original_find_or_create = nullptr;
constexpr const char* messages_version = "SteamNetworkingMessages002";
void* __cdecl find_or_create_hook(int32_t user, const char* version) {
    void* object = original_find_or_create(user, version);
    if (object && version && std::strcmp(version, messages_version) == 0) {
        std::lock_guard lock(mutex);
        last_bind_attempt = GetTickCount64();
        bind(object);
    }
    return object; // never withheld on a server: the game expects its interface
}
// How many players the gate tracks follows the server's max_players (server_config.xml), which can be above a
// client host's max_peers.
void apply_server_limit() {
    const int max_players = core_server_max_players();
    gate.limit = swml_gate::server_peer_limit(max_players);
    if (max_players > 0) corelog("multiplayer: server max_players %d: up to %zu players tracked", max_players, gate.limit);
    else corelog("multiplayer: server max_players not readable from server_config.xml: up to %zu players tracked", gate.limit);
}
bool install_server(HMODULE api) {
    apply_server_limit();
    const auto get = api ? GetProcAddress(api, "SteamAPI_SteamGameServerNetworkingMessages_SteamAPI_v002") : nullptr;
    const auto find = api ? GetProcAddress(api, "SteamInternal_FindOrCreateGameServerInterface") : nullptr;
    installed = get && find &&
        core_internal_hook(reinterpret_cast<void*>(find), reinterpret_cast<void*>(&find_or_create_hook),
                           reinterpret_cast<void**>(&original_find_or_create), "SWML Steam game-server interfaces");
    if (!installed) { corelog("multiplayer: dedicated server Steam exports not found"); return false; }
    original_get = reinterpret_cast<Get>(get); // tick fallback, called directly (the game doesn't call it)
    corelog("multiplayer: dedicated server; SWML protocol %u required of every player; gameplay held until their check succeeds",
            swml_gate::protocol);
    return true;
}
}

bool core_multiplayer_install() {
    std::lock_guard lock(mutex);
    if (installed) return !bind_failed;
    const auto api = GetModuleHandleW(L"steam_api64.dll");
    if (core_dedicated_server()) return install_server(api);
    const auto get = api ? GetProcAddress(api, "SteamAPI_SteamNetworkingMessages_SteamAPI_v002") : nullptr;
    const auto shutdown = api ? GetProcAddress(api, "SteamAPI_Shutdown") : nullptr;
    installed = get && shutdown &&
        core_internal_hook(reinterpret_cast<void*>(get), reinterpret_cast<void*>(&get_hook), reinterpret_cast<void**>(&original_get), "SWML Steam Messages accessor") &&
        core_internal_hook(reinterpret_cast<void*>(shutdown), reinterpret_cast<void*>(&shutdown_hook), reinterpret_cast<void**>(&original_shutdown), "SWML multiplayer shutdown");
    if (!installed) { notice.store(3); return false; }
    auto* object = original_get();
    if (object && !bind(object)) return false;
    corelog("multiplayer: SWML protocol %u required; gameplay held until fresh challenge succeeds", swml_gate::protocol);
    return true;
}
void core_multiplayer_tick() {
    std::lock_guard lock(mutex);
    if (!installed || stopped || bind_failed) return;
    const auto now = GetTickCount64();
    if (!bound && now - last_bind_attempt >= 500) {
        last_bind_attempt = now;
        auto* object = original_get(); if (object) bind(object);
    }
    if (bound) keep_wrapped();
    pump(now, false);
}
const char* core_multiplayer_notice() {
    switch (notice.load()) {
    case 1: return "multiplayer: waiting for SWML handshake";
    case 2:
        switch (notice_reason.load()) {
        case swml_gate::Reason::no_swml: return "multiplayer blocked: other side has no SWML 4.6+";
        case swml_gate::Reason::protocol: return "multiplayer blocked: different SWML versions";
        case swml_gate::Reason::incomplete: return "multiplayer blocked: SWML check did not finish";
        default: return "multiplayer blocked: compatible SWML required";
        }
    case 3: return "multiplayer protection unavailable";
    default: return "";
    }
}
std::string core_multiplayer_denial() {
    std::lock_guard lock(mutex);
    if (!denial.text.empty()) return denial.text; // the server's own words (its join rules)
    return swml_gate::denial_text(denial.reason, denial.version, SWML_LOADER_VERSION);
}
void core_multiplayer_denial_clear() {
    std::lock_guard lock(mutex);
    denial = {};
}
namespace {
// The peer this PC is joining whose join waits on the player, if any.
std::pair<const uint64_t, Join>* offered_join() {
    std::pair<const uint64_t, Join>* best = nullptr;
    for (auto& entry : joins) {
        auto p = gate.peers.find(entry.first);
        if (p == gate.peers.end() || p->second.state == swml_gate::State::rejected || entry.second.cleared) continue;
        if (entry.second.choice != Choice::offered && entry.second.choice != Choice::connect) continue;
        if (!best || entry.second.offered_at > best->second.offered_at) best = &entry;
    }
    return best;
}
}
JoinOffer core_multiplayer_offer() {
    std::lock_guard lock(mutex);
    JoinOffer out;
    auto* entry = offered_join();
    if (!entry) return out;
    const auto& j = entry->second;
    const auto& p = gate.peers.at(entry->first);
    out.active = true; out.serial = j.serial; out.vanilla = j.vanilla;
    out.server_known = j.have_remote && j.remote.role == swml_join::Role::host;
    out.waiting = j.choice == Choice::connect;
    out.own = own_info(entry->first, false, j);
    if (out.server_known) out.server = j.remote;
    // A server without join details (older SWML) or without SWML: compared against an empty server, so every mod of
    // this PC shows as its own; its rules are unknown, so nothing is a problem.
    out.comparison = swml_join::compare(out.server, &out.own);
    if (out.server_known) out.problems = swml_join::problems(out.server, out.comparison);
    const auto now = GetTickCount64();
    // The game gives up after game_join_ms without a message from the host: counted from the join's start, or from
    // the password request SWML handed it (that was its last message).
    const uint64_t deadline = (j.asked_at ? j.asked_at : p.started) + game_join_ms;
    out.seconds_left = now < deadline ? (deadline - now + 999) / 1000 : 0;
    return out;
}
bool core_multiplayer_choose(bool connect) {
    std::lock_guard lock(mutex);
    auto* entry = offered_join();
    if (!entry || entry->second.choice != Choice::offered) return false;
    auto& j = entry->second;
    if (!connect) {
        j.choice = Choice::cancel;
        corelog("multiplayer join: the player chose Cancel");
    } else {
        if (j.have_remote && j.remote.role == swml_join::Role::host) {
            const auto own = own_info(entry->first, false, j);
            if (!swml_join::problems(j.remote, swml_join::compare(j.remote, &own)).empty()) return false;
        }
        j.choice = Choice::connect; j.connect_at = GetTickCount64(); j.serial = ++join_serial; j.last_info = 0;
        corelog("multiplayer join: the player chose Connect");
    }
    pump(GetTickCount64(), true);
    return true;
}
uint32_t core_session_rules() {
    // Joined to another game: that host's rules as it sent them. A host without SWML lets players without SWML in by
    // definition; a host whose details haven't arrived (or an older SWML that sends none) is treated the same way.
    {
        std::lock_guard lock(mutex);
        for (const auto& [id, j] : joins) {
            if (!j.role_known || !j.joining || !j.cleared) continue;
            if (j.vanilla) return SWML_SESSION_JOINED | SWML_SESSION_VANILLA_PLAYERS | SWML_SESSION_MISMATCHING_MODS;
            if (!j.have_remote || j.remote.role != swml_join::Role::host) return SWML_SESSION_JOINED | SWML_SESSION_VANILLA_PLAYERS;
            return SWML_SESSION_JOINED | (j.remote.rules.allow_vanilla_clients ? SWML_SESSION_VANILLA_PLAYERS : 0u) |
                   (j.remote.rules.allow_mismatching_mods ? SWML_SESSION_MISMATCHING_MODS : 0u);
        }
    }
    // Single player or hosting: this PC's own swml.ini [server] rules (read at most once a second).
    static std::atomic<uint64_t> read_at{0};
    static std::atomic<uint32_t> own{0};
    const uint64_t now = GetTickCount64();
    if (!read_at.load(std::memory_order_relaxed) || now - read_at.load(std::memory_order_relaxed) >= 1000) {
        auto settings = core_join_settings();
        if (!settings.password.empty()) SecureZeroMemory(settings.password.data(), settings.password.size());
        own.store((settings.rules.allow_vanilla_clients ? SWML_SESSION_VANILLA_PLAYERS : 0u) |
                      (settings.rules.allow_mismatching_mods ? SWML_SESSION_MISMATCHING_MODS : 0u),
                  std::memory_order_relaxed);
        read_at.store(now ? now : 1, std::memory_order_relaxed);
    }
    return own.load(std::memory_order_relaxed);
}
