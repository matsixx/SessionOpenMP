// SessionOpenMP -- co-op multiplayer for Session, as an overlay on N solo games.
// Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under the
// terms of the GNU General Public License as published by the Free Software Foundation,
// either version 3 of the License, or (at your option) any later version. It is
// distributed WITHOUT ANY WARRANTY; see the GNU GPL (LICENSE) for details.
//
// Additional permission under GNU GPL version 3 section 7: you may link and convey this
// work combined with the Epic Online Services SDK and the proprietary game runtime it
// loads into. See LICENSE-EXCEPTION.txt.
//
// SessionTweaks -- BOARD END: through a catch, which end of the board each foot takes is decided by where the
// board is being steered (the rule the landing itself uses), not by the real board's side of sideways.
#pragma once
#include <cstddef>

struct OmpMenuApi;

void  BoardEnd_ReadConfig(const char* iniText);
void  BoardEnd_SaveConfig(char* iniText, size_t cap);
void  BoardEnd_ResetDefaults();
void  BoardEnd_Install();
void  BoardEnd_DrawMenu(const OmpMenuApi* api);   // RENDER THREAD (menu_ext contract)
bool  BoardEnd_On();                              // enabled and hooked: the sideways socket hold stands down
// The local skater's air, watched every frame: the air count, whether a flip or shove has run in this air, and
// seconds since the catch began (-1 = not catching). False = not in the air or not being watched right now.
bool  BoardEnd_AirState(int* airSerial, bool* trickSeen, double* catchAgeSec);
