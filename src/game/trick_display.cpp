// SessionOpenMP -- GPL-3.0-or-later; see LICENSE and LICENSE-EXCEPTION.txt.
// Observe the ORIGINAL HUD's final text. Never infer completion from SetTrick
// or animate a proxy HUD.
#include "trick_display.h"
#include "../replication/trickfeed.h"
#include "game_syms.h"
#include <MinHook.h>
#include <windows.h>

namespace omp::game::trickdisplay {
namespace {
TextSetTextFn original = nullptr;
NoticeFn notify = nullptr;
bool active = false, suppressed = false;
volatile LONG gameThread = 0;
// UTrickDisplayTextWidget::_displayTextParams.Duration, already used by
// game_hud.cpp. UObjectBase::OuterPrivate. Walk a bounded WidgetTree -> widget
// chain, never retain UObject pointers.
void Capture(void *textBlock, const void *text) {
    if ((DWORD)InterlockedCompareExchange(&gameThread, 0, 0) !=
        GetCurrentThreadId())
        return;
    if (!active || suppressed || !notify || !text)
        return;
    __try {
        void *owner = textBlock;
        for (int i = 0; i < 4 && owner; ++i) {
            if (IsObjectOfClass(owner, "TrickDisplayTextWidget")) {
                if (*(void **)((uint8_t *)owner + off::kNoticeText) !=
                    textBlock)
                    return;
                const float duration = *(const float *)((const uint8_t *)owner +
                                                        off::kNoticeDuration);
                // Our pooled names/chat use Duration=1e9. Exclude them,
                // including received notices, so rendering can NEVER echo
                // another player's notice back onto the wire.
                if (!(duration >= 0 && duration <= 15))
                    return;
                struct Str {
                    const wchar_t *p;
                    int n, cap;
                };
                const Str *s = (const Str *)Get().TextToString(
                    text); // borrowed const FString&, no ownership
                if (!s || !s->p || s->n < 2 || s->n > trickfeed::kText ||
                    s->cap < s->n)
                    return;
                char utf8[trickfeed::kText]{};
                const int n = WideCharToMultiByte(
                    CP_UTF8, WC_ERR_INVALID_CHARS, s->p, s->n - 1, utf8,
                    sizeof(utf8) - 1, nullptr, nullptr);
                if (n > 0 && trickfeed::ValidText(utf8, n))
                    notify(utf8, duration >= 0.25f ? duration : 5.0f);
                return;
            }
            owner = *(void **)((uint8_t *)owner + off::kNoticeOuter);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) { /* A transient HUD rebuild is not a
                                                notice. */
    }
}
void Hook(void *block, const void *text) {
    Capture(block,
            text); // SetText's argument is only borrowed during this call.
    original(block, text);
}
} // namespace
void SetActive(bool on) {
    InterlockedExchange(&gameThread, (LONG)GetCurrentThreadId());
    active = on;
}
void Suppress(bool drawing) { suppressed = drawing; }
void Install(NoticeFn notice, void (*logf)(const char *)) {
    const auto &s = Get();
    if (!s.TextBlockSetText || !s.TextToString) {
        if (logf)
            logf("[trickfeed] disabled: native text setter/converter "
                 "unresolved");
        return;
    }
    if (MH_CreateHook((void *)s.TextBlockSetText, (void *)&Hook,
                      (void **)&original) != MH_OK ||
        MH_EnableHook((void *)s.TextBlockSetText) != MH_OK) {
        if (logf)
            logf("[trickfeed] disabled: native text hook failed");
        return;
    }
    notify = notice;
    if (logf)
        logf("[trickfeed] observing original trick HUD text; remote notices "
             "use native text widgets");
}
} // namespace omp::game::trickdisplay
