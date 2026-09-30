// Ambient peds synced between the coop clients (M7 S3, RESEARCH §9.10 point 18,
// protocol AMBIENT_PED* in shared/coop_protocol.hpp).
#pragma once
#include <cstddef>
#include <cstdint>
#include <set>

#include "../sdk/VCMP.h"

namespace ambient_peds {

void init(PluginFuncs* vc, const std::set<int32_t>* coop_clients);
void on_offer(int32_t player, const uint8_t* p, size_t n);    // AMBIENT_PED
void on_states(int32_t player, const uint8_t* p, size_t n);   // AMBIENT_PED_STATES
void on_damage(int32_t player, const uint8_t* p, size_t n);   // AMBIENT_PED_DAMAGE
void tick(double real_ms);                                    // ownership, streaming, culling
void clear();                                                 // /ambient off: every copy deleted
void set_multiplier(float m);                                 // /ambient on MULT: the density cap follows

}  // namespace ambient_peds
