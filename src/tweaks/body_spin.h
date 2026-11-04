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
// SessionTweaks -- DECOUPLE BOARD AND BODY: the rider's in-air body spin does not turn a board that has left the feet, so a
// flip trick only turns as far as it is shoved.
#pragma once
#include <cstddef>

struct OmpMenuApi;

void  BodySpin_ReadConfig(const char* iniText);
void  BodySpin_SaveConfig(char* iniText, size_t cap);
void  BodySpin_ResetDefaults();
void  BodySpin_Install();
void  BodySpin_DrawMenu(const OmpMenuApi* api);   // RENDER THREAD (menu_ext contract)
bool  BodySpin_Enabled();   void BodySpin_SetEnabled(bool on);   // the pause menu's row
