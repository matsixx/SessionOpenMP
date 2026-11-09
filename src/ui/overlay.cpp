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
// SessionOpenMP -- the in-game menu. Dear ImGui drawn from a hooked IDXGISwapChain::Present.
//
// Do not "simplify" the hook machinery below -- every branch is a fact about Session:
//  * the game runs the DX12 RHI (D3D12Core loaded; ID3D11Device off the swapchain fails silently),
//    so the D3D12 path is the live one and D3D11 is the fallback for another RHI.
//  * on DX12 you cannot render to the swapchain without the game's OWN direct command queue, which is
//    captured via an ID3D12CommandQueue::ExecuteCommandLists hook. This is why the menu appears a beat
//    after the game window: Present binds only once that queue has been seen.
//  * Present is found through a THROWAWAY D3D11 swapchain's vtable -- the DXGI swapchain class and its
//    vtable are shared regardless of which device API is behind it.
//  * the window-class check ("UnrealWindow") rejects other swapchains in the process (the EOS overlay).
//
// The session panel toggles on F1 (F8/F9/F6 remain direct hotkeys, so the menu must not steal one),
// and the interface to the rest of the mod is the 3-call thread boundary in overlay.h -- publish a
// snapshot, post an action. No EOS, no session, no Unreal on this thread.
#define _CRT_SECURE_NO_WARNINGS
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <atomic>
#include <mutex>
#include <cstdio>
#include <cstdarg>
#include <cstring>
#include "imgui.h"
#include "imgui_internal.h"   // GImGui->Viewports: every pop-out window, including ones about to be retired
#include "imgui_impl_win32.h"
#include "imgui_impl_dx11.h"
#include "imgui_impl_dx12.h"
#include "MinHook.h"
#include "overlay.h"
#include "menu_ext.h"
#include "mp_name.h"
#include "mp_prefs.h"
#include "chat.h"
#include "pause_menu.h"
#include "nameplates.h"
#include "game_hud.h"
#include "../transport/eos_sideload.h"      // GameSdkWasReplaced: an older install overwrote the game's EOS file
#include "theme.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);
void ImGui_ImplDX12_OmpWaitViewports();   // imgui_impl_dx12_omp.cpp

typedef HRESULT(WINAPI* pfn_Present)(IDXGISwapChain*, UINT, UINT);
typedef HRESULT(WINAPI* pfn_ResizeBuffers)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);
typedef void(WINAPI* pfn_ECL)(ID3D12CommandQueue*, UINT, ID3D12CommandList* const*);
static pfn_Present       o_Present = nullptr;
static pfn_ResizeBuffers o_ResizeBuffers = nullptr;
static pfn_ECL           o_ECL = nullptr;

static std::atomic<bool> g_visible{false};
// THE POP-OUT: the F1 menu in an OS window of its own, for a second monitor (ImGui's multi-viewport
// feature, setting MpPrefs_F1PopOut, off by default). g_f1Popped is published by the frame: the F1
// window is living in its own window RIGHT NOW. While it is, the menu does not own the game -- no
// input is taken from the game window, no cursor is drawn over it, and Enter still opens the chat,
// because the point of a menu on the other screen is to keep playing.
static std::atomic<bool> g_f1Popped{false};
static std::atomic<bool> g_vpCloseReq{false};   // Alt+F4 / taskbar close on the pop-out: close the MENU
// A mouse button went down on the menu while it was in the game's window and has not come up yet.
// Set/cleared by the window hook (game thread); see there.
static std::atomic<bool> g_menuMouseHeld{false};
// The menu has just moved out of the game into its own window (a drag or the checkbox): give that
// window the focus once the mouse is let go (render thread only). Until then the cursor stays
// unlocked -- putting the game's lock back first would yank the cursor to the game's screen.
// g_f1ViewportId = which window.
static bool    g_popHandoff = false;
static std::atomic<bool> g_backToGame{false};   // the menu was closed from its own window: the game is being put in front
static ImGuiID g_f1ViewportId = 0;

// THE GAME'S CURSOR LOCK. While it has the mouse, Session clips the cursor to its own screen
// (logged: LOCKED to (0,0)-(2560,1440) on a desktop reaching -3840), so a menu dragged toward another
// monitor stopped dead at the edge. WITH THE POP-OUT SETTING ON, while the in-game menu owns the
// mouse, the lock is held off: the game's ClipCursor calls are recorded instead of applied, and the
// last one goes back when the menu lets go. The rest of the time this hook only passes calls through.
typedef BOOL(WINAPI* pfn_ClipCursor)(const RECT*);
static pfn_ClipCursor o_ClipCursor = nullptr;
static std::mutex g_clipMx;                          // held around every ClipCursor, ours and the game's
static bool g_clipKnown = false, g_clipNull = true;  // the game's last request
static RECT g_clipRect = {};
static bool g_clipFree = false;
static int  g_clipHeldCalls = 0;                     // game lock requests held off in the current stretch
static BOOL callClip(const RECT* r) { return o_ClipCursor ? o_ClipCursor(r) : ClipCursor(r); }
static BOOL WINAPI hkClipCursor(const RECT* r) {
    std::lock_guard<std::mutex> lk(g_clipMx);
    g_clipKnown = true; g_clipNull = (r == nullptr); if (r) g_clipRect = *r;
    if (r && g_clipFree) { g_clipHeldCalls++; return TRUE; }
    return callClip(r);
}
static void clipHoldOff(bool on, bool restore) {
    std::lock_guard<std::mutex> lk(g_clipMx);
    if (on == g_clipFree) return;
    if (on) {
        if (!g_clipKnown) {                      // locked before the hook went in: read what is there
            RECT c;
            if (GetClipCursor(&c)) {
                const LONG vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
                g_clipNull = c.left <= vx && c.top <= vy &&
                             c.right >= vx + GetSystemMetrics(SM_CXVIRTUALSCREEN) &&
                             c.bottom >= vy + GetSystemMetrics(SM_CYVIRTUALSCREEN);
                g_clipRect = c; g_clipKnown = true;
            }
        }
        g_clipFree = true;
        g_clipHeldCalls = 0;
        callClip(nullptr);
        OvLog("[overlay] cursor lock: off (the menu has the mouse)");
    } else {
        g_clipFree = false;
        const bool put = restore && g_clipKnown;
        if (put) callClip(g_clipNull ? nullptr : &g_clipRect);
        char b[200];
        snprintf(b, sizeof(b), "[overlay] cursor lock: %s (game asked %d time(s) meanwhile; its last ask: %s)",
                 put ? "given back to the game" : "left off (the game is not in front)",
                 g_clipHeldCalls, !g_clipKnown ? "none seen" : g_clipNull ? "unlock" : "lock");
        OvLog(b);
    }
}
static bool g_vpAvail = false;                   // both backends installed their multi-window support
static bool g_vpLive  = false;                   // a pop-out OS window exists (render thread only)
static bool g_vpNoOtherMonitor = false;          // popping out, but the game is on the only monitor
// ---- the JOIN-CODE PROMPT. A second, much smaller overlay mode: the pause menu can show a code but
// it cannot take one -- Session's editable-text widgets need style assets that are not available, and
// its own name entry is welded into the customization container. So the code is typed into an ImGui
// box that appears ON DEMAND, over the pause menu, and closes itself the moment it has an answer.
// It shares the render/input machinery with the F1 window and NOTHING else: the prompt has its own
// visibility flag, so opening it does not open the dev panel.
enum PromptKind { PK_NONE = 0, PK_CODE, PK_NAME };
static std::atomic<int>  g_promptKind{PK_NONE};
static std::mutex        g_promptMx;
static char              g_promptResult[16] = {0};   // a submitted code, waiting for the game thread
static bool              g_promptHave = false;
static std::atomic<bool> g_nameChanged{false};       // the name box saved a new one
static HWND    g_gameHwnd = nullptr;
static WNDPROC g_origWndProc = nullptr;
static bool    g_init = false, g_dead = false, g_isD3D12 = false;

// D3D11 path
static ID3D11Device*           g_dev11 = nullptr;
static ID3D11DeviceContext*    g_ctx11 = nullptr;
static ID3D11RenderTargetView* g_rtv11 = nullptr;

// D3D12 path
#define MAX_BB 4
static ID3D12Device*              g_dev12 = nullptr;
static ID3D12CommandQueue*        g_queue12 = nullptr;      // the game's direct queue
static IDXGISwapChain3*           g_swap3 = nullptr;
static ID3D12DescriptorHeap*      g_rtvHeap = nullptr;
static ID3D12DescriptorHeap*      g_srvHeap = nullptr;
static ID3D12CommandAllocator*    g_alloc12[MAX_BB] = {};
static ID3D12GraphicsCommandList* g_list12 = nullptr;
static ID3D12Resource*            g_bb12[MAX_BB] = {};
static D3D12_CPU_DESCRIPTOR_HANDLE g_rtv12[MAX_BB] = {};
static UINT g_bbCount = 0, g_rtvSize = 0;

// direct queues seen through the ExecuteCommandLists hook (the game's is among them;
// matched to the swapchain's device at bind time)
static ID3D12CommandQueue* g_qCand[4] = {};
static volatile LONG g_nQCand = 0;

bool Overlay_Visible() { return (g_visible.load() && !g_f1Popped.load()) || g_promptKind.load() != PK_NONE; }
void Overlay_PromptCode(bool open) { g_promptKind = open ? PK_CODE : PK_NONE; }
void Overlay_PromptName(bool open) { g_promptKind = open ? PK_NAME : PK_NONE; }
bool Overlay_PromptOpen() { return g_promptKind.load() != PK_NONE; }
bool Overlay_TakeNameChanged() { return g_nameChanged.exchange(false); }
// ---- the DIRECT-CONNECT endpoint, handed across the thread boundary exactly like the join code.
// This file deliberately does not know the transport exists (it is the render thread; it publishes a
// snapshot in and posts actions out), so the typed address is PARKED here and the game thread collects
// it alongside the action it was posted with.
static std::mutex g_directMx;
static char       g_directAddr[128] = {0};
static int        g_directPort = 7777;
static void directPark(const char* addr, int port) {
    std::lock_guard<std::mutex> lk(g_directMx);
    strncpy_s(g_directAddr, addr ? addr : "", _TRUNCATE);
    g_directPort = port;
}
void Overlay_TakeDirect(char* addrOut, int cap, int* portOut) {
    std::lock_guard<std::mutex> lk(g_directMx);
    if (addrOut && cap > 0) strncpy_s(addrOut, (size_t)cap, g_directAddr, _TRUNCATE);
    if (portOut) *portOut = g_directPort;
}
static char g_roomBuf[16] = {0};
static void roomPark(const char* r) {
    std::lock_guard<std::mutex> lk(g_directMx);
    strncpy_s(g_roomBuf, r ? r : "", _TRUNCATE);
}
void Overlay_TakeRoom(char* out, int cap) {
    std::lock_guard<std::mutex> lk(g_directMx);
    if (out && cap > 0) strncpy_s(out, (size_t)cap, g_roomBuf, _TRUNCATE);
}

bool Overlay_TakeCode(char* out, int cap) {
    if (!out || cap <= 0) return false;
    std::lock_guard<std::mutex> lk(g_promptMx);
    if (!g_promptHave) return false;
    g_promptHave = false;
    strncpy_s(out, (size_t)cap, g_promptResult, _TRUNCATE);
    return true;
}
static void ovlogf(const char* fmt, ...) {
    char b[256]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof(b), fmt, ap); va_end(ap); OvLog(b);
}

static void WINAPI hkECL(ID3D12CommandQueue* q, UINT n, ID3D12CommandList* const* lists) {
    if (q && g_nQCand < 4 && q->GetDesc().Type == D3D12_COMMAND_LIST_TYPE_DIRECT) {
        bool known = false;
        for (LONG i = 0; i < g_nQCand; i++) if (g_qCand[i] == q) known = true;
        if (!known) { LONG i = InterlockedIncrement(&g_nQCand) - 1; if (i < 4) g_qCand[i] = q; }
    }
    o_ECL(q, n, lists);
}
static ID3D12CommandQueue* matchQueue(ID3D12Device* dev) {
    for (LONG i = 0; i < g_nQCand && i < 4; i++) {
        ID3D12CommandQueue* q = g_qCand[i]; if (!q) continue;
        ID3D12Device* qd = nullptr;
        if (SUCCEEDED(q->GetDevice(__uuidof(ID3D12Device), (void**)&qd)) && qd) {
            bool m = (qd == dev); qd->Release();
            if (m) return q;
        }
    }
    return nullptr;
}

// IMGUI IS NOT THREAD-SAFE, and it was being used from two threads. Input is fed from the WINDOW'S
// thread -- the game thread, which pumps messages into this hook -- while frames run on the thread that
// calls Present, and ImGui::NewFrame drains the very queue the feed appends to. With nothing between
// them, an event appended while a frame was draining could land where the drain had already been:
// held there, then released later in a burst. Field symptom: the cursor sticks with the F1 menu open,
// then plays back the movements and clicks it missed. This lock is taken around exactly the two
// places that touch ImGui's input -- the feed below, and NewFrame in the render paths -- and held for
// well under a millisecond, so neither thread waits on the other in any way that matters.
// RECURSIVE, and it has to be. On a click ImGui's handler calls SetCapture/ReleaseCapture, and
// Windows answers with WM_CAPTURECHANGED delivered SYNCHRONOUSLY into this same hook on this same
// thread -- while the feed above it still holds the lock. A plain std::mutex locked twice by one thread
// makes MSVC throw resource_deadlock_would_occur, and an exception escaping a window procedure is
// 0xC000041D (STATUS_FATAL_USER_CALLBACK_EXCEPTION): the game died on the first click into the menu.
// Dump-confirmed: hkWndProc -> user32 nested dispatch -> hkWndProc -> msvcp140 mutex::lock -> throw.
static std::recursive_mutex g_imguiInputMx;
static void imguiFeed(HWND h, UINT m, WPARAM w, LPARAM l) {
    // ...and nothing may throw out of a window procedure at all, whatever the reason: the cost of a
    // dropped input event is nothing, the cost of an escaped exception is the game.
    try {
        std::lock_guard<std::recursive_mutex> lk(g_imguiInputMx);
        ImGui_ImplWin32_WndProcHandler(h, m, w, l);
    } catch (...) { }
}

// ---- THE POP-OUT'S OWN WINDOWS. ImGui creates them on the thread that calls Present -- the engine's
// render thread, which has no message loop -- so the frame pumps them itself (vpPump). Their window
// procedure is ImGui's, wrapped for three reasons:
//  * THE LOCK. ImGui's handler feeds input just as the game window's hook does, but from this thread,
//    and the game thread's key releases can land at the same moment.
//  * WM_CLOSE. Alt+F4 would reach DefWindowProc and DESTROY the window out from under ImGui, which
//    would then present into a dead window. It closes the menu instead.
//  * NO MODAL LOOPS. There is no caption and no system menu, but Alt still asks DefWindowProc for the
//    menu loop -- and a modal loop here would stop the render thread, the game, until it ended.
// The windows have NO OWNER (ConfigViewportsNoDefaultParent): owned by the game window they would be
// tied to the game thread, and one thread blocking on the other is how a hook hangs a game.
static WNDPROC g_vpOrigProc = nullptr;
static void (*g_vpOrigCreate)(ImGuiViewport*) = nullptr;
static void (*g_vpOrigDestroy)(ImGuiViewport*) = nullptr;
static LRESULT CALLBACK vpWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_CLOSE) { g_vpCloseReq = true; return 0; }
    if (m == WM_SYSCOMMAND) {
        const UINT c = (UINT)(w & 0xFFF0);
        if (c == SC_KEYMENU || c == SC_MOVE || c == SC_SIZE) return 0;
    }
    if (!g_vpOrigProc) return DefWindowProcW(h, m, w, l);
    try {
        std::lock_guard<std::recursive_mutex> lk(g_imguiInputMx);
        return CallWindowProcW(g_vpOrigProc, h, m, w, l);
    } catch (...) { return DefWindowProcW(h, m, w, l); }
}
static void vpCreate(ImGuiViewport* vp) {
    g_vpOrigCreate(vp);
    if (HWND h = (HWND)vp->PlatformHandle) {
        WNDPROC prev = (WNDPROC)SetWindowLongPtrW(h, GWLP_WNDPROC, (LONG_PTR)&vpWndProc);
        if (prev && prev != &vpWndProc) g_vpOrigProc = prev;
    }
}
static void vpDestroy(ImGuiViewport* vp) {
    // ImGui hands a mouse capture the dying window held over to the MAIN window -- the game's, on
    // another thread. Released here instead: nothing of ours takes the game window's mouse.
    if (vp != ImGui::GetMainViewport())
        if (HWND h = (HWND)vp->PlatformHandle) if (GetCapture() == h) ReleaseCapture();
    g_vpOrigDestroy(vp);
}
// Messages for the pop-out windows, pumped at the top of each frame, outside the input lock (the
// procedure takes it per message). Filtered BY WINDOW: whatever else this thread owns is the
// engine's business, and a thread message (WM_QUIT) is never touched.
static void vpPump() {
    if (!g_vpAvail || !GImGui) return;
    HWND hw[16]; int n = 0;
    for (int i = 1; i < GImGui->Viewports.Size && n < 16; i++) {
        ImGuiViewportP* vp = GImGui->Viewports[i];
        if (vp->PlatformWindowCreated && vp->PlatformHandle) hw[n++] = (HWND)vp->PlatformHandle;
    }
    for (int i = 0; i < n; i++) {
        MSG msg; int guard = 0;
        while (guard++ < 256 && PeekMessageW(&msg, hw[i], 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
}
static bool vpAnyLive() {
    if (!g_vpAvail || !GImGui) return false;
    for (int i = 1; i < GImGui->Viewports.Size; i++)
        if (GImGui->Viewports[i]->PlatformWindowCreated) return true;
    return false;
}

// A FROZEN SCREEN LOOKS LIKE A STUCK CURSOR while a menu is open, so the two are told apart here: a
// long gap between the game thread's messages, or between frames, is logged with whether F1 was up.
// Measured on FRAMES, not messages: a stalled game thread stalls Present too, while a quiet
// message queue only means the mouse is still. If the cursor sticks again, this says whether the game froze.
static void noteGap(const char* which, uint64_t& lastMs) {
    const uint64_t now = GetTickCount64();
    if (lastMs && now - lastMs > 300) {
        static uint64_t lastSaidMs = 0;
        if (now - lastSaidMs > 2000) {
            lastSaidMs = now;
            char b[160];
            snprintf(b, sizeof(b), "[overlay] %s stalled for %llu ms (F1 menu %s)", which,
                     (unsigned long long)(now - lastMs), g_visible.load() ? "open" : "closed");
            OvLog(b);
        }
    }
    lastMs = now;
}

static LRESULT CALLBACK hkWndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    // THE WINDOW COMING BACK is the one moment the pause menu is known to lose its keyboard focus:
    // the game restores the pause it thinks it had on the way in, and this mod refuses every pause.
    // Reported here and acted on by the game thread -- nothing Unreal may be touched from here.
    if (m == WM_ACTIVATEAPP && w != 0) PauseMenu_NoteWindowActivated();

    // Chat is in this list for the same reason the code prompt is: while it is OPEN the player is
    // typing, and a WASD that reaches the game would send them rolling down the street mid-sentence.
    // A POPPED-OUT menu takes nothing here: it has a window of its own, and the game keeps playing.
    // EXCEPT A DRAG THAT STARTED HERE. Dragging the menu off the game's screen pops it out the moment
    // it crosses the edge -- but the game window still holds the mouse capture from the press, so the
    // rest of the drag keeps arriving HERE. Cut off at the pop, the menu froze right at the edge
    // (field-reported). So a press on the in-game menu is fed through to its release.
    const bool menuOwns = g_visible.load() && !g_f1Popped.load();
    const bool dragging = g_visible.load() && g_menuMouseHeld.load();
    const bool capturing = menuOwns || dragging || Overlay_PromptOpen() || Chat_IsOpen();
    if (m == WM_CAPTURECHANGED) g_menuMouseHeld = false;
    if (capturing) {
        if (menuOwns && (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN ||
                         m == WM_LBUTTONDBLCLK || m == WM_RBUTTONDBLCLK || m == WM_MBUTTONDBLCLK))
            g_menuMouseHeld = true;
        imguiFeed(h, m, w, l);
        // The last button up ends it (wParam carries the buttons STILL down).
        if ((m == WM_LBUTTONUP || m == WM_RBUTTONUP || m == WM_MBUTTONUP) &&
            !(w & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON)))
            g_menuMouseHeld = false;
        // THE TYPING, WHEN THE GAME IS DRAWING THE BOX. The keys are already being swallowed here --
        // they have to be, or a WASD typed mid-sentence rolls you down the street -- so this is the
        // one place they exist at all. Chat decides whether it wants them (they are a no-op unless
        // the game-drawn box is open), which keeps the surface choice out of the window hook.
        // The auto-repeat bit is PASSED, not filtered: holding backspace should keep deleting, while
        // the repeats of the Enter that opened the box must not send the empty line. See chat.h.
        switch (m) {
        case WM_CHAR:
            Chat_NoteChar((unsigned int)w);
            break;
        case WM_KEYDOWN: case WM_SYSKEYDOWN:
            Chat_NoteKey((int)w, (GetKeyState(VK_CONTROL) & 0x8000) != 0, (l & (1 << 30)) != 0);
            break;
        case WM_MOUSEWHEEL:
            // The wheel walks the history back. It is swallowed here whether or not the chat wants
            // it, so this is the only place it exists -- and there is no cursor on screen while the
            // box is open, which is exactly why the wheel has to be the way through it.
            Chat_Scroll(GET_WHEEL_DELTA_WPARAM(w) > 0 ? 3 : -3);
            break;
        default: break;
        }
        switch (m) { // swallow input while the menu is up so clicks/keys don't leak into the game
        case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK:
        case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_MBUTTONDOWN: case WM_MBUTTONUP:
        case WM_MOUSEWHEEL: case WM_MOUSEHWHEEL:
        case WM_KEYDOWN: case WM_KEYUP: case WM_SYSKEYDOWN: case WM_SYSKEYUP: case WM_CHAR:
            return 0;
        }
    } else {
        // A fresh Enter that reached the game (bit 30 = it was already down: an auto-repeat) is the
        // chat's open key. Reported, not acted on: the game frame decides whether the box may open.
        // Here rather than polled there -- see chat.h.
        if (m == WM_KEYDOWN && w == VK_RETURN && !(l & (1 << 30))) {
            Chat_NoteEnterPressed();
            // SWALLOWED when the game thread says the box will take it. The chat opens from the
            // pause menu now, and an Enter that fell through would confirm whatever row was selected
            // on its way past -- so the press that opens the box stops here.
            if (Chat_EnterOurs()) return 0;
        }
    }
    if (!capturing && (m == WM_KEYUP || m == WM_SYSKEYUP)) {
        // RELEASES ALWAYS REACH IMGUI, capturing or not. The capture gate opens and closes
        // MID-KEYSTROKE: the Escape that closes the chat is delivered while capturing, the box closes
        // on it, and the matching KEYUP then arrives with the gate shut -- which leaves ImGui
        // convinced Escape is held DOWN forever. `IsKeyPressed` defaults to repeat=true, so from then
        // on a phantom repeat shuts every chat box within a frame of it opening, permanently, because
        // nothing can ever deliver that release. Handing ImGui a release it did not expect is
        // harmless (it clears a key that is genuinely up); withholding one corrupts its state until
        // restart. The message still falls through to the game below -- this adds a listener, it
        // swallows nothing.
        imguiFeed(h, m, w, l);
    }
    return CallWindowProcW(g_origWndProc, h, m, w, l);
}

// ---- the thread boundary (see overlay.h). A mutex, not a seqlock: this is 60 Hz of one small struct,
// and correctness here is worth more than the handful of nanoseconds a lock-free version would save.
static std::mutex  g_uiMx;
static MpUiState   g_uiState;
static volatile LONG g_pending = OVA_NONE;

void Overlay_Publish(const MpUiState* s) {
    if (!s) return;
    std::lock_guard<std::mutex> lk(g_uiMx);
    g_uiState = *s;
}
int Overlay_TakeAction() { return (int)InterlockedExchange(&g_pending, OVA_NONE); }
static void post(OvAction a) { InterlockedExchange(&g_pending, (LONG)a); }

// ---- the menu-extension seam (menu_ext.h): sections registered by OTHER mod DLLs.
// The api struct hands the guest widget calls that run in OUR ImGui context; the guest never
// links ImGui. Registration may arrive from any thread; drawing happens on the render thread
// under the same mutex, so a mid-registration draw can never see a half-written entry.
//
// COMPACT ROWS. A guest writes every setting the same way --
//     Checkbox / SliderFloat / Button;   SameLine();   TextDisabled("(what it does)");
// -- and drawn literally those descriptions are most of the text in its tab: the settings are hard to
// find among them and the long ones run off the window. So the host reads that three-call shape as ONE
// row. The description becomes the control's hover text; with "Show descriptions" on (mp_prefs) it stays
// on the row when it fits and wraps underneath when it does not. The SameLine is therefore DEFERRED until
// the next call says what it was for: anything but TextDisabled flushes it as a real SameLine, so two
// controls on one line still work.
static bool g_extAfterCtl = false;     // the last call drew a control
static bool g_extHintNext = false;     // ...and SameLine followed it: the next TextDisabled describes it
static bool g_extCtlHover = false;     // that control is hovered and at rest (the tooltip timing rule)
static void extFlush(void) {
    if (g_extHintNext) ImGui::SameLine();
    g_extAfterCtl = g_extHintNext = false;
}
static void extCtlDone(void) {
    g_extCtlHover = ImGui::IsItemHovered(ImGuiHoveredFlags_ForTooltip) && !ImGui::IsItemActive();
    g_extAfterCtl = true; g_extHintNext = false;
}
// The hover text is drawn on the window's own viewport rather than as an ImGui tooltip: with the F1
// pop-out on, a tooltip that does not fit inside the popped window becomes a platform window of its own,
// created and destroyed on every hover. A few vertices on the foreground list cannot do that.
static void extHoverText(const char* s) {
    const ThemePalette& T = Theme();
    const ImGuiViewport* vp = ImGui::GetWindowViewport();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const float fs = ImGui::GetFontSize(), pad = fs * 0.45f;
    float wrap = fs * 26.0f;
    if (wrap > vp->Size.x - 2.0f * pad - 8.0f) wrap = vp->Size.x - 2.0f * pad - 8.0f;
    if (wrap < fs * 6.0f) return;                              // no room to say anything
    const ImVec2 ts = ImGui::CalcTextSize(s, nullptr, false, wrap);
    const ImVec2 sz(ts.x + 2.0f * pad, ts.y + 2.0f * pad);
    ImVec2 at(mouse.x + fs * 0.7f, mouse.y + fs * 0.9f);
    if (at.x + sz.x > vp->Pos.x + vp->Size.x - 4.0f) at.x = vp->Pos.x + vp->Size.x - 4.0f - sz.x;
    if (at.y + sz.y > vp->Pos.y + vp->Size.y - 4.0f) at.y = mouse.y - sz.y - fs * 0.4f;   // above the cursor
    if (at.x < vp->Pos.x + 4.0f) at.x = vp->Pos.x + 4.0f;
    if (at.y < vp->Pos.y + 4.0f) at.y = vp->Pos.y + 4.0f;
    ImDrawList* dl = ImGui::GetForegroundDrawList(ImGui::GetWindowViewport());
    const ImVec2 br(at.x + sz.x, at.y + sz.y);
    dl->AddRectFilled(at, br, ImGui::GetColorU32(ImVec4(0.13f, 0.13f, 0.15f, 1.0f)));
    dl->AddRect(at, br, ImGui::GetColorU32(T.rule));
    dl->AddText(ImGui::GetFont(), fs, ImVec2(at.x + pad, at.y + pad), ImGui::GetColorU32(T.text), s, nullptr, wrap);
}
static void extDescription(const char* s) {
    char b[512];                                               // "(what it does)" -> what it does
    size_t n = strlen(s);
    if (n >= 2 && s[0] == '(' && s[n - 1] == ')') { s++; n -= 2; }
    if (n >= sizeof(b)) n = sizeof(b) - 1;
    memcpy(b, s, n); b[n] = 0;
    if (!MpPrefs_F1Descriptions()) { if (g_extCtlHover) extHoverText(b); return; }
    ImGui::SameLine();
    if (ImGui::CalcTextSize(b).x <= ImGui::GetContentRegionAvail().x) { ImGui::TextDisabled("%s", b); return; }
    ImGui::NewLine();                                          // no room beside the control: wrapped underneath
    ImGui::Indent();
    ImGui::PushTextWrapPos(0.0f); ImGui::TextDisabled("%s", b); ImGui::PopTextWrapPos();
    ImGui::Unindent();
}
static void extText(const char* s)         { extFlush(); if (s) ImGui::TextUnformatted(s); }
static void extTextDisabled(const char* s) {
    if (!s) { extFlush(); return; }
    if (g_extHintNext) { g_extAfterCtl = g_extHintNext = false; extDescription(s); return; }
    extFlush();
    ImGui::PushTextWrapPos(0.0f); ImGui::TextDisabled("%s", s); ImGui::PopTextWrapPos();
}
static void extTextWrapped(const char* s)  { extFlush(); if (s) ImGui::TextWrapped("%s", s); }
static void extSeparator(void)             { extFlush(); ImGui::Separator(); }
static void extSameLine(void) {
    if (g_extAfterCtl) { g_extAfterCtl = false; g_extHintNext = true; return; }   // decided by the next call
    extFlush(); ImGui::SameLine();
}
static bool extCheckbox(const char* l, bool* v) {
    extFlush();
    if (!(l && v)) return false;
    const bool ch = ImGui::Checkbox(l, v);
    extCtlDone();
    return ch;
}
// A fixed, compact slider with its name straight after it. ImGui's default gives the slider two thirds of
// the window, which on a wide window puts the value and the name it belongs to half a screen apart.
static bool extSliderFloat(const char* l, float* v, float lo, float hi, const char* f) {
    extFlush();
    if (!(l && v)) return false;
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 11.0f);
    const bool ch = ImGui::SliderFloat(l, v, lo, hi, f ? f : "%.3f");
    extCtlDone();
    return ch;
}
static void extIndent(void)                { extFlush(); ImGui::Indent(); }
static void extUnindent(void)              { extFlush(); ImGui::Unindent(); }
static bool extButton(const char* l) {
    extFlush();
    if (!l) return false;
    const bool hit = ImGui::Button(l);
    extCtlDone();
    return hit;
}
// A guest's collapsible group. The open/closed state is ImGui's own, keyed by the label, so it
// persists for the session without the host storing anything.
//
// The depth counter is what makes the pair safe to hand to somebody else's code. EndGroup must be
// callable once per BeginGroup whatever BeginGroup returned -- that is the shape guests will write,
// because it is ImGui's own -- so the closed case has to be remembered rather than inferred. And a
// nested BeginGroup is drawn FLAT instead of refused: losing one heading is a better failure than a
// guest whose Indent/Unindent no longer balance for the rest of its section.
static int  g_extGroupDepth = 0;
static bool g_extGroupOpen  = false;     // was the OUTER group open? EndGroup needs it to un-indent
static bool extBeginGroup(const char* l) {
    extFlush();
    if (!l) return false;
    if (g_extGroupDepth++ > 0) return true;                  // nested: no header, body still drawn
    // A band clearly lighter than a row's field, and full-strength text: the categories are how the tab
    // is navigated, and at the theme's field colour they read as one more row.
    ImGui::PushStyleColor(ImGuiCol_Header, ImVec4(1.0f, 1.0f, 1.0f, 0.13f));
    ImGui::PushStyleColor(ImGuiCol_Text,   ImVec4(1.0f, 1.0f, 1.0f, 1.0f));
    g_extGroupOpen = ImGui::CollapsingHeader(l);
    ImGui::PopStyleColor(2);
    if (g_extGroupOpen) ImGui::Indent();
    return g_extGroupOpen;
}
static void extEndGroup(void) {
    extFlush();
    if (g_extGroupDepth <= 0) return;                        // unbalanced guest: ignore, never fault
    if (--g_extGroupDepth == 0 && g_extGroupOpen) {
        ImGui::Unindent();
        g_extGroupOpen = false;
    }
}
// APPEND-ONLY, and the version number is the guest's only way to know what is safe to call: a
// guest DLL built against v1 has a struct one pointer SHORTER, so new entries go at the END and the
// version goes up with them. Never insert, never reorder.
static const OmpMenuApi g_extApi = {
    3, extText, extTextDisabled, extTextWrapped, extSeparator, extSameLine,
    extCheckbox, extSliderFloat, extIndent, extUnindent,
    extButton,
    extBeginGroup, extEndGroup,
};
struct ExtSection { char title[48]; OmpMenuDrawFn draw; void* user; bool dead; };
static ExtSection g_ext[8];
static int        g_nExt = 0;
static std::mutex g_extMx;

extern "C" __declspec(dllexport) int OmpMenu_Register(const char* title, OmpMenuDrawFn draw, void* user) {
    if (!title || !draw) return 0;
    std::lock_guard<std::mutex> lk(g_extMx);
    if (g_nExt >= (int)(sizeof(g_ext) / sizeof(g_ext[0]))) { OvLog("[overlay] menu extension table FULL"); return 0; }
    ExtSection& s = g_ext[g_nExt];
    strncpy(s.title, title, sizeof(s.title) - 1); s.title[sizeof(s.title) - 1] = 0;
    s.draw = draw; s.user = user; s.dead = false;
    g_nExt++;
    ovlogf("[overlay] menu extension registered: \"%s\"", s.title);
    return 1;
}

// A guest fault must not take the render thread (and the game) with it. SEH lives in its own
// C-shaped helper: a function with __try may not contain objects needing unwinding.
static bool extCallGuarded(OmpMenuDrawFn fn, void* user) {
    __try { fn(&g_extApi, user); return true; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
// One TAB per registered guest, rather than a stack of headers under everything else. A guest with a
// lot of settings used to be an extra screenful on the end of this window; now it is a word in the
// tab bar, and what it costs the rest of the UI is nothing.
//
// A guest that faults mid-draw can leave its groups unclosed, and a leaked Indent would push every
// widget drawn after it -- including ours, in other tabs -- permanently to the right. So the group
// depth is unwound here rather than trusted: this is the same argument as the SEH around the call
// itself, one level down.
static void drawExtTabs() {
    std::lock_guard<std::mutex> lk(g_extMx);
    for (int i = 0; i < g_nExt; i++) {
        ExtSection& s = g_ext[i];
        if (s.dead) continue;
        if (!ImGui::BeginTabItem(s.title)) continue;
        ImGui::Spacing();
        // Where the descriptions go (see COMPACT ROWS above), switchable where it can be compared live.
        bool desc = MpPrefs_F1Descriptions() != 0;
        if (ImGui::Checkbox("Show descriptions##ompextdesc", &desc)) MpPrefs_SetF1Descriptions(desc ? 1 : 0);
        if (!desc) { ImGui::SameLine(); ImGui::TextDisabled("hover a setting to read what it does"); }
        ImGui::Spacing();
        // Rows a little closer together than the host's own tabs: a guest tab is a long list.
        const ImGuiStyle& sty = ImGui::GetStyle();
        const float gsc = ImGui::GetIO().FontGlobalScale > 0.01f ? ImGui::GetIO().FontGlobalScale : 1.0f;
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,  ImVec2(sty.ItemSpacing.x,  3.0f * gsc));
        ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(sty.FramePadding.x, 2.0f * gsc));
        g_extAfterCtl = g_extHintNext = false;
        const bool ok = extCallGuarded(s.draw, s.user);
        g_extAfterCtl = g_extHintNext = false;           // a row the guest left half-described
        while (g_extGroupDepth > 0) extEndGroup();       // whatever the guest left open
        g_extGroupDepth = 0; g_extGroupOpen = false;
        ImGui::PopStyleVar(2);
        if (!ok) {
            s.dead = true;   // drawn never again; the game outlives the guest's bug
            ovlogf("[overlay] menu extension \"%s\" FAULTED -- disabled for this run", s.title);
        }
        ImGui::EndTabItem();
    }
}

// The typing box -- join code or multiplayer name. Centred, small, styled like the chat window
// (theme.h), and it OWNS the keyboard while it is up (the wndproc swallows input for it exactly as it
// does for the F1 window), so typing cannot leak into the game behind it.
//
// ONE box for both, because they differ only in their strings and their validation: two near-identical
// copies would drift the first time either was touched, which is the same argument theme.h makes about
// the palette. The kind is read ONCE per frame into a local, so a close from inside the body cannot
// make the rest of the frame draw the other box.
static void buildPrompt() {
    const int kind = g_promptKind.load();
    if (kind == PK_NONE) return;
    const bool isName = (kind == PK_NAME);

    static char buf[40] = {0};
    static int  primedFor = PK_NONE;
    static char msg[96] = {0};
    static bool msgOk = false;
    if (primedFor != kind) {
        primedFor = kind;
        msg[0] = 0; msgOk = false;
        // The name box opens on your CURRENT name, so a small edit is a small edit; the code box is
        // always blank, because a stale code is never the one you want.
        if (isName) strncpy_s(buf, MpName_Get(), _TRUNCATE); else buf[0] = 0;
    }
    const auto close = [&]() { primedFor = PK_NONE; msg[0] = 0; g_promptKind = PK_NONE; };

    const ThemePalette& T = Theme();
    const ImGuiIO& io = ImGui::GetIO();
    const float sc = io.FontGlobalScale > 0.01f ? io.FontGlobalScale : 1.0f;

    // Positions are relative to the GAME's window: with the pop-out on, ImGui works in desktop
    // coordinates and the game's corner is not (0,0). The prompt stays on the game's screen.
    const ImVec2 org = ImGui::GetMainViewport()->Pos;
    ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
    ImGui::SetNextWindowPos(ImVec2(org.x + io.DisplaySize.x * 0.5f, org.y + io.DisplaySize.y * 0.5f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(400 * sc, 0), ImGuiCond_Always);

    Theme_Push(true);                       // it owns the screen while it is up
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(18 * sc, 16 * sc));
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing,   ImVec2(8 * sc, 8 * sc));
    if (ImGui::Begin("##ompprompt", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                     ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextColored(T.dim, isName ? "YOUR NAME" : "JOIN A PRIVATE GAME");
        ImGui::Separator();
        ImGui::TextColored(T.dim, isName ? "Everyone in the session sees this."
                                         : "Type the 6-character code the host gave you.");
        ImGui::SetNextItemWidth(-1.0f);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        // Codes are generated uppercase and matched exactly, so force the case as you type; a name is
        // whatever the player wants (within the filter).
        const ImGuiInputTextFlags flags = ImGuiInputTextFlags_EnterReturnsTrue |
            (isName ? 0 : (ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_CharsNoBlank));
        const bool entered = ImGui::InputText("##omppromptin", buf,
                                              isName ? sizeof(buf) : 8, flags);
        const bool ready = isName ? (buf[0] != 0) : (strlen(buf) >= 6);

        ImGui::BeginDisabled(!ready);
        const bool go = ImGui::Button(isName ? "  Save  " : "  Join  ");
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button(" Cancel ") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) { close(); }
        else if ((entered || go) && ready) {
            if (isName) {
                // Validated and saved HERE -- MpName_Set already runs on this thread for the F1
                // panel's field, and a rejected name has to say WHY on the spot rather than being
                // silently swallowed on its way to the game thread.
                msgOk = MpName_Set(buf, msg, sizeof(msg));
                if (msgOk) { g_nameChanged = true; close(); }
            } else {
                { std::lock_guard<std::mutex> lk(g_promptMx);
                  strncpy_s(g_promptResult, buf, _TRUNCATE); g_promptHave = true; }
                close();
            }
        }
        if (!isName && !ready && buf[0]) ImGui::TextColored(T.dim, "%d of 6 characters", (int)strlen(buf));
        if (msg[0]) ImGui::TextColored(msgOk ? T.dim : T.warn, "%s", msg);
        ImGui::TextColored(T.dim, "ENTER confirm    ESC cancel");
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    Theme_Pop();
}

static void buildUI() {
    // g_f1Popped is LEFT as it was: the window reopens where it closed, so it is the right guess for
    // the first frame of the next open (every reader also checks g_visible).
    static bool wasInGame = false;
    if (!g_visible.load()) { g_menuMouseHeld = false; wasInGame = false; g_popHandoff = false; return; }   // the prompt can request a frame without opening the panel
    MpUiState st;
    { std::lock_guard<std::mutex> lk(g_uiMx); st = g_uiState; }

    // WHERE IT OPENS. Placed only when the pop-out setting changes (and the first time): popping out
    // puts it on a monitor the game is NOT on, popping back in returns it to the corner it always
    // opened in. Any other time it stays wherever it was dragged. With the pop-out off the main
    // viewport sits at (0,0), so this is the old (60,60) exactly.
    {
        static int placedFor = -1;
        const int pop = (g_vpAvail && MpPrefs_F1PopOut()) ? 1 : 0;
        if (placedFor != pop) {
            placedFor = pop;
            const ImGuiViewport* mv = ImGui::GetMainViewport();
            ImVec2 at(mv->Pos.x + 60.0f, mv->Pos.y + 60.0f);
            g_vpNoOtherMonitor = false;
            if (pop) {
                const ImVec2 c(mv->Pos.x + mv->Size.x * 0.5f, mv->Pos.y + mv->Size.y * 0.5f);
                bool found = false;
                for (const ImGuiPlatformMonitor& m : ImGui::GetPlatformIO().Monitors) {
                    const bool hasGame = c.x >= m.MainPos.x && c.x < m.MainPos.x + m.MainSize.x &&
                                         c.y >= m.MainPos.y && c.y < m.MainPos.y + m.MainSize.y;
                    if (hasGame) continue;
                    at = ImVec2(m.WorkPos.x + 60.0f, m.WorkPos.y + 60.0f);
                    found = true;
                    break;
                }
                g_vpNoOtherMonitor = !found;
            }
            ImGui::SetNextWindowPos(at, ImGuiCond_Always);
        }
    }
    ImGui::SetNextWindowSize(ImVec2(560, 470), ImGuiCond_FirstUseEver);
    // Same look as the chat box and the pause menu (theme.h), so the mod's surfaces read as one.
    Theme_Push(true);
    // This window is pages of small text over a moving game: nearly opaque (the shared solid panel still
    // shows shapes through it), and in the face baked at the size it is drawn.
    ImVec4 f1Bg = Theme().panelSolid; f1Bg.w = 0.98f;
    ImGui::PushStyleColor(ImGuiCol_WindowBg, f1Bg);
    ImGui::PushStyleColor(ImGuiCol_TitleBg, f1Bg);
    ImGui::PushStyleColor(ImGuiCol_TitleBgActive, f1Bg);
    ImGui::PushStyleColor(ImGuiCol_TitleBgCollapsed, f1Bg);
    ImFont* const f1Font = Theme_CrispFont();
    if (f1Font) ImGui::PushFont(f1Font);
    const bool panelOpen = ImGui::Begin("SessionOpenMP  (F1 closes)");
    {
        const bool popped = (ImGui::GetWindowViewport() != ImGui::GetMainViewport());
        g_f1Popped = popped;
        g_f1ViewportId = ImGui::GetWindowViewport()->ID;
        if (popped && wasInGame) g_popHandoff = true;    // it just LEFT the game -- not a reopen
        wasInGame = !popped;
    }
    if (panelOpen) {
        // ---- status: everything needed to tell "it is working" from "it is not", without the log.
        const char* bk = (st.backend == 2) ? "shared memory (this PC)"
                       : (st.backend == 1) ? "EOS (online)" : "-";
        if (st.armed) {
            ImGui::TextColored(ImVec4(0.4f, 1.0f, 0.5f, 1.0f), "SESSION ACTIVE");
            ImGui::SameLine(); ImGui::TextDisabled("via %s", bk);
            ImGui::Text("players connected: %d     skaters drawn: %d     sending: %.0f Hz",
                        st.peers, st.proxies, st.pubHz);
            if (st.peers == 0)
                ImGui::TextDisabled("waiting for the other player -- they must also press Host/Join");
            else if (st.proxies == 0)
                ImGui::TextDisabled("connected, but no skater yet -- are you both loaded into a map?");
        } else if (st.tpState == 1) {
            ImGui::TextDisabled("signing in to EOS...");
        } else if (st.tpState == 3) {
            ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.4f, 1.0f), "transport failed -- see SessionOpenMP_eos.log");
        } else if (st.lobby == -1) {
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "last attempt failed -- nobody hosting? try again");
        } else if (st.backend != 0) {
            // transport up but no lobby: after an F6 leave or a failed attempt. Clicks from here
            // re-request the lobby or switch backends.
            ImGui::TextDisabled("no session -- transport ready via %s", bk);
        } else {
            ImGui::TextDisabled("no session yet");
        }
        // The local EOS ProductUserId is deliberately NOT shown. It is an address peers can reach
        // this machine at, and with relays turned off that reaches an IP -- so putting it on screen
        // is a hazard for anyone streaming. It stays in the log, where sharing it is a deliberate act.

        // Both are read by the Session tab AND the Dev tab, so they are computed once, above the
        // tab bar, rather than by whichever tab happens to be drawing.
        const bool busy = (st.tpState == 1);
        const bool live = st.armed;

        // ---- THE TABS. This window used to be one scroll: status, name, privacy, nameplates,
        // online, direct connect, dev tools, and then every guest mod's settings on the end. Each
        // piece was reasonable and the whole was a page you had to read to navigate.
        //
        // The status block above stays OUT of the tabs on purpose -- "is it working" is the question
        // the window exists to answer, and it must never be one click away.
        ImGui::Separator();
        if (ImGui::BeginTabBar("##omptabs", ImGuiTabBarFlags_None)) {

        // ---- YOU: the things that are true of you whatever session you are in.
        if (ImGui::BeginTabItem("You")) {
        ImGui::Spacing();
        // ---- YOUR NAME. The one place in the mod you can actually type: the pause menu can show
        // this name but has no text-entry widget of its own (the game's editable-text widgets need
        // style assets that are not available). Applied through the filter, saved to disk, and
        // published in the cosmetics packet's existing name field -- see mp_name.h.
        {
            static char nameBuf[OMP_NAME_MAX + 1] = {0};
            static char nameMsg[128] = {0};
            static bool nameOk = true;
            static bool primed = false;
            if (!primed) { primed = true; strncpy_s(nameBuf, MpName_Get(), _TRUNCATE); }
            ImGui::Text("Your name");
            ImGui::SetNextItemWidth(220);
            const bool entered = ImGui::InputText("##ompname", nameBuf, sizeof(nameBuf),
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
            ImGui::SameLine();
            if (ImGui::Button(" Set ") || entered) {
                nameOk = MpName_Set(nameBuf, nameMsg, sizeof(nameMsg));
                if (nameOk) snprintf(nameMsg, sizeof(nameMsg), "Saved.");
            }
            ImGui::SameLine();
            ImGui::TextDisabled("shown as: %s", MpName_Get());
            if (nameMsg[0]) {
                if (nameOk) ImGui::TextDisabled("%s", nameMsg);
                else        ImGui::TextColored(ImVec4(1.0f, 0.6f, 0.4f, 1.0f), "%s", nameMsg);
            }
        }

        ImGui::Separator();
        // ---- PRIVACY. Writing a preference is pure storage (mp_prefs.h): it bumps a generation and
        // the GAME thread turns it into the SDK call, because this is the render thread and the EOS
        // platform must only be driven from the thread that ticks it.
        {
            bool hide = MpPrefs_HideAddress();
            if (ImGui::Checkbox("Hide my IP address", &hide)) MpPrefs_SetHideAddress(hide);
            ImGui::TextDisabled(hide
                ? "Traffic goes through Epic's relays. Peers never see your IP."
                : "Direct connections when possible: lower latency, but peers can see your IP.");
            ImGui::TextDisabled("Applies to new connections -- it does not re-route a session already up.");
        }

        // ---- THIS MENU IN ITS OWN WINDOW, for a second monitor (see g_f1Popped).
        {
            bool pop = MpPrefs_F1PopOut() != 0;
            if (!g_vpAvail) ImGui::BeginDisabled();
            if (ImGui::Checkbox("Pop this menu out onto another monitor", &pop)) MpPrefs_SetF1PopOut(pop ? 1 : 0);
            if (!g_vpAvail) ImGui::EndDisabled();
            if (!g_vpAvail)
                ImGui::TextDisabled("Not available with this graphics setup.");
            else if (pop && g_vpNoOtherMonitor)
                ImGui::TextDisabled("Only one monitor found -- drag this window off the game to pop it out.");
            else if (pop)
                ImGui::TextDisabled("While it is out the game keeps your mouse and keys; click the menu to use it.");
            else
                ImGui::TextDisabled("Its own window, so it can sit on the other screen while you play.");
        }

        // ---- PLAYER NAMES. The same three settings as the pause menu's "Player names" page: one
        // setting, two surfaces, one store (mp_prefs.h). Collapsed by default so it does not push the
        // connect buttons down the panel -- this is a preference, not something you come here to do.
        // A SLIDER IS COMMITTED ON RELEASE, NOT WHILE DRAGGING: every setter call rewrites the
        // preferences file, and a drag crosses a few hundred integer values. While the widget is
        // active the local copy is authoritative; the rest of the time it mirrors the store, so a
        // change made in the pause menu shows up here without any plumbing between them.
        if (ImGui::CollapsingHeader("Player names", ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::Indent();
            int mode = MpPrefs_NameMode();
            ImGui::SetNextItemWidth(220.0f);
            if (ImGui::Combo("Show names", &mode, "Off\0Off board only\0Always\0Always on Screen\0"))
                MpPrefs_SetNameMode(mode);
            ImGui::TextDisabled("Off board only keeps your screen clear while you skate.");

            bool tricks = MpPrefs_ShowTricks();
            if (ImGui::Checkbox("Show Tricks", &tricks)) MpPrefs_SetShowTricks(tricks);

            static int  nameD = 0;   static bool nameActive = false;
            static int  bubD  = 0;   static bool bubActive  = false;
            if (!nameActive) nameD = MpPrefs_NameDistM();
            ImGui::SetNextItemWidth(220.0f);
            ImGui::SliderInt("Name distance", &nameD, MPNAME_DIST_MIN, MPNAME_DIST_MAX, "%d m");
            nameActive = ImGui::IsItemActive();
            if (ImGui::IsItemDeactivatedAfterEdit()) MpPrefs_SetNameDistM(nameD);

            if (!bubActive) bubD = MpPrefs_BubbleDistM();
            ImGui::SetNextItemWidth(220.0f);
            ImGui::SliderInt("Chat bubble distance", &bubD, MPBUBBLE_DIST_MIN, MPBUBBLE_DIST_MAX, "%d m");
            bubActive = ImGui::IsItemActive();
            if (ImGui::IsItemDeactivatedAfterEdit()) MpPrefs_SetBubbleDistM(bubD);
            static int bubT = 0; static bool bubTActive = false;
            if (!bubTActive) bubT = MpPrefs_BubbleTextSize();
            ImGui::SetNextItemWidth(220.0f);
            ImGui::SliderInt("Chat bubble text size", &bubT, MPBUBBLE_TEXT_MIN, MPBUBBLE_TEXT_MAX);
            bubTActive = ImGui::IsItemActive();
            if (ImGui::IsItemDeactivatedAfterEdit()) MpPrefs_SetBubbleTextSize(bubT);
            ImGui::TextDisabled("Bubbles are shown whether you are on your board or not.");

            // WHICH SURFACE DRAWS THEM. The game's own text widget is the one that should be on;
            // this is the way back if it ever misbehaves, and the A/B while it is new. Not saved:
            // a fallback is not a preference, and a fresh launch should always try the good path.
            // It covers the CHAT as well -- they share the widget pool, and a build where the names
            // were native and the chat was not would be the worst of both.
            bool gameDrawn = omp::ui::GameHud_Enabled();
            if (ImGui::Checkbox("Draw names and chat with the game's own UI", &gameDrawn))
                omp::ui::GameHud_SetEnabled(gameDrawn);
            if (!omp::ui::GameHud_Available())
                ImGui::TextDisabled("The game's text widget is not loaded here -- using the overlay.");
            ImGui::Unindent();
        }

        ImGui::EndTabItem();
        }   // You

        // ---- CHAT: the box itself. Everything here is the PLAYER'S and is kept in the preferences
        // file, not a live static -- the game-thread publish copies the lot into the chat's tuning
        // every frame, so a slider moved here shows on the next one and survives a restart.
        //
        // Sliders are written on RELEASE, not while dragged: each setter saves the preferences file,
        // and a slider dragged across its range would otherwise write it once per frame.
        if (ImGui::BeginTabItem("Chat")) {
        ImGui::Spacing();
        // ---- WHERE THE BOX SITS, and whether the talk shows at all. The sliders commit on release
        // like every other one here (each commit rewrites the prefs file), but while one is held the
        // box is drawn OPEN at the value under the thumb (Chat_PreviewBox), so it can be seen moving.
        {
            ImGui::TextUnformatted("Where it sits");
            ImGui::Spacing();
            bool hid = MpPrefs_ChatHidden() != 0;
            if (ImGui::Checkbox("Hide the chat  (F2)", &hid)) MpPrefs_SetChatHidden(hid ? 1 : 0);
            ImGui::TextDisabled("Nothing anyone says shows up. ENTER still opens the box to type, and "
                                "F2 brings it back.");
            ImGui::Spacing();
            static int  pos[2]  = {};
            static bool held[2] = {};
            static const char* const lbl[2]  = { "Across", "Up" };
            static const char* const hint[2] = {
                "0 is the left edge of the screen, 100 the right.",
                "0 is the bottom, 100 the top. The whole box stays on screen at any setting." };
            int  (*const get[2])()    = { &MpPrefs_ChatPosX,    &MpPrefs_ChatPosY };
            void (*const set[2])(int) = { &MpPrefs_SetChatPosX, &MpPrefs_SetChatPosY };
            bool moving = false;
            for (int i = 0; i < 2; i++) {
                if (!held[i]) pos[i] = get[i]();
                ImGui::SetNextItemWidth(220.0f);
                ImGui::SliderInt(lbl[i], &pos[i], 0, 100, "%d%%");
                held[i] = ImGui::IsItemActive();
                moving |= held[i];
                if (ImGui::IsItemDeactivatedAfterEdit()) set[i](pos[i]);
                ImGui::TextDisabled("%s", hint[i]);
                ImGui::Spacing();
            }
            if (ImGui::Button("Back to the corner")) {
                MpPrefs_SetChatPosX(MPCHAT_POSX_DEFAULT); MpPrefs_SetChatPosY(MPCHAT_POSY_DEFAULT);
                pos[0] = MPCHAT_POSX_DEFAULT; pos[1] = MPCHAT_POSY_DEFAULT;
                moving = true;
            }
            ImGui::SameLine();
            ImGui::TextDisabled("The box shows while you move it.");
            if (moving) Chat_PreviewBox(pos[0], pos[1]);
            ImGui::Spacing();
            ImGui::Separator();
        }
        {
            // `heading`, when set, prints a section title above the row. The tab covers two things
            // that are the same subject and not the same object -- the box you open with ENTER, and
            // the bubbles over people's heads -- and one flat list of sliders made them look like one.
            struct Knob {
                const char* heading;
                const char* label; const char* hint; int lo, hi; const char* fmt;
                int  (*get)(); void (*set)(int);
            };
            static const Knob knobs[] = {
                { "The chat box",
                  "Text size",      "How big the talk is. The header and the key hints follow it.",
                  MPCHAT_TEXT_MIN,  MPCHAT_TEXT_MAX,  "%d",
                  &MpPrefs_ChatTextSize, &MpPrefs_SetChatTextSize },
                { nullptr,
                  "Header size",    "The SESSION CHAT line and the key hints under the box. Its own "
                                    "setting, so big talk need not mean a big header.",
                  MPCHAT_SMALL_MIN, MPCHAT_SMALL_MAX, "%d",
                  &MpPrefs_ChatSmallSize, &MpPrefs_SetChatSmallSize },
                { nullptr,
                  "Box width",      "How wide the box is, and where a long line wraps.",
                  MPCHAT_WIDTH_MIN, MPCHAT_WIDTH_MAX, "%d",
                  &MpPrefs_ChatWidth,    &MpPrefs_SetChatWidth },
                { nullptr,
                  "Lines shown",    "How much history the open box holds. It is the same size every "
                                    "time it opens, so this sets that size.",
                  MPCHAT_LINES_MIN, MPCHAT_LINES_MAX, "%d",
                  &MpPrefs_ChatLines,    &MpPrefs_SetChatLines },
                { nullptr,
                  "Lines linger",   "With the box CLOSED, how long a message stays on screen before "
                                    "it fades.",
                  MPCHAT_HOLD_MIN,  MPCHAT_HOLD_MAX,  "%d s",
                  &MpPrefs_ChatHoldSec,  &MpPrefs_SetChatHoldSec },
                { nullptr,
                  "Panel darkness", "How dark the panel behind the open box is. 0 leaves the words "
                                    "on the world.",
                  0, 100, "%d%%",
                  &MpPrefs_ChatPanelPct, &MpPrefs_SetChatPanelPct },
                { nullptr,
                  "Panel blur",     "How much the world behind the box is blurred. 0 turns it off.",
                  0, 100, "%d%%",
                  &MpPrefs_ChatBlurPct,  &MpPrefs_SetChatBlurPct },
                { "Nameplates",
                  "Name text",      "How big the name over a player's head is at the distance it is "
                                    "drawn at its natural size. It still shrinks with distance.",
                  MPNAME_TEXT_MIN, MPNAME_TEXT_MAX, "%d",
                  &MpPrefs_NameTextSize, &MpPrefs_SetNameTextSize },
                { "Speech bubbles",
                  "Bubble text",    "How big the words over a player's head are at the distance a "
                                    "name is drawn at its natural size. They still shrink with "
                                    "distance from there.",
                  MPBUBBLE_TEXT_MIN, MPBUBBLE_TEXT_MAX, "%d",
                  &MpPrefs_BubbleTextSize, &MpPrefs_SetBubbleTextSize },
                { nullptr,
                  "Bubble darkness", "How dark the panel behind a bubble is. Its own setting: a bubble "
                                    "hangs in the world over somebody's head, a chat box does not.",
                  0, 100, "%d%%",
                  &MpPrefs_BubblePanelPct, &MpPrefs_SetBubblePanelPct },
                { nullptr,
                  "Bubble blur",    "How much the world behind a bubble is blurred. 0 turns it off, "
                                    "which is the default -- this is one blur per talking player, so "
                                    "a busy lobby pays for it several times over.",
                  0, 100, "%d%%",
                  &MpPrefs_BubbleBlurPct, &MpPrefs_SetBubbleBlurPct },
            };
            static int  vals[sizeof(knobs) / sizeof(knobs[0])] = {};
            static bool held[sizeof(knobs) / sizeof(knobs[0])] = {};
            for (int i = 0; i < (int)(sizeof(knobs) / sizeof(knobs[0])); i++) {
                const Knob& k = knobs[i];
                if (k.heading) {
                    if (i) ImGui::Separator();
                    ImGui::TextUnformatted(k.heading);
                    ImGui::Spacing();
                }
                if (!held[i]) vals[i] = k.get();        // the store is authoritative while nobody drags
                ImGui::SetNextItemWidth(220.0f);
                ImGui::SliderInt(k.label, &vals[i], k.lo, k.hi, k.fmt);
                held[i] = ImGui::IsItemActive();
                if (ImGui::IsItemDeactivatedAfterEdit()) k.set(vals[i]);
                ImGui::TextDisabled("%s", k.hint);
                ImGui::Spacing();
            }
            // The bubble's two pieces, as plain on/off. Written straight through: a checkbox has no
            // drag to wait out, so there is nothing to defer to a release the way a slider has.
            {
                bool panel = MpPrefs_BubblePanel() != 0;
                if (ImGui::Checkbox("Panel behind the words", &panel)) MpPrefs_SetBubblePanel(panel ? 1 : 0);
                ImGui::TextDisabled("Off leaves the words on the world, with their shadow to read against.");
                ImGui::Spacing();
                bool border = MpPrefs_BubbleBorder() != 0;
                if (ImGui::Checkbox("Border round the bubble", &border)) MpPrefs_SetBubbleBorder(border ? 1 : 0);
                ImGui::TextDisabled("The bracketed frame and its corners. Off is just the panel.");
                ImGui::Spacing();
            }
            ImGui::Separator();
            ImGui::TextDisabled("ENTER opens the box, ESC closes it, UP recalls your last line,");
            ImGui::TextDisabled("the wheel scrolls back through what was said, and F2 hides it all.");
            if (!omp::ui::GameHud_Enabled())
                ImGui::TextDisabled("The overlay is drawing the chat, so these do not apply to it.");
        }
        ImGui::EndTabItem();
        }   // Chat

        // ---- SESSION: the ways in and out of one.
        if (ImGui::BeginTabItem("Session")) {
        ImGui::Spacing();
        {   // AN OLDER INSTALL OF THIS MOD OVERWROTE THE GAME'S OWN EOS FILE, and on Epic that stops DLC working.
            // The mod no longer touches it (ours is loaded beside it), but only the player can put the game's
            // back -- so they are told here, where they will see it, until they have.
            static int replaced = 0; static char ver[64] = ""; static ULONGLONG nextMs = 0;
            const ULONGLONG nowMs = GetTickCount64();
            if (!replaced && nowMs >= nextMs) { nextMs = nowMs + 5000; replaced = omp::eosb::GameSdkWasReplaced(ver, sizeof(ver)) ? 1 : 0; }
            if (replaced) {
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + 520.0f);
                ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.35f, 1.0f), "Your game's own EOS file was replaced by an older SessionOpenMP install.");
                ImGui::TextWrapped("On the Epic version this stops your DLC from working. The mod does not need that file replaced any "
                                   "more. To fix it, verify the game's files once: Epic -- Library > Session > Manage > Verify. "
                                   "Steam -- Properties > Installed Files > Verify integrity. Multiplayer keeps working either way.");
                ImGui::PopTextWrapPos();
                ImGui::Separator();
            }
        }
        // ---- ONLINE. The only mode a player is expected to use, so it leads.
        ImGui::Text("Online (another player, another PC)");
        ImGui::TextDisabled("Signs in to Epic's relay. Both players load the same map, one Hosts.");
        ImGui::BeginDisabled(busy || live);
        if (ImGui::Button("  Host online  "))  { post(OVA_HOST_ONLINE); }
        ImGui::SameLine();
        if (ImGui::Button("  Join online  "))  { post(OVA_JOIN_ONLINE); }
        ImGui::EndDisabled();
        ImGui::TextDisabled("(Join finds any open SessionOpenMP session)");

        ImGui::Separator();
        ImGui::BeginDisabled(!live);
        if (ImGui::Button("  Leave session  ")) { post(OVA_LEAVE); }
        ImGui::EndDisabled();
        if (live) ImGui::TextDisabled("Leave first to switch between this-PC and online.");


        ImGui::Separator();
        // ---- RELAY. The only wire here that works for three or more players over the internet.
        // Direct connect needs the host to forward a port and can never introduce two joiners behind
        // different routers to each other; here everyone dials OUT to one server, which is what opens
        // a return path through a home router. Collapsed by default only because it asks for an
        // address -- for anyone who has one it is the easiest option in this window.
        if (ImGui::CollapsingHeader("Relay server (no Epic account, works for 3+)")) {
            ImGui::TextDisabled("Everyone connects out to one server, so nobody forwards a port and");
            ImGui::TextDisabled("nobody sees anybody else's IP. Whoever runs the relay can see the");
            ImGui::TextDisabled("traffic -- it is not encrypted. Run tools/relay to host one yourself.");
            ImGui::Separator();
            static char relayAddr[128] = {0};
            static char roomBuf[16] = {0};
            static bool primed = false;
            if (!primed) {
                primed = true;
                strncpy_s(relayAddr, MpPrefs_RelayAddress(), _TRUNCATE);
                strncpy_s(roomBuf, MpPrefs_RelayRoom(), _TRUNCATE);
            }
            ImGui::Text("Relay address");
            ImGui::SetNextItemWidth(240);
            ImGui::InputTextWithHint("##omprelayaddr", "address or address:port", relayAddr, sizeof(relayAddr));
            if (ImGui::IsItemDeactivatedAfterEdit()) MpPrefs_SetRelayAddress(relayAddr);
            ImGui::Text("Room");
            ImGui::SetNextItemWidth(140);
            ImGui::InputTextWithHint("##omproom", "any name", roomBuf, sizeof(roomBuf),
                                     ImGuiInputTextFlags_CharsUppercase | ImGuiInputTextFlags_CharsNoBlank);
            if (ImGui::IsItemDeactivatedAfterEdit()) MpPrefs_SetRelayRoom(roomBuf);
            ImGui::SameLine();
            ImGui::TextDisabled("(the first person to use a name opens it)");
            const bool ready = relayAddr[0] && roomBuf[0];
            ImGui::BeginDisabled(busy || live || !ready);
            if (ImGui::Button("  Open / join room  ")) {
                MpPrefs_SetRelayAddress(relayAddr);
                directPark(relayAddr, 0);
                MpPrefs_SetRelayRoom(roomBuf);
                roomPark(roomBuf);
                post(OVA_JOIN_RELAY);
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(busy || live || !relayAddr[0]);
            if (ImGui::Button("  See rooms  ")) {
                MpPrefs_SetRelayAddress(relayAddr);
                directPark(relayAddr, 0);
                roomPark("");
                post(OVA_BROWSE_RELAY);
            }
            ImGui::EndDisabled();
            if (!ready) ImGui::TextDisabled("An address and a room name are both needed.");
            // Whatever the last browse found. The list is only ever this relay's own rooms: there is
            // no directory, so without its address there is nothing to see.
            if (st.browseState == 1) ImGui::TextDisabled("asking the relay...");
            else if (st.browseState == -1) ImGui::TextDisabled("no answer -- is the address right, and is it running?");
            else if (st.browseState == 2) {
                if (!st.browseCount) ImGui::TextDisabled("no rooms open on that relay yet -- name one above.");
                for (int i = 0; i < st.browseCount; i++) {
                    const MpUiState::RoomRow& R = st.rooms[i];
                    ImGui::PushID(i);
                    ImGui::BeginDisabled(busy || live);
                    if (ImGui::Button("Join")) {
                        MpPrefs_SetRelayAddress(relayAddr);
                        directPark(relayAddr, 0);
                        strncpy_s(roomBuf, R.code, _TRUNCATE);
                        MpPrefs_SetRelayRoom(roomBuf);
                        roomPark(roomBuf);
                        post(OVA_JOIN_RELAY);
                    }
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    ImGui::Text("%-8s %s  (%d player%s)", R.code, R.map[0] ? R.map : "?",
                                R.players, R.players == 1 ? "" : "s");
                    ImGui::PopID();
                }
            }
        }
        ImGui::Separator();
        // ---- DIRECT CONNECT. No Epic at all: the host opens a port, the joiner is given an address.
        // THIS SECTION ONLY EXISTS IN F1, and it has to: joining needs a typed address and the
        // game's pause menu has no text-entry widget (mp_name.h explains why). Collapsed by default
        // because it is the harder path -- it works for LAN and for a host who can forward a port,
        // and it asks the player to know something about their network.
        if (ImGui::CollapsingHeader("Direct connect (no Epic account)")) {
            ImGui::TextDisabled("More than two players works on a LAN: everyone is introduced to");
            ImGui::TextDisabled("everyone. Over the internet only the host is reachable, so joiners");
            ImGui::TextDisabled("see the host but not each other. Everyone here learns everyone's IP.");
            ImGui::Separator();
            static char addrBuf[128] = {0};
            static int  portBuf = 7777;
            static bool primed = false;
            if (!primed) {
                primed = true;
                strncpy_s(addrBuf, MpPrefs_DirectAddress(), _TRUNCATE);
                portBuf = MpPrefs_DirectPort();
            }

            ImGui::TextDisabled("For people who cannot or would rather not use Epic Online Services.");
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                               "Not encrypted, and the people you play with see your IP address.");

            ImGui::Text("Host");
            ImGui::SetNextItemWidth(120);
            ImGui::InputInt("port##ompport", &portBuf);
            const bool portEdited = ImGui::IsItemDeactivatedAfterEdit();
            if (portBuf < 1)     portBuf = 1;
            if (portBuf > 65535) portBuf = 65535;
            if (portEdited) MpPrefs_SetDirectPort(portBuf);
            ImGui::BeginDisabled(busy || live);
            if (ImGui::Button("  Open this port  ")) {
                MpPrefs_SetDirectPort(portBuf);
                directPark(addrBuf, portBuf);          // parked BEFORE the action is posted
                post(OVA_HOST_DIRECT);
            }
            ImGui::EndDisabled();
            ImGui::TextDisabled("Others reach you at <your IP>:%d. On a LAN that is your local address;", portBuf);
            ImGui::TextDisabled("over the internet it is your public one AND this port must be forwarded.");
            if (st.bound[0]) ImGui::Text("listening on %s", st.bound);

            ImGui::Spacing();
            ImGui::Text("Join");
            ImGui::SetNextItemWidth(240);
            const bool entered = ImGui::InputText("##ompaddr", addrBuf, sizeof(addrBuf),
                                                  ImGuiInputTextFlags_EnterReturnsTrue);
            if (ImGui::IsItemDeactivatedAfterEdit()) MpPrefs_SetDirectAddress(addrBuf);
            ImGui::SameLine();
            ImGui::BeginDisabled(busy || live || !addrBuf[0]);
            if (ImGui::Button(" Connect ") || (entered && addrBuf[0] && !busy && !live)) {
                MpPrefs_SetDirectAddress(addrBuf);
                directPark(addrBuf, portBuf);
                post(OVA_JOIN_DIRECT);
            }
            ImGui::EndDisabled();
            ImGui::TextDisabled("Their address and port, e.g. 203.0.113.7:7777 (or 192.168.1.20:7777 on a LAN).");
        }

        ImGui::EndTabItem();
        }   // Session

        drawExtTabs();       // a tab each for other mod DLLs (menu_ext.h) -- before Dev on purpose

        // ---- DEV TOOLS, its own tab. The same-PC (shared memory) rig lives here and ONLY here: it
        // is a development wire, not a way to play, and in the pause menu a player would reasonably
        // try it and end up in a session with nobody.
        if (ImGui::BeginTabItem("Dev")) {
            ImGui::Spacing();
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "For testing on ONE PC. Not for playing with friends.");
            ImGui::TextDisabled("Two windows of the game talk through a shared-memory mailbox: no sign-in,");
            ImGui::TextDisabled("no network. Launch the game twice, load the SAME map in both, then press");
            ImGui::TextDisabled("Host in one window and Join in the other.");
            ImGui::BeginDisabled(busy || live);
            if (ImGui::Button("  Host on this PC  ")) { post(OVA_HOST_LOCAL); }
            ImGui::SameLine();
            if (ImGui::Button("  Join on this PC  ")) { post(OVA_JOIN_LOCAL); }
            ImGui::EndDisabled();
            ImGui::TextDisabled("(either order works -- both just claim a mailbox slot)");
            ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f),
                               "Restart the game before going online after using this.");
            ImGui::TextDisabled("Switching this-PC -> online inside one session can stall the Epic");
            ImGui::TextDisabled("sign-in. A fresh launch signs in normally.");
            ImGui::EndTabItem();
        }   // Dev

        ImGui::EndTabBar();
        }

        // Below the tabs, because it is true in all of them.
        ImGui::Separator();
        ImGui::TextDisabled("Keyboard: F8 host / F9 join (this PC), F6 leave, F1 this menu.");
        ImGui::TextDisabled("Everyone keeps playing their own game -- nobody is a server.");
    }
    ImGui::End();
    if (f1Font) ImGui::PopFont();
    ImGui::PopStyleColor(4);
    Theme_Pop();
}

// An ImGui frame is now rendered for PASSIVE surfaces too -- chat lines fading with the box shut, and
// the nameplates -- and `ImGui::Render` paints the software cursor on every frame the flag is set. Left
// on, that puts a pointer over the game permanently. It is set here, per frame, to exactly the
// condition under which the WndProc takes the mouse: we draw a cursor when, and only when, we have
// taken the one the game would have drawn.
static void frameCursorPolicy() {
    ImGui::GetIO().MouseDrawCursor = (g_visible.load() && (!g_f1Popped.load() || g_menuMouseHeld.load()))
                                     || Overlay_PromptOpen() || Chat_IsOpen();
}

// The pop-out setting, applied where it can be: between frames, on this thread. The flag is the whole
// switch -- off, ImGui runs its single-window path exactly as before the pop-out existed.
static void popOutPolicy() {
    ImGuiIO& io = ImGui::GetIO();
    if (g_vpAvail && MpPrefs_F1PopOut()) io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    else                                 io.ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
    if (g_vpCloseReq.exchange(false)) {
        g_visible = false;
        SetForegroundWindow(g_gameHwnd);   // Alt+F4 in the pop-out: back to the game, as F1 does
        g_backToGame = true;
    }
    vpPump();
}
// After the game's window is drawn: create/move/draw the pop-out windows. UpdatePlatformWindows runs
// every frame -- it is also ImGui's end-of-frame bookkeeping for the feature, and returns at once
// with the flag off.
static void popOutRender() {
    ImGui::UpdatePlatformWindows();
    if (ImGui::GetIO().ConfigFlags & ImGuiConfigFlags_ViewportsEnable) ImGui::RenderPlatformWindowsDefault();
    g_vpLive = vpAnyLive();
    // THE HANDOFF. The menu was dragged (or ticked) out of the game: its window takes the focus as soon
    // as the button is up -- not during the drag, which the game window's mouse capture is carrying.
    // From then on the lock follows the focus (see the cursor-lock block in hkPresent).
    if (g_popHandoff && !g_menuMouseHeld.load() && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000) &&
        !(GetAsyncKeyState(VK_RBUTTON) & 0x8000) && !(GetAsyncKeyState(VK_MBUTTON) & 0x8000)) {
        g_popHandoff = false;
        ImGuiViewport* vp = ImGui::FindViewportByID(g_f1ViewportId);
        if (vp && vp != ImGui::GetMainViewport() && vp->PlatformHandle && ImGui::GetPlatformIO().Platform_SetWindowFocus)
            ImGui::GetPlatformIO().Platform_SetWindowFocus(vp);
    }
}

// ------------------------------------------------------------------ D3D11 render
static void renderD3D11(IDXGISwapChain* sc) {
    if (!g_rtv11) {
        ID3D11Texture2D* bb = nullptr;
        if (SUCCEEDED(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&bb)) && bb) {
            g_dev11->CreateRenderTargetView(bb, nullptr, &g_rtv11); bb->Release();
        }
        if (!g_rtv11) return;
    }
    // The game's own typeface arrives from the game thread; swapping it means rebuilding the
    // atlas, which may only happen BETWEEN frames -- hence here, and hence the backend's
    // device objects going with it so the new texture is uploaded.
    if (Theme_ConsumePendingFont()) ImGui_ImplDX11_InvalidateDeviceObjects();
    frameCursorPolicy();
    popOutPolicy();
    ImGui_ImplDX11_NewFrame();
    { std::lock_guard<std::recursive_mutex> lk(g_imguiInputMx); ImGui_ImplWin32_NewFrame(); ImGui::NewFrame(); }
    buildUI();
    buildPrompt();
    Nameplates_Draw();
    Chat_Draw();                 // after the plates: a name must not land on top of the talk
    ImGui::Render();
    g_ctx11->OMSetRenderTargets(1, &g_rtv11, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
    popOutRender();
}

// ------------------------------------------------------------------ D3D12 render
static void releaseBB12() {
    for (UINT i = 0; i < MAX_BB; i++) { if (g_bb12[i]) { g_bb12[i]->Release(); g_bb12[i] = nullptr; } }
    g_bbCount = 0;
}
static bool acquireBB12(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC d; if (FAILED(sc->GetDesc(&d))) return false;
    g_bbCount = d.BufferCount; if (g_bbCount > MAX_BB) g_bbCount = MAX_BB; if (!g_bbCount) return false;
    for (UINT i = 0; i < g_bbCount; i++) {
        if (FAILED(sc->GetBuffer(i, __uuidof(ID3D12Resource), (void**)&g_bb12[i])) || !g_bb12[i]) { releaseBB12(); return false; }
        D3D12_CPU_DESCRIPTOR_HANDLE h = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += (SIZE_T)i * g_rtvSize;
        g_dev12->CreateRenderTargetView(g_bb12[i], nullptr, h);
        g_rtv12[i] = h;
    }
    return true;
}
static void renderD3D12(IDXGISwapChain* sc) {
    if (!g_bbCount && !acquireBB12(sc)) return;   // (re)acquired lazily after ResizeBuffers
    UINT idx = g_swap3->GetCurrentBackBufferIndex(); if (idx >= g_bbCount) return;
    // The game's own typeface arrives from the game thread; swapping it means rebuilding the
    // atlas, which may only happen BETWEEN frames -- hence here, and hence the backend's
    // device objects going with it so the new texture is uploaded.
    // (A pop-out frame can still be on the GPU -- its window does not wait for one -- so it is waited
    // for before the font texture it reads is thrown away.)
    if (Theme_ConsumePendingFont()) { ImGui_ImplDX12_OmpWaitViewports(); ImGui_ImplDX12_InvalidateDeviceObjects(); }
    frameCursorPolicy();
    popOutPolicy();
    ImGui_ImplDX12_NewFrame();
    { std::lock_guard<std::recursive_mutex> lk(g_imguiInputMx); ImGui_ImplWin32_NewFrame(); ImGui::NewFrame(); }
    buildUI();
    buildPrompt();
    Nameplates_Draw();
    Chat_Draw();                 // after the plates: a name must not land on top of the talk
    ImGui::Render();
    // by the time buffer idx comes around again its previous frame is done (Present-throttled)
    g_alloc12[idx]->Reset();
    g_list12->Reset(g_alloc12[idx], nullptr);
    D3D12_RESOURCE_BARRIER b; ZeroMemory(&b, sizeof(b));
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = g_bb12[idx];
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_RENDER_TARGET;
    g_list12->ResourceBarrier(1, &b);
    g_list12->OMSetRenderTargets(1, &g_rtv12[idx], FALSE, nullptr);
    g_list12->SetDescriptorHeaps(1, &g_srvHeap);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), g_list12);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter  = D3D12_RESOURCE_STATE_PRESENT;
    g_list12->ResourceBarrier(1, &b);
    g_list12->Close();
    g_queue12->ExecuteCommandLists(1, (ID3D12CommandList* const*)&g_list12);
    popOutRender();
}

// ------------------------------------------------------------------ bind & hooks
static void bindCommon(HWND hwnd) {
    g_gameHwnd = hwnd;
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.MouseDrawCursor = true;    // the game may keep the HW cursor hidden; draw our own.
                                  // Re-decided every frame -- see frameCursorPolicy().
    ImGui::StyleColorsDark();
    ImGui::GetStyle().ScaleAllSizes(1.3f); io.FontGlobalScale = 1.3f;
    // THE POP-OUT'S PLUMBING is installed whatever the setting: the backends register their window
    // handlers only if the flag is up during their Init. vpFinishInit then drops the flag, and each
    // frame raises it again only if the setting is on.
    io.ConfigFlags |= ImGuiConfigFlags_ViewportsEnable;
    io.ConfigViewportsNoDefaultParent = true;   // no owner window: see vpWndProc
    ImGui_ImplWin32_Init(hwnd);
    g_origWndProc = (WNDPROC)SetWindowLongPtrW(hwnd, GWLP_WNDPROC, (LONG_PTR)hkWndProc);
}
static void vpFinishInit() {
    ImGuiIO& io = ImGui::GetIO();
    ImGuiPlatformIO& pio = ImGui::GetPlatformIO();
    g_vpAvail = (io.BackendFlags & ImGuiBackendFlags_PlatformHasViewports) &&
                (io.BackendFlags & ImGuiBackendFlags_RendererHasViewports) &&
                pio.Platform_CreateWindow && pio.Platform_DestroyWindow;
    if (g_vpAvail) {
        g_vpOrigCreate  = pio.Platform_CreateWindow;  pio.Platform_CreateWindow  = vpCreate;
        g_vpOrigDestroy = pio.Platform_DestroyWindow; pio.Platform_DestroyWindow = vpDestroy;
    }
    io.ConfigFlags &= ~ImGuiConfigFlags_ViewportsEnable;
}
static void initFromSwapchain(IDXGISwapChain* sc) {
    DXGI_SWAP_CHAIN_DESC d; if (FAILED(sc->GetDesc(&d)) || !d.OutputWindow) return;
    char cls[32] = {0}; GetClassNameA(d.OutputWindow, cls, sizeof(cls));
    if (strcmp(cls, "UnrealWindow")) return;   // some other swapchain (EOS overlay etc.)

    ID3D11Device* d11 = nullptr; ID3D12Device* d12 = nullptr;
    HRESULT h11 = sc->GetDevice(__uuidof(ID3D11Device), (void**)&d11);
    HRESULT h12 = d11 ? E_FAIL : sc->GetDevice(__uuidof(ID3D12Device), (void**)&d12);
    static bool logged = false;
    if (!logged) {
        ovlogf("[overlay] game swapchain: hwnd=%p fmt=%d buffers=%u d3d11=0x%08lX d3d12=0x%08lX",
               (void*)d.OutputWindow, (int)d.BufferDesc.Format, d.BufferCount,
               (unsigned long)h11, (unsigned long)h12);
        logged = true;
    }
    if (d11) {
        g_dev11 = d11; g_dev11->GetImmediateContext(&g_ctx11);
        bindCommon(d.OutputWindow);
        ImGui_ImplDX11_Init(g_dev11, g_ctx11);
        vpFinishInit();
        g_isD3D12 = false; g_init = true;
        ovlogf("[overlay] ready (D3D11) - press F1 for the menu");
        return;
    }
    if (!d12) { g_dead = true; OvLog("[overlay] swapchain device is neither D3D11 nor D3D12  -- no menu; F8/F9/F6 hotkeys still work"); return; }

    // D3D12: we also need the game's direct queue; wait until the ECL hook has seen it
    ID3D12CommandQueue* q = matchQueue(d12);
    if (!q) { static bool once = false; if (!once) { OvLog("[overlay] d3d12: waiting to capture the game's command queue..."); once = true; }
        d12->Release(); return; }
    if (FAILED(sc->QueryInterface(__uuidof(IDXGISwapChain3), (void**)&g_swap3)) || !g_swap3) {
        d12->Release(); g_dead = true; OvLog("[overlay] no IDXGISwapChain3  -- no menu; F8/F9/F6 hotkeys still work"); return; }
    g_dev12 = d12; g_queue12 = q;

    D3D12_DESCRIPTOR_HEAP_DESC hd; ZeroMemory(&hd, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV; hd.NumDescriptors = MAX_BB;
    if (FAILED(g_dev12->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&g_rtvHeap))) { g_dead = true; OvLog("[overlay] rtv heap failed"); return; }
    g_rtvSize = g_dev12->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    ZeroMemory(&hd, sizeof(hd));
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV; hd.NumDescriptors = 1;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_dev12->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void**)&g_srvHeap))) { g_dead = true; OvLog("[overlay] srv heap failed"); return; }
    for (UINT i = 0; i < MAX_BB; i++)
        if (FAILED(g_dev12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void**)&g_alloc12[i]))) { g_dead = true; OvLog("[overlay] allocator failed"); return; }
    if (FAILED(g_dev12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc12[0], nullptr, __uuidof(ID3D12GraphicsCommandList), (void**)&g_list12))) { g_dead = true; OvLog("[overlay] command list failed"); return; }
    g_list12->Close();

    bindCommon(d.OutputWindow);
    ImGui_ImplDX12_Init(g_dev12, (int)(d.BufferCount ? d.BufferCount : 3), d.BufferDesc.Format, g_srvHeap,
                        g_srvHeap->GetCPUDescriptorHandleForHeapStart(),
                        g_srvHeap->GetGPUDescriptorHandleForHeapStart());
    vpFinishInit();
    g_isD3D12 = true; g_init = true;
    ovlogf("[overlay] ready (D3D12, %u buffers) - press F1 for the menu", d.BufferCount);
}

static HRESULT WINAPI hkPresent(IDXGISwapChain* sc, UINT sync, UINT flags) {
    if (!g_dead) {
        if (!g_init) initFromSwapchain(sc);
        if (g_init) {
            DXGI_SWAP_CHAIN_DESC d;
            if (SUCCEEDED(sc->GetDesc(&d)) && d.OutputWindow == g_gameHwnd) {
                static bool f1Held = false;
                // F1 works from the pop-out too, when that is the window you are in.
                const HWND fg = GetForegroundWindow();
                const bool ours = fg == g_gameHwnd ||
                                  (fg && g_vpAvail && ImGui::FindViewportByPlatformHandle((void*)fg));
                bool now = (GetAsyncKeyState(VK_F1) & 0x8000) && ours;
                if (now && !f1Held) {
                    g_visible = !g_visible.load();
                    // Closed from its own window: back to the game, which takes its lock back as it
                    // comes to the front. (Our process is in front, so it may hand the focus over.)
                    if (!g_visible.load() && fg != g_gameHwnd && g_vpAvail && fg &&
                        ImGui::FindViewportByPlatformHandle((void*)fg)) {
                        SetForegroundWindow(g_gameHwnd);
                        g_backToGame = true;
                    }
                    // Diagnostic for the pop-out: a cursor LOCKED to the game's screen cannot drag
                    // the menu to another one. Said once per open, only with the setting on.
                    if (g_visible.load() && g_vpAvail && MpPrefs_F1PopOut()) {
                        RECT c = {}, v = { GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN), 0, 0 };
                        v.right  = v.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
                        v.bottom = v.top  + GetSystemMetrics(SM_CYVIRTUALSCREEN);
                        if (GetClipCursor(&c)) {
                            const bool locked = c.left > v.left || c.top > v.top || c.right < v.right || c.bottom < v.bottom;
                            ovlogf("[overlay] F1 opened (pop-out on): cursor %s (%ld,%ld)-(%ld,%ld), desktop (%ld,%ld)-(%ld,%ld)",
                                   locked ? "LOCKED to" : "free,", c.left, c.top, c.right, c.bottom,
                                   v.left, v.top, v.right, v.bottom);
                        }
                    }
                }
                f1Held = now;
                // A lost button-up must not leave the game window's input with the menu for good.
                if (g_menuMouseHeld.load() && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000) &&
                    !(GetAsyncKeyState(VK_RBUTTON) & 0x8000) && !(GetAsyncKeyState(VK_MBUTTON) & 0x8000))
                    g_menuMouseHeld = false;
                // THE CURSOR LOCK (see hkClipCursor), pop-out setting on. It FOLLOWS THE FOCUS: off while
                // the menu has the mouse -- the menu is up in the game, a drag that started there is
                // still going, the menu is being handed its own window, or its window is the one in
                // front -- and given back only when the GAME is in front. Relying on the game to drop
                // its lock on losing focus did not hold: it does not, and a menu clicked into after a
                // click on the game dragged into the old wall at the screen edge.
                {
                    static bool menuHadMouse = false;
                    const ImGuiViewport* fgVp = fg ? ImGui::FindViewportByPlatformHandle((void*)fg) : nullptr;
                    const bool popFront = fgVp && fgVp != ImGui::GetMainViewport();
                    const bool menuHasMouse = g_vpAvail && MpPrefs_F1PopOut() && g_visible.load() &&
                                              (!g_f1Popped.load() || g_menuMouseHeld.load() || g_popHandoff || popFront);
                    if (menuHasMouse) g_backToGame = false;
                    if (menuHasMouse != menuHadMouse) {
                        menuHadMouse = menuHasMouse;
                        clipHoldOff(menuHasMouse, fg == g_gameHwnd || g_backToGame.load());
                        if (!menuHasMouse) g_backToGame = false;
                    }
                }
                { static uint64_t lastFrameMs = 0;
                  if (g_visible.load()) noteGap("drawing frames", lastFrameMs); else lastFrameMs = 0; }
                // g_vpLive: a pop-out window still exists. ImGui retires one two frames after the menu
                // stops using it, so frames keep running until it has -- stop early and the window
                // would stay on the other screen, frozen on its last picture.
                if (g_visible.load() || Overlay_PromptOpen() || Chat_HasVisible()
                    || Nameplates_HasVisible() || g_vpLive) {
                    if (g_isD3D12) renderD3D12(sc); else renderD3D11(sc);
                } else {
                    // NO FRAME, SO NOTHING MAY PILE UP. Since 1.2.4 the game draws the names and the
                    // chat, so ImGui runs NO frames at all during normal play -- but the window hook
                    // still feeds it: every key release, and everything typed while chat is open, each
                    // one five events (the key plus Ctrl/Shift/Alt/Super). Nothing drained them, so a
                    // session's worth of typing waited in the queue until F1 next opened, and ImGui
                    // trickles a queue one repeated key-change per frame -- every capital letter is a
                    // Shift toggle. The cursor's new moves sat behind the whole backlog: stuck for
                    // seconds, then played back. Worse the longer the session. Field-reported exactly so.
                    // Nobody is looking at ImGui here, so its input is simply discarded, and every key
                    // and button released -- which also covers what feeding the releases was for (an
                    // Escape left held down when the gate shut mid-keystroke).
                    std::lock_guard<std::recursive_mutex> lk(g_imguiInputMx);
                    ImGuiIO& io = ImGui::GetIO();
                    io.ClearEventsQueue();
                    io.ClearInputKeys();
                    io.ClearInputMouse();
                }
            }
        }
    }
    return o_Present(sc, sync, flags);
}

static HRESULT WINAPI hkResizeBuffers(IDXGISwapChain* sc, UINT n, UINT w, UINT h, DXGI_FORMAT f, UINT fl) {
    // Every swapchain in the process resizes through this one hook -- the pop-out's included, from
    // inside our own frame -- and only the GAME's owns the buffers held here.
    DXGI_SWAP_CHAIN_DESC d;
    const bool game = !g_gameHwnd || FAILED(sc->GetDesc(&d)) || d.OutputWindow == g_gameHwnd;
    if (game) {
        if (g_rtv11) { g_rtv11->Release(); g_rtv11 = nullptr; }   // both recreated lazily
        releaseBB12();
    }
    return o_ResizeBuffers(sc, n, w, h, f, fl);
}

static DWORD WINAPI ovlThread(LPVOID) {
    HMODULE d3d = nullptr;
    for (int i = 0; i < 240 && !d3d; i++) { d3d = GetModuleHandleA("d3d11.dll"); if (!d3d) Sleep(500); }
    if (!d3d) { OvLog("[overlay] d3d11.dll never loaded  -- no menu; F8/F9/F6 hotkeys still work"); return 0; }
    Sleep(2000); // let the game create its real device/swapchain first

    MH_STATUS ms = MH_Initialize();   // dllmain's EOS tick hook may already have init'd it
    if (ms != MH_OK && ms != MH_ERROR_ALREADY_INITIALIZED) { ovlogf("[overlay] MinHook init failed (%d)", ms); return 0; }

    // The game's cursor lock, for the pop-out (see hkClipCursor). A failure costs only that: the
    // lock is then lifted by a plain ClipCursor call and the game may put it straight back.
    {
        LPVOID target = nullptr;
        if (MH_CreateHookApiEx(L"user32", "ClipCursor", (LPVOID)&hkClipCursor, (LPVOID*)&o_ClipCursor, &target) != MH_OK ||
            !target || MH_EnableHook(target) != MH_OK) {
            o_ClipCursor = nullptr;
            OvLog("[overlay] ClipCursor hook failed -- the pop-out may not be draggable off the game's screen");
        }
    }

    // D3D12 queue capture first, so the game's queue is known by the time Present binds.
    if (GetModuleHandleA("d3d12.dll")) {
        ID3D12Device* dev = nullptr;
        if (SUCCEEDED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device), (void**)&dev)) && dev) {
            D3D12_COMMAND_QUEUE_DESC qd; ZeroMemory(&qd, sizeof(qd));
            ID3D12CommandQueue* q = nullptr;
            if (SUCCEEDED(dev->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void**)&q)) && q) {
                void** vt = *(void***)q;
                if (MH_CreateHook(vt[10] /*ExecuteCommandLists*/, (void*)&hkECL, (void**)&o_ECL) == MH_OK)
                    MH_EnableHook(vt[10]);
                q->Release();
            }
            dev->Release();
        }
    }

    // throwaway D3D11 swapchain just to read the shared DXGI vtable
    WNDCLASSEXA wc = { sizeof(wc) }; wc.lpfnWndProc = DefWindowProcA;
    wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "SMPOvlDummy";
    RegisterClassExA(&wc);
    HWND hw = CreateWindowExA(0, wc.lpszClassName, "", WS_OVERLAPPED, 0, 0, 2, 2, nullptr, nullptr, wc.hInstance, nullptr);
    DXGI_SWAP_CHAIN_DESC sd = {};
    sd.BufferCount = 1; sd.BufferDesc.Width = 2; sd.BufferDesc.Height = 2;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.BufferDesc.RefreshRate.Numerator = 60; sd.BufferDesc.RefreshRate.Denominator = 1;
    sd.OutputWindow = hw; sd.SampleDesc.Count = 1; sd.Windowed = TRUE;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
    IDXGISwapChain* sc = nullptr; ID3D11Device* dev = nullptr;
    HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                               D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, nullptr);
    if (FAILED(hr) || !sc) {
        ovlogf("[overlay] dummy swapchain failed (0x%08lX)  -- no menu; F8/F9/F6 hotkeys still work", (unsigned long)hr);
        if (hw) DestroyWindow(hw);
        return 0;
    }
    void** vt = *(void***)sc;
    void* pPresent = vt[8]; void* pResize = vt[13];
    sc->Release(); dev->Release(); DestroyWindow(hw); UnregisterClassA(wc.lpszClassName, wc.hInstance);

    if (MH_CreateHook(pPresent, (void*)&hkPresent, (void**)&o_Present) != MH_OK || MH_EnableHook(pPresent) != MH_OK) {
        OvLog("[overlay] Present hook failed  -- no menu; F8/F9/F6 hotkeys still work"); return 0;
    }
    if (MH_CreateHook(pResize, (void*)&hkResizeBuffers, (void**)&o_ResizeBuffers) == MH_OK) MH_EnableHook(pResize);
    OvLog("[overlay] Present hooked -- waiting for the game swapchain");
    return 0;
}

void Overlay_Install() { CreateThread(nullptr, 0, ovlThread, nullptr, 0, nullptr); }
