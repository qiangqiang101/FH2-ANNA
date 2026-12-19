// Routes: the game's own, to the nearest race, bucket list, festival, barn find, bonus board; a garage in Fast & Furious
// (which has no festivals).
#pragma once
#include "common.h"

namespace fh2anna {

enum class Route { Race, BucketList, Festival, BarnFind, BonusBoard, Garage };

// The game's CareerNavigationModule.
bool hook_routes();
bool routes_available();
void routes_tick();   // each HUD update: looks for the navigation module if its making was missed
bool set_route(Route r);            // the game thread
void start_nearest_search(uint8_t* status);   // "what should I do?": the nearest of them
void nearest_search_tick(uint8_t* status);    // each HUD update

} // namespace fh2anna
