#pragma once
#include "MapItemSync.h"
#include "PlayerMovement.h"
#include "BombSync.h"
#include <climits>

namespace network {
// One authoritative point in the server loop. The TCP stream orders this
// replacement with the incremental events before and after it.
struct FullState {
    std::uint32_t sequence = 0;
    bool finished = false;
    int pickupCounts[2][3]{};
    MapItemState map;
    PlayerFrame players;
    BombFrame bombs;
};

inline bool IsNewFullState(const FullState& state, std::uint32_t lastSequence,
                           std::uint32_t playerTick, std::uint32_t bombSequence) {
    return state.sequence > lastSequence && state.players.tick >= playerTick &&
        state.bombs.sequence >= bombSequence;
}

inline std::vector<std::uint8_t> EncodeFullState(const FullState& state) {
    auto map = EncodeMapItemSnapshot(state.map);
    auto players = EncodePlayerState(state.players);
    auto bombs = EncodeBombState(state.bombs);
    if (!state.sequence || map.empty() || map.size() > 65535 || bombs.empty() ||
        state.players.tick != state.bombs.tick) return {};
    std::vector<std::uint8_t> out;
    BombWrite32(out, state.sequence);
    out.push_back(state.finished ? 1 : 0);
    for (const auto& counts : state.pickupCounts)
        for (int count : counts) {
            if (count < 0) return {};
            BombWrite32(out, static_cast<std::uint32_t>(count));
        }
    out.push_back(static_cast<std::uint8_t>(map.size() >> 8));
    out.push_back(static_cast<std::uint8_t>(map.size()));
    out.insert(out.end(), map.begin(), map.end());
    out.insert(out.end(), players.begin(), players.end());
    out.insert(out.end(), bombs.begin(), bombs.end());
    return out.size() <= kMaxPacketSize - kHeaderSize ? out : std::vector<std::uint8_t>{};
}

inline bool ReadFullState(const std::vector<std::uint8_t>& bytes, FullState& output) {
    constexpr std::size_t prefix = 31;
    if (bytes.size() < prefix + kPlayerStateSize + 10 || bytes[4] > 1) return false;
    FullState state;
    state.sequence = BombRead32(bytes.data());
    state.finished = bytes[4] != 0;
    if (!state.sequence) return false;
    std::size_t pos = 5;
    for (auto& counts : state.pickupCounts)
        for (int& count : counts) {
            const auto value = BombRead32(bytes.data() + pos);
            if (value > INT_MAX) return false;
            count = static_cast<int>(value);
            pos += 4;
        }
    const auto size = PayloadWord(bytes.data() + pos);
    pos += 2;
    if (size > bytes.size() - pos || bytes.size() - pos - size < kPlayerStateSize + 10) return false;
    Packet mapPacket;
    mapPacket.header.packetType = PacketType::SC_SNAPSHOT;
    mapPacket.payload.assign(bytes.begin() + pos, bytes.begin() + pos + size);
    pos += size;
    if (!ApplyMapItemPacket(mapPacket, state.map)) return false;
    std::vector<std::uint8_t> playerBytes(bytes.begin() + pos, bytes.begin() + pos + kPlayerStateSize);
    pos += kPlayerStateSize;
    std::vector<std::uint8_t> bombBytes(bytes.begin() + pos, bytes.end());
    if (!ReadPlayerState(playerBytes, state.players) || !ReadBombState(bombBytes, state.bombs) ||
        state.players.tick != state.bombs.tick) return false;
    Board occupied[MAP_TILES][MAP_TILES];
    for (int y = 0; y < MAP_TILES; ++y)
        for (int x = 0; x < MAP_TILES; ++x) occupied[y][x] = state.map.board[y][x];
    ApplyBombOccupancy(occupied, state.bombs);
    for (int y = 0; y < MAP_TILES; ++y)
        for (int x = 0; x < MAP_TILES; ++x)
            if (occupied[y][x].obstacle != state.map.board[y][x].obstacle) return false;
    const bool ended = state.map.stage == 1 ? state.map.forest.winner != 0 :
        state.map.stage == 2 ? state.map.city.result != CityResult::Playing :
        state.map.ice.result != IceResult::Playing;
    if (ended != state.finished) return false;
    output = std::move(state);
    return true;
}
} // namespace network
