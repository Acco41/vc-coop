// The game-independent coop client core, part 3: garages (GARAGES, GARAGE_EVENT).
// Moved out of client/src/vccoop.cpp (docs/HEADLESS_BOT_RESEARCH.md §18). The
// server owns the garage states (docs/GARAGES_RESEARCH.md); this game only
// defines each garage once (SET_GARAGE: type 5 runs its own Pay'n'Spray, 19
// only moves the door) and opens or closes the door when told. 1.0's
// CGarages::AddOne writes slot NumGarages without a bound: never past 32.
#pragma once
#include <cstdint>
#include <vector>

#include "ped_sync.hpp"

namespace coop_core {

struct GarageRec { int32_t handle; float c[8]; uint8_t type, flags; };
struct LocalGarage { float c[8]; int32_t local; uint8_t type; bool rotating, no_camera, open; int32_t handle; };
inline std::vector<GarageRec> garage_queue;   // from the message handler, applied in garages_frame
inline std::vector<LocalGarage> local_garages;

void on_garages(const uint8_t* p, uint32_t n);   // GARAGES: i32 handle, 8 f32, u8 type, u8 flags each
// Every frame: defines and opens/closes the queued garages, and every 250 ms
// asks our Pay'n'Sprays whether they resprayed (GARAGE_EVENT to the server).
// True when one did this frame.
bool garages_frame();

}  // namespace coop_core
