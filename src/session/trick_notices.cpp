// SessionOpenMP -- GPL-3.0-or-later; see LICENSE and LICENSE-EXCEPTION.txt.
#include "trick_notices.h"
#include "../game/game_syms.h"
#include "../omp_peers.h"
#include "modapi.h"
#include <cstdio>
#include <windows.h>

namespace omp::notices {
namespace {
trickfeed::History histories[OMP_MAX_PEERS];
void *actors[OMP_MAX_PEERS]{};
int channel = 0;
uint32_t serial = 0;
bool active = false;
void *lastWorld = nullptr;
void (*logger)(const char *) = nullptr;
uint64_t Now() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return (uint64_t)((double)c.QuadPart * 1e6 / (double)f.QuadPart);
}
void Message(int peer, const uint8_t *data, int len, void *) {
    if (!active || peer < 0 || peer >= OMP_MAX_PEERS)
        return;
    trickfeed::Event e;
    if (trickfeed::Unpack(data, len, e))
        histories[peer].Push(e);
}
void Player(int peer, int, void *) {
    if (peer >= 0 && peer < OMP_MAX_PEERS) {
        histories[peer].Clear();
        actors[peer] = nullptr;
    }
}
} // namespace
void Init(void (*logf)(const char *)) {
    logger = logf;
    channel = modapi::Register("sessionopenmp.trick-notices.v1", Message,
                               Player, nullptr);
    if (!channel && logger)
        logger("[trickfeed] disabled: could not register mod channel");
}
void Frame(bool armed, void *world) {
    const bool on = armed && world != nullptr;
    if (on != active || world != lastWorld) {
        for (auto &h : histories)
            h.Clear();
        memset(actors, 0, sizeof(actors));
    }
    active = on;
    lastWorld = world;
    if (on && modapi::OnGameThread())
        for (int i = 0; i < OMP_MAX_PEERS; ++i) {
            void *actor = modapi::PlayerActor(i);
            if (actors[i] && actors[i] != actor)
                histories[i].Clear(); // away/map/respawn, not just departure
            actors[i] = actor;
        }
}
void Capture(const char *utf8, float duration) {
    if (!active || !channel || !modapi::OnGameThread() ||
        game::LocalReplayMode() == 2)
        return;
    trickfeed::Event e;
    e.serial = ++serial;
    if (!e.serial)
        e.serial = ++serial;
    e.us = Now();
    e.durationMs = (uint16_t)(duration * 1000.0f);
    strncpy_s(e.text, utf8, _TRUNCATE);
    uint8_t data[trickfeed::kPacket];
    const int n = trickfeed::Pack(e, data, sizeof(data));
    if (n && modapi::Send(channel, -1, data, n, 1) && logger) {
        char m[256];
        snprintf(m, sizeof(m), "[trickfeed] own notice %u: %s", e.serial,
                 e.text);
        logger(m);
    }
}
int Sample(int peer, uint64_t playUs, trickfeed::Line *out) {
    if (!active || peer < 0 || peer >= OMP_MAX_PEERS)
        return 0;
    return histories[peer].Sample(playUs, out);
}
} // namespace omp::notices
