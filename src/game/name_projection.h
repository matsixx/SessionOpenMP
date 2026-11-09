// SessionOpenMP -- co-op multiplayer for Session, as an overlay on N solo
// games. Copyright (C) 2026 matsix
//
// This program is free software: you can redistribute it and/or modify it under
// the terms of the GNU General Public License as published by the Free Software
// Foundation, either version 3 of the License, or (at your option) any later
// version. It is distributed WITHOUT ANY WARRANTY; see the GNU GPL (LICENSE)
// for details.
//
// Additional permission under GNU GPL version 3 section 7: you may link and
// convey this work combined with the Epic Online Services SDK and the
// proprietary game runtime it loads into. See LICENSE-EXCEPTION.txt.
// SessionOpenMP -- the game-function table.
#pragma once
#include <cmath>

namespace omp {
namespace game {
// Plain projection math: row-vector UE matrices, signed clip direction,
// viewport pixels. No divide by W: a player behind the camera must not swap
// left and right.
inline bool NameEdgeProjection(const float world[3], const float origin[3],
                               const float rotation[16],
                               const float projection[16], const int rect[4],
                               float outPx[2], float *outDistCm) {
    float delta[4] = {world[0] - origin[0], world[1] - origin[1],
                      world[2] - origin[2], 1.0f};
    float view[4] = {}, clip[4] = {};
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i)
            view[j] += delta[i] * rotation[i * 4 + j];
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i)
            clip[j] += view[i] * projection[i * 4 + j];
    const float width = (float)(rect[2] - rect[0]),
                height = (float)(rect[3] - rect[1]);
    if (!(width > 0 && height > 0))
        return false;
    float dx = clip[0] * width, dy = -clip[1] * height;
    if (!std::isfinite(dx) || !std::isfinite(dy))
        return false;
    // Exactly behind the view axis has no left/right bearing. Use the bottom
    // edge.
    if (fabsf(dx) + fabsf(dy) < 0.001f) {
        dx = 0;
        dy = 1;
    }
    const float denom = fmaxf(fabsf(dx) / width, fabsf(dy) / height);
    outPx[0] = (float)rect[0] + width * 0.5f + dx / denom * 0.5f;
    outPx[1] = (float)rect[1] + height * 0.5f + dy / denom * 0.5f;
    if (outDistCm)
        *outDistCm = sqrtf(delta[0] * delta[0] + delta[1] * delta[1] +
                           delta[2] * delta[2]);
    return true;
}
} // namespace game
} // namespace omp
