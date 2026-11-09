// SessionOpenMP -- GPL-3.0-or-later; see LICENSE and LICENSE-EXCEPTION.txt.
#pragma once
#include "../replication/trickfeed.h"
namespace omp::notices {
void Init(void (*logf)(const char *));
void Frame(bool armed, void *world);
void Capture(const char *utf8, float duration);
int Sample(int peer, uint64_t playUs, trickfeed::Line *out);
} // namespace omp::notices
