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
// SessionTweaks -- FOOT RETURN: on a one-foot catch, the foot that did not catch comes back to the board over a
// set time instead of at once, still answering its stick on the way.
#pragma once
#include <cstddef>

struct OmpMenuApi;

void  FootReturn_ReadConfig(const char* iniText);
void  FootReturn_SaveConfig(char* iniText, size_t cap);
void  FootReturn_ResetDefaults();
void  FootReturn_OnFlip(void* mesh);                // from sit's FlipEditableSpaceBases detour: the finished pose
void  FootReturn_DrawMenu(const OmpMenuApi* api);   // RENDER THREAD (menu_ext contract)
