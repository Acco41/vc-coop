// See garage_sync.hpp.
#include "garage_sync.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

namespace coop_core {

void on_garages(const uint8_t* p, uint32_t n) {
    if (n < 1 || n != 1 + p[0] * 38u) {   // i32 handle, 8 f32, u8 type, u8 flags
        static bool said = false;
        if (!said && (said = true)) game->log("garages: a GARAGES message of unexpected size, ignored");
        return;
    }
    for (int i = 0; i < p[0]; ++i) {
        const uint8_t* s = p + 1 + i * 38;
        GarageRec r;
        std::memcpy(&r.handle, s, 4), std::memcpy(r.c, s + 4, 32);
        r.type = s[36], r.flags = s[37];
        garage_queue.push_back(r);
    }
}

// Our Pay'n'Spray resprayed our car (HAS_RESPRAY_HAPPENED reads and clears the
// flag): the server charges, clears the team's stars and recolours the car
// for everyone. A passenger's game runs the respray as well (it closes the door
// there too); only the driver's report counts on the server.
static bool poll_resprays() {
    static uint32_t next = 0;
    if (game->now_ms() < next) return false;
    next = game->now_ms() + 250;
    const int32_t me = game->player_char();
    int32_t car = -1;
    if (ped_command(0x03C0, me, nullptr, 0, &car, 1) < 0) car = -1;   // STORE_CAR_CHAR_IS_IN_NO_SAVE
    bool any = false;
    for (const LocalGarage& g : local_garages) {
        bool done = false;
        if (g.type != 5 || !scm_run(ScmCode(0x0329).i(g.local), nullptr, 0, &done) || !done) continue;
        any = true;
        // STORE_CAR_CHAR_IS_IN_NO_SAVE (00D9 would make the car a mission car), then
        // GET_CAR_COLOURS. 2026-09-29's run got no colours through 00D9.
        int32_t colours[2] = {-1, -1};
        const bool read = car > 0 && scm_run(ScmCode(0x03F3).i(car).out(0).out(1), colours, 2);
        const int charged = game->respray_charged();
        std::string msg(reinterpret_cast<const char*>(&g.handle), 4);
        msg += char(charged == 1);
        msg.append(reinterpret_cast<const char*>(colours), 8);
        game->send(coop_protocol::GARAGE_EVENT, msg);
        char text[160];
        std::snprintf(text, sizeof text, "garages: respray in local %d (server %d), charged %d, colours %d %d (player 0x%X, car 0x%X, read %d)",
                      g.local, g.handle, charged, colours[0], colours[1], unsigned(me), unsigned(car), int(read));
        game->log(text);
    }
    return any;
}

bool garages_frame() {
    const bool resprayed = poll_resprays();
    if (garage_queue.empty()) return resprayed;
    int count = game->num_garages();
    static int logged = 0;
    auto say = [&](const char* text) { if (logged < 60 && ++logged) game->log(text); };
    if (count < 0) {
        say("garages: the game's garage count is unknown, garages off");
        garage_queue.clear();
        return resprayed;
    }
    if (count < int(local_garages.size())) {   // the game reset its garages (CGarages::Init)
        say("garages: the game cleared its garages; defining them again");
        local_garages.clear();
    }
    for (const GarageRec& r : garage_queue) {
        auto g = std::find_if(local_garages.begin(), local_garages.end(),
                              [&](const LocalGarage& l) { return std::memcmp(l.c, r.c, sizeof l.c) == 0; });
        char text[128];
        if (g == local_garages.end()) {
            if (count >= 32) {
                say("garages: 32 already, one not defined");
                continue;
            }
            ScmCode c(0x0219);
            for (float f : r.c) c.f(f);
            c.i(r.type).out(0);
            int32_t local = -1;
            if (!scm_run(c, &local, 1) || local < 0 || local >= 32) {
                std::snprintf(text, sizeof text, "garages: SET_GARAGE for server garage %d failed", r.handle);
                say(text);
                continue;
            }
            ++count;
            local_garages.push_back({{}, local, r.type, false, false, false, r.handle});
            g = local_garages.end() - 1;
            std::memcpy(g->c, r.c, sizeof g->c);
            std::snprintf(text, sizeof text, "garages: server garage %d is local %d, type %d, at %.0f %.0f", r.handle, local, r.type, r.c[0], r.c[1]);
            say(text);
        }
        g->handle = r.handle;   // a restarted story gives the same garage a new handle
        if ((r.flags & 1) && !g->rotating) g->rotating = scm_run(ScmCode(0x03BB).i(g->local));   // SET_ROTATING_GARAGE_DOOR
        if ((r.flags & 2) && !g->no_camera) g->no_camera = scm_run(ScmCode(0x03DA).i(g->local));  // NO_SPECIAL_CAMERA_FOR_THIS_GARAGE
        const bool open = r.flags & 4;
        if (g->type != 5 && open != g->open) {   // a Pay'n'Spray runs its own door
            scm_run(ScmCode(open ? 0x0360 : 0x0361).i(g->local));   // OPEN_GARAGE / CLOSE_GARAGE
            g->open = open;
            std::snprintf(text, sizeof text, "garages: local %d door %s", g->local, open ? "opens" : "closes");
            say(text);
        }
    }
    garage_queue.clear();
    return resprayed;
}

}  // namespace coop_core
