// Autodrive's prompts on the game's own HUD prompt ("Press (LB) to activate Cinematic Camera", then "Ask ANNA
// (D-pad down) to disable Auto Drive"), as the game shows "Press (Menu) to open the map".
#pragma once
#include "common.h"

namespace fh2anna {

bool hook_press_prompt();   // the prompt component's update (from start)
bool press_prompts_on();    // they show there (else ANNA's row shows them, as before)

} // namespace fh2anna
