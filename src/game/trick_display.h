// SessionOpenMP -- GPL-3.0-or-later; see LICENSE and LICENSE-EXCEPTION.txt.
#pragma once
namespace omp::game::trickdisplay {
using NoticeFn = void (*)(const char *utf8, float duration);
void Install(NoticeFn notice, void (*logf)(const char *));
void SetActive(bool active);
void Suppress(bool drawing); // pooled widget construction must not publish its
                             // default text
} // namespace omp::game::trickdisplay
