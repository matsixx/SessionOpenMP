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
// SessionTweaks -- FLIP STUDY (measurement only): per flip, how much of the game's steering reaches the board's
// spin, the pop pivot (the deck's moved centre of mass) through the air, and the twist of the position hold.
#pragma once
#include <cstddef>

struct OmpMenuApi;

void  FlipStudy_ReadConfig(const char* iniText);
void  FlipStudy_SaveConfig(char* iniText, size_t cap);
void  FlipStudy_ResetDefaults();
void  FlipStudy_Install();
void  FlipStudy_DrawMenu(const OmpMenuApi* api);   // RENDER THREAD (menu_ext contract)
