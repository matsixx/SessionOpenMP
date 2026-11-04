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
// SessionTweaks -- CAUGHT FOOT STAYS CAUGHT: the foot you caught with keeps the board when your stick lets go,
// even on a trick whose definition names the other foot.
#pragma once
#include <cstddef>

struct OmpMenuApi;

void  CatchKeep_ReadConfig(const char* iniText);
void  CatchKeep_SaveConfig(char* iniText, size_t cap);
void  CatchKeep_ResetDefaults();
void  CatchKeep_Install();
void  CatchKeep_DrawMenu(const OmpMenuApi* api);   // RENDER THREAD (menu_ext contract)
